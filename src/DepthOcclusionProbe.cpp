#include "DepthOcclusionProbe.h"

#include <algorithm>
#include <numeric>
#include <utility>

namespace DepthOcclusion
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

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

	bool Probe::Arm(ID3D11DeviceContext* immediate, uint32_t frames, uint32_t stride, uint32_t budget)
	{
		if (context || !immediate || immediate->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE ||
			!frames || frames > 360 || !stride || stride > 32768 || !budget || budget > 16)
			return false;

		Report next{};
		next.frames = frames;
		next.stride = stride;
		next.budget = budget;
		next.samples.reserve(static_cast<std::size_t>(frames) * budget);

		ComPtr<ID3D11Device> device;
		immediate->GetDevice(device.GetAddressOf());
		const D3D11_QUERY_DESC descriptor{ D3D11_QUERY_OCCLUSION, 0 };
		for (auto& slot : slots) {
			if (FAILED(device->CreateQuery(&descriptor, slot.query.GetAddressOf()))) {
				slots = {};
				next.queryFailure = true;
				report = std::move(next);
				return false;
			}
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
		slots = {};
		EndFrame();
		context.Reset();
	}
	void Probe::BeginFrame()
	{
		if (!context || frameActive)
			return;
		++frame;
		Collect();
		if (frame > report.frames) {
			if (std::none_of(slots.begin(), slots.end(), [](const Slot& slot) { return slot.sample != 0; })) {
				slots = {};
				context.Reset();
			}
			return;
		}

		ordinal = 0;
		emitted = 0;
		// Use a stride permutation across frames. Consecutive frames neither
		// restart at draw one nor select only one region of a long draw list.
		uint32_t step = report.stride / 2 + 1;
		while (std::gcd(step, report.stride) != 1)
			++step;
		phase = (phase + step) % report.stride;
		frameActive = true;
	}

	void Probe::EndFrame() noexcept
	{
		frameActive = false;
		expectedDSV = nullptr;
	}

	void Probe::BeginDepth(ID3D11DepthStencilView* expectedMainDSV) noexcept
	{
		if (frameActive)
			expectedDSV = expectedMainDSV;
	}

	void Probe::EndDepth() noexcept
	{
		expectedDSV = nullptr;
	}

	void Probe::Collect()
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

	Status Probe::CheckState(Sample& sample)
	{
		ComPtr<ID3D11DepthStencilView> depth;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> color{};
		context->OMGetRenderTargets(static_cast<UINT>(color.size()), color.data(), depth.GetAddressOf());
		const bool hasColor = ReleaseAndCheck(color);
		if (depth.Get() != expectedDSV)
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

		sample.depthFunc = depthState.DepthFunc;
		if (!depthState.DepthEnable || depthState.StencilEnable ||
			depthState.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL ||
			(view.Flags & D3D11_DSV_READ_ONLY_DEPTH) ||
			(depthState.DepthFunc != D3D11_COMPARISON_LESS && depthState.DepthFunc != D3D11_COMPARISON_LESS_EQUAL))
			return Status::DepthState;

		return Status::Pending;
	}

	ID3D11Query* Probe::Start(Material material, uint32_t indexCount)
	{
		if (!expectedDSV || indexCount == 0)
			return nullptr;
		const auto materialIndex = static_cast<std::size_t>(material);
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

		auto& sample = report.samples.emplace_back(Sample{ frame, index + 1, material, indexCount });
		sample.status = CheckState(sample);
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

	Probe::Draw::Draw(Probe& probe, ID3D11DeviceContext* immediate, Material material, uint32_t indexCount)
	{
		if (immediate != probe.context.Get())
			return;
		query = probe.Start(material, indexCount);
		if (!query)
			return;
		context = immediate;
		context->Begin(query);
	}

	Probe::Draw::~Draw()
	{
		if (query)
			context->End(query);
	}
}
