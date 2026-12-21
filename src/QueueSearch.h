#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <memory>
#include <new>
#include <utility>
#include <vector>

namespace QueueSearch
{
	using Key = std::uintptr_t;

	enum class Result : std::uint8_t { Defer, Found, Absent, Invalid };

	// Recheck after a short quiet interval. Never use a previous queue's
	// positive answers. Only the decision to index can persist.
	struct Demand
	{
		std::uint32_t weak{}, remaining{};

		void Observe(std::uint64_t hits, std::uint64_t comparisons, std::uint64_t steps, std::uint64_t copies) noexcept
		{
			// A single cheap sample should never turn off a busy scene.
			// Compare estimated native search lengths to index construction.
			if (hits >= 128 || (hits && (!comparisons || steps / comparisons > copies / hits))) {
				weak = 0;
			} else if (++weak >= 4) {
				weak = 0;
				remaining = 32;
			}
		}

		[[nodiscard]] bool Idle() noexcept
		{
			if (!remaining)
				return false;
			--remaining;
			return true;
		}
	};

	struct Stats
	{
		std::uint64_t builds{}, copies{}, invalidated{}, changed{}, conflicts{};
		std::uint64_t victimHeld{}, victimPromoted{}, victimReused{}, victimNodes{};
	};

	// Storage is reused, identities are valid only in the current queue.
	// Keep no pointers to nodes. Every actual erase retires its light, even
	// if the next insertion restores both endpoint addresses and the size.
	struct Index
	{
		struct Entry
		{
			Key light{}, head{}, tail{};
			std::uint32_t count{}, visits{};
			std::vector<Key> keys;

			void Reset() noexcept
			{
				light = head = tail = 0;
				count = visits = 0;
				keys.clear();
			}

			std::size_t Slot(Key key) const noexcept
			{
				auto i = ((key >> 4) * 11400714819323198485ull) >> (64 - std::countr_zero(keys.size()));
				while (keys[i] && keys[i] != key)
					i = (i + 1) & (keys.size() - 1);
				return i;
			}
		};

		static constexpr std::size_t kVictimCount = 16;
		std::array<Entry, 64> entries{};
		std::unique_ptr<std::array<Entry, kVictimCount>> victims;
		bool victimRequested{};

		void EnableVictims() noexcept
		{
			if (!victimRequested) {
				victimRequested = true;
				victims.reset(new (std::nothrow) std::array<Entry, kVictimCount>{});
			}
		}

		[[nodiscard]] static std::size_t BinIndex(Key light) noexcept
		{
			return ((light >> 4) * 11400714819323198485ull) >> 58;
		}

		void Clear() noexcept
		{
			for (auto& e : entries)
				e.Reset();
			if (victims)
				for (auto& e : *victims)
					e.Reset();
		}

		[[nodiscard]] Entry& Bin(Key light) noexcept
		{
			return entries[BinIndex(light)];
		}

		void Forget(Key light, Stats& stats) noexcept
		{
			const auto bin = BinIndex(light);
			auto* e = &entries[bin];
			if (e->light != light && victims)
				e = &(*victims)[bin & (kVictimCount - 1)];
			if (e->light == light) {
				stats.invalidated += !e->keys.empty();
				e->Reset();
			}
		}

		// Only already built entries are worth keeping in the reserve.
		// Swap metadata and vector ownership. No list walk or key copy.
		[[nodiscard]] Entry& Select(Key light, Stats& stats, bool& promoted) noexcept
		{
			const auto bin = BinIndex(light);
			auto& primary = entries[bin];
			if (!victims || primary.light == light)
				return primary;
			auto& victim = (*victims)[bin & (kVictimCount - 1)];
			if (victim.light == light) {
				std::swap(primary, victim);
				// An existing victim may take the place of an empty or
				// probationary primary. Those entries have no reusable keys.
				if (victim.keys.empty())
					victim.Reset();
				promoted = true;
				++stats.victimPromoted;
			} else if (!primary.keys.empty()) {
				std::swap(primary, victim);
				++stats.victimHeld;
			}
			return primary;
		}

		template <class Node>
		[[nodiscard]] Result Query(Key light, Key shape, const Node* first, const Node* last, std::uint32_t n, Stats& stats)
		{
			if (!first || !last || !shape || !light || n < 64 || n > 16384)
				return Result::Invalid;
			bool promoted = false;
			auto& e = Select(light, stats, promoted);
			const Key head = reinterpret_cast<Key>(first);
			const Key tail = reinterpret_cast<Key>(last);
			if (e.light != light || e.head != head || e.tail != tail || e.count != n) {
				stats.changed += e.light == light && !e.keys.empty();
				stats.conflicts += e.light && e.light != light && !e.keys.empty();
				e.Reset();
				e.light = light;
				e.head = head;
				e.tail = tail;
				e.count = n;
				e.visits = 1;
				return Result::Defer;
			}
			if (promoted && !e.keys.empty()) {
				++stats.victimReused;
				stats.victimNodes += n;
			}
			if (e.keys.empty()) {
				if (++e.visits < 3)
					return Result::Defer;
				e.keys.assign(std::bit_ceil(n * 2u), 0);
				auto* node = first;
				const Node* prev = nullptr;
				for (std::uint32_t i = 0; i < n; ++i) {
					if (!node || node->prev != prev) {
						e.Reset();
						return Result::Invalid;
					}
					const auto key = reinterpret_cast<Key>(node->element.get());
					if (key)
						e.keys[e.Slot(key)] = key;
					prev = node;
					node = node->next;
				}
				if (node || prev != last) {
					e.Reset();
					return Result::Invalid;
				}
				++stats.builds;
				stats.copies += n;
			}
			return e.keys[e.Slot(shape)] == shape ? Result::Found : Result::Absent;
		}
	};
}
