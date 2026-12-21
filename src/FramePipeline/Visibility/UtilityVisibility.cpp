#include "UtilityVisibility.h"

#include <algorithm>
#include <bit>
#include <cmath>

namespace FramePipeline::Visibility
{
	namespace
	{
		bool IsDepthDirection(DepthDirection a_direction) noexcept
		{
			return a_direction == DepthDirection::Forward || a_direction == DepthDirection::Reversed;
		}

		bool IsDepthFormat(DepthFormat a_format) noexcept
		{
			return a_format == DepthFormat::D24Unorm || a_format == DepthFormat::D32Float;
		}

		bool ValidView(const ViewStamp& a_stamp) noexcept
		{
			const auto& v = a_stamp.viewport;
			return a_stamp.frame && a_stamp.viewGeneration && a_stamp.projectionGeneration &&
			       a_stamp.device && a_stamp.context && a_stamp.depthTarget &&
			       RequiredPyramid(a_stamp.target).mipCount && std::isfinite(v.x) && std::isfinite(v.y) &&
			       std::isfinite(v.width) && std::isfinite(v.height) && v.x >= 0.0f && v.y >= 0.0f &&
			       v.width >= 128.0f && v.height >= 128.0f &&
			       double(v.x) + double(v.width) <= a_stamp.target.width &&
			       double(v.y) + double(v.height) <= a_stamp.target.height &&
			       v.minDepth >= 0.0f && v.maxDepth <= 1.0f && v.minDepth < v.maxDepth;
		}
	}

	PyramidShape RequiredPyramid(Extent a_depthExtent) noexcept
	{
		if (!a_depthExtent.width || !a_depthExtent.height ||
			a_depthExtent.width > MaxDepthExtent || a_depthExtent.height > MaxDepthExtent)
			return {};
		const Extent base{ std::bit_ceil((a_depthExtent.width + TilePixels - 1) / TilePixels),
			std::bit_ceil((a_depthExtent.height + TilePixels - 1) / TilePixels) };
		return { base, static_cast<Word>(std::bit_width((std::max)(base.width, base.height))) };
	}

	Extent MipExtent(const PyramidShape& a_shape, Word a_mip) noexcept
	{
		if (!a_shape.base.width || !a_shape.base.height || a_mip >= a_shape.mipCount || a_mip >= 32)
			return {};
		return { (std::max)(1u, a_shape.base.width >> a_mip), (std::max)(1u, a_shape.base.height >> a_mip) };
	}

	Dispatch BuildDispatch(Word a_requestedFeatures, const DrawEvidence& a_draw,
		const PyramidReceipt* a_receipt, Cookie a_effectivePyramidSRV) noexcept
	{
		Dispatch result;
		if (!(a_requestedFeatures & (Side | HierarchicalDepth)))
			return result;
		if (!a_draw.ordinaryUtility || !a_draw.exactPositionInputs ||
			!a_draw.currentBounds || !a_draw.ordinaryRaster || !ValidView(a_draw.stamp)) {
			result.status = OcclusionStatus::DrawAuthority;
			return result;
		}
		const auto& v = a_draw.stamp.viewport;
		result.constants.viewport = { v.x, v.y, v.width, v.height };
		result.constants.depthRange = { v.minDepth, v.maxDepth };
		result.constants.target = a_draw.stamp.target;
		result.constants.flags = a_requestedFeatures & Side;
		if (!(a_requestedFeatures & HierarchicalDepth))
			result.status = OcclusionStatus::SideOnly;
		else if (!a_receipt || !a_receipt->published)
			result.status = OcclusionStatus::MissingPyramid;
		else if (!a_draw.stamp.depthEpoch || a_receipt->stamp != a_draw.stamp)
			result.status = OcclusionStatus::StaleView;
		else if (!IsDepthDirection(a_draw.direction) || !IsDepthFormat(a_draw.format) ||
			!a_receipt->physicalSamples || a_receipt->direction != a_draw.direction || a_receipt->format != a_draw.format)
			result.status = OcclusionStatus::DepthOrder;
		else if (!a_draw.monotoneDepth || !a_receipt->producerSerial ||
			a_receipt->lastOccluderOrdinal >= a_draw.firstOrdinal)
			result.status = OcclusionStatus::EarlierDepth;
		else if (!a_receipt->effectiveDepthSRV || !a_receipt->pyramidSRV ||
			a_receipt->effectiveDepthSRV == a_receipt->pyramidSRV || a_receipt->pyramidSRV != a_effectivePyramidSRV)
			result.status = OcclusionStatus::Binding;
		else if (a_receipt->shape != RequiredPyramid(a_draw.stamp.target))
			result.status = OcclusionStatus::Shape;
		else {
			result.status = OcclusionStatus::Enabled;
			result.constants.flags |= HierarchicalDepth;
			result.constants.direction = a_draw.direction;
			result.constants.base = a_receipt->shape.base;
			result.constants.mipCount = a_receipt->shape.mipCount;
			result.pyramidSRV = a_receipt->pyramidSRV;
		}
		if (!result.constants.flags)
			result.constants = {};
		return result;
	}

	bool PreparePyramidPass(const ViewStamp& a_stamp, DepthDirection a_direction,
		Word a_mip, BuildConstants& a_constants) noexcept
	{
		a_constants = {};
		if (!ValidView(a_stamp) || !a_stamp.depthEpoch || !IsDepthDirection(a_direction))
			return false;
		const auto shape = RequiredPyramid(a_stamp.target);
		const auto output = MipExtent(shape, a_mip);
		if (!output.width || !output.height)
			return false;
		const auto& v = a_stamp.viewport;
		a_constants = { a_mip ? MipExtent(shape, a_mip - 1) : a_stamp.target,
			output, { v.x, v.y, v.width, v.height }, { v.minDepth, v.maxDepth }, a_direction, 0 };
		return true;
	}
}
