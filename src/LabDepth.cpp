#include "LabDepth.h"
#include "LabGpuReplay.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <mutex>
#include <utility>

namespace LabDepth
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Clock = std::chrono::steady_clock;

		constexpr uint32_t maxFrames = 600;
		constexpr uint32_t queryTimeoutFrames = 120;

		enum class Phase
		{
			Idle,
			Queued,
			Recording
		};

		struct TimestampPair
		{
			ComPtr<ID3D11Query> begin, end;
		};

		struct Slot
		{
			ComPtr<ID3D11Query> disjoint;
			std::array<TimestampPair, Frame::sampleLimit> timestamps;
			uint32_t frame{};
			uint32_t age{};
		};

		std::atomic<Phase> phase{ Phase::Idle };
		std::mutex mutex;
		uint32_t sequence{};
		uint32_t requestedFrames{};
		Mode requestedMode{};
		std::optional<Report> completed;

		Report report;
		std::array<Slot, 6> slots;
		ComPtr<ID3D11DeviceContext> context;
		thread_local Frame* currentFrame{};
		thread_local Slot* currentSlot{};
		thread_local bool census{};
		thread_local uint32_t fullScopes{};

		struct OcclusionRequest
		{
			uint32_t id{};
			uint32_t frames{};
			uint32_t stride{};
			uint32_t budget{};
			DepthOcclusion::Mode mode{};
		};

		std::atomic<Phase> occlusionPhase{ Phase::Idle };
		OcclusionRequest occlusionRequest;
		std::shared_ptr<const OcclusionResult> completedOcclusion;
		DepthOcclusion::Probe occlusionProbe;
		ID3D11DeviceContext* occlusionContext{};
		thread_local bool occlusionDepthActive{};
		thread_local ID3D11DepthStencilView* expectedPrepassDepth{};
		thread_local std::optional<D3D11_VIEWPORT> prepassViewport;
		thread_local DepthOcclusion::Dispatch occlusionDispatch;

		void PublishOcclusion(DepthOcclusion::Report result, uint32_t measuredFrames)
		{
			std::scoped_lock lock(mutex);
			completedOcclusion = std::make_shared<OcclusionResult>(OcclusionResult{
				occlusionRequest.id, measuredFrames, std::move(result)
			});
			occlusionContext = nullptr;
			occlusionPhase.store(Phase::Idle);
		}
		bool AllocateQueries()
		{
			ComPtr<ID3D11Device> device;
			context->GetDevice(device.GetAddressOf());
			const D3D11_QUERY_DESC disjoint{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			const D3D11_QUERY_DESC stamp{ D3D11_QUERY_TIMESTAMP, 0 };
			for (auto& slot : slots) {
				if (FAILED(device->CreateQuery(&disjoint, slot.disjoint.GetAddressOf())))
					return false;
				for (auto& pair : slot.timestamps) {
					if (FAILED(device->CreateQuery(&stamp, pair.begin.GetAddressOf())) ||
						FAILED(device->CreateQuery(&stamp, pair.end.GetAddressOf())))
						return false;
				}
			}
			return true;
		}

		void Publish()
		{
			slots = {};
			context.Reset();
			std::scoped_lock lock(mutex);
			completed = std::move(report);
			phase.store(Phase::Idle);
		}

		HRESULT Resolve(const Slot& slot, Frame& frame)
		{
			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data{};
			auto result = context->GetData(slot.disjoint.Get(), &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (result != S_OK)
				return result;
			if (data.Disjoint || !data.Frequency)
				return E_FAIL;

			std::array<double, Frame::sampleLimit> times{};
			const auto toMs = 1000.0 / static_cast<double>(data.Frequency);
			for (uint32_t i = 0; i < frame.sampleCount; ++i) {
				UINT64 start{}, end{};
				result = context->GetData(slot.timestamps[i].begin.Get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (result != S_OK)
					return result;
				result = context->GetData(slot.timestamps[i].end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (result != S_OK)
					return result;
				if (end < start)
					return E_FAIL;
				times[i] = static_cast<double>(end - start) * toMs;
			}
			for (uint32_t i = 0; i < frame.sampleCount; ++i)
				frame.samples[i].gpuMs = times[i];
			return S_OK;
		}

		void Collect(Slot& slot)
		{
			if (!slot.frame)
				return;
			auto& frame = report.frames[slot.frame - 1];
			const auto result = Resolve(slot, frame);
			if (result == S_FALSE && ++slot.age <= queryTimeoutFrames)
				return;
			frame.gpuStatus = result == S_OK ? GpuStatus::Valid : GpuStatus::Invalid;
			if (result == S_FALSE)
				slot = {};  // An expired command may still be in flight.
			else
				slot.frame = 0;
		}
	}

	bool Arm(uint32_t frames, Mode mode)
	{
		if (!frames || frames > maxFrames || (mode != Mode::Timing && mode != Mode::FullTiming && mode != Mode::Census))
			return false;
		std::scoped_lock lock(mutex);
		if (phase.load() != Phase::Idle || OcclusionBusy())
			return false;
		++sequence;
		completed.reset();
		requestedFrames = frames;
		requestedMode = mode;
		phase.store(Phase::Queued);
		return true;
	}

	std::optional<Report> Read()
	{
		std::scoped_lock lock(mutex);
		return completed;
	}

	void BeginFrame(ID3D11DeviceContext* deviceContext)
	{
		const auto state = phase.load();
		if (state == Phase::Idle || currentFrame || !deviceContext)
			return;

		if (state == Phase::Queued) {
			phase.store(Phase::Recording);
			report = {};
			report.captureId = sequence;
			report.requestedFrames = requestedFrames;
			report.mode = requestedMode;
			report.frames.reserve(requestedFrames);
			context = deviceContext;
			if (report.mode != Mode::Census && !AllocateQueries()) {
				report.queryFailure = true;
				slots = {};
			}
			// Start on the frame after query allocation.
			return;
		} else if (deviceContext != context.Get()) {
			report.queryFailure = true;
			for (const auto& slot : slots)
				if (slot.frame)
					report.frames[slot.frame - 1].gpuStatus = GpuStatus::Invalid;
			Publish();
			return;
		}

		Slot* available = nullptr;
		bool pending = false;
		for (auto& slot : slots) {
			Collect(slot);
			if (slot.frame)
				pending = true;
			else if (slot.disjoint && !available)
				available = &slot;
		}
		if (report.frames.size() == report.requestedFrames) {
			if (!pending)
				Publish();
			return;
		}

		currentFrame = &report.frames.emplace_back();
		currentFrame->number = static_cast<uint32_t>(report.frames.size());
		census = report.mode == Mode::Census;
		if (census)
			return;

		currentFrame->gpuStatus = available ? GpuStatus::Pending : GpuStatus::NoSlot;
		currentSlot = available;
		if (currentSlot) {
			currentSlot->frame = currentFrame->number;
			currentSlot->age = 0;
			context->Begin(currentSlot->disjoint.Get());
		}
	}

	void EndFrame()
	{
		if (occlusionPhase.load() == Phase::Recording)
			occlusionProbe.EndFrame();
		if (currentSlot)
			context->End(currentSlot->disjoint.Get());
		currentSlot = nullptr;
		currentFrame = nullptr;
		census = false;
		fullScopes = 0;
	}

	bool ArmOcclusion(uint32_t frames, uint32_t stride, uint32_t budget, DepthOcclusion::Mode mode)
	{
		if (!frames || frames > 360 || !stride || stride > 32768 || !budget || budget > 16 ||
			mode > DepthOcclusion::Mode::GpuControl)
			return false;
		std::scoped_lock lock(mutex);
		if (OcclusionBusy() || phase.load() != Phase::Idle)
			return false;
		occlusionRequest = { ++sequence, frames, stride, budget, mode };
		occlusionPhase.store(Phase::Queued);
		return true;
	}

	bool OcclusionBusy() noexcept
	{
		return occlusionPhase.load() != Phase::Idle;
	}

	bool Busy() noexcept
	{
		return phase.load() != Phase::Idle || OcclusionBusy();
	}

	std::shared_ptr<const OcclusionResult> ReadOcclusion()
	{
		std::scoped_lock lock(mutex);
		return completedOcclusion;
	}

	void BeginOcclusionFrame(ID3D11DeviceContext* deviceContext, bool drawHookAvailable)
	{
		const auto state = occlusionPhase.load();
		if (state == Phase::Idle)
			return;
		if (state == Phase::Queued) {
			const auto [id, frames, stride, budget, mode] = occlusionRequest;
			if (!drawHookAvailable || !occlusionProbe.Arm(deviceContext, frames, stride, budget, mode)) {
				DepthOcclusion::Report failed{};
				failed.frames = frames;
				failed.stride = stride;
				failed.budget = budget;
				failed.mode = mode;
				failed.queryFailure = true;
				PublishOcclusion(std::move(failed), 0);
				return;
			}
			occlusionContext = deviceContext;
			occlusionPhase.store(Phase::Recording);
			return;  // Leave the query allocation frame outside the samples.
		}

		if (!drawHookAvailable || deviceContext != occlusionContext)
			occlusionProbe.Abort();
		else
			occlusionProbe.BeginFrame();

		if (occlusionProbe.Done()) {
			const auto measuredFrames = occlusionProbe.MeasuredFrames();
			PublishOcclusion(occlusionProbe.TakeReport(), measuredFrames);
		}
	}

	bool InOcclusionDepth(ID3D11DeviceContext* drawContext) noexcept
	{
		// The rasterizer may already be drawing a cubemap when RenderWorld starts.
		// Snapshot an indexed draw inside RenderDepth on the actual main DSV.
		if (drawContext && expectedPrepassDepth && !prepassViewport &&
		    drawContext->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
			ComPtr<ID3D11DepthStencilView> bound;
			drawContext->OMGetRenderTargets(0, nullptr, bound.GetAddressOf());
			if (bound.Get() == expectedPrepassDepth) {
				D3D11_VIEWPORT vp{};
				UINT count = 1;
				drawContext->RSGetViewports(&count, &vp);
				if (count == 1)
					prepassViewport = vp;
			}
		}
		return occlusionDepthActive;
	}

	std::optional<D3D11_VIEWPORT> TakePrepassViewport() noexcept
	{
		return std::exchange(prepassViewport, std::nullopt);
	}

	OcclusionDepth::OcclusionDepth(ID3D11DepthStencilView* depth)
	{
		if (depth && !expectedPrepassDepth && LabGpuReplay::PrepassRequested()) {
			prepassViewport.reset();
			expectedPrepassDepth = depth;
			sampling = true;
		}
		if (!depth || occlusionDepthActive || occlusionPhase.load() != Phase::Recording)
			return;
		opened = occlusionProbe.BeginDepth(depth);
		occlusionDepthActive = opened;
	}

	OcclusionDepth::~OcclusionDepth()
	{
		if (sampling)
			expectedPrepassDepth = nullptr;
		if (opened) {
			occlusionProbe.EndDepth();
			occlusionDepthActive = false;
		}
	}

	void OcclusionMaterial::Set(DepthOcclusion::Material material, const void* geometry, uint32_t technique,
		ID3D11Buffer* vertexBuffer, ID3D11Buffer* indexBuffer)
	{
		if (!previous)
			previous = occlusionDispatch;
		occlusionDispatch = occlusionProbe.MarkDispatch(material, geometry != nullptr, technique, vertexBuffer, indexBuffer);
	}

	OcclusionMaterial::~OcclusionMaterial()
	{
		if (previous)
			occlusionDispatch = *previous;
	}

	DepthOcclusion::Probe::Draw OcclusionDraw(ID3D11DeviceContext* deviceContext, uint32_t indexCount)
	{
		return DepthOcclusion::Probe::Draw(occlusionProbe, deviceContext, occlusionDispatch, indexCount);
	}
	bool Counting() noexcept
	{
		return census && fullScopes;
	}

	void CountPass(Material material, bool terrainExtra) noexcept
	{
		if (!Counting())
			return;
		const auto index = static_cast<std::size_t>(material);
		if (index >= currentFrame->passes.size())
			return;
		if (terrainExtra)
			++currentFrame->terrainExtraCalls;
		else
			++currentFrame->passes[index];
	}

	Scope::Scope(Stage stage)
	{
		if (!currentFrame)
			return;

		full = stage == Stage::Full;
		if (full) {
			++currentFrame->depthCalls;
			++fullScopes;
		}
		if (census || (report.mode == Mode::FullTiming && !full))
			return;
		if (currentFrame->sampleCount == Frame::sampleLimit) {
			++currentFrame->omittedScopes;
			return;
		}

		frame = currentFrame;
		index = frame->sampleCount++;
		frame->samples[index].stage = stage;
		if (currentSlot)
			context->End(currentSlot->timestamps[index].begin.Get());
		started = Clock::now();
	}

	Scope::~Scope()
	{
		if (frame) {
			frame->samples[index].cpuMs = std::chrono::duration<double, std::milli>(Clock::now() - started).count();
			if (currentSlot)
				context->End(currentSlot->timestamps[index].end.Get());
		}
		if (full)
			--fullScopes;
	}
}
