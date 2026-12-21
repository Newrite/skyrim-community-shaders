#pragma once

#include <cstdint>

namespace FramePipeline::Parity
{
	inline constexpr std::uint32_t MaxReplayOwners = 8;

	struct ReplayResult
	{
		std::uint32_t draws{}, indices{};
		bool restored{}, accepted{};
	};

	// Restore even when a setter partially applied or the next owner lost its authority.
	// A successful retry makes the live state usable again but cannot certify this replay.
	template <class Apply, class Issue, class Restore>
	ReplayResult ReplaySequence(std::uint32_t owners, Apply apply, Issue issue, Restore restore) noexcept
	{
		ReplayResult result{ 0, 0, true, false };
		if (owners < 2 || owners > MaxReplayOwners)
			return result;
		for (std::uint32_t i = 0; i < owners; ++i) {
			if (!apply(i))
				break;
			const auto count = issue(i);
			if (!count)
				break;
			++result.draws;
			result.indices += count;
		}
		const bool firstRestore = restore();
		result.restored = firstRestore || restore();
		result.accepted = firstRestore && result.draws == owners;
		return result;
	}
}
