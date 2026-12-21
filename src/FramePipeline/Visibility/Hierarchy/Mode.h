#pragma once

#include <array>
#include <cstdint>

namespace FramePipeline::Visibility::Hierarchy
{
	enum class Mode : std::uint32_t { Off, Uniform, LaneZero, RootsOnly };
	inline constexpr std::array names{ "off", "uniform", "lane0", "roots" };
}
