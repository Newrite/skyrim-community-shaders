#include "LabShadow.h"
#include "LiveStream.h"
#include "Globals.h"

#include <d3d11.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <mutex>

namespace LabShadow
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Clock = std::chrono::steady_clock;
		constexpr uint32_t maxFrames = 600;
		constexpr uint32_t maxScopes = 8;
		constexpr uint32_t queryTimeoutFrames = 120;
		enum class Phase
		{
			Idle,
			Queued,
			Recording
		};

		struct TimestampPair
		{
			ComPtr<ID3D11Query> begin, end, activity;
		};

		struct Slot
		{
			ComPtr<ID3D11Query> disjoint;
			std::array<TimestampPair, maxScopes> stamps;
			uint32_t frame{};
			uint32_t age{};
		};

		std::mutex reportMutex;
		std::atomic<Phase> phase{ Phase::Idle };
		uint32_t requested{};
		bool requestedActivity{};
		uint32_t sequence{};
		std::optional<Report> completed;

		// Once rendering begins only that thread owns the queries and report.
		Report report;
		std::array<Slot, 6> slots;
		ComPtr<ID3D11DeviceContext> context;
		thread_local Frame* currentFrame{};
		thread_local Frame* closedFrame{};
		thread_local Slot* currentSlot{};
		thread_local std::optional<uint32_t> currentCascade;
		thread_local Clock::time_point cpuStart;
		thread_local bool measuring{};

		bool AllocateQueries()
		{
			ComPtr<ID3D11Device> device;
			context->GetDevice(device.GetAddressOf());
			const D3D11_QUERY_DESC disjoint{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			const D3D11_QUERY_DESC stamp{ D3D11_QUERY_TIMESTAMP, 0 };
			const D3D11_QUERY_DESC stats{ D3D11_QUERY_PIPELINE_STATISTICS, 0 };
			for (auto& slot : slots) {
				if (FAILED(device->CreateQuery(&disjoint, slot.disjoint.GetAddressOf())))
					return false;
				for (auto& pair : slot.stamps) {
					if (FAILED(device->CreateQuery(&stamp, pair.begin.GetAddressOf())) ||
						FAILED(device->CreateQuery(&stamp, pair.end.GetAddressOf())))
						return false;
					if (report.activityRequested && FAILED(device->CreateQuery(&stats, pair.activity.GetAddressOf())))
						return false;
				}
			}
			return true;
		}

		void Publish()
		{
			slots = {};
			context.Reset();
			std::scoped_lock lock(reportMutex);
			completed = std::move(report);
			phase.store(Phase::Idle);
		}

		void Collect(Slot& slot)
		{
			if (!slot.frame)
				return;
			auto& frame = report.frames[slot.frame - 1];
			const auto finish = [&](HRESULT result) {
				if (result == S_FALSE && ++slot.age <= queryTimeoutFrames)
					return;
				if (result != S_OK) {
					frame.invalidGpu = true;
					slot = {};  // Never reuse a pending or failed query slot.
				} else {
					slot.frame = 0;
				}
			};

			D3D11_QUERY_DATA_TIMESTAMP_DISJOINT data{};
			auto result = context->GetData(slot.disjoint.Get(), &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (result != S_OK) {
				finish(result);
				return;
			}
			if (data.Disjoint || !data.Frequency) {
				frame.invalidGpu = true;
				slot.frame = 0;  // The disjoint query completed, but its clock was unusable.
				return;
			}
			const auto toMs = 1000.0 / static_cast<double>(data.Frequency);
			std::array<double, maxScopes> timings{};
			std::array<Activity, maxScopes> activity{};
			for (size_t i = 0; i < frame.scopes.size(); ++i) {
				UINT64 begin{}, end{};
				result = context->GetData(slot.stamps[i].begin.Get(), &begin, sizeof(begin), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (result != S_OK)
					break;
				result = context->GetData(slot.stamps[i].end.Get(), &end, sizeof(end), D3D11_ASYNC_GETDATA_DONOTFLUSH);
				if (result != S_OK)
					break;
				if (end < begin) {
					result = E_FAIL;
					break;
				}
				timings[i] = static_cast<double>(end - begin) * toMs;
				if (report.activityRequested) {
					D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
					result = context->GetData(slot.stamps[i].activity.Get(), &stats, sizeof(stats), D3D11_ASYNC_GETDATA_DONOTFLUSH);
					if (result != S_OK)
						break;
					activity[i] = { stats.IAVertices, stats.IAPrimitives, stats.VSInvocations,
						stats.PSInvocations, stats.CSInvocations };
				}
			}
			if (result == S_OK) {
				for (size_t i = 0; i < frame.scopes.size(); ++i) {
					frame.scopes[i].gpuMs = timings[i];
					if (report.activityRequested)
						frame.scopes[i].activity = activity[i];
				}
			}
			finish(result);
		}
	}

	bool Arm(uint32_t frames, bool activity)
	{
		if (!frames || frames > maxFrames)
			return false;
		std::scoped_lock lock(reportMutex);
		if (phase.load() != Phase::Idle)
			return false;
		requested = frames;
		requestedActivity = activity;
		++sequence;
		phase.store(Phase::Queued);
		return true;
	}

	std::optional<Report> Read()
	{
		std::scoped_lock lock(reportMutex);
		return completed;
	}

	bool Capturing() noexcept
	{
		return currentFrame != nullptr;
	}

	bool Busy() noexcept
	{
		return phase.load() != Phase::Idle;
	}

	void BeginFrame(ID3D11DeviceContext* deviceContext)
	{
		ShadowLab::BeginFrame(deviceContext);
		const auto state = phase.load();
		if (state == Phase::Idle || currentFrame || !deviceContext)
			return;
		if (state == Phase::Queued) {
			phase.store(Phase::Recording);
			report = {};
			report.captureId = sequence;
			report.requestedFrames = requested;
			report.activityRequested = requestedActivity;
			report.frames.reserve(requested);
			context = deviceContext;
			report.queryFailure = !AllocateQueries();
			if (report.queryFailure)
				slots = {};
		} else if (deviceContext != context.Get()) {
			report.queryFailure = true;
			for (const auto& slot : slots)
				if (slot.frame)
					report.frames[slot.frame - 1].invalidGpu = true;
			Publish();
			return;
		}

		Slot* available = nullptr;
		bool waiting = false;
		for (auto& slot : slots) {
			Collect(slot);
			if (slot.frame)
				waiting = true;
			else if (slot.disjoint && !available)
				available = &slot;
		}
		if (report.frames.size() == report.requestedFrames) {
			if (!waiting)
				Publish();
			return;
		}

		currentFrame = &report.frames.emplace_back();
		currentFrame->number = static_cast<uint32_t>(report.frames.size());
		currentFrame->scopes.reserve(maxScopes);
		currentFrame->noQuerySlot = !available;
		currentSlot = available;
		if (currentSlot) {
			currentSlot->frame = currentFrame->number;
			currentSlot->age = 0;
			context->Begin(currentSlot->disjoint.Get());
		}
	}

	void EndFrame()
	{
		ShadowLab::EndFrame();
		if (currentSlot)
			context->End(currentSlot->disjoint.Get());
		currentSlot = nullptr;
		closedFrame = currentFrame;
		currentFrame = nullptr;
	}

	void TagPrimaryPresent(uint64_t serial, uint64_t scene, uint64_t qpc, bool eligible) noexcept
	{
		if (!closedFrame)
			return;
		closedFrame->presentSerial = serial;
		closedFrame->scene = scene;
		closedFrame->presentQpc = qpc;
		closedFrame->eligible = eligible;
		closedFrame = nullptr;
	}

	Scope::Scope(uint32_t cascade, const MapState* map, const void* descriptorTransform) :
		previous(currentCascade)
	{
		currentCascade = cascade;
		if (ShadowLab::Active())
			trace.emplace(cascade, descriptorTransform);
		if (!currentFrame)
			return;
		if (measuring || currentFrame->scopes.size() >= maxScopes) {
			++currentFrame->omittedScopes;
			return;
		}
		sampleIndex = static_cast<int32_t>(currentFrame->scopes.size());
		auto& sample = currentFrame->scopes.emplace_back();
		sample.cascade = cascade;
		if (map)
			sample.map = *map;
		measuring = true;
		if (currentSlot) {
			auto& pair = currentSlot->stamps[sampleIndex];
			context->End(pair.begin.Get());
			if (pair.activity)
				context->Begin(pair.activity.Get());
		}
		cpuStart = Clock::now();
	}

	Scope::~Scope()
	{
		if (LiveStream::Enabled())
			LiveStream::Flush(globals::d3d::context);
		if (sampleIndex >= 0) {
			currentFrame->scopes[sampleIndex].cpuMs = std::chrono::duration<double, std::milli>(Clock::now() - cpuStart).count();
			if (currentSlot) {
				auto& pair = currentSlot->stamps[sampleIndex];
				if (pair.activity)
					context->End(pair.activity.Get());
				context->End(pair.end.Get());
			}
			measuring = false;
		}
		currentCascade = previous;
	}

	std::optional<uint32_t> CurrentCascade() noexcept
	{
		return currentCascade;
	}
}
