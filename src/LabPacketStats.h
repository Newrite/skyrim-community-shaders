#pragma once

#include <cstdint>

namespace LabGpuReplay
{
	// Counts from one opaque pass. Only complete IA-confirmed packets enter
	// this comparison. No result authorizes a draw or affects scene visibility.
	struct PacketStats
	{
		std::uint32_t full{}, mixed{}, empty{};
		std::uint64_t original{}, nativeSpan{}, compact{};
		bool paired{};

		constexpr std::uint32_t Count() const noexcept { return full + mixed + empty; }
	};

	struct PacketRange
	{
		std::uint32_t count{}, first{}, end{}, selected{};

		constexpr bool Add(std::uint32_t start, std::uint32_t indices, bool visible) noexcept
		{
			if (start != count || !indices || indices % 3 || indices > 65535u*3u - count)
				return false;
			count += indices;
			if (visible) {
				if (!selected)
					first = start;
				selected += indices;
				end = count;
			}
			return true;
		}

		constexpr bool Finish(std::uint32_t submitted, PacketStats& stats) const noexcept
		{
			if (!submitted)
				return true;
			if (submitted != count)
				return false;
			if (selected == count)
				++stats.full;
			else if (selected)
				++stats.mixed;
			else
				++stats.empty;
			stats.original += count / 3;
			stats.nativeSpan += (end - first) / 3;
			stats.compact += selected / 3;
			return true;
		}
	};
}
