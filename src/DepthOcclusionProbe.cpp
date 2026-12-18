#include "DepthOcclusionProbe.h"

#include <algorithm>
#include <numeric>
#include <utility>

namespace DepthOcclusion
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Clock = std::chrono::steady_clock;

		// D3D Get methods AddRef each non-null output slot. Duplicate views
		// are released by slot because each output carries its own reference.
		template <class T, std::size_t N>
		bool ReleaseAndCheck(std::array<T*, N>& objects)
		{
			bool any = false;
			for (auto* object : objects) {
				if (object) {
					any = true;
					object->Release();
				}
			}
			return any;
		}
	}

	bool Probe::Arm(ID3D11DeviceContext* immediate, uint32_t frames, uint32_t stride, uint32_t budget, Mode mode)
	{
		if (context || !immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
			!frames || frames > 360 || !stride || stride > 32768 || !budget || budget > 16 ||
			mode > Mode::GpuControl)
			return false;

		Report next{};
		next.frames = frames;
		next.stride = stride;
		next.budget = budget;
		next.mode = mode;
		next.samples.reserve(static_cast<std::size_t>(frames) * budget);

		ComPtr<ID3D11Device> device;
		immediate->GetDevice(device.GetAddressOf());
		const auto create = [&](D3D11_QUERY type, ComPtr<ID3D11Query>& query) {
			const D3D11_QUERY_DESC descriptor{ type, 0 };
			return SUCCEEDED(device->CreateQuery(&descriptor, query.GetAddressOf()));
		};
		bool allocated = true;
		if (mode == Mode::Visibility) {
			for (auto& slot : slots)
				allocated = allocated && create(D3D11_QUERY_OCCLUSION, slot.query);
		} else if (mode != Mode::Cpu) {
			for (auto& slot : timestampFrames) {
				allocated = allocated && create(D3D11_QUERY_TIMESTAMP_DISJOINT, slot.disjoint);
				for (uint32_t i = 0; i < budget; ++i) {
					auto& pair = slot.pairs[i];
					allocated = allocated && create(D3D11_QUERY_TIMESTAMP, pair.begin)
					                      && create(D3D11_QUERY_TIMESTAMP, pair.end);
				}
			}
		}
		if (!allocated) {
			slots = {};
			timestampFrames = {};
			return false;
		}

		uavCount = device->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_1 ?
			D3D11_1_UAV_SLOT_COUNT : D3D11_PS_CS_UAV_REGISTER_COUNT;
		context = immediate;
		report = std::move(next);
		frame = 0;
		phase = report.stride - 1;
		return true;
	}

	void Probe::Abort() noexcept
	{
		for (auto& sample : report.samples)
			if (sample.status == Status::Pending)
				sample.status = Status::GpuUnavailable;
		report.queryFailure = true;
		EndFrame();
		slots = {};
		timestampFrames = {};
		context.Reset();
	}

	void Probe::BeginFrame()
	{
		if (!context || frameActive)
			return;
		++frame;
		if (report.mode == Mode::Visibility)
			CollectVisibility();
		else if (report.mode != Mode::Cpu)
			CollectTimestamps();
		if (frame > report.frames) {
			const bool visibilityPending = std::any_of(slots.begin(), slots.end(), [](const Slot& slot) { return slot.sample != 0; });
			const bool timingPending = std::any_of(timestampFrames.begin(), timestampFrames.end(),
				[](const TimestampFrame& slot) { return slot.frame != 0; });
			if (!visibilityPending && !timingPending) {
				slots = {};
				timestampFrames = {};
				context.Reset();
			}
			return;
		}

		ordinal = 0;
		dispatchOrdinal = 0;
		emitted = 0;
		// Use a stride permutation across frames. Consecutive frames neither
		// restart at draw one nor select only one region of a long draw list.
		uint32_t step = report.stride / 2 + 1;
		while (std::gcd(step, report.stride) != 1)
			++step;
		phase = (phase + step) % report.stride;
		frameActive = true;
		if (report.mode == Mode::Gpu || report.mode == Mode::GpuControl) {
			for (auto& slot : timestampFrames) {
				if (slot.disjoint && !slot.frame) {
					currentTimestamps = &slot;
					slot.frame = frame;
					slot.used = 0;
					context->Begin(slot.disjoint.Get());
					break;
				}
			}
		}
	}

	void Probe::EndFrame() noexcept
	{
		if (currentTimestamps) {
			context->End(currentTimestamps->disjoint.Get());
			currentTimestamps = nullptr;
		}
		frameActive = false;
		expectedDSV = nullptr;
	}

	bool Probe::BeginDepth(ID3D11DepthStencilView* expectedMainDSV) noexcept
	{
		if (!frameActive || !expectedMainDSV)
			return false;
		expectedDSV = expectedMainDSV;
		return true;
	}

	void Probe::EndDepth() noexcept
	{
		expectedDSV = nullptr;
	}

	Dispatch Probe::MarkDispatch(Material material, bool geometryKnown, uint32_t technique,
		ID3D11Buffer* vertexBuffer, ID3D11Buffer* indexBuffer) noexcept
	{
		return { material, geometryKnown ? ++dispatchOrdinal : 0, technique, vertexBuffer, indexBuffer };
	}

	void Probe::CollectVisibility()
	{
		for (auto& slot : slots) {
			if (!slot.sample)
				continue;
			auto& sample = report.samples[slot.sample - 1];
			UINT64 surviving{};
			const auto code = context->GetData(slot.query.Get(), &surviving, sizeof(surviving),
				D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (code == S_FALSE && frame - sample.frame <= expiry)
				continue;
			if (code == S_OK) {
				sample.status = Status::Resolved;
				sample.survivingSamples = surviving;
			} else {
				sample.status = Status::GpuUnavailable;
				report.queryFailure = true;
				slot.query.Reset();
			}
			slot.sample = 0;
		}
	}

	void Probe::CollectTimestamps()
	{
		const auto read = [&](ID3D11Query* query, auto& data) {
			return context->GetData(query, &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH);
		};
		for (auto& slot : timestampFrames) {
			if (!slot.frame)
				continue;
			const bool expired = frame - slot.frame > expiry;
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
			const auto code = read(slot.disjoint.Get(), disjoint);
			if (code == S_FALSE && !expired)
				continue;

			bool stillPending = false;
			bool retireSlot = code != S_OK;
			for (uint32_t i = 0; i < slot.used; ++i) {
				auto& pair = slot.pairs[i];
				if (!pair.sample)
					continue;
				auto& sample = report.samples[pair.sample - 1];
				if (code != S_OK) {
					sample.status = Status::GpuUnavailable;
				} else if (!disjoint.Frequency || disjoint.Disjoint) {
					sample.status = Status::Disjoint;
				} else {
					UINT64 start{}, end{};
					auto status = read(pair.begin.Get(), start);
					if (status == S_OK)
						status = read(pair.end.Get(), end);
					if (status == S_FALSE && !expired) {
						stillPending = true;
						continue;
					}
					if (status == S_OK && end >= start) {
						sample.gpuMs = static_cast<double>(end - start) * 1000.0 / static_cast<double>(disjoint.Frequency);
						sample.status = Status::Resolved;
					} else {
						sample.status = Status::GpuUnavailable;
						retireSlot = true;
					}
				}
				pair.sample = 0;
			}
			if (stillPending && !retireSlot)
				continue;
			if (retireSlot) {
				report.queryFailure = true;
				for (uint32_t i = 0; i < slot.used; ++i) {
					if (const auto pending = slot.pairs[i].sample)
						report.samples[pending - 1].status = Status::GpuUnavailable;
				}
				slot = {};
			} else {
				slot.frame = 0;
			}
		}
	}

	bool Probe::MatchesDispatch(const Dispatch& dispatch)
	{
		if (!dispatch.ordinal || !dispatch.vertexBuffer || !dispatch.indexBuffer)
			return false;
		ComPtr<ID3D11Buffer> vertex, index;
		UINT stride{}, vertexOffset{}, indexOffset{};
		DXGI_FORMAT format{};
		context->IAGetVertexBuffers(0, 1, vertex.GetAddressOf(), &stride, &vertexOffset);
		context->IAGetIndexBuffer(index.GetAddressOf(), &format, &indexOffset);
		return vertex.Get() == dispatch.vertexBuffer && index.Get() == dispatch.indexBuffer;
	}

	Status Probe::CheckTimingTarget()
	{
		ComPtr<ID3D11DepthStencilView> depth;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> color{};
		context->OMGetRenderTargets(static_cast<UINT>(color.size()), color.data(), depth.GetAddressOf());
		const bool hasColor = ReleaseAndCheck(color);
		if (depth.Get() != expectedDSV)
			return Status::UnexpectedTarget;
		return hasColor ? Status::ColorOrUav : Status::Pending;
	}

	Status CheckVisibilityState(ID3D11DeviceContext* context, ID3D11DepthStencilView* expectedMainDSV,
		uint32_t uavCount, D3D11_COMPARISON_FUNC& depthFunc)
	{
		if (!context || !expectedMainDSV || !uavCount || uavCount > D3D11_1_UAV_SLOT_COUNT)
			return Status::UnexpectedTarget;

		ComPtr<ID3D11DepthStencilView> depth;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> color{};
		context->OMGetRenderTargets(static_cast<UINT>(color.size()), color.data(), depth.GetAddressOf());
		const bool hasColor = ReleaseAndCheck(color);
		if (depth.Get() != expectedMainDSV)
			return Status::UnexpectedTarget;
		if (hasColor)
			return Status::ColorOrUav;

		std::array<ID3D11UnorderedAccessView*, D3D11_1_UAV_SLOT_COUNT> uavs{};
		context->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, uavCount, uavs.data());
		if (ReleaseAndCheck(uavs))
			return Status::ColorOrUav;

		ComPtr<ID3D11PixelShader> pixel;
		context->PSGetShader(pixel.GetAddressOf(), nullptr, nullptr);
		if (pixel)
			return Status::PixelShader;

		std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> stream{};
		context->SOGetTargets(static_cast<UINT>(stream.size()), stream.data());
		if (ReleaseAndCheck(stream))
			return Status::StreamOutput;

		ComPtr<ID3D11Predicate> predicate;
		BOOL predicateValue{};
		context->GetPredication(predicate.GetAddressOf(), &predicateValue);
		if (predicate)
			return Status::Predication;

		D3D11_DEPTH_STENCIL_VIEW_DESC view{};
		depth->GetDesc(&view);

		ComPtr<ID3D11DepthStencilState> state;
		UINT stencil{};
		context->OMGetDepthStencilState(state.GetAddressOf(), &stencil);
		D3D11_DEPTH_STENCIL_DESC depthState{};
		if (state)
			state->GetDesc(&depthState);
		else {
			depthState.DepthEnable = TRUE;
			depthState.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
			depthState.DepthFunc = D3D11_COMPARISON_LESS;
		}

		depthFunc = depthState.DepthFunc;
		if (!depthState.DepthEnable || depthState.StencilEnable ||
			depthState.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL ||
			(view.Flags & D3D11_DSV_READ_ONLY_DEPTH) ||
			(depthState.DepthFunc != D3D11_COMPARISON_LESS && depthState.DepthFunc != D3D11_COMPARISON_LESS_EQUAL))
			return Status::DepthState;

		return Status::Pending;
	}

	Sample* Probe::Select(Dispatch dispatch, uint32_t indexCount)
	{
		if (!expectedDSV || indexCount == 0)
			return nullptr;
		const auto materialIndex = static_cast<std::size_t>(dispatch.material);
		if (materialIndex >= report.calls.size())
			return nullptr;

		++report.calls[materialIndex];
		const uint32_t index = ordinal++;
		if ((index % report.stride) != phase)
			return nullptr;
		if (emitted == report.budget) {
			++report.budgetDropped;
			return nullptr;
		}
		++emitted;

		auto& sample = report.samples.emplace_back();
		sample.frame = frame;
		sample.ordinal = index + 1;
		sample.material = dispatch.material;
		sample.indexCount = indexCount;
		sample.dispatchOrdinal = MatchesDispatch(dispatch) ? dispatch.ordinal : 0;
		sample.technique = dispatch.technique;
		return &sample;
	}

	ID3D11Query* Probe::Visibility(Sample& sample)
	{
		sample.status = CheckVisibilityState(context.Get(), expectedDSV, uavCount, sample.depthFunc);
		if (sample.status != Status::Pending)
			return nullptr;
		for (auto& slot : slots) {
			if (slot.query && !slot.sample) {
				slot.sample = report.samples.size();
				return slot.query.Get();
			}
		}
		sample.status = Status::GpuUnavailable;
		return nullptr;
	}

	Probe::TimestampPair* Probe::Timing(Sample& sample)
	{
		if (!currentTimestamps) {
			sample.status = Status::GpuUnavailable;
			return nullptr;
		}
		auto& pair = currentTimestamps->pairs[currentTimestamps->used++];
		pair.sample = report.samples.size();
		return &pair;
	}

	Probe::Draw::Draw(Probe& probe, ID3D11DeviceContext* immediate, Dispatch dispatch, uint32_t indexCount)
	{
		if (immediate != probe.context.Get())
			return;
		auto* sample = probe.Select(dispatch, indexCount);
		if (!sample)
			return;
		context = immediate;
		if (probe.report.mode == Mode::Visibility) {
			query = probe.Visibility(*sample);
			if (query)
				context->Begin(query);
		} else if ((sample->status = probe.CheckTimingTarget()) != Status::Pending) {
			return;
		} else if (probe.report.mode == Mode::Cpu) {
			cpuSample = sample;
			started = Clock::now();
		} else if (auto* pair = probe.Timing(*sample)) {
			context->End(pair->begin.Get());
			if (probe.report.mode == Mode::GpuControl)
				context->End(pair->end.Get());
			else
				endTimestamp = pair->end.Get();
		}
	}

	Probe::Draw::~Draw()
	{
		if (cpuSample) {
			cpuSample->cpuMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
			cpuSample->status = Status::Resolved;
		}
		if (endTimestamp)
			context->End(endTimestamp);
		if (query)
			context->End(query);
	}
}
