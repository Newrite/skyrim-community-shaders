#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace FramePipeline::Visibility
{
	using Word = std::uint32_t;
	using Cookie = const void*;
	inline constexpr Word TilePixels = 4;
	inline constexpr Word MaxDepthExtent = 16384;

	enum class DepthDirection : Word { Unknown, Forward, Reversed };
	enum class DepthFormat : Word { Unknown, D24Unorm, D32Float };
	enum Feature : Word { Side = 1u << 0, HierarchicalDepth = 1u << 1 };

	struct Viewport
	{
		float x{}, y{}, width{}, height{}, minDepth{}, maxDepth{};
		friend bool operator==(const Viewport&, const Viewport&) = default;
	};

	struct Extent
	{
		Word width{}, height{};
		friend bool operator==(const Extent&, const Extent&) = default;
	};

	struct ViewStamp
	{
		std::uint64_t frame{}, viewGeneration{}, projectionGeneration{}, depthEpoch{};
		Cookie device{}, context{}, depthTarget{};
		Viewport viewport;
		Extent target;
		friend bool operator==(const ViewStamp&, const ViewStamp&) = default;
	};

	struct DrawEvidence
	{
		ViewStamp stamp;
		std::uint64_t firstOrdinal{};
		DepthDirection direction{};
		DepthFormat format{};
		// Opaque PS-null Utility depth. No queries, predication, UAV/SO or stencil writes.
		bool ordinaryUtility{};
		// Effective Utility VS and the b12/World values used by this page match.
		bool exactPositionInputs{};
		// Bounds enclose every referenced XYZ of these immutable position ranges.
		bool currentBounds{};
		// Single sample and viewport, solid standard raster, depth clip enabled, no depth bias.
		bool ordinaryRaster{};
		// All intervening commands move the same depth in only the accepted direction.
		bool monotoneDepth{};
	};

	struct PyramidShape
	{
		Extent base;
		Word mipCount{};
		friend bool operator==(const PyramidShape&, const PyramidShape&) = default;
	};

	struct PyramidReceipt
	{
		ViewStamp stamp;
		std::uint64_t producerSerial{}, lastOccluderOrdinal{};
		Cookie effectiveDepthSRV{}, pyramidSRV{};
		PyramidShape shape;
		DepthDirection direction{};
		DepthFormat format{};
		// The producer saw physical source samples matching position depth on the same
		// target epoch, from a distinct copy containing strictly preceding occluders.
		bool physicalSamples{};
		// Full max/min chain submitted in order and unbound on this immediate context.
		bool published{};
		friend bool operator==(const PyramidReceipt&, const PyramidReceipt&) = default;
	};

	// UtilityVisibility.hlsli at CS b1. All-zero state means draw every owner.
	struct alignas(16) Constants
	{
		std::array<float, 4> viewport{};
		std::array<float, 2> depthRange{};
		Extent target;
		Word flags{};
		DepthDirection direction{};
		Extent base;
		Word mipCount{};
		std::array<Word, 3> reserved{};
	};
	static_assert(sizeof(Constants) == 64 && offsetof(Constants, flags) == 32 && offsetof(Constants, mipCount) == 48);

	enum class OcclusionStatus : Word
	{
		Disabled, DrawAuthority, SideOnly, MissingPyramid, StaleView, DepthOrder, EarlierDepth, Binding, Shape, Enabled
	};

	struct Dispatch
	{
		Constants constants{};
		Cookie pyramidSRV{};
		OcclusionStatus status{};
	};

	struct alignas(16) BuildConstants
	{
		Extent input, output;
		std::array<float, 4> viewport{};
		std::array<float, 2> depthRange{};
		DepthDirection direction{};
		Word reserved{};
	};
	static_assert(sizeof(BuildConstants) == 48 && offsetof(BuildConstants, direction) == 40);

	/// Four-pixel base tiles, padded up to powers of two to preserve odd edges during mip reduction.
	[[nodiscard]] PyramidShape RequiredPyramid(Extent a_depthExtent) noexcept;

	/// Returns the actual view extent for a zero-based mip, or an empty extent if out of range.
	[[nodiscard]] Extent MipExtent(const PyramidShape& a_shape, Word a_mip) noexcept;

	/// Validates the page cull after effective t3 is observed. Caller clears t3 if the returned cookie is null.
	[[nodiscard]] Dispatch BuildDispatch(Word a_requestedFeatures, const DrawEvidence& a_draw,
		const PyramidReceipt* a_receipt = nullptr, Cookie a_effectivePyramidSRV = nullptr) noexcept;

	/// Prepares constants for the base pass or a reduction to a_mip. Does not publish the pyramid.
	[[nodiscard]] bool PreparePyramidPass(const ViewStamp& a_stamp, DepthDirection a_direction,
		Word a_mip, BuildConstants& a_constants) noexcept;
}
