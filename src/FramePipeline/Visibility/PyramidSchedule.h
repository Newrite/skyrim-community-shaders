#pragma once

#include "UtilityVisibility.h"

#include <array>
#include <bit>

namespace FramePipeline::Visibility
{
	inline constexpr Word MaxPyramidMips = 13;
	inline constexpr Word PyramidGroupWidth = 8;

	enum class PyramidStepKind : Word { Base, Reduce, ReducePair };
	struct PyramidStep
	{
		PyramidStepKind kind{};
		Word inputMip{}, outputMip{};
		Extent groups;
	};

	struct PyramidSchedule
	{
		std::array<PyramidStep, MaxPyramidMips> steps{};
		Word count{};
	};

	/// Groups read one completed mip and may write the next two, without overlapping another group.
	[[nodiscard]] inline PyramidSchedule SchedulePyramid(PyramidShape a_shape, bool a_pair) noexcept
	{
		const auto width = a_shape.base.width > a_shape.base.height ? a_shape.base.width : a_shape.base.height;
		if (a_shape.mipCount != static_cast<Word>(std::bit_width(width)) || a_shape.mipCount > MaxPyramidMips ||
			!std::has_single_bit(a_shape.base.width) || !std::has_single_bit(a_shape.base.height))
			return {};
		PyramidSchedule schedule;
		for (Word mip = 0; mip < a_shape.mipCount;) {
			const bool pair = mip && a_pair && mip + 1 < a_shape.mipCount;
			const auto extent = MipExtent(a_shape, mip);
			const Extent groups{ (extent.width + PyramidGroupWidth - 1) / PyramidGroupWidth,
				(extent.height + PyramidGroupWidth - 1) / PyramidGroupWidth };
			schedule.steps[schedule.count++] = { !mip ? PyramidStepKind::Base : pair ? PyramidStepKind::ReducePair : PyramidStepKind::Reduce,
				mip ? mip - 1 : 0, mip, groups };
			mip += pair ? 2 : 1;
		}
		return schedule;
	}

	enum class EncodeResult : Word { State, Stale, Binding, RestoreFailed, Encoded };

	/// Adapter performs no work after failure except restoration. Publication requires a final live proof.
	template <class Adapter>
	EncodeResult EncodePyramid(Adapter& a_adapter, const PyramidSchedule& a_schedule, bool a_copy) noexcept
	{
		if (!a_schedule.count || a_schedule.count > a_schedule.steps.size() || !a_adapter.Begin())
			return EncodeResult::State;
		EncodeResult result = EncodeResult::Encoded;
		if (!a_adapter.Current())
			result = EncodeResult::Stale;
		else if ((a_copy && !a_adapter.Copy()) || !a_adapter.Constants())
			result = EncodeResult::Binding;
		for (Word i = 0; i < a_schedule.count && result == EncodeResult::Encoded; ++i) {
			if (!a_adapter.Current())
				result = EncodeResult::Stale;
			else if (!a_adapter.Bind(a_schedule.steps[i]))
				result = EncodeResult::Binding;
			else if (!a_adapter.Current())
				result = EncodeResult::Stale;
			else
				a_adapter.Dispatch(a_schedule.steps[i]);
		}
		if (!a_adapter.Restore())
			return EncodeResult::RestoreFailed;
		if (result == EncodeResult::Encoded && !a_adapter.Current())
			return EncodeResult::Stale;
		return result;
	}
}
