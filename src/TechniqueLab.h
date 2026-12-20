#pragma once

#include "TechniqueLookup.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <memory>
#include <new>
#include <mutex>
#include <nlohmann/json.hpp>

namespace TechniqueLab
{
	using namespace TechniqueLookup;
	using Clock = std::chrono::steady_clock;
	using Json = nlohmann::json;

	enum class Mode : uint8_t { Stock, Check, Fast };
	enum Counter : size_t
	{
		Calls, Stock, Skipped, Missing, Uncached, Learned, Checks, Applied, Errors, Changed,
		VertexSteps, PixelSteps, LongPairs, Total
	};
	inline constexpr std::array names{ "calls", "stock", "skipped", "missing", "uncached", "learned",
		"checks", "applied", "errors", "changed", "vertexSteps", "pixelSteps", "longPairs" };
	static_assert(names.size() == Total);

	struct Session
	{
		uint64_t id{};
		Mode mode{};
		Clock::time_point deadline{};
		uint32_t frames{};
		std::array<uint64_t, Total> counts{};
	};

	struct Local
	{
		Session sample{};
		std::unique_ptr<Hints> cache;
		uint64_t qualified{}, tick{};
		bool active{}, inside{};
	};

	inline thread_local Local current;
	inline thread_local bool testing{};
	inline std::atomic<bool> running{}, failed{}, ready{}, automatic{};
	inline Session trial;
	inline std::mutex guard;
	inline uintptr_t technique{};
	inline uint64_t installedBytes{};

	inline uint64_t Body(uintptr_t address)
	{
		// BSShader::BeginTechnique SE 1.5.97, through its RET at +107.
		const auto* bytes = reinterpret_cast<const uint8_t*>(address);
		uint64_t hash = 14695981039346656037ull;
		for (uint32_t i = 0; i < 0x108; ++i)
			hash = (hash ^ bytes[i]) * 1099511628211ull;
		return hash;
	}

	inline void Before(uintptr_t address)
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 ||
			address != REL::Module::get().base() + 0x131FBD0)
			return;
		const bool lab = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\Techniques.enable)"));
		const bool opt = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\TechniqueAuto.enable)"));
		if (lab != opt && Body(address) == 0x51AE1F6BF4D6DC7Eull) {
			technique = address;
			automatic = opt;
		}
	}

	inline void After(uintptr_t vertex, uintptr_t pixel)
	{
		const auto base = REL::Module::get().base();
		if (technique && vertex == base + 0xD6F9B0 && pixel == base + 0xD6FD60) {
			installedBytes = Body(technique);
			ready = installedBytes != 0x51AE1F6BF4D6DC7Eull;
			if (ready && automatic) {
				trial.mode = Mode::Fast;
				trial.deadline = Clock::time_point::max();
				trial.id = 1;
				running = true;
				logger::info("[Shader lookup] Automatic checks armed on SE 1.5.97");
			}
		}
	}

	inline Json Control(const Json& args)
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
				return { { "error", "Need an idle, verified SE technique trial" } };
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
				return { { "error", "Wrong technique trial" } };
			running = false;
		} else if (command != "status") {
			return { { "error", "Expected start, status or stop" } };
		}
		constexpr std::array modes{ "stock", "check", "fast" };
		Json result{
			{ "available", ready.load() }, { "active", running.load() }, { "failed", failed.load() }, { "automatic", automatic.load() },
			{ "mode", modes[static_cast<size_t>(trial.mode)] }, { "id", trial.id }, { "frames", trial.frames }
		};
		for (size_t i = 0; i < names.size(); ++i)
			result[names[i]] = trial.counts[i];
		return result;
	}

	// Owner is the presenting thread. No cache or counters shared between
	// concurrent callers. Observe a changed native body before the next test.
	inline void Frame(bool allow)
	{
		auto& t = current;
		if (!t.active && !running.load(std::memory_order_relaxed))
			return;
		std::scoped_lock lock(guard);
		const auto now = Clock::now();
		if (t.active && t.sample.id == trial.id) {
			if (automatic && t.sample.counts[Errors])
				logger::error("[Shader lookup] Native shader pair mismatch, retaining original lookup");
			if (automatic && t.sample.counts[Applied] && !trial.counts[Applied])
				logger::info("[Shader lookup] Verified {} pairs, first {} successful uses", t.qualified, t.sample.counts[Applied]);
			++trial.frames;
			for (size_t i = 0; i < names.size(); ++i)
				trial.counts[i] += t.sample.counts[i];
		}
		testing = t.active = false;
		// In the optional permanent mode, menus clear per-thread hints and
		// qualification. Cumulative telemetry remains available after reload.
		if (!allow && automatic && running && !failed) {
			t.sample.id = 0;
			t.cache.reset();
			t.qualified = t.tick = 0;
			return;
		}
		if (!running || failed || !allow || now >= trial.deadline || Body(technique) != installedBytes) {
			if (running && Body(technique) != installedBytes) {
				logger::warn("[Shader lookup] Technique body changed, retaining original lookup");
				failed = true;
			}
			running = false;
			return;
		}
		if (t.sample.id != trial.id) {
			t.cache.reset(new (std::nothrow) Hints);
			t.qualified = t.tick = 0;
		}
		if (!t.cache) {
			failed = true;
			running = false;
			return;
		}
		t.sample = trial;
		t.sample.counts.fill(0);
		testing = t.active = true;
	}
}
