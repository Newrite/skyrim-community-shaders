#pragma once

#include "Utils/VersionedRelocation.h"
#include "InverseLease.h"
#include "AmbientSpecular.h"
#include <mutex>
#include <nlohmann/json.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <immintrin.h>
#include <xbyak/xbyak.h>

namespace LabInverseSkip
{
	// Installed from Hooks.cpp once, immediately after the known point-light interposer.
	namespace
	{
		using Address = std::uintptr_t;
		using MatrixFn = std::uintptr_t (*)(const void*, std::uintptr_t, void*);
		using ProbeFn = std::uintptr_t (*)(const void*, std::uintptr_t, void*, std::uint32_t);
		using SavedPointFn = std::uintptr_t (*)();
		enum class Trial { observe, stock, apply };
		enum class StopReason { none, ownership, arguments, floatingPoint, frameLimit, wallLimit, presentThread };
		constexpr std::uintptr_t setup = 0x12F2BB0;
		constexpr std::uintptr_t inverseCall = 0x12F2F0D;
		constexpr std::uintptr_t inverse = 0xD42C50;
		constexpr std::uintptr_t point = 0x12F4700;
		constexpr std::uintptr_t pointCall = 0x12F30D3;
		constexpr std::size_t skseJumpSize = InverseLease::trampolineBytes;
		constexpr std::uint32_t auditMask = 255;

		struct Ownership
		{
			std::uintptr_t base{}, pointEntry{}, gateEntry{};
			Address ambientRelay{}, ambientTarget{};
			SavedPointFn savedPoint{};
			std::array<std::uint8_t, 24> pointEntryBytes{};
			std::array<std::uint8_t, 128> gateBytes{};
			std::size_t gateSize{};
		};
		Ownership owner;
		std::atomic<bool> installed{};
		std::atomic<StopReason> stopped{ StopReason::none };
		std::atomic<std::uint32_t> publishedFrame{};
		// x64 JIT reads this aligned LONG. C++ mutates it only with InterlockedExchange.
		alignas(4) volatile LONG gateOpen{};

		struct Batch
		{
			std::uint32_t frames{}, calls{}, eligible{}, skipped{}, audited{}, space{}, scratch{}, bad{};
		};
		thread_local Batch batch;
		thread_local InverseLease::Window window;
		thread_local std::uint32_t activeFrame{};

		constexpr std::uint32_t absMask = 0x7FFFFFFF;
		constexpr std::uint32_t vectorMin = 0x2F800000;  // 2^-32
		constexpr std::uint32_t vectorMax = 0x4D7FFFFF;  // below 2^28
		constexpr std::uint32_t scaleMin = 0x3B800000;   // 2^-8
		constexpr std::uint32_t scaleMax = 0x437FFFFF;   // below 2^8
		constexpr std::uint32_t precisionAndMasks = 0x1FA0;
		MatrixFn original{};

		__m128i RejectedVector(const std::byte* ptr) noexcept
		{
			const auto words = _mm_loadu_si128(reinterpret_cast<const __m128i*>(ptr));
			const auto abs = _mm_and_si128(words, _mm_set1_epi32(absMask));
			const auto zero = _mm_cmpeq_epi32(abs, _mm_setzero_si128());
			const auto below = _mm_cmpgt_epi32(_mm_set1_epi32(vectorMin), abs);
			const auto above = _mm_cmpgt_epi32(abs, _mm_set1_epi32(vectorMax));
			return _mm_andnot_si128(zero, _mm_or_si128(below, above));
		}

		bool CanSkip(const void* ptr, std::uintptr_t mode, std::uint32_t space, std::uint32_t mxcsr) noexcept
		{
			if (space != 0 || mode != 0 || !ptr || (mxcsr & precisionAndMasks) != precisionAndMasks)
				return false;

			const auto* bytes = static_cast<const std::byte*>(ptr);
			std::uint32_t scale{};
			std::memcpy(&scale, bytes + 48, sizeof(scale));
			scale &= absMask;
			if (scale < scaleMin || scale > scaleMax)
				return false;

			// All operands to the native divss/mulss/addss are zero or normal.
			// The guarded domain can only add the precision flag, which is already set.
			const auto rejected = _mm_or_si128(_mm_or_si128(RejectedVector(bytes), RejectedVector(bytes + 16)),
				RejectedVector(bytes + 32));
			return _mm_movemask_epi8(rejected) == 0;
		}

		void CloseGate() noexcept
		{
			publishedFrame.store(0, std::memory_order_release);
			InterlockedExchange(&gateOpen, 0);
		}

		void Stop(StopReason reason) noexcept
		{
			auto expected = StopReason::none;
			stopped.compare_exchange_strong(expected, reason, std::memory_order_release, std::memory_order_relaxed);
			CloseGate();
		}

		std::uint64_t ClockNow(std::uint32_t mxcsr) noexcept
		{
			const auto now = GetTickCount64();
			_mm_setcsr(mxcsr);
			return now;
		}

		bool CurrentFrame() noexcept
		{
			return InverseLease::Current(activeFrame, publishedFrame.load(std::memory_order_acquire)) &&
				stopped.load(std::memory_order_acquire) == StopReason::none;
		}

		template <Trial mode>
		std::uintptr_t Meter(const void* ptr, std::uintptr_t engineMode, void* out, std::uint32_t witness)
		{
			if (!CurrentFrame())
				return original(ptr, engineMode, out);
			if (witness || engineMode != 0 || !ptr) {
				++batch.calls;
				batch.space += (witness & 1u) != 0;
				batch.scratch += (witness & 2u) != 0;
				++batch.bad;
				Stop(StopReason::arguments);
				return original(ptr, engineMode, out);
			}
			const auto incoming = _mm_getcsr();
			const bool eligible = CanSkip(ptr, engineMode, witness, incoming);
			const bool audit = eligible && (mode == Trial::observe || (batch.eligible & auditMask) == 0);
			// The same wall admission applies to stock, observe and apply.
			if (window.WallExpired(ClockNow(incoming))) {
				Stop(StopReason::wallLimit);
				return original(ptr, engineMode, out);
			}
			if (!CurrentFrame())
				return original(ptr, engineMode, out);
			++batch.calls;
			batch.eligible += eligible;
			if (mode == Trial::apply && eligible && !audit && CurrentFrame()) {
				++batch.skipped;
				return 0;  // Native mode-zero routine's EAX.
			}

			const auto result = original(ptr, engineMode, out);
			if (audit) {
				++batch.audited;
				if (incoming != _mm_getcsr() || result != 0) {
					++batch.bad;
					Stop(StopReason::floatingPoint);
				}
			}
			return result;
		}

		struct Gate : Xbyak::CodeGenerator
		{
			explicit Gate(ProbeFn target, MatrixFn native)
			{
				Xbyak::Label sameScratch, stock;
				// Idle or expired: preserve native arguments and bypass TLS, clock and witness.
				mov(rax, reinterpret_cast<std::uintptr_t>(&gateOpen));
				cmp(dword[rax], 0);
				je(stock);
				// CALL pushes 8 bytes. The parent selector and matrix are rsp+40h and rsp+C0h before it.
				mov(r9d, r12d);
				or_(r9d, dword[rsp + 0x48]);
				setne(r9b);
				movzx(r9d, r9b);
				lea(rax, ptr[rsp + 0xC8]);
				cmp(r8, rax);
				je(sameScratch);
				or_(r9d, 2);
				L(sameScratch);
				mov(rax, reinterpret_cast<std::uintptr_t>(target));
				jmp(rax);
				L(stock);
				mov(rax, reinterpret_cast<std::uintptr_t>(native));
				jmp(rax);
			}
		};

		bool ReadableCode(std::uintptr_t address, std::size_t size) noexcept
		{
			MEMORY_BASIC_INFORMATION info{};
			if (!address || VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info)) != sizeof(info))
				return false;
			const auto begin = reinterpret_cast<std::uintptr_t>(info.BaseAddress);
			const auto protection = info.Protect & 0xFF;
			return info.State == MEM_COMMIT && !(info.Protect & PAGE_GUARD) &&
				(protection == PAGE_EXECUTE_READ || protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY) &&
				address >= begin && size <= info.RegionSize && address - begin <= info.RegionSize - size;
		}

		bool CallsThroughSkseJump(std::uintptr_t call, std::uintptr_t destination) noexcept
		{
			// SKSE write_5branch emits exactly FF 25 00000000 followed by the thunk address.
			// Compare the terminal destination without following unrecognized chains.
			const auto jump = Util::VersionedRelocation::GetCallTarget(call);
			if (!ReadableCode(jump, skseJumpSize))
				return false;
			static constexpr std::array<std::uint8_t, 6> opcode{ 0xFF, 0x25, 0, 0, 0, 0 };
			const auto* bytes = reinterpret_cast<const std::uint8_t*>(jump);
			std::uintptr_t next{};
			std::memcpy(&next, bytes + opcode.size(), sizeof(next));
			return std::memcmp(bytes, opcode.data(), opcode.size()) == 0 && next == destination;
		}

		bool MatchAmbient(Address base, bool capture) noexcept
		{
			Ambient::Source source{};
			Ambient::Jump jump{};
			Ambient::Body body{};
			const auto code = base + Ambient::site;
			const auto copy = [](Address from, auto& data) {
				SIZE_T bytes{};
				return ReadableCode(from, data.size()) &&
				       ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(from), data.data(), data.size(), &bytes) &&
				       bytes == data.size();
			};
			if (!copy(code, source))
				return false;
			constexpr Ambient::Source stock{ 0x41, 0xF7, 0x85, 0x94, 0, 0, 0, 0, 2, 0, 0 };
			Address relay{}, dest{};
			if (source != stock &&
				(!Ambient::Branch(source, code, relay) || !copy(relay, jump) || !Ambient::Relay(jump, dest) ||
				 !copy(dest, body) || !Ambient::Valid(body, base)))
				return false;
			if (capture) {
				owner.ambientRelay = relay;
				owner.ambientTarget = dest;
			}
			return relay == owner.ambientRelay && dest == owner.ambientTarget;
		}

		std::uint64_t Hash(std::uintptr_t address, std::size_t size, bool geometry = false) noexcept
		{
			std::uint64_t value = 14695981039346656037ull;
			auto* bytes = reinterpret_cast<const std::uint8_t*>(address);
			for (std::size_t i = 0; i < size; ++i) {
				// Normalize the checked inverse and point callsites and the late PS Unmap hook.
				const bool dynamic = geometry && ((0x35D <= i && i < 0x362) || (0x523 <= i && i < 0x528) || (0xC1E <= i && i < 0xC24));
				// The separate branch proof must succeed before restoring these bytes for the stock hash.
				constexpr std::uint8_t ambient[]{ 0x41, 0xF7, 0x85, 0x94, 0 };
				const auto actual = geometry && 0xBAD <= i && i < 0xBB2 ? ambient[i - 0xBAD] : bytes[i];
				value = (value ^ (dynamic ? 0 : actual)) * 1099511628211ull;
			}
			return value;
		}

		bool Matches(bool patched) noexcept
		{
			const auto base = owner.base;
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			const auto matches = [&](std::uintptr_t rva, std::size_t size, std::uint64_t hash, bool geometry = false) {
				const auto address = base + rva;
				return address >= text.address() && size <= text.size() &&
					address - text.address() <= text.size() - size && Hash(address, size, geometry) == hash;
			};
			// Stock code plus the three existing CS SE render-space edits.
			return MatchAmbient(base, !patched) && matches(setup, 0xCB3, 0x78CDACEEB5FBB5B4ull, true) &&
				matches(0x12F4500, 0xFF, 0xC07A0923407D9E88ull) &&
				matches(0x12F4610, 0xE0, 0xAE87A1B5BD68D28Bull) &&
				matches(0x12F4700, 0x282, 0x165D4EA319C3C2BAull) &&
				matches(inverse, 0x151, 0xA0732CDD0DCAF34Dull) &&
				matches(0x39A980, 0x13D, 0x77831DF36E198483ull) &&
				*reinterpret_cast<const std::uint32_t*>(base + 0x15232D8) == 0x3F800000 &&
				*reinterpret_cast<const std::uint32_t*>(base + 0x152D050) == 0x80000000 &&
				owner.savedPoint() == base + point &&
				CallsThroughSkseJump(base + pointCall, owner.pointEntry) &&
				std::memcmp(owner.pointEntryBytes.data(), reinterpret_cast<const void*>(owner.pointEntry), owner.pointEntryBytes.size()) == 0 &&
				(patched ?
					CallsThroughSkseJump(base + inverseCall, owner.gateEntry) &&
						std::memcmp(owner.gateBytes.data(), reinterpret_cast<const void*>(owner.gateEntry), owner.gateSize) == 0 :
					Util::VersionedRelocation::IsCallTo(base + inverseCall, base + inverse));
		}

		struct Run
		{
			Trial mode{ Trial::stock };
			std::uint32_t id{}, frames{}, limit{};
			std::uint64_t started{};
			Batch counts{};
			const char* reason{ "idle" };
		};
		Run run{};
		std::mutex guard;
		std::uint32_t renderTid{};
		bool qualified{}, broken{};
		std::atomic<std::uint32_t> active{};
		thread_local Trial localMode{};
		thread_local std::uint32_t localId{};
		thread_local bool completedFrame{};

		void Revoke() noexcept
		{
			active.store(0, std::memory_order_release);
			CloseGate();
		}
		void Stop(const char* why)
		{
			Revoke();
			run.reason = why;
			if (run.mode == Trial::observe && !broken && run.counts.eligible && run.counts.audited == run.counts.eligible &&
				run.frames >= 60 && std::strcmp(why, "complete") == 0)
				qualified = true;
		}

		std::uintptr_t Dispatch(const void* ptr, std::uintptr_t engineMode, void* out, std::uint32_t witness)
		{
			if (!localId || localId != active.load(std::memory_order_acquire) || !CurrentFrame())
				return original(ptr, engineMode, out);
			if (localMode == Trial::observe)
				return Meter<Trial::observe>(ptr, engineMode, out, witness);
			if (localMode == Trial::apply)
				return Meter<Trial::apply>(ptr, engineMode, out, witness);
			return Meter<Trial::stock>(ptr, engineMode, out, witness);
		}
	}

	inline void EndFrame()
	{
		if (!installed.load(std::memory_order_acquire))
			return;
		if (activeFrame) {
			activeFrame = 0;
			completedFrame = true;
			CloseGate();
		}
	}

	inline void BeginFrame(bool gameplay, bool healthy)
	{
		if (!installed.load(std::memory_order_acquire))
			return;
		std::scoped_lock lock(guard);
		const auto tid = GetCurrentThreadId();
		const auto* game = healthy && gameplay ? RE::Main::GetSingleton() : nullptr;
		const bool primary = game && game->GetMainRuntimeData().threadID == tid;
		const auto id = active.load();
		if (!id) {
			if (primary && renderTid != tid) {
				renderTid = tid;
				qualified = false;
			}
			return;
		}
		if (stopped.load() != StopReason::none) {
			broken = true;
			Stop("witnessFailure");
			return;
		}
		const auto now = GetTickCount64();
		if (!primary || renderTid != tid || now < run.started || now - run.started >= InverseLease::millis) {
			if (renderTid != tid)
				qualified = false;
			Stop(!primary ? "sceneOrPresent" : renderTid != tid ? "ownerChanged" : "deadline");
			return;
		}
		if (localId == id && completedFrame) {
			auto& n = run.counts;
			n.calls += batch.calls;
			n.eligible += batch.eligible;
			n.audited += batch.audited;
			n.skipped += batch.skipped;
			n.bad += batch.bad;
			++run.frames;
		}
		const auto saved = GetLastError();
		const bool valid = Matches(true);
		SetLastError(saved);
		if (!valid || run.counts.bad) {
			broken = true;
			Stop("routeChanged");
			return;
		}
		if (run.frames >= run.limit) {
			Stop("complete");
			return;
		}
		batch = {};
		completedFrame = false;
		localId = id;
		localMode = run.mode;
		window = { run.started, run.frames + 1 };
		run.reason = "running";
		activeFrame = id;
		publishedFrame.store(id, std::memory_order_release);
		InterlockedExchange(&gateOpen, 1);
	}

	inline nlohmann::json Request(const nlohmann::json& args)
	{
		std::scoped_lock lock(guard);
		const auto now = GetTickCount64();
		if (active.load() && (now < run.started || now - run.started >= InverseLease::millis))
			Stop("deadline");
		if (!args.is_object() || !args.contains("action"))
			return { { "error", "Expected action" } };
		const auto& action = args.at("action");
		if (action == "start") {
			if (!installed.load() || !renderTid || broken || active.load() || stopped.load() != StopReason::none)
				return { { "error", "Need idle, verified gameplay and InverseProbe.enable" } };
			if (!args.contains("frames") || !args.at("frames").is_number_integer() ||
				args.at("frames") < 1 || args.at("frames") > InverseLease::frames || !args.contains("mode"))
				return { { "error", "Expected mode and 1..1800 frames" } };
			const auto& mode = args.at("mode");
			if ((mode != "observe" && mode != "stock" && mode != "fast") || (mode == "fast" && !qualified))
				return { { "error", "Need supported mode and verified observation before fast" } };
			const auto next = run.id + 1;
			if (!next)
				return { { "error", "Sequence exhausted" } };
			run = {};
			run.id = next;
			run.mode = mode == "observe" ? Trial::observe : mode == "fast" ? Trial::apply : Trial::stock;
			run.limit = args.at("frames").get<unsigned>();
			run.reason = "pending";
			run.started = now;
			active.store(next, std::memory_order_release);
		} else if (action == "stop") {
			if (!active.load() || !args.contains("id") || args.at("id") != run.id)
				return { { "error", "Expected live ID" } };
			Stop("stopped");
		} else if (action != "status") {
			return { { "error", "Unknown action" } };
		}
		const auto& n = run.counts;
		return {
			{ "site", "lightingInverse" }, { "available", installed.load() }, { "failed", broken || stopped.load() != StopReason::none },
			{ "failure", static_cast<unsigned>(stopped.load()) }, { "id", run.id }, { "owner", renderTid },
			{ "reason", run.reason }, { "active", active.load() != 0 }, { "qualified", qualified },
			{ "mode", run.mode == Trial::observe ? "observe" : run.mode == Trial::apply ? "fast" : "stock" },
			{ "ambient", owner.ambientTarget != 0 }, { "frames", run.frames }, { "limit", run.limit },
			{ "ordinary", n.calls }, { "eligible", n.eligible }, { "audited", n.audited }, { "omitted", n.skipped }, { "changed", n.bad }
		};
	}

	inline void Install(std::uintptr_t pointEntry, SavedPointFn savedPoint)
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 || installed.load(std::memory_order_acquire))
			return;
		const auto marker = [](const char* path) { return std::ifstream(path).good(); };
		if (!marker(R"(Data\SKSE\Plugins\CommunityShaders\InverseProbe.enable)"))
			return;
		if (marker(R"(Data\SKSE\Plugins\CommunityShaders\Transforms.enable)") ||
			marker(R"(Data\SKSE\Plugins\CommunityShaders\WorldPack.enable)") ||
			marker(R"(Data\SKSE\Plugins\CommunityShaders\LightColorTrial.enable)") ||
			marker(R"(Data\SKSE\Plugins\CommunityShaders\NativeCommit.enable)") ||
			marker(R"(Data\SKSE\Plugins\CommunityShaders\PixelRuns.enable)"))
			return;
		auto& trampoline = SKSE::GetTrampoline();
		if (trampoline.free_size() < skseJumpSize || !savedPoint || !ReadableCode(pointEntry, owner.pointEntryBytes.size())) {
			logger::warn("[InverseSkip] refused by trampoline or point thunk");
			return;
		}
		owner.base = REL::Module::get().base();
		owner.pointEntry = pointEntry;
		owner.savedPoint = savedPoint;
		std::memcpy(owner.pointEntryBytes.data(), reinterpret_cast<const void*>(pointEntry), owner.pointEntryBytes.size());
		if (!Matches(false)) {
			logger::warn("[InverseSkip] refused by native ownership");
			return;
		}
		original = reinterpret_cast<MatrixFn>(owner.base + inverse);
		static Gate gate(Dispatch, original);
		owner.gateEntry = reinterpret_cast<std::uintptr_t>(gate.getCode());
		owner.gateSize = gate.getSize();
		if (owner.gateSize > owner.gateBytes.size())
			return;
		std::memcpy(owner.gateBytes.data(), gate.getCode(), owner.gateSize);
		(void)trampoline.write_call<5>(owner.base + inverseCall, owner.gateEntry);
		installed.store(true, std::memory_order_release);
		logger::info("[InverseSkip] installed idle, Engine Fixes Ambient Specular = {}", owner.ambientTarget != 0);
	}
}
