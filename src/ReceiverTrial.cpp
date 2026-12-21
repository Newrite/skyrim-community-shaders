#include "ReceiverTrial.h"

#include "DrawSurvey.h"
#include "Features/RemoteControl/NvPerf.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "LabDepth.h"
#include "LabGpuReplay.h"
#include "LabIndirect.h"
#include "LabInstances.h"
#include "LabPresentHealth.h"
#include "LabShadow.h"
#include "LiveStream.h"
#include "Profiler.h"
#include "UtilityQueryObserver.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <thread>
#include <wrl/client.h>

namespace ReceiverTrial
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		constexpr GUID shaderProof{ 0xe9a4c326, 0x7ae2, 0x4c79, { 0x9a, 0xcd, 0xa2, 0x19, 0x35, 0x85, 0xd8, 0x74 } };
		constexpr std::array<std::uint8_t, 5> stock{ 0xE8, 0x7B, 0x47, 0x02, 0x00 };
		static_assert(receiverCall + stock.size() + 0x2477B == dispatcher);
		constexpr auto queryCount = 6;

		enum class Phase { idle, queued, recording, draining, complete };
		constexpr const char* phases[]{ "idle", "queued", "recording", "draining", "complete" };
		constexpr const char* gates[]{ "none", "drawShape", "descriptor", "target", "predicate", "unknownShader",
			"differentShader", "instrumentBusy" };
		constexpr const char* gpuStates[]{ "off", "pending", "valid", "noSlot", "disjoint", "invalid", "timedOut" };

		struct Slot
		{
			ComPtr<ID3D11Query> disjoint, begin, end;
			Sample* pending{};
		};

		struct Capture
		{
			Lease lease{};
			std::uint64_t id{}, expected{};
			std::uint32_t completed{};
			bool gpu{};
			const char* reason{ "none" };
			std::array<Sample, maxFrames> samples{};
		};

		// DevBench only reads the immutable completed report. The presenting
		// owner has exclusive use of the context, live samples and query ring.
		std::mutex control;
		Capture capture;
		Phase phase{};
		std::atomic<bool> active{}, stopRequested{};
		std::atomic<const char*> installation{ "notInstalled" };
		const char* interruption{};
		std::uint64_t lastId{};
		std::uintptr_t site{}, installedTarget{};
		std::thread::id owner;
		thread_local Sample* live{};
		ID3D11DeviceContext* immediate{};
		std::array<Slot, queryCount> slots;
		Clock::time_point drainUntil{};

		bool StartupMarker()
		{
#ifdef DEVBENCH_BRIDGE_ENABLED
			static const bool enabled = [] {
				std::error_code error;
				return REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
				       std::filesystem::is_regular_file("Data/SKSE/Plugins/CommunityShaders/ReceiverTrial.enable", error);
			}();
			return enabled;
#else
			return false;
#endif
		}

		struct ReceiverCall
		{
			static void thunk(RE::BSRenderPass* pass, std::uint32_t technique, bool alpha, std::uint32_t flags)
			{
				if (!live || stopRequested.load(std::memory_order_relaxed) ||
					!capture.lease.CanRecord(Clock::now(), capture.completed))
					return func(pass, technique, alpha, flags);

				++live->nativeCalls;
				const bool previous = std::exchange(inReceiver, true);
				const SKSE::stl::scope_exit restore([previous] { inReceiver = previous; });
				func(pass, technique, alpha, flags);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool CertifiedReceiverIndexed(ID3D11DeviceContext* context) noexcept
		{
			const auto authority = UtilityQueryObserver::Read();
			return authority.phase == UtilityQueryObserver::Phase::Certified && authority.nativeIndexed &&
			       DrawSurvey::ReceiverIndexedCurrent(context);
		}

		bool OwnsCall()
		{
			if (!installedTarget || !Util::VersionedRelocation::IsCallTo(site, installedTarget))
				return false;
			constexpr std::array<std::uint8_t, 6> jump{ 0xFF, 0x25, 0, 0, 0, 0 };
			const auto* code = reinterpret_cast<const std::uint8_t*>(installedTarget);
			std::uintptr_t destination{};
			std::memcpy(&destination, code + jump.size(), sizeof(destination));
			return std::memcmp(code, jump.data(), jump.size()) == 0 &&
			       destination == reinterpret_cast<std::uintptr_t>(&ReceiverCall::thunk);
		}

		bool PrivateTimingBusy()
		{
			if (globals::profiler && globals::profiler->IsActive())
				return true;
			const auto nv = NvPerf::GetStatus().state;
			return nv == NvPerf::CaptureState::Waiting || nv == NvPerf::CaptureState::Capturing ||
			       nv == NvPerf::CaptureState::Decoding;
		}

		bool OtherDiagnostics()
		{
			return DrawSurvey::Busy() || LabShadow::Busy() || ShadowLab::Busy() || LabGpuReplay::Busy() ||
			       LabIndirect::Busy() || LabInstances::Busy() || LiveStream::Enabled() || LabDepth::Busy();
		}

		bool Allocate(ID3D11DeviceContext* ctx)
		{
			ComPtr<ID3D11Device> device;
			ctx->GetDevice(device.GetAddressOf());
			if (!device)
				return false;
			const D3D11_QUERY_DESC disjoint{ D3D11_QUERY_TIMESTAMP_DISJOINT, 0 };
			const D3D11_QUERY_DESC timestamp{ D3D11_QUERY_TIMESTAMP, 0 };
			for (auto& s : slots)
				if (FAILED(device->CreateQuery(&disjoint, s.disjoint.GetAddressOf())) ||
					FAILED(device->CreateQuery(&timestamp, s.begin.GetAddressOf())) ||
					FAILED(device->CreateQuery(&timestamp, s.end.GetAddressOf())))
					return false;
			return true;
		}

		template <class T>
		HRESULT Read(ID3D11Query* query, T& data)
		{
			return immediate->GetData(query, &data, sizeof(data), D3D11_ASYNC_GETDATA_DONOTFLUSH);
		}

		bool Poll()
		{
			bool waiting = false;
			for (auto& s : slots) {
				if (!s.pending)
					continue;
				D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disjoint{};
				UINT64 start{}, stop{};
				auto hr = Read(s.disjoint.Get(), disjoint);
				if (hr == S_OK && !disjoint.Disjoint && disjoint.Frequency)
					hr = Read(s.begin.Get(), start);
				if (hr == S_OK && !disjoint.Disjoint && disjoint.Frequency)
					hr = Read(s.end.Get(), stop);
				if (hr == S_FALSE) {
					waiting = true;
					continue;
				}
				auto* sample = std::exchange(s.pending, nullptr);
				if (hr != S_OK || stop < start) {
					sample->gpu = GPU::invalid;
					s = {};  // Do not recycle a failed query triple.
				} else if (disjoint.Disjoint || !disjoint.Frequency) {
					sample->gpu = GPU::disjoint;
				} else {
					sample->gpuMs = 1000.0 * static_cast<double>(stop - start) / static_cast<double>(disjoint.Frequency);
					sample->gpu = GPU::valid;
				}
			}
			return waiting;
		}

		void Complete(const char* reason, GPU pending = GPU::invalid)
		{
			for (auto& slot : slots)
				if (slot.pending)
					slot.pending->gpu = pending;
			slots = {};
			immediate = nullptr;
			live = nullptr;
			capture.reason = reason;
			phase = Phase::complete;
			active.store(false, std::memory_order_relaxed);
		}

		json Row(const Sample& f)
		{
			return {
				{ "nativeCalls", f.nativeCalls }, { "indexed", f.indexed }, { "otherGraphics", nullptr },
				{ "matched", f.matched }, { "usable", f.Usable() },
				{ "rawDescriptor", f.raw }, { "effectiveDescriptor", f.effective },
				{ "fingerprint", f.fingerprint.bytes ? json(fmt::format("{:016x}", f.fingerprint.digest)) : json(nullptr) },
				{ "byteCount", f.fingerprint.bytes }, { "gate", gates[static_cast<unsigned>(f.gate)] },
				{ "viewport", { f.width, f.height } }, { "gpuStatus", gpuStates[static_cast<unsigned>(f.gpu)] },
				{ "cpuMs", f.Usable() ? json(f.cpuMs) : json(nullptr) },
				{ "gpuMs", f.Usable() && f.gpu == GPU::valid ? json(f.gpuMs) : json(nullptr) }
			};
		}
	}

	std::size_t Reserve() noexcept
	{
		return StartupMarker() ? 14 : 0;
	}

	bool CandidateRequested() noexcept
	{
		static const bool requested = [] {
			std::error_code error;
			return StartupMarker() && std::filesystem::is_regular_file(
				"Data/SKSE/Plugins/CommunityShaders/ReceiverTrialZeroWeight.enable", error);
		}();
		return requested;
	}

	void Install()
	{
		if (!StartupMarker()) {
			installation.store("markerOrRuntime");
			return;
		}
		const auto& module = REL::Module::get();
		const auto text = module.segment(REL::Segment::textx);
		site = module.base() + receiverCall;
		if (site < text.address() || stock.size() > text.size() || site - text.address() > text.size() - stock.size() ||
			std::memcmp(reinterpret_cast<const void*>(site), stock.data(), stock.size()) != 0) {
			installation.store("receiverCallOwned");
			return;
		}
		if (SKSE::GetTrampoline().free_size() < 14) {
			installation.store("trampolineFull");
			return;
		}
		stl::write_thunk_call<ReceiverCall>(site);
		installedTarget = Util::VersionedRelocation::GetCallTarget(site);
		installation.store(OwnsCall() ? "installed" : "unverifiedTrampoline");
	}

	void MarkShader(ID3D11PixelShader* shader, std::uint32_t descriptor, std::span<const std::byte> bytes)
	{
		if (!shader || descriptor != lookup || !StartupMarker() || bytes.size() < 32 || bytes.size() > UINT32_MAX ||
			std::memcmp(bytes.data(), "DXBC", 4) != 0)
			return;
		const Fingerprint fingerprint{ Digest(bytes), static_cast<std::uint32_t>(bytes.size()), descriptor };
		shader->SetPrivateData(shaderProof, sizeof(fingerprint), &fingerprint);
	}

	void Present(ID3D11DeviceContext* context, bool gameplay, bool healthy)
	{
		if (!active.load(std::memory_order_relaxed))
			return;
		std::scoped_lock lock(control);
		const auto now = Clock::now();
		if (phase == Phase::queued) {
			if (now >= capture.lease.deadline)
				return Complete("wall");
			if (!healthy)
				return Complete("presentFailure");
			if (!gameplay || !context)
				return;
			if (globals::features::upscaling.IsFrameGenerationActive())
				return Complete("frameGeneration");
			if (!CertifiedReceiverIndexed(context) || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return Complete("noCertifiedIndexedReceiver");
			if (!OwnsCall())
				return Complete("receiverOwnershipChanged");
			if (OtherDiagnostics() || (capture.gpu && PrivateTimingBusy()))
				return Complete("instrumentBusy");
			if (capture.gpu && !Allocate(context))
				return Complete("queryAllocationFailed");
			owner = std::this_thread::get_id();
			immediate = context;
			phase = Phase::recording;
			live = capture.samples.data();
			return;
		}
		if (phase != Phase::recording && phase != Phase::draining)
			return;
		if (owner != std::this_thread::get_id()) {
			interruption = "presentThreadChanged";
			stopRequested.store(true, std::memory_order_relaxed);
			return;
		}

		live = nullptr;
		if (!healthy || context != immediate)
			return Complete("presentOrContextLost");
		if (phase == Phase::recording) {
			const char* reason = interruption;
			if (!reason && stopRequested.load(std::memory_order_relaxed))
				reason = "stopped";
			if (!reason && !gameplay)
				reason = "leftGameplay";
			if (!reason && (!CertifiedReceiverIndexed(context) || !OwnsCall()))
				reason = "receiverOwnershipChanged";
			if (!reason && (OtherDiagnostics() || globals::features::upscaling.IsFrameGenerationActive()))
				reason = "incompatibleState";
			if (!reason && capture.gpu && PrivateTimingBusy())
				reason = "instrumentBusy";
			if (!reason && now >= capture.lease.deadline)
				reason = "wall";
			if (!reason && ++capture.completed == capture.lease.frames)
				reason = "frames";
			if (reason) {
				capture.reason = reason;
				phase = Phase::draining;
				drainUntil = now + std::chrono::seconds(3);
			}
		}

		const bool waiting = Poll();
		if (phase == Phase::draining) {
			if (!waiting || now >= drainUntil)
				Complete(capture.reason, GPU::timedOut);
		} else {
			live = &capture.samples[capture.completed];
		}
	}

	void DrawScope::Begin(ID3D11DeviceContext* ctx, unsigned indices, unsigned first, int base)
	{
		if (ctx != immediate || !live || !DrawSurvey::ReceiverIndexedCurrent(ctx) ||
			stopRequested.load(std::memory_order_relaxed) ||
			!capture.lease.CanRecord(Clock::now(), capture.completed))
			return;
		auto& f = *live;
		if (++f.indexed != 1)
			return;
		f.raw = globals::state->currentPixelDescriptor;
		f.effective = globals::state->modifiedPixelDescriptor;
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		ctx->IAGetPrimitiveTopology(&topology);
		if (!Shape(indices, first, base) || topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST) {
			f.gate = Gate::drawShape;
			return;
		}
		const auto* shader = globals::state->currentShader;
		if (!shader || shader->shaderType.get() != RE::BSShader::Type::Utility || !Descriptors(f.raw, f.effective)) {
			f.gate = Gate::descriptor;
			return;
		}
		ComPtr<ID3D11RenderTargetView> rtv;
		ComPtr<ID3D11DepthStencilView> dsv;
		ctx->OMGetRenderTargets(1, rtv.GetAddressOf(), dsv.GetAddressOf());
		auto* renderer = globals::game::renderer;
		const auto expectedTarget = renderer ?
			REX::W32::AsReal(renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kSHADOW_MASK].RTV) : nullptr;
		D3D11_VIEWPORT viewport{};
		UINT numViewports = 1;
		ctx->RSGetViewports(&numViewports, &viewport);
		if (!rtv || rtv.Get() != expectedTarget || !dsv || numViewports != 1 ||
			viewport.Width <= 0.0f || viewport.Height <= 0.0f) {
			f.gate = Gate::target;
			return;
		}
		f.width = viewport.Width;
		f.height = viewport.Height;
		ComPtr<ID3D11Predicate> predicate;
		BOOL value{};
		ctx->GetPredication(predicate.GetAddressOf(), &value);
		if (predicate) {
			f.gate = Gate::predicate;
			return;
		}
		ComPtr<ID3D11PixelShader> actual;
		ctx->PSGetShader(actual.GetAddressOf(), nullptr, nullptr);
		const auto* custom = globals::state->customPixelShader;
		UINT bytes = sizeof(f.fingerprint);
		if (!actual || !custom || actual.Get() != REX::W32::AsReal(custom->shader) ||
			FAILED(actual->GetPrivateData(shaderProof, &bytes, &f.fingerprint)) ||
			bytes != sizeof(f.fingerprint) || !f.fingerprint.bytes || f.fingerprint.descriptor != f.effective) {
			f.fingerprint = {};
			f.gate = Gate::unknownShader;
			return;
		}
		if (capture.expected && f.fingerprint.digest != capture.expected) {
			f.gate = Gate::differentShader;
			return;
		}
		++f.matched;
		if (capture.gpu && globals::profiler && globals::profiler->IsActive()) {
			f.gate = Gate::instrumentBusy;
			return;
		}
		actual.Reset();
		dsv.Reset();
		rtv.Reset();
		if (capture.gpu) {
			f.gpu = GPU::noSlot;
			for (std::size_t i = 0; i < slots.size(); ++i) {
				auto& s = slots[i];
				if (!s.disjoint || s.pending)
					continue;
				slot = static_cast<int>(i);
				s.pending = &f;
				f.gpu = GPU::pending;
				ctx->Begin(s.disjoint.Get());
				ctx->End(s.begin.Get());
				break;
			}
		}
		sample = &f;
		start = Clock::now();
	}

	void DrawScope::Finish() noexcept
	{
		sample->cpuMs = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
		if (slot >= 0) {
			const auto& s = slots[slot];
			immediate->End(s.end.Get());
			immediate->End(s.disjoint.Get());
		}
	}

	json Control(const json& args)
	{
		const auto action = args.value("action", "status");
		std::scoped_lock lock(control);
		const auto now = Clock::now();
		if (phase == Phase::queued && now >= capture.lease.deadline)
			Complete("wall");
		if (action == "start") {
			if (const auto* status = installation.load(); std::string_view(status) != "installed")
				return { { "error", status } };
			if (active.load(std::memory_order_relaxed))
				return { { "error", "busy" }, { "id", capture.id } };
			if (LabPresentHealth::firstFailure.load(std::memory_order_relaxed))
				return { { "error", "presentFailure" } };
			const auto frameArg = args.value("frames", json(60));
			const auto secondsArg = args.value("seconds", json(30));
			if (!frameArg.is_number_integer() || !secondsArg.is_number_integer())
				return { { "error", "invalidLimits" } };
			const auto frames = frameArg.get<std::uint64_t>();
			const auto seconds = secondsArg.get<std::uint64_t>();
			const auto gpu = args.value("gpu", false);
			const auto expected = args.value("fingerprint", std::string{});
			std::uint64_t hash{};
			const auto result = std::from_chars(expected.data(), expected.data() + expected.size(), hash, 16);
			if ((!expected.empty() && (expected.size() != 16 || result.ec != std::errc{} ||
						result.ptr != expected.data() + expected.size() || !hash)) || (gpu && !hash))
				return { { "error", "expectedFingerprint" } };
			if (frames < 1 || frames > maxFrames || seconds < 1 || seconds > 90)
				return { { "error", "invalidLimits" } };
			capture = {};
			capture.id = ++lastId;
			capture.expected = hash;
			capture.lease = { now + std::chrono::seconds(static_cast<int>(seconds)), static_cast<std::uint32_t>(frames) };
			capture.gpu = gpu;
			interruption = nullptr;
			stopRequested.store(false, std::memory_order_relaxed);
			phase = Phase::queued;
			active.store(true, std::memory_order_relaxed);
		} else if (action == "stop") {
			if (!capture.id || args.value("id", std::uint64_t{}) != capture.id)
				return { { "error", "wrongId" } };
			if (phase == Phase::queued)
				Complete("stopped");
			if (phase == Phase::recording)
				stopRequested.store(true, std::memory_order_relaxed);
		} else if (action != "status") {
			return { { "error", "unknownAction" } };
		}

		const auto* state = phase == Phase::recording &&
			(stopRequested.load(std::memory_order_relaxed) || now >= capture.lease.deadline) ?
			"draining" : phases[static_cast<unsigned>(phase)];
		json response = { { "state", state }, { "installation", installation.load() }, { "id", capture.id },
			{ "reason", capture.reason }, { "completedFrames", capture.completed }, { "frameLimit", capture.lease.frames },
			{ "gpuRequested", capture.gpu }, { "coverage", "nativeIndexedOnly" },
			{ "candidateDefine", CandidateRequested() },
			{ "expectedFingerprint", capture.expected ? json(fmt::format("{:016x}", capture.expected)) : json(nullptr) } };
		if (phase == Phase::complete) {
			auto rows = json::array();
			for (uint32_t i = 0; i < capture.completed; ++i)
				rows.push_back(Row(capture.samples[i]));
			response["frames"] = std::move(rows);
		}
		return response;
	}
}
