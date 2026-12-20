#include "LightWalk.h"
#include "Features/LightLimitFix.h"
#include "LightSearch.h"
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
			Visited, Steps, Reverse, HintMiss, NoHintHit, NoHintSteps, HitSteps, HitReverse, Total
		};
		constexpr std::array names{ "calls", "stock", "skipped", "fenced", "small", "noHint", "missing", "hits",
			"checks", "applied", "errors", "visited", "steps", "reverse", "hintMiss", "noHintHit", "noHintSteps", "hitSteps", "hitReverse" };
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
			bool active{}, inside{};
		};
		thread_local Local local;
		std::mutex guard;
		Session trial;
		std::atomic<bool> ready{}, automatic{}, running{}, failed{};
		uintptr_t attach{};
		uint64_t body{};

		uint64_t Fingerprint()
		{
			uint64_t hash = 14695981039346656037ull;
			const auto* bytes = reinterpret_cast<const uint8_t*>(attach);
			for (size_t i = 0; i < 0x119; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ull;
			return hash;
		}

		// True means the original forward search and mutation must still run.
		// Always run native admission, LLF and the existing player path first.
		bool Valid(RE::BSShaderProperty* prop, Light* light, Shape* shape)
		{
			if (!Original::thunk(prop, light))
				return false;
			auto& t = local;
			if (!t.active || t.inside || !running.load(std::memory_order_relaxed) || failed.load(std::memory_order_relaxed))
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
			if (!LabPlayerLinks::WalkEligible() || !prop || !prop->lightData || !light || !shape ||
				prop != shape->GetGeometryRuntimeData().shaderProperty.get()) {
				++c[Skipped];
				return true;
			}
			// A fenced hit requires a splice. Preserve the original suffix loop.
			if (light->geomListFence) {
				++c[Fenced];
				return true;
			}
			const uint32_t count = light->geomList.size();
			if (count < 64 || count > 1024 * 1024) {
				++c[Short];
				return true;
			}
			const auto* data = prop->lightData;
			const auto& lights = data->lights;
			// The reciprocal list is only an admission hint. It cannot prove a
			// hit. A miss may otherwise cause a second native traversal.
			const bool hint = !lights.empty() && Util::ContainsPointer(reinterpret_cast<const void* const*>(lights.data()), lights.size(), light);
			const bool audit = t.sample.mode == Mode::Check;
			if (!hint) {
				++c[NoHint];
				if (!audit)
					return true;
			}

			const Node* ends[2]{};
			static_assert(sizeof(Node) == 24 && offsetof(Node, element) == 16);
			std::memcpy(ends, &light->geomList, sizeof(ends));
			const bool found = LightSearch::Both(ends[0], ends[1], count, shape);
			if (hint)
				++c[found ? Hits : Missing];
			if (audit || t.verified < 4096 || (++t.tick & 1023) == 0) {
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
				if (hint && found) {
					++t.verified;
					c[HitSteps] += steps;
					c[HitReverse] += distance;
				} else if (!hint && found) {
					++c[NoHintHit];
					c[NoHintSteps] += steps;
				} else if (hint) {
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
		refresh = reinterpret_cast<Refresh>(update);
		Original::func = SKSE::GetTrampoline().write_call<5>(call, reinterpret_cast<uintptr_t>(passShape.getCode()));
		body = Fingerprint();
		ready = Original::func.address() == REL::ID(98902).address();
		automatic = ready && opt;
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
			{ "mode", detail::modes[static_cast<size_t>(trial.mode)] }, { "id", trial.id }, { "frames", trial.frames }
		};
		for (size_t i = 0; i < names.size(); ++i)
			result[names[i]] = trial.counts[i];
		return result;
	}

	void Frame(bool allow)
	{
		auto& t = local;
		if (!t.active && !running.load(std::memory_order_relaxed))
			return;
		std::scoped_lock lock(guard);
		if (t.active && t.sample.id == trial.id) {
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
		if (running && Fingerprint() != body) {
			logger::warn("[Light walk] AttachGeometry changed, retaining original lookup");
			failed = true;
		}
		if (!running || failed || !allow || Clock::now() >= trial.deadline) {
			running = false;
			return;
		}
		if (t.sample.id != trial.id)
			t.verified = t.tick = 0;
		t.sample = trial;
		t.sample.counts.fill(0);
		t.active = true;
	}
}
