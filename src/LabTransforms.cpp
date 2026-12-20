#include "LabTransforms.h"

#include "Globals.h"
#include "PackedInverse.h"
#include "State.h"
#include "Utils/VersionedRelocation.h"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <immintrin.h>
#include <memory>
#include <new>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string_view>
#include <thread>
#include <utility>

namespace LabTransforms
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		using Json = nlohmann::json;
		using Transform = std::array<std::byte, 52>;
		using Matrix = std::array<std::byte, 64>;
		using MatrixFn = std::uintptr_t (*)(const void*, std::uintptr_t, void*);
		constexpr std::uint32_t kMaxFrames = 6000;
		// About 5,000 world transforms per frame in Save167. Allocate only on the
		// render thread during an explicit trial, and keep the exact input checks.
		constexpr std::size_t kSlots = 8192;
		static_assert((kSlots & (kSlots - 1)) == 0);
		constexpr std::uint32_t kMaxCallsPerFrame = 32768;
		constexpr auto kDeadline = std::chrono::seconds(10);
		constexpr std::uint32_t kExceptionMasks = 0x1F80;
		constexpr std::uintptr_t kMatrixRva = 0xD42C50;
		constexpr std::uintptr_t kInvertRva = 0x39A980;
		constexpr std::array<std::uintptr_t, 4> kCallRvas{ 0x12F2F0D, 0x12FF5F4, 0x12FF78C, 0x130F3D8 };
		constexpr std::array kNames{ "lighting", "effect0", "effect1", "utility" };
		static_assert(kNames.size() == kCallRvas.size());
		static_assert(sizeof(RE::NiTransform) == sizeof(Transform));

		enum class Mode { Observe, Stock, Cache, VerifyPacked, Packed };
		enum Counter : std::size_t
		{
			Calls,
			OutsideWorld,
			Stock,
			AlternateMode,
			InvalidArguments,
			InvalidScale,
			ExceptionsUnmasked,
			Cold,
			Collision,
			TransformChanged,
			MxcsrChanged,
			UnstableStock,
			Opportunity,
			Reused,
			Audited,
			Mismatches,
			PreviousFrameHits,
			PackedRejected,
			PackedApplied,
			CounterCount
		};
		using Counters = std::array<std::uint64_t, CounterCount>;
		using Sites = std::array<Counters, kCallRvas.size()>;

		struct Entry
		{
			const void* source{};
			std::uint64_t captureId{};
			std::uint32_t frame{};
			std::uint32_t mxcsrIn{};
			std::uint32_t mxcsrOut{};
			std::uintptr_t result{};
			Transform input{};
			Matrix output{};
		};

		struct Frame
		{
			std::uint64_t id{};
			std::uint64_t auditId{};
			std::uint32_t stamp{};
			std::uint32_t calls{};
			Mode mode{};
			Clock::time_point begin{};
			Clock::time_point deadline{};
			Sites sites{};
			std::array<std::uint32_t, kCallRvas.size()> opportunities{};
			std::unique_ptr<Entry[]> cache;
		};

		struct Capture
		{
			std::uint64_t id{};
			std::uint32_t requestedFrames{};
			std::uint32_t completedFrames{};
			std::uint32_t excludedFrames{};
			std::uint32_t partialFrames{};
			Mode mode{};
			std::thread::id thread;
			Clock::time_point deadline{};
			std::string_view reason{};
			Sites sites{};
			std::array<std::uint64_t, kMaxFrames> frameNs{};
		};

		std::mutex captureLock;
		Capture capture;
		thread_local Frame frame;
		thread_local std::array<std::uint64_t, kCallRvas.size()> packedChecks{};
		thread_local std::array<std::uint64_t, kCallRvas.size()> packedSequence{};
		std::atomic<bool> packedFailed{};
		std::atomic<bool> busy{ false };
		std::atomic<std::uint64_t> activeId{ 0 };
		std::atomic<std::uint32_t> installedMask{ 0 };
		std::atomic<std::uint32_t> verifiedCallMask{ 0 };
		std::atomic<const char*> installation{ "notInstalled" };
		MatrixFn engine{};

		void Finish(std::string_view reason)
		{
			capture.reason = reason;
			activeId.store(0, std::memory_order_relaxed);
			busy.store(false, std::memory_order_relaxed);
		}

		void CloseFrame(Clock::time_point now, std::string_view reason = {})
		{
			std::lock_guard lock(captureLock);
			const auto id = frame.id;
			frame.id = 0;
			if (activeId.load(std::memory_order_relaxed) != id)
				return;
			for (std::size_t site = 0; site < frame.sites.size(); ++site)
				for (std::size_t counter = 0; counter < CounterCount; ++counter)
					capture.sites[site][counter] += frame.sites[site][counter];
			if (reason.empty()) {
				capture.frameNs[capture.completedFrames++] =
					static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now - frame.begin).count());
			} else {
				++capture.partialFrames;
			}
			if (!reason.empty())
				Finish(reason);
			else if (now >= capture.deadline)
				Finish("deadline");
			else if (capture.completedFrames >= capture.requestedFrames)
				Finish("frames");
		}

		bool ValidArguments(const void* source, const void* destination) noexcept
		{
			if (!source || !destination)
				return false;
			const auto input = reinterpret_cast<std::uintptr_t>(source);
			const auto output = reinterpret_cast<std::uintptr_t>(destination);
			return input < output ? output - input >= sizeof(Transform) : input - output >= sizeof(Matrix);
		}

		template <std::size_t Site>
		std::uintptr_t MatrixThunk(const void* source, std::uintptr_t mode, void* destination)
		{
			const auto id = activeId.load(std::memory_order_relaxed);
			if (!id || id != frame.id)
				return engine(source, mode, destination);

			if ((++frame.calls & 127) == 0) {
				const auto now = Clock::now();
				if (frame.calls >= kMaxCallsPerFrame || now >= frame.deadline) {
					CloseFrame(now, frame.calls >= kMaxCallsPerFrame ? "callLimit" : "deadline");
					return engine(source, mode, destination);
				}
			}
			auto& counts = frame.sites[Site];
			++counts[Calls];
			if (!globals::state->inWorld) {
				++counts[OutsideWorld];
				return engine(source, mode, destination);
			}
			if (frame.mode == Mode::Stock) {
				++counts[Stock];
				return engine(source, mode, destination);
			}
			if (mode != 0) {
				++counts[AlternateMode];
				return engine(source, mode, destination);
			}
			if (!ValidArguments(source, destination)) {
				++counts[InvalidArguments];
				return engine(source, mode, destination);
			}
			if (frame.mode == Mode::VerifyPacked || frame.mode == Mode::Packed) {
				if (packedFailed.load(std::memory_order_relaxed)) {
					++counts[PackedRejected];
					return engine(source, mode, destination);
				}

				// Qualify each call site separately on the presenting thread.
				// Neither output bytes nor engine pointers survive this call.
				const bool audit = frame.mode == Mode::VerifyPacked || packedChecks[Site] < 32768 ||
					(++packedSequence[Site] & 1023) == 0;
				if (!audit) {
					if (!PackedInverse::Build(source, destination)) {
						++counts[PackedRejected];
						return engine(source, mode, destination);
					}
					++counts[PackedApplied];
					return 0;
				}

				Matrix predicted;
				Transform input;
				std::memcpy(input.data(), source, sizeof(Transform));
				const auto before = _mm_getcsr();
				if (!PackedInverse::Build(input.data(), predicted.data())) {
					++counts[PackedRejected];
					return engine(source, mode, destination);
				}
				const auto predictedCSR = _mm_getcsr();
				_mm_setcsr(before);
				const auto result = engine(source, mode, destination);
				const auto originalCSR = _mm_getcsr();
				++counts[Audited];
				if (result != 0 || originalCSR != predictedCSR ||
					std::memcmp(destination, predicted.data(), sizeof(Matrix)) ||
					std::memcmp(source, input.data(), sizeof(Transform))) {
					packedFailed.store(true, std::memory_order_relaxed);
					++counts[Mismatches];
					CloseFrame(Clock::now(), "packedMismatch");
					_mm_setcsr(originalCSR);
				} else {
					++packedChecks[Site];
				}
				return result;
			}
			std::uint32_t scale{};
			std::memcpy(&scale, static_cast<const std::byte*>(source) + 48, sizeof(scale));
			const auto exponent = scale & 0x7F800000;
			if (exponent == 0 || exponent == 0x7F800000) {
				++counts[InvalidScale];
				return engine(source, mode, destination);
			}
			const auto mxcsr = _mm_getcsr();
			if ((mxcsr & kExceptionMasks) != kExceptionMasks) {
				++counts[ExceptionsUnmasked];
				return engine(source, mode, destination);
			}

			const auto address = reinterpret_cast<std::uintptr_t>(source);
			const auto hash = ((address >> 2) ^ (address >> 23)) * 0x9E3779B97F4A7C15ull;
			auto& entry = frame.cache[hash >> (64 - std::countr_zero(kSlots))];
			if (entry.captureId != id || !entry.frame || (entry.frame != frame.stamp && entry.frame + 1 != frame.stamp))
				++counts[Cold];
			else if (entry.source != source)
				++counts[Collision];
			else if (entry.mxcsrIn != mxcsr)
				++counts[MxcsrChanged];
			else if (std::memcmp(entry.input.data(), source, sizeof(Transform)) != 0)
				++counts[TransformChanged];
			else {
				++counts[Opportunity];
				if (entry.frame != frame.stamp)
					++counts[PreviousFrameHits];
				entry.frame = frame.stamp;
				// Observe performs the original operation on every hit. Compare all
				// such results before running a separate sampled substitution trial.
				const bool audit = frame.mode == Mode::Observe || (frame.opportunities[Site]++ & 63) == 0;
				if (frame.mode == Mode::Cache && !audit) {
					std::memcpy(destination, entry.output.data(), sizeof(Matrix));
					if (entry.mxcsrOut != mxcsr)
						_mm_setcsr(entry.mxcsrOut);
					++counts[Reused];
					return entry.result;
				}
				const auto result = engine(source, mode, destination);
				if (audit) {
					++counts[Audited];
					if (result != entry.result || _mm_getcsr() != entry.mxcsrOut ||
					    std::memcmp(destination, entry.output.data(), sizeof(Matrix)) != 0 ||
					    std::memcmp(source, entry.input.data(), sizeof(Transform)) != 0) {
						++counts[Mismatches];
						CloseFrame(Clock::now(), "auditMismatch");
					}
				}
				return result;
			}

			std::memcpy(entry.input.data(), source, sizeof(Transform));
			const auto result = engine(source, mode, destination);
			entry.mxcsrOut = _mm_getcsr();
			if (std::memcmp(entry.input.data(), source, sizeof(Transform)) != 0 || result != 0) {
				++counts[UnstableStock];
				entry.frame = 0;
				return result;
			}
			entry.frame = frame.stamp;
			entry.captureId = id;
			entry.source = source;
			entry.mxcsrIn = mxcsr;
			entry.result = result;
			std::memcpy(entry.output.data(), destination, sizeof(Matrix));
			return result;
		}

		std::uint64_t Fingerprint(std::uintptr_t address, std::size_t size) noexcept
		{
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(address);
			std::uint64_t hash = 14695981039346656037ull;
			for (std::size_t i = 0; i < size; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ull;
			return hash;
		}
	}

	void Install()
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97) {
			installation.store("unsupportedRuntime");
			return;
		}
		if (!std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\Transforms.enable)")) {
			installation.store("markerMissing");
			return;
		}
		const auto base = REL::Module::get().base();
		const auto text = REL::Module::get().segment(REL::Segment::textx);
		const auto inText = [&](std::uintptr_t address, std::size_t size) {
			return address >= text.address() && size <= text.size() &&
			       address - text.address() <= text.size() - size;
		};
		// Read-only fingerprints from the clean 1.5.97 helper and its inverse leaf.
		if (!inText(base + kMatrixRva, 0x151) || !inText(base + kInvertRva, 0x13D) ||
		    Fingerprint(base + kMatrixRva, 0x151) != 0xA0732CDD0DCAF34Dull ||
		    Fingerprint(base + kInvertRva, 0x13D) != 0x77831DF36E198483ull) {
			installation.store("helperChanged");
			return;
		}
		if (installedMask.load() != 0)
			return;
		engine = reinterpret_cast<MatrixFn>(base + kMatrixRva);
		constexpr std::array<MatrixFn, kCallRvas.size()> thunks{ MatrixThunk<0>, MatrixThunk<1>, MatrixThunk<2>, MatrixThunk<3> };
		std::uint32_t mask = 0;
		std::uint32_t verified = 0;
		auto& trampoline = SKSE::GetTrampoline();
		for (std::size_t i = 0; i < kCallRvas.size(); ++i) {
			const auto call = base + kCallRvas[i];
			if (!inText(call, 5) || !Util::VersionedRelocation::IsCallTo(call, base + kMatrixRva))
				continue;
			verified |= 1u << i;
			if (trampoline.free_size() < 14)
				continue;
			(void)trampoline.write_call<5>(call, thunks[i]);
			mask |= 1u << i;
		}
		verifiedCallMask.store(verified);
		installedMask.store(mask);
		installation.store(mask ? "installed" : verified ? "trampolineFull" : "callsChanged");
	}

	bool Busy() noexcept
	{
		return busy.load(std::memory_order_relaxed);
	}

	void BeginFrame(bool allow)
	{
		if (!Busy())
			return;
		std::lock_guard lock(captureLock);
		if (!Busy())
			return;
		const auto now = Clock::now();
		if (now >= capture.deadline) {
			Finish("deadline");
			return;
		}
		const auto thread = std::this_thread::get_id();
		if (capture.thread != std::thread::id{} && capture.thread != thread)
			return;
		if (!allow) {
			++capture.excludedFrames;
			return;
		}
		capture.thread = thread;
		if (!frame.cache) {
			frame.cache.reset(new (std::nothrow) Entry[kSlots]);
			if (!frame.cache) {
				Finish("allocationFailed");
				return;
			}
		}
		if (++frame.stamp == 0) {
			for (std::size_t slot = 0; slot < kSlots; ++slot)
				frame.cache[slot].frame = 0;
			++frame.stamp;
		}
		frame.id = capture.id;
		if (frame.auditId != capture.id) {
			frame.auditId = capture.id;
			frame.opportunities = {};
		}
		frame.calls = 0;
		frame.mode = capture.mode;
		frame.begin = now;
		frame.deadline = capture.deadline;
		frame.sites = {};
		activeId.store(capture.id, std::memory_order_relaxed);
	}

	void EndFrame()
	{
		if (frame.id)
			CloseFrame(Clock::now());
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args["action"].is_string()))
			return { { "error", "Expected an object with a string action" } };
		const auto action = args.value("action", "status");
		if (action != "start" && action != "stop" && action != "status")
			return { { "error", "Expected start, stop or status" } };

		std::uint32_t frames = 120;
		Mode mode = Mode::Observe;
		if (action == "start") {
			if (!installedMask.load())
				return { { "available", false }, { "installation", installation.load() } };
			if (args.contains("mode")) {
				if (args["mode"] == "verify-packed")
					mode = Mode::VerifyPacked;
				else if (args["mode"] == "packed")
					mode = Mode::Packed;
				else if (args["mode"] == "cache")
					mode = Mode::Cache;
				else if (args["mode"] == "stock")
					mode = Mode::Stock;
				else if (args["mode"] != "observe")
					return { { "error", "Expected observe, stock, cache, verify-packed or packed" } };
			}
			if (args.contains("frames")) {
				const auto& requested = args["frames"];
				const auto limit = mode == Mode::Stock || mode == Mode::Packed ? kMaxFrames : 300u;
				if (!requested.is_number_integer() || requested < 1 || requested > limit)
					return { { "error", "Expected 1..300 frames, or up to 6000 in stock or packed" } };
				frames = requested.get<std::uint32_t>();
			}
		}

		Capture snapshot;
		bool running;
		{
			std::lock_guard lock(captureLock);
			const auto now = Clock::now();
			if (Busy() && now >= capture.deadline)
				Finish("deadline");
			if (action == "start") {
				if (Busy())
					return { { "error", "A SetupGeometry transform capture is active" }, { "id", capture.id } };
				const auto id = capture.id + 1;
				capture = {};
				capture.id = id;
				capture.mode = mode;
				capture.requestedFrames = frames;
				capture.deadline = now + (frames > 300 ? std::chrono::seconds(100) : kDeadline);
				busy.store(true, std::memory_order_relaxed);
			} else if (action == "stop" && Busy()) {
				Finish("stop");
			}
			snapshot = capture;
			running = Busy();
		}

		const auto mask = installedMask.load();
		const auto verified = verifiedCallMask.load();
		constexpr std::array keys{ "calls", "outsideWorld", "stock", "alternateMode", "invalidArguments", "invalidScale",
			"exceptionsUnmasked", "cold", "collision", "transformChanged", "mxcsrChanged", "unstableStock",
			"opportunity", "reused", "audited", "mismatches", "previousFrameHits", "packedRejected", "packedApplied" };
		static_assert(keys.size() == CounterCount);
		Json sites = Json::object();
		for (std::size_t site = 0; site < snapshot.sites.size(); ++site) {
			auto& item = sites[kNames[site]];
			item["installed"] = (mask & (1u << site)) != 0;
			item["callVerified"] = (verified & (1u << site)) != 0;
			for (std::size_t counter = 0; counter < CounterCount; ++counter)
				item[keys[counter]] = snapshot.sites[site][counter];
		}
		constexpr std::array modeNames{ "observe", "stock", "cache", "verify-packed", "packed" };
		return { { "available", mask != 0 }, { "installation", installation.load() }, { "active", running },
			{ "mode", modeNames[static_cast<std::size_t>(snapshot.mode)] }, { "id", snapshot.id },
			{ "stopReason", snapshot.reason }, { "requestedFrames", snapshot.requestedFrames },
			{ "completedFrames", snapshot.completedFrames }, { "excludedFrames", snapshot.excludedFrames }, { "partialFrames", snapshot.partialFrames },
			{ "frameElapsedNs", std::vector(snapshot.frameNs.begin(), snapshot.frameNs.begin() + snapshot.completedFrames) },
			{ "packedFailed", packedFailed.load() }, { "slots", kSlots }, { "sites", std::move(sites) } };
	}
}
