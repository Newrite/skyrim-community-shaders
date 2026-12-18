#pragma once

#include <cstdint>

namespace LabDepthPolicy
{
	struct ViewStamp
	{
		uint64_t frame{};
		uint64_t viewRevision{};
		uint64_t targetGeneration{};

		constexpr bool operator==(const ViewStamp&) const = default;
		constexpr bool Valid() const noexcept { return frame && viewRevision && targetGeneration; }
	};

	constexpr bool MayReadPrepass(ViewStamp published, ViewStamp requested, bool beforeOpaque,
		bool worldView, bool distinctFromLiveDepth, bool singleSample) noexcept
	{
		return published.Valid() && published == requested && beforeOpaque && worldView &&
		       distinctFromLiveDepth && singleSample;
	}

	enum class TrialMode : uint8_t
	{
		Disabled,
		Observe,
		Omit
	};

	constexpr bool MayOmit(TrialMode mode, bool unchangedView, bool liveMainDepth,
		bool outputOnlyDepth, bool emptyScissors) noexcept
	{
		return mode == TrialMode::Omit && unchangedView && liveMainDepth &&
		       outputOnlyDepth && emptyScissors;
	}
}
