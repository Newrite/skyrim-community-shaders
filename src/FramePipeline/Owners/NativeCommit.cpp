#include "NativeCommit.h"
#include "NativeCommitPolicy.h"

#include "FramePipeline/PixelRuns/PixelRuns.h"
#include "Globals.h"

#include <chrono>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>

namespace FramePipeline::NativeCommit
{
	namespace
	{
		using Json = nlohmann::json;
		using Clock = std::chrono::steady_clock;
		using Address = std::uintptr_t;
		constexpr Address kEntry = 0xD705B0, kTail = 0xD705BC, kEnd = 0xD70CEB;
		constexpr Address kEmitter = 0xD6BFE0, kReturn = 0xD6C048, kEmitterEnd = 0xD6C0CD;
		constexpr Address kMask = 0x3027EB0;
		constexpr std::uint64_t kEntryHash = 0xAD7458081F0CC04Cull;
		constexpr std::uint64_t kTailHash = 0xA2DB38C1CBE9D1EFull;
		constexpr std::uint64_t kEmitterHash = 0x825FEE5F0DACB6DEull;
		constexpr std::array<const char*, 3> names{ "stock", "observe", "fast" };
		Address image{}, original{};
		std::array<std::uint8_t, kTail - kEntry> entry{};
		std::array<std::uint8_t, 96> trampoline{};
		const char* installation = "disabled";
		std::mutex guard;

		struct Trial
		{
			std::uint64_t id{};
			Clock::time_point deadline{};
			unsigned frames{}, maxFrames{};
			Mode mode{};
			Counts stats{};
			const char* reason = "idle";
		};

		struct Local
		{
			std::uint64_t id{};
			Mode mode{};
			Counts stats{};
		};

		Trial trial{};
		thread_local Local local{};
		DWORD owner{};
		bool qualified{}, failed{};

		template <std::size_t N>
		bool Read(Address at, std::array<std::uint8_t, N>& bytes) noexcept
		{
			SIZE_T copied{};
			return ::ReadProcessMemory(::GetCurrentProcess(), reinterpret_cast<const void*>(at),
				bytes.data(), bytes.size(), &copied) && copied == bytes.size();
		}

		template <Address First, Address End>
		bool Matches(std::uint64_t expected) noexcept
		{
			std::array<std::uint8_t, End - First> bytes{};
			if (!Read(image + First, bytes))
				return false;
			std::uint64_t digest = 14695981039346656037ull;
			for (auto value : bytes)
				digest = (digest ^ value) * 1099511628211ull;
			return digest == expected;
		}

		// MS Detours copies the complete five-byte, position-independent
		// prologue and returns to the original sub rsp instruction.
		bool OriginalEntry(Address thunk) noexcept
		{
			// Detours 4.0.1 x64. rbCode uses [pbRemain], rbCodeIn uses [pbDetour].
			constexpr std::array<std::uint8_t, 11> head{
				0x4C, 0x8B, 0xDC, 0x41, 0x56, 0xFF, 0x25, 0x3D, 0, 0, 0
			};
			constexpr std::array<std::uint8_t, 6> branch{ 0xFF, 0x25, 0xF2, 0xFF, 0xFF, 0xFF };
			constexpr std::array<std::uint8_t, 7> resume{ 0x48, 0x81, 0xEC, 0xA0, 0, 0, 0 };
			if (!Read(original, trampoline) || std::memcmp(trampoline.data(), head.data(), head.size()) ||
			    std::memcmp(trampoline.data() + 32, head.data(), 5) ||
			    std::memcmp(trampoline.data() + 88, branch.data(), branch.size()) ||
			    std::memcmp(entry.data() + 5, resume.data(), resume.size()))
				return false;
			std::int32_t delta{};
			Address remain{}, target{};
			std::memcpy(&delta, entry.data() + 1, sizeof(delta));
			std::memcpy(&remain, trampoline.data() + 72, sizeof(remain));
			std::memcpy(&target, trampoline.data() + 80, sizeof(target));
			return static_cast<std::int64_t>(image + kEntry + 5) + delta == static_cast<std::int64_t>(original + 88) &&
			       remain == image + kEntry + 5 && target == thunk;
		}

		bool Intact() noexcept
		{
			decltype(entry) current{};
			decltype(trampoline) jump{};
			return !PixelRuns::Enabled() &&
			       Read(image + kEntry, current) && current == entry &&
			       Read(original, jump) && jump == trampoline &&
			       Matches<kTail, kEnd>(kTailHash) && Matches<kEmitter, kEmitterEnd>(kEmitterHash);
		}

		Masks Pending() noexcept
		{
			const auto* p = reinterpret_cast<const volatile std::uint32_t*>(image + kMask);
			return { p[0], p[1], p[2], p[3], p[4], p[5] };
		}

		void Stop(const char* reason) noexcept
		{
			active.store(0, std::memory_order_release);
			trial.reason = reason;
			if (trial.mode == Mode::Observe && trial.stats.empty && !trial.stats.changed && !failed &&
			    trial.frames >= 2 && std::strcmp(reason, "complete") == 0)
				qualified = true;
		}

		Json State()
		{
			const auto& s = trial.stats;
			return {
				{ "available", installed.load() }, { "installation", installation }, { "failed", failed },
				{ "qualified", qualified }, { "active", active.load() != 0 }, { "id", trial.id },
				{ "mode", names[static_cast<std::size_t>(trial.mode)] }, { "reason", trial.reason },
				{ "owner", owner }, { "frames", trial.frames }, { "limit", trial.maxFrames },
				{ "ordinary", s.ordinary }, { "empty", s.empty }, { "omitted", s.omitted },
				{ "layout", s.layout }, { "topology", s.topology }, { "layoutTopology", s.layoutTopology },
				{ "mixed", s.mixed }, { "resources", s.resources }, { "alpha", s.alpha },
				{ "alphaOnly", s.alphaOnly }, { "changed", s.changed }
			};
		}
	}

	void BeforeAttach(Address target) noexcept
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return;
		try {
			std::error_code ec;
			if (!std::filesystem::is_regular_file("Data/SKSE/Plugins/CommunityShaders/NativeCommit.enable", ec))
				return;
			image = REL::Module::get().base();
			if (target != image + kEntry || !Matches<kEntry, kEnd>(kEntryHash) ||
			    !Matches<kEmitter, kEmitterEnd>(kEmitterHash)) {
				image = 0;
				installation = "foreignBody";
				return;
			}
			installation = "detourMismatch";
		} catch (...) {
			image = 0;
			installation = "markerError";
		}
	}

	void AfterAttach(Address predecessor, Address thunk) noexcept
	{
		if (!image)
			return;
		original = predecessor;
		if (original && original != image + kEntry && Read(image + kEntry, entry) &&
		    entry[0] == 0xE9 && OriginalEntry(thunk) && Intact()) {
			installation = "installed";
			installed.store(true, std::memory_order_release);
		}
	}

	bool Omit(std::uint64_t serial, const void* caller, Address predecessor, bool& verify) noexcept
	{
		if (local.id != serial || reinterpret_cast<Address>(caller) != image + kReturn || predecessor != original)
			return false;
		if (local.mode == Mode::Stock) {
			++local.stats.ordinary;
			return false;
		}
		const auto bits = Pending();
		const bool omit = local.stats.Decide(local.mode, bits);
		verify = local.mode == Mode::Observe && bits == Masks{};
		return omit;
	}

	void CheckForward(std::uint64_t serial) noexcept
	{
		if (local.id == serial && Pending() != Masks{})
			++local.stats.changed;
	}

	void Frame(bool gameplay, bool healthy)
	{
		std::scoped_lock lock(guard);
		const auto tid = GetCurrentThreadId();
		const auto id = active.load();
		if (!id) {
			// A startup/loading presenter may hand the swap chain back to
			// the game thread. Never transfer an observation to another owner.
			if (gameplay && healthy && owner != tid) {
				qualified = false;
				owner = tid;
			}
			return;
		}
		if (!healthy || !gameplay || owner != tid || Clock::now() >= trial.deadline) {
			if (owner != tid)
				qualified = false;
			Stop(!healthy ? "present" : !gameplay ? "menu" : owner != tid ? "ownerChanged" : "deadline");
			return;
		}
		if (local.id == id) {
			trial.stats += local.stats;
			++trial.frames;
			local = {};
			if (trial.stats.changed) {
				failed = true;
				Stop("nativeDifference");
				return;
			}
		}
		const auto saved = GetLastError();
		const bool sound = Intact();
		SetLastError(saved);
		if (!sound) {
			failed = true;
			Stop("routeChanged");
		} else if (trial.frames >= trial.maxFrames) {
			Stop("complete");
		} else {
			local = { id, trial.mode, {} };
			trial.reason = "running";
		}
	}

	nlohmann::json Control(const nlohmann::json& args)
	{
		std::scoped_lock lock(guard);
		if (!args.is_object() || !args.contains("action") || !args.at("action").is_string())
			return { { "error", "Expected action" } };
		if (active.load() && Clock::now() >= trial.deadline)
			Stop("deadline");
		const auto& action = args.at("action");
		if (action == "start") {
			if (!installed.load() || !owner || failed || active.load() || !Intact())
				return { { "error", "Need idle, verified gameplay and NativeCommit.enable" } };
			if (!args.contains("frames") || !args.at("frames").is_number_integer() ||
			    args.at("frames") < 1 || args.at("frames") > 3600 || !args.contains("mode"))
				return { { "error", "Expected mode and 1..3600 frames" } };
			const auto& mode = args.at("mode");
			if (mode != "observe" && mode != "stock" && mode != "fast")
				return { { "error", "Unknown mode" } };
			if (mode == "fast" && !qualified)
				return { { "error", "Complete a positive observation first" } };
			const auto next = trial.id + 1;
			trial = {};
			trial.id = next;
			trial.mode = mode == "observe" ? Mode::Observe : mode == "fast" ? Mode::Fast : Mode::Stock;
			trial.maxFrames = args.at("frames").get<unsigned>();
			trial.deadline = Clock::now() + std::chrono::seconds(90);
			trial.reason = "pending";
			active.store(next, std::memory_order_release);
		} else if (action == "stop") {
			if (!active.load() || !args.contains("id") || args.at("id") != trial.id)
				return { { "error", "Expected live ID" } };
			Stop("stopped");
		} else if (action != "status") {
			return { { "error", "Unknown action" } };
		}
		return State();
	}
}
