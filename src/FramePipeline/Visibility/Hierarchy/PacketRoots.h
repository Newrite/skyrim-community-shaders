#pragma once

#include "FramePipeline/PageUpload.h"

#include <cstddef>
#include <span>

namespace FramePipeline::Visibility::Hierarchy
{
	inline constexpr Word MinRootOwners = 8;

	struct PacketRoot
	{
		std::array<float, 3> low{};
		Word first{};
		std::array<float, 3> high{};
		Word count{};
		std::array<float, 3> mass{};
		Word ready{};
	};
	static_assert(sizeof(PacketRoot) == 48 && offsetof(PacketRoot, first) == 12 &&
	              offsetof(PacketRoot, count) == 28 && offsetof(PacketRoot, ready) == 44);

	struct RootStats
	{
		Word roots{}, residentOwners{}, residentIndices{};
	};

	// Build from the same resident upload image that will populate the exact selector's t0/t63.
	// Invalid, too-small or stale packets leave a zero-ready record and take the ordinary path.
	[[nodiscard]] RootStats BuildPacketRoots(const ScenePlan&, const PageUpload&, std::span<PacketRoot>) noexcept;
}
