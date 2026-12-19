#include "LabPlayerLinks.h"
#include "EngineFixes/LightListSearchFix.h"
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
			uint64_t changed{}, nested{}, untracked{}, deferred{}, elapsedNs{}, longestNs{}, indexedNs{};
		};

		enum class Mode
		{
			Off,
			Audit,
			Apply,
			Auto
		};
		std::mutex guard;
		Stats totals;
		Mode mode{};
		Clock::time_point deadline{};
		bool installed{}, autoAllowed{}, qualified{}, failed{};

		uint64_t Fingerprint(uintptr_t address, size_t count) noexcept
		{
			const auto text = REL::Module::get().segment(REL::Segment::textx);
			if (address < text.address() || count > text.size() || address - text.address() > text.size() - count)
				return 0;
			const auto bytes = reinterpret_cast<const uint8_t*>(address);
			uint64_t hash = 14695981039346656037ull;
			for (size_t i = 0; i < count; ++i)
				hash = (hash ^ bytes[i]) * 1099511628211ull;
			return hash;
		}

		// A light can be queried once for each shape of the player's model.
		// Only positive membership in a stable, unfenced list is reusable.
		// Keys are borrowed identities. Never store a list node or a NiPointer.
		struct Entry
		{
			Light* light{};
			const void* first{};
			const void* last{};
			size_t count{};
			unsigned stableQueries{};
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

			void Observe() noexcept
			{
				auto& list = light->geomList;
				count = list.size();
				first = std::addressof(list.front());
				last = std::addressof(list.back());
				stableQueries = 1;
			}

			bool Build(Stats& stats)
			{
				auto& list = light->geomList;
				Observe();
				const auto start = mode == Mode::Auto ? Clock::time_point{} : Clock::now();
				keys.assign(std::bit_ceil(2 * count), nullptr);
				size_t seen = 0;
				for (const auto& member : list) {
					if (++seen > count)
						return false;
					if (auto* ptr = member.get())
						keys[Slot(ptr)] = ptr;
				}
				if (mode != Mode::Auto)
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
					entries.back().Observe();
					return false;
				}
				if (!item->keys.empty() && !item->Same()) {
					++totals.changed;
					item->keys.clear();
				}
				if (item->keys.empty()) {
					// Copying a short list on every insertion can cost more than
					// the linear searches it replaces. Wait for four visits to
					// the same endpoints. Large lists keep the second-visit path.
					if (size < 1024) {
						if (!item->Same())
							item->Observe();
						else
							++item->stableQueries;
						if (item->stableQueries < 4) {
							++totals.deferred;
							return false;
						}
					}
					if (!item->Build(totals)) {
						++totals.failures;
						invalid = true;
						return false;
					}
				}
				const bool found = item->keys[item->Slot(shape)] == shape;
				found ? ++totals.hits : ++totals.misses;
				// With automatic opt-in, check the first positive and sample
				// the same native search periodically. Negative lookups always
				// continue through AttachGeometry, including its allocation.
				if (mode == Mode::Audit || (mode == Mode::Auto && found && (totals.hits % 1024 == 1))) {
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
						return false;
					}
					if (mode == Mode::Audit)
						return false;
					qualified = true;
				}
				return found && qualified && item->Same();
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
				if (!lock || mode == Mode::Off || (mode != Mode::Auto && Clock::now() >= deadline)) {
					if (lock)
						active.store(false);
					return func(model, scene, test, sort);
				}
				const auto start = mode == Mode::Auto ? Clock::time_point{} : Clock::now();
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
				++totals.walks;
				if (mode != Mode::Auto) {
					const uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
					totals.elapsedNs += ns;
					totals.longestNs = std::max(totals.longestNs, ns);
				}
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
		if (!std::getline(marker, opt) || (opt != "audit" && opt != "auto") || !marker.eof())
			return;

		const auto player = REL::ID(39375).address() + 0xAD6;
		const auto visit = REL::ID(99717).address() + 0x4B;
		const auto attach = REL::ID(101296).address();
		const auto update = REL::ID(100990).address();
		const bool original = Fingerprint(update, 0x40) == 0xE370B5513A73AA75ull;
		const bool owned = LightListSearchFix::OwnsEntry(update) && Fingerprint(update + 5, 0x3B) == 0xD413A207F8C10564ull;
		using Util::VersionedRelocation::IsCallTo;
		// Check the player call, shape caller, LLF call, list walk, both
		// refresh targets and insertion site before installing either hook.
		if (SKSE::GetTrampoline().free_size() < 56 ||
			Fingerprint(player - 0x20, 0x25) != 0xAD3ECA91AD545176ull ||
			Fingerprint(visit - 0x4B, 0x50) != 0xFD6AB6A0B3D5380Eull ||
			Fingerprint(attach, 0xB7) != 0xF2F3B216C1196C47ull ||
			Fingerprint(attach + 0x96, 0x83) != 0x6D20195123C2F708ull ||
			(!original && !owned) ||
			!IsCallTo(player, REL::ID(99713).address()) || !IsCallTo(visit, attach) ||
			!IsCallTo(attach + 0xB7, REL::ID(98902).address()) ||
			!IsCallTo(attach + 0x112, update) || !IsCallTo(attach + 0x12E, update) ||
			!IsCallTo(attach + 0x13E, REL::ID(101320).address())) {
			logger::warn("[PlayerLinks] declined, free={}, original={}, owned={}, player={}, visit={}, validation={}, search={}",
				SKSE::GetTrampoline().free_size(), original, owned,
				IsCallTo(player, REL::ID(99713).address()), IsCallTo(visit, attach), IsCallTo(attach + 0xB7, REL::ID(98902).address()),
				Fingerprint(attach + 0x96, 0x83) == 0x6D20195123C2F708ull);
			return;
		}
		refresh = reinterpret_cast<Refresh>(update);
		stl::write_thunk_call<Visit>(visit);
		stl::write_thunk_call<Player>(player);
		installed = true;
		autoAllowed = opt == "auto";
		mode = autoAllowed ? Mode::Auto : Mode::Off;
		active.store(autoAllowed);
		logger::info("[PlayerLinks] SE player light walk available, automatic={}, refresh={}", autoAllowed, owned ? "LightListSearchFix" : "native");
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
		} else if (action == "auto") {
			if (!autoAllowed || failed)
				return { { "error", "Automatic player links unavailable" } };
			mode = Mode::Auto;
			qualified = false;
			totals = {};
			active.store(true);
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
		const char* name = mode == Mode::Off ? "off" : mode == Mode::Audit ? "audit" :
		                                           mode == Mode::Auto      ? "auto" :
		                                                                     "apply";
		return {
			{ "available", true }, { "active", active.load() }, { "qualified", qualified && !failed }, { "failed", failed },
			{ "mode", name }, { "automatic", autoAllowed },
			{ "walks", t.walks }, { "visits", t.visits }, { "accepted", t.accepted }, { "small", t.shortLists },
			{ "fenced", t.fenced }, { "maxList", t.maxList }, { "builds", t.builds }, { "indexedNodes", t.indexedNodes },
			{ "hits", t.hits }, { "misses", t.misses }, { "verified", t.verified }, { "mismatch", t.mismatch },
			{ "skipped", t.skipped }, { "steps", t.steps }, { "maxSteps", t.maxSteps }, { "failures", t.failures },
			{ "changed", t.changed }, { "nested", t.nested }, { "untracked", t.untracked }, { "deferred", t.deferred },
			{ "elapsedNs", t.elapsedNs }, { "longestNs", t.longestNs }, { "indexedNs", t.indexedNs }
		};
	}
}
