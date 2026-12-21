#pragma once

#include "SourceData.h"

#include <array>
#include <atomic>
#include <limits>

namespace FramePipeline::Sources
{
	class ResourceWriteFilter
	{
	public:
		static constexpr std::size_t Blocks = 2048;
		static constexpr unsigned Bits = 64;

		struct Key
		{
			std::size_t block;
			unsigned first, second;
			std::uint64_t Mask() const noexcept { return (UINT64_C(1) << first) | (UINT64_C(1) << second); }
		};

		static Key Locate(const void* resource) noexcept
		{
			auto hash = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(resource)) >> 3;
			hash ^= hash >> 23;
			hash *= UINT64_C(0x9E3779B97F4A7C15);
			hash ^= hash >> 29;
			const auto first = static_cast<unsigned>((hash >> 11) & (Bits - 1));
			const auto delta = static_cast<unsigned>((hash >> 17) & 31) + 1;
			return { static_cast<std::size_t>(hash & (Blocks - 1)), first, (first + delta) & (Bits - 1) };
		}

		bool MayContain(const void* resource) const noexcept
		{
			const auto key = Locate(resource);
			const auto mask = key.Mask();
			return (visible_[key.block].load() & mask) == mask;
		}

		// The store mutex serializes all modifications. Write notices only
		// read the published bit word, so they never observe half of a key.
		void Add(const void* resource) noexcept
		{
			const auto key = Locate(resource);
			auto& counts = refs_[key.block];
			const auto previous = visible_[key.block].load(std::memory_order_relaxed);
			++counts[key.first];
			++counts[key.second];
			const auto admitted = previous | key.Mask();
			if (previous != admitted)
				visible_[key.block].store(admitted);
		}

		void Remove(const void* resource) noexcept
		{
			const auto key = Locate(resource);
			auto& counts = refs_[key.block];
			std::uint64_t cleared{};
			if (--counts[key.first] == 0)
				cleared |= UINT64_C(1) << key.first;
			if (--counts[key.second] == 0)
				cleared |= UINT64_C(1) << key.second;
			if (cleared)
				visible_[key.block].store(visible_[key.block].load(std::memory_order_relaxed) & ~cleared);
		}

		void Clear() noexcept
		{
			refs_.fill({});
			for (auto& mask : visible_)
				mask.store(0);
		}

	private:
		// Each source owns at most two reverse-map entries, including drafts.
		static_assert(2 * MaxSources <= (std::numeric_limits<std::uint16_t>::max)());
		static_assert(std::atomic_uint64_t::is_always_lock_free);
		std::array<std::atomic_uint64_t, Blocks> visible_{};
		std::array<std::array<std::uint16_t, Bits>, Blocks> refs_{};
	};
}
