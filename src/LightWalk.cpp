#include "LightWalk.h"
#include "Features/LightLimitFix.h"
#include "QueueSearch.h"
#include "Utils/PointerSearch.h"
#include "Utils/VersionedRelocation.h"
#include <atomic>
#include <chrono>
#include <cstring>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

namespace LightWalk
{
	namespace
	{
		using Clock = std::chrono::steady_clock;
		using Light = RE::BSLight;
		using Shape = RE::BSTriShape;
		using Node = RE::NiTListItem<RE::NiPointer<Shape>>;
		using Original = LightLimitFix::Hooks::ValidLight3;
		using Refresh = void (*)(RE::BSShaderPropertyLightData*, Light*, const RE::NiBound*);
		Refresh refresh{};
		using Json = nlohmann::json;

		enum class Mode : uint8_t { Stock, Check, Fast };
		enum Counter : size_t
		{
			Calls, Stock, Skipped, Fenced, Short, NoHint, Missing, Hits, Checks, Applied, Errors,
			Visited, Steps, Reverse, HintMiss, NoHintHit, NoHintSteps, HitSteps, HitReverse,
			Queues, Nested, LostLock, Erases, Sorted, Nearby, SortedHits, NearbyHits, Deferred,
			Builds, Copies, Invalidated, Stamp, Conflicts, Idle, VictimHeld, VictimPromoted, VictimReused, VictimNodes, Total
		};
		constexpr std::array names{ "calls", "stock", "skipped", "fenced", "small", "noHint", "missing", "hits",
			"checks", "applied", "errors", "visited", "steps", "reverse", "hintMiss", "noHintHit", "noHintSteps", "hitSteps", "hitReverse",
			"queues", "nested", "lostLock", "erases", "sorted", "nearby", "sortedHits", "nearbyHits", "deferred",
			"builds", "copies", "invalidated", "stamp", "conflicts", "idle", "victimHeld", "victimPromoted", "victimReused", "victimNodes" };
		static_assert(names.size() == Total);

		struct Session
		{
			uint64_t id{};
			Clock::time_point deadline{};
			Mode mode{};
			uint32_t frames{};
			std::array<uint64_t, Total> counts{};
		};
		struct Local
		{
			Session sample{};
			uint64_t verified{}, tick{};
			bool active{}, inside{}, invalid{};
			uint8_t kind{};
			uintptr_t queueLock{};
			QueueSearch::Demand demand;
			QueueSearch::Stats stats{};
			QueueSearch::Index index;
		};
		thread_local Local local;
		std::mutex guard;
		Session trial;
		std::atomic<bool> ready{}, automatic{}, running{}, failed{}, victimMode{}, victimReady{};
		uintptr_t attach{};
		uint64_t body{};

		uint64_t CodeHash(uintptr_t start, size_t size)
		{
			uint64_t hash = 14695981039346656037ull;
			const auto* bytes = reinterpret_cast<const uint8_t*>(start);
			for (size_t i = 0; i < size; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ull;
			return hash;
		}

		struct Site
		{
			uint32_t rva;
			size_t bytes;
			uint64_t expected;
			uint64_t actual{};
		};
		std::array queueBodies{
			Site{ 0x12B9DB0, 0x40, 0x157EDB3A0A34EE42ull },  // first lock
			Site{ 0x12B9F32, 0x4A7, 0x564D02BE1F8AE52Aull }, // second lock through unlock
			Site{ 0x12BB090, 0x4A5, 0xB9E5AECC9E15D490ull }, // sort
			Site{ 0x12BB8F0, 0x11D, 0x3C0D50BE3CB9CCA4ull }, // recursive root
			Site{ 0x12BBA50, 0x4B, 0xF622F30D3471F14Bull },  // leaf before the existing player visit
			Site{ 0x12BBAA0, 0x3B, 0x75354127FE8F2157ull },  // leaf after the visit
			Site{ 0x12BB6B5, 0x226, 0x01BB72F937FCC650ull }, // nearby body after the guard, through return
			Site{ 0x1310D40, 0xA0, 0xDEDF6AF271B76F7Bull },  // retire stale static lights
			Site{ 0x1311700, 0x38, 0x8FCE9D0A0856B79Full },  // remove one light link
			Site{ 0x131CE9C, 0xA8, 0x18E6DF2F514573ACull }   // splice, reciprocal, insertion
		};

		// The installed crash guard registers at DataLoaded, after CS. Its
		// five-argument wrapper may clear entire overflowing light lists.
		// Never replace it or admit a list it could clear on the next visit.
		uint32_t maxIndexed = 16384;
		bool guardSeen{};

		bool NearbyEntry(uintptr_t entry)
		{
			if (CodeHash(entry, 5) == 0xFB2180303D6805CEull)
				return !guardSeen;
			if (*reinterpret_cast<const uint8_t*>(entry) != 0xE9)
				return false;
			const auto module = reinterpret_cast<uintptr_t>(GetModuleHandleW(L"NewriteCrashFixes.dll"));
			if (!module)
				return false;
			const auto* mz = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
			const auto* pe = reinterpret_cast<const IMAGE_NT_HEADERS64*>(module + mz->e_lfanew);
			if (pe->FileHeader.TimeDateStamp != 0x6AE5EACF || pe->OptionalHeader.SizeOfImage != 0xD2000 ||
				CodeHash(module + 0x30980, 64) != 0xA286E0377E044B06ull)
				return false;
			int32_t displacement{};
			std::memcpy(&displacement, reinterpret_cast<const void*>(entry + 1), 4);
			uint8_t stub[14]{};
			constexpr uint8_t jump[]{ 0xFF, 0x25, 0, 0, 0, 0 };
			if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(entry + 5 + displacement),
					stub, sizeof(stub), nullptr) || std::memcmp(stub, jump, sizeof(jump)) != 0)
				return false;
			uintptr_t dest{};
			std::memcpy(&dest, stub + sizeof(jump), sizeof(dest));
			if (dest != module + 0x30980)
				return false;
			if (!guardSeen) {
				const auto limit = GetPrivateProfileIntA("LightLists", "MaxEntries", 2048,
					R"(.\Data\SKSE\Plugins\NewriteCrashFixes.ini)");
				maxIndexed = std::clamp<uint32_t>(limit, 256, 16384);
				guardSeen = true;
				logger::info("[Light walk] Preserving NewriteCrashFixes, maximum indexed count {}", maxIndexed);
			}
			return true;
		}

		bool Intact(bool first)
		{
			const auto base = REL::Module::get().base();
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			if (!NearbyEntry(base + 0x12BB6B0)) {
				logger::warn("[Light walk] Unrecognized nearby entry");
				return false;
			}
			for (const auto& entry : queueBodies) {
				const auto start = base + entry.rva;
				if (start < text.address() || entry.bytes > text.size() || start - text.address() > text.size() - entry.bytes)
					return false;
				const auto seen = CodeHash(start, entry.bytes);
				const auto expected = first ? entry.expected : entry.actual;
				if (seen != expected) {
					logger::warn("[Light walk] RVA {:X} changed, expected {:016X}, observed {:016X}", entry.rva, expected, seen);
					return false;
				}
			}
			return true;
		}

		// Native BSSpinLock stores the owning thread id then recursion depth.
		// Read only while executing within the native critical section.
		bool Owned(const void* scene)
		{
			const auto tid = GetCurrentThreadId();
			for (const auto offset : { 0x1A8, 0x1F8 }) {
				uint32_t state[2]{};
				std::memcpy(state, static_cast<const std::byte*>(scene) + offset, sizeof(state));
				if (state[0] != tid || state[1] != 1)
					return false;
			}
			return true;
		}

		struct Queue
		{
			// Begin after the native second lock. Earlier calls in the queue
			// belong to ShadowSceneNodeCrashFix on some installations.
			static void thunk(void* lock, uint32_t spins)
			{
				func(lock, spins);
				auto& t = local;
				if (t.queueLock)
					t.index.Clear();
				t.queueLock = 0;
				t.invalid = t.kind != 0;
				if (!t.active || !lock || !running || failed)
					return;
				if (t.invalid) {
					++t.sample.counts[Nested];
					return;
				}
				++t.sample.counts[Queues];
				t.queueLock = reinterpret_cast<uintptr_t>(lock);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		template <bool sorted, class... Extra>
		struct Root
		{
			// Direct callers place the second room pointer at [rsp+20h].
			// The sorted variant has a single extra byte. All ignore RAX.
			static void thunk(void* object, void* scene, uint8_t flag, Extra... extra)
			{
				auto& t = local;
				if (!t.active || !t.queueLock || t.invalid || !running || failed)
					return func(object, scene, flag, extra...);
				if (t.kind || !scene || reinterpret_cast<uintptr_t>(scene) + 0x1F8 != t.queueLock || !Owned(scene)) {
					t.invalid = true;
					++t.sample.counts[LostLock];
					return func(object, scene, flag, extra...);
				}
				struct Exit
				{
					~Exit() { local.kind = 0; }
				} exit;
				++t.sample.counts[sorted ? Sorted : Nearby];
				t.kind = sorted ? 1 : 2;
				func(object, scene, flag, extra...);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Prune
		{
			static void thunk(Light* light, Shape* shape)
			{
				auto& t = local;
				if (t.queueLock) {
					t.index.Forget(reinterpret_cast<uintptr_t>(light), t.stats);
					++t.sample.counts[Erases];
				}
				func(light, shape);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool QueueHooks()
		{
			const auto base = REL::Module::get().base();
			using Util::VersionedRelocation::IsCallTo;
			// Only the two sorted and two direct queue calls may reuse entries.
			// Detach, light-first, destructor and stale-light paths are outside.
			if (SKSE::GetTrampoline().free_size() < 7 * 14 || !Intact(true) ||
				!IsCallTo(base + 0x12B9FAF, base + 0x12BB090) ||
				!IsCallTo(base + 0x12BA09E, base + 0x12BB090) ||
				!IsCallTo(base + 0x12BA013, base + 0x12BB6B0) ||
				!IsCallTo(base + 0x12BA102, base + 0x12BB6B0) ||
				!IsCallTo(base + 0x1310D9A, base + 0x1311700) ||
				!IsCallTo(base + 0x12B9DEA, base + 0x132BD0) ||
				!IsCallTo(base + 0x12B9F43, base + 0x132BD0)) {
				logger::warn("[Light walk] Queue sites unavailable, {} trampoline bytes remain", SKSE::GetTrampoline().free_size());
				return false;
			}
			stl::write_thunk_call<Prune>(base + 0x1310D9A);
			stl::write_thunk_call<Root<true, uint8_t>>(base + 0x12B9FAF);
			stl::write_thunk_call<Root<true, uint8_t>>(base + 0x12BA09E);
			stl::write_thunk_call<Root<false, void*, void*>>(base + 0x12BA013);
			stl::write_thunk_call<Root<false, void*, void*>>(base + 0x12BA102);
			stl::write_thunk_call<Queue>(base + 0x12B9F43);
			for (auto& site : queueBodies)
				site.actual = CodeHash(base + site.rva, site.bytes);
			return true;
		}

		// True means the original forward search and mutation must still run.
		// Always run native admission, LLF and the existing player path first.
		bool Valid(RE::BSShaderProperty* prop, Light* light, Shape* shape)
		{
			if (!Original::thunk(prop, light))
				return false;
			auto& t = local;
			if (t.inside) {
				t.invalid = true;
				++t.sample.counts[Nested];
				return true;
			}
			if (!t.active || !running.load(std::memory_order_relaxed) || failed.load(std::memory_order_relaxed))
				return true;
			auto& c = t.sample.counts;
			if ((++c[Calls] & 255) == 0 && Clock::now() >= t.sample.deadline) {
				t.active = false;
				return true;
			}
			if (t.sample.mode == Mode::Stock) {
				++c[Stock];
				return true;
			}
			const auto key = reinterpret_cast<uintptr_t>(light);
			auto discard = [&]() { t.index.Forget(key, t.stats); };
			if (!t.queueLock || !t.kind || t.invalid || !LabPlayerLinks::WalkEligible() ||
				!prop || !prop->lightData || !light || !shape ||
				prop != shape->GetGeometryRuntimeData().shaderProperty.get()) {
				if (t.queueLock)
					discard();
				++c[Skipped];
				return true;
			}
			if (light->geomListFence) {
				discard();
				++c[Fenced];
				return true;
			}
			const uint32_t count = light->geomList.size();
			if (count < 64 || count > maxIndexed) {
				discard();
				++c[Short];
				return true;
			}
			const auto* data = prop->lightData;
			const auto& lights = data->lights;
			// A reciprocal match can never establish a forward hit. Retire
			// before possible insertion by any non-admitted attachment.
			if (lights.empty() || !Util::ContainsPointer(reinterpret_cast<const void* const*>(lights.data()), lights.size(), light)) {
				discard();
				++c[NoHint];
				return true;
			}
			const Node* ends[2]{};
			static_assert(sizeof(Node) == 24 && offsetof(Node, element) == 16);
			std::memcpy(ends, &light->geomList, sizeof(ends));
			QueueSearch::Result result{};
			try {
				result = t.index.Query(key, reinterpret_cast<uintptr_t>(shape), ends[0], ends[1], count, t.stats);
			} catch (const std::bad_alloc&) {
				t.invalid = true;
				++c[Skipped];
				return true;
			}
			if (result == QueueSearch::Result::Defer) {
				++c[Deferred];
				++c[Skipped];
				return true;
			}
			if (result == QueueSearch::Result::Invalid) {
				t.invalid = true;
				failed = true;
				++c[Errors];
				return true;
			}
			const bool found = result == QueueSearch::Result::Found;
			++c[found ? Hits : Missing];
			if (!found)
				discard();
			else
				++c[t.kind == 1 ? SortedHits : NearbyHits];
			if (t.sample.mode == Mode::Check || t.verified < 4096 || (++t.tick & 1023) == 0 || !c[Checks]) {
				uint32_t steps = 0;
				bool linear = false;
				for (const auto& member : light->geomList) {
					++steps;
					if (member.get() == shape) {
						linear = true;
						break;
					}
					if (steps > count)
						break;
				}
				++c[Checks];
				c[Visited] += count;
				c[Steps] += steps;
				if (linear != found || !ends[0] || !ends[1] || steps > count || (!linear && steps != count) ||
					light->geomListFence || count != light->geomList.size() || prop->lightData != data) {
					failed = true;
					++c[Errors];
					return true;
				}
				const auto distance = found ? count - steps + 1u : count;
				c[Reverse] += distance;
				if (found) {
					++t.verified;
					c[HitSteps] += steps;
					c[HitReverse] += distance;
				} else {
					++c[HintMiss];
				}
				return true;
			}
			if (!found)
				return true;
			// Same allocator context and exact reciprocal update, including
			// any active property-side fence. No list edit or persistent cache.
			t.inside = true;
			refresh(prop->lightData, light, &shape->worldBound);
			t.inside = false;
			++c[Applied];
			return false;
		}
	}

	bool Install()
	{
		if (!LabPlayerLinks::WalkEligible())
			return false;
		const bool test = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\LightWalk.enable)"));
		const bool opt = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\LightWalkAuto.enable)"));
		if (test == opt)
			return false;

		// PlayerLinks installation already verified RDI = shape, the exact
		// native search, and ownership of both reciprocal call sites on SE.
		attach = REL::ID(101296).address();
		const auto update = REL::ID(100990).address();
		const auto call = attach + 0xB7;
		using Util::VersionedRelocation::IsCallTo;
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 ||
			attach != REL::Module::get().base() + 0x131CDE0 ||
			SKSE::GetTrampoline().free_size() < 14 || !IsCallTo(call, REL::ID(98902).address()) ||
			!IsCallTo(attach + 0x112, update) || !IsCallTo(attach + 0x12E, update))
			return false;

		struct ShapeCall : Xbyak::CodeGenerator
		{
			ShapeCall()
			{
				mov(r8, rdi);
				mov(rax, reinterpret_cast<uintptr_t>(&Valid));
				jmp(rax);
			}
		};
		static ShapeCall passShape;
		if (!QueueHooks())
			return false;
		refresh = reinterpret_cast<Refresh>(update);
		Original::func = SKSE::GetTrampoline().write_call<5>(call, reinterpret_cast<uintptr_t>(passShape.getCode()));
		body = CodeHash(attach, 0x119);
		ready = Original::func.address() == REL::ID(98902).address();
		automatic = ready && opt;
		victimMode = ready && bool(std::ifstream("Data/SKSE/Plugins/CommunityShaders/LightWalkVictim.enable"));
		if (automatic) {
			trial.mode = Mode::Fast;
			trial.id = 1;
			trial.deadline = Clock::time_point::max();
			running = true;
		}
		logger::info("[Light walk] SE list probe available={}, automatic={}", ready.load(), automatic.load());
		return true;  // Occupied the existing LLF call. Never install a second hook.
	}

	namespace detail
	{
		constexpr std::array modes{ "stock", "check", "fast" };
	}

	Json Control(const Json& args)
	{
		std::scoped_lock lock(guard);
		const auto command = args.value("action", "status");
		const auto now = Clock::now();
		if (automatic && command != "status")
			return { { "error", "Read-only startup option" } };
		if (running && now >= trial.deadline)
			running = false;
		if (command == "start") {
			if (!ready || failed || running)
				return { { "error", "Need an idle, verified SE light walk" } };
			const auto mode = args.value("mode", "stock");
			if (mode != "stock" && mode != "check" && mode != "fast")
				return { { "error", "Expected stock, check or fast" } };
			const auto id = trial.id + 1;
			trial = {};
			trial.id = id;
			trial.mode = mode == "fast" ? Mode::Fast : mode == "check" ? Mode::Check : Mode::Stock;
			trial.deadline = now + std::chrono::seconds(90);
			running = true;
		} else if (command == "stop") {
			if (args.value("id", trial.id) != trial.id)
				return { { "error", "Wrong light walk trial" } };
			running = false;
		} else if (command != "status") {
			return { { "error", "Expected start, status or stop" } };
		}
		Json result{
			{ "available", ready.load() }, { "active", running.load() }, { "failed", failed.load() }, { "automatic", automatic.load() },
			{ "victimMode", victimMode.load() }, { "victimReady", victimReady.load() },
			{ "mode", detail::modes[static_cast<size_t>(trial.mode)] }, { "id", trial.id }, { "frames", trial.frames }
		};
		for (size_t i = 0; i < names.size(); ++i)
			result[names[i]] = trial.counts[i];
		return result;
	}

	void Frame(bool allow)
	{
		auto& t = local;
		// Root exit already closed access. Discard the last queue's keys
		// even on a frame without a subsequent second-lock acquisition.
		if (t.queueLock) {
			t.index.Clear();
			t.queueLock = 0;
			t.invalid = false;
		}
		if (!t.active && !running.load(std::memory_order_relaxed))
			return;
		std::scoped_lock lock(guard);
		if (t.active && t.sample.id == trial.id) {
			t.sample.counts[Builds] = t.stats.builds;
			t.sample.counts[Copies] = t.stats.copies;
			t.sample.counts[Invalidated] = t.stats.invalidated;
			t.sample.counts[Stamp] = t.stats.changed;
			t.sample.counts[Conflicts] = t.stats.conflicts;
			t.sample.counts[VictimHeld] = t.stats.victimHeld;
			t.sample.counts[VictimPromoted] = t.stats.victimPromoted;
			t.sample.counts[VictimReused] = t.stats.victimReused;
			t.sample.counts[VictimNodes] = t.stats.victimNodes;
			if (t.sample.mode == Mode::Fast && (t.verified >= 4096 || !t.sample.counts[Hits])) {
				const auto& c = t.sample.counts;
				t.demand.Observe(c[Hits], c[Checks] - c[HintMiss], c[HitSteps], c[Copies]);
			}
			if (automatic && t.sample.counts[Errors])
				logger::error("[Light walk] Membership mismatch, retaining original lookup");
			if (automatic && t.sample.counts[Applied] && !trial.counts[Applied])
				logger::info("[Light walk] Verified {} hits, first {} successful uses", t.verified, t.sample.counts[Applied]);
			++trial.frames;
			for (size_t i = 0; i < names.size(); ++i)
				trial.counts[i] += t.sample.counts[i];
		}
		t.active = false;
		if (!allow && automatic && running && !failed) {
			t.sample.id = 0;
			t.verified = t.tick = 0;
			return;
		}
		if (running && (CodeHash(attach, 0x119) != body || !Intact(false))) {
			logger::warn("[Light walk] Light call path changed, retaining original lookup");
			failed = true;
		}
		if (!running || failed || !allow || Clock::now() >= trial.deadline) {
			running = false;
			return;
		}
		if (t.sample.id != trial.id) {
			t.verified = t.tick = 0;
			t.demand = {};
		}
		if (trial.mode == Mode::Fast && t.demand.Idle()) {
			++trial.frames;
			++trial.counts[Idle];
			return;
		}
		if (victimMode.load(std::memory_order_relaxed) && !t.index.victimRequested) {
			t.index.EnableVictims();
			victimReady.store(bool(t.index.victims), std::memory_order_relaxed);
		}
		t.stats = {};
		t.sample = trial;
		t.sample.counts.fill(0);
		t.active = true;
	}
}
