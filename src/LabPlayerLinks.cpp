#include "LabPlayerLinks.h"
#include "Utils/VersionedRelocation.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <vector>

namespace LabPlayerLinks
{
	std::atomic<bool> active{ false };

	namespace
	{
		using Clock = std::chrono::steady_clock;
		using Light = RE::BSLight;
		using Shape = RE::BSTriShape;
		using Refresh = void (*)(RE::BSShaderPropertyLightData*, Light*, const RE::NiBound*);
		Refresh refresh{};

		struct Stats
		{
			uint64_t walks{}, visits{}, accepted{}, shortLists{}, fenced{}, maxList{}, builds{}, indexedNodes{};
			uint64_t hits{}, misses{}, verified{}, mismatch{}, skipped{}, steps{}, maxSteps{}, failures{};
			uint64_t changed{}, nested{}, untracked{}, elapsedNs{}, longestNs{}, indexedNs{};
		};

		enum class Mode
		{
			Off,
			Audit,
			Apply
		};
		std::mutex guard;
		Stats totals;
		Mode mode{};
		Clock::time_point deadline{};
		bool installed{}, qualified{}, failed{};

		// A light can be queried once for each shape of the player's model.
		// Only positive membership in a stable, unfenced list is reusable.
		// Keys are borrowed identities. Never store a list node or a NiPointer.
		struct Entry
		{
			Light* light{};
			const void* first{};
			const void* last{};
			size_t count{};
			std::vector<const Shape*> keys;

			size_t Slot(const Shape* shape) const noexcept
			{
				size_t index = ((reinterpret_cast<uintptr_t>(shape) >> 4) * 11400714819323198485ull) >> (64 - std::countr_zero(keys.size()));
				while (keys[index] && keys[index] != shape)
					index = (index + 1) & (keys.size() - 1);
				return index;
			}

			bool Same() const noexcept
			{
				auto& list = light->geomList;
				return !light->geomListFence && count == list.size() && count &&
				       first == std::addressof(list.front()) && last == std::addressof(list.back());
			}

			bool Build(Stats& stats)
			{
				auto& list = light->geomList;
				count = list.size();
				first = std::addressof(list.front());
				last = std::addressof(list.back());
				const auto start = Clock::now();
				keys.assign(std::bit_ceil(2 * count), nullptr);
				size_t seen = 0;
				for (const auto& member : list) {
					if (++seen > count)
						return false;
					if (auto* ptr = member.get())
						keys[Slot(ptr)] = ptr;
				}
				stats.indexedNs += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
				stats.indexedNodes += seen;
				++stats.builds;
				return seen == count && Same();
			}
		};

		struct Walk
		{
			std::vector<Entry> entries;
			Light* light{};
			Shape* shape{};
			bool invalid{};

			bool Check(Light* source)
			{
				const size_t size = source->geomList.size();
				totals.maxList = std::max<uint64_t>(totals.maxList, size);
				if (source->geomListFence) {
					++totals.fenced;
					return false;
				}
				if (size < 32) {
					++totals.shortLists;
					return false;
				}
				if (size > 1024 * 1024) {
					++totals.untracked;
					return false;
				}
				auto item = std::find_if(entries.begin(), entries.end(), [source](const Entry& e) { return e.light == source; });
				if (item == entries.end()) {
					// Leave the first search to the game. A light queried only
					// once does not justify materializing the list.
					entries.emplace_back().light = source;
					return false;
				}
				if (!item->keys.empty() && !item->Same()) {
					++totals.changed;
					item->keys.clear();
				}
				if (item->keys.empty() && !item->Build(totals)) {
					++totals.failures;
					invalid = true;
					return false;
				}
				const bool found = item->keys[item->Slot(shape)] == shape;
				found ? ++totals.hits : ++totals.misses;
				if (mode == Mode::Audit) {
					bool linear = false;
					uint64_t steps = 0;
					for (const auto& member : source->geomList) {
						if (++steps > size)
							break;
						if (member.get() == shape) {
							linear = true;
							break;
						}
					}
					totals.steps += steps;
					totals.maxSteps = std::max(totals.maxSteps, steps);
					++totals.verified;
					if (found != linear || steps > size || !item->Same()) {
						++totals.mismatch;
						invalid = true;
					}
					return false;
				}
				return found && item->Same();
			}
		};

		thread_local Walk* current{};

		struct Player
		{
			static uint8_t thunk(RE::NiAVObject* model, RE::ShadowSceneNode* scene, uint8_t test, uint8_t sort)
			{
				if (!active.load(std::memory_order_relaxed) || !model || !scene)
					return func(model, scene, test, sort);
				if (current) {
					current->invalid = true;
					++totals.nested;
					return func(model, scene, test, sort);
				}

				std::unique_lock lock(guard, std::try_to_lock);
				if (!lock || mode == Mode::Off || Clock::now() >= deadline) {
					if (lock)
						active.store(false);
					return func(model, scene, test, sort);
				}
				const auto start = Clock::now();
				uint8_t result;
				{
					Walk walk;
					current = &walk;
					struct Reset
					{
						~Reset() { current = nullptr; }
					} reset;
					result = func(model, scene, test, sort);
					if (walk.invalid) {
						failed = true;
						active.store(false);
					}
				}
				const uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
				++totals.walks;
				totals.elapsedNs += ns;
				totals.longestNs = std::max(totals.longestNs, ns);
				return result;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		struct Visit
		{
			static void thunk(Light* light, Shape* shape)
			{
				auto* walk = current;
				if (!walk || walk->invalid)
					return func(light, shape);
				if (walk->shape) {
					++totals.nested;
					walk->invalid = true;
					return func(light, shape);
				}
				++totals.visits;
				walk->light = light;
				walk->shape = shape;
				func(light, shape);
				walk->light = nullptr;
				walk->shape = nullptr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
	}

	bool Handled(RE::BSShaderProperty* prop, Light* source) noexcept
	{
		auto* walk = current;
		if (!walk || walk->invalid || !walk->shape || walk->light != source || !prop || !prop->lightData ||
			prop != walk->shape->GetGeometryRuntimeData().shaderProperty.get())
			return false;
		++totals.accepted;
		try {
			if (!walk->Check(source))
				return false;
		} catch (const std::bad_alloc&) {
			++totals.failures;
			walk->invalid = true;
			return false;
		}
		// Native AttachGeometry established the allocator context and
		// validated this exact pair, including LLF. For an existing link
		// with no fence only the reciprocal property update remains.
		refresh(prop->lightData, source, &walk->shape->worldBound);
		++totals.skipped;
		return true;
	}

	void Install()
	{
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 || installed)
			return;
		std::ifstream marker(R"(Data\SKSE\Plugins\CommunityShaders\PlayerLinks.enable)", std::ios::binary);
		std::string opt;
		if (!std::getline(marker, opt) || opt != "audit" || !marker.eof())
			return;

		const auto player = REL::ID(39375).address() + 0xAD6;
		const auto visit = REL::ID(99717).address() + 0x4B;
		const auto attach = REL::ID(101296).address();
		const auto update = REL::ID(100990).address();
		using Util::VersionedRelocation::IsCallTo;
		if (SKSE::GetTrampoline().free_size() < 56 ||
			!IsCallTo(player, REL::ID(99713).address()) || !IsCallTo(visit, attach) ||
			!IsCallTo(attach + 0xB7, REL::ID(98902).address()) ||
			!IsCallTo(attach + 0x112, update) || !IsCallTo(attach + 0x12E, update) ||
			!IsCallTo(attach + 0x13E, REL::ID(101320).address())) {
			logger::warn("[PlayerLinks] unsupported call sites or trampoline");
			return;
		}
		refresh = reinterpret_cast<Refresh>(update);
		stl::write_thunk_call<Visit>(visit);
		stl::write_thunk_call<Player>(player);
		installed = true;
		logger::info("[PlayerLinks] SE player light walk available, starts disabled");
	}

	nlohmann::json Control(const nlohmann::json& args)
	{
		std::scoped_lock lock(guard);
		if (!installed)
			return { { "available", false } };
		if (!args["playerLinks"].is_string())
			return { { "error", "Expected playerLinks mode" } };
		const auto action = args["playerLinks"].get<std::string>();
		const auto& t = totals;
		if (mode == Mode::Audit && t.verified && t.hits && t.walks >= 3 && !failed && !t.mismatch)
			qualified = true;
		if (action == "off") {
			active.store(false);
			mode = Mode::Off;
		} else if (action == "audit" || action == "apply") {
			if (failed || (action == "apply" && !qualified))
				return { { "error", "A clean live membership audit is required" } };
			mode = action == "audit" ? Mode::Audit : Mode::Apply;
			if (mode == Mode::Audit)
				qualified = false;
			totals = {};
			deadline = Clock::now() + std::chrono::seconds(120);
			active.store(true);
		} else if (action != "status") {
			return { { "error", "Unknown playerLinks mode" } };
		}
		return {
			{ "available", true }, { "active", active.load() }, { "qualified", qualified && !failed }, { "failed", failed },
			{ "mode", mode == Mode::Off ? "off" : mode == Mode::Audit ? "audit" :
																		"apply" },
			{ "walks", t.walks }, { "visits", t.visits }, { "accepted", t.accepted }, { "small", t.shortLists },
			{ "fenced", t.fenced }, { "maxList", t.maxList }, { "builds", t.builds }, { "indexedNodes", t.indexedNodes },
			{ "hits", t.hits }, { "misses", t.misses }, { "verified", t.verified }, { "mismatch", t.mismatch },
			{ "skipped", t.skipped }, { "steps", t.steps }, { "maxSteps", t.maxSteps }, { "failures", t.failures },
			{ "changed", t.changed }, { "nested", t.nested }, { "untracked", t.untracked },
			{ "elapsedNs", t.elapsedNs }, { "longestNs", t.longestNs }, { "indexedNs", t.indexedNs }
		};
	}
}
