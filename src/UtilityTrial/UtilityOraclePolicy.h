#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace utility_oracle
{
	inline constexpr std::uint32_t kMaxSide = 256;
	inline constexpr std::uint32_t kMaxIndices = 16384;
	inline constexpr std::uint32_t kMaxPresents = 12;
	inline constexpr std::uint32_t kFarD24 = 0x00FFFFFF;
	inline constexpr std::uint8_t kStencil = 0xA7;
	inline constexpr std::uint32_t kCursorCount = 9;

	enum class PairOutcome
	{
		Ready, BindingMismatch, LeaseLost, RestoreRecovered, RestoreMismatch, CandidateRejected
	};

	// All writes belong to the caller's narrow diagnostic lease. After the
	// first bind, every outcome verifies the original state before it returns.
	template <class Bind, class Bound, class Recheck, class Draw, class Restore, class Restored>
	PairOutcome RunVerifiedPair(Bind bind, Bound bound, Recheck recheck, Draw draw,
		Restore restore, Restored restored) noexcept
	{
		const auto one = [&](bool candidate) {
			bind(candidate);
			if (!bound(candidate))
				return PairOutcome::BindingMismatch;
			if (!recheck())
				return PairOutcome::LeaseLost;
			return draw(candidate);
		};
		auto outcome = one(false);
		if (outcome == PairOutcome::Ready)
			outcome = one(true);
		restore();
		if (!restored()) {
			restore();
			const bool recovered = restored();
			return recovered && outcome != PairOutcome::RestoreMismatch ? PairOutcome::RestoreRecovered : PairOutcome::RestoreMismatch;
		}
		if (outcome == PairOutcome::Ready && !recheck())
			return PairOutcome::LeaseLost;
		return outcome;
	}

	template <class Bind, class Bound, class Recheck, class Draw, class Restore, class Restored>
	PairOutcome RunPair(Bind bind, Bound bound, Recheck recheck, Draw draw,
		Restore restore, Restored restored) noexcept
	{
		return RunVerifiedPair(bind, bound, recheck, [&](bool) {
			draw();
			return PairOutcome::Ready;
		}, restore, restored);
	}

	struct Viewport
	{
		float x{}, y{}, width{}, height{}, minDepth{}, maxDepth{};
		bool operator==(const Viewport&) const noexcept = default;
	};

	struct Bindings
	{
		const void* depth{};
		const void* vs{};
		const void* world{};
		Viewport viewport{};
		bool outputsClear{};
		bool unlinkedVS{};
		bool singleViewport{};
	};

	inline bool MatchesBindings(const Bindings& actual, const Bindings& expected) noexcept
	{
		return actual.outputsClear && actual.unlinkedVS && actual.singleViewport &&
		       actual.depth && actual.depth == expected.depth &&
		       actual.vs && actual.vs == expected.vs &&
		       actual.world == expected.world && actual.viewport == expected.viewport;
	}

	struct ScreenPoint { double x{}, y{}; };

	struct Region
	{
		std::uint32_t x{}, y{}, side{};
		Viewport shifted{};
		bool focused{};
	};

	inline bool AllowedCount(std::uint32_t count, std::uint32_t limit) noexcept
	{
		return count >= 3 && count % 3 == 0 && count <= limit && limit <= kMaxIndices;
	}

	inline bool FitsWorldView(std::uint32_t bytes, std::uint32_t first, std::uint32_t elements) noexcept
	{
		return elements == 1 && bytes % 64 == 0 && first < bytes / 64;
	}

	// Cursor 0 samples screen center. Remaining cursors take a staggered 3 x 3
	// pattern in the actual active viewport, clamped to full-sized in-view ROIs.
	inline bool MakeRegion(Viewport view, std::uint32_t targetWidth, std::uint32_t targetHeight,
		std::uint32_t side, std::uint32_t cursor, Region& result, const ScreenPoint* focus = nullptr) noexcept
	{
		if (!side || side > kMaxSide || cursor >= kCursorCount ||
			!std::isfinite(view.x) || !std::isfinite(view.y) ||
			!std::isfinite(view.width) || !std::isfinite(view.height) ||
			!std::isfinite(view.minDepth) || !std::isfinite(view.maxDepth) ||
			view.width < side || view.height < side || view.minDepth < 0 ||
			view.maxDepth > 1 || view.minDepth >= view.maxDepth)
			return false;

		static constexpr float anchors[][2]{
			{ .5f, .5f }, { .5f, .7f }, { .3f, .6f }, { .7f, .6f }, { .5f, .3f },
			{ .3f, .3f }, { .7f, .3f }, { .3f, .8f }, { .7f, .8f }
		};
		const double minX = std::ceil((std::max)(0.0, double(view.x)));
		const double minY = std::ceil((std::max)(0.0, double(view.y)));
		const double maxX = std::floor((std::min)(double(targetWidth), double(view.x) + view.width)) - side;
		const double maxY = std::floor((std::min)(double(targetHeight), double(view.y) + view.height)) - side;
		if (maxX < minX || maxY < minY)
			return false;

		if (focus && (!std::isfinite(focus->x) || !std::isfinite(focus->y)))
			return false;
		const double aimX = focus ? focus->x : view.x + double(view.width) * anchors[cursor][0];
		const double aimY = focus ? focus->y : view.y + double(view.height) * anchors[cursor][1];
		const double x = std::clamp(std::floor(aimX - 0.5 * side), minX, maxX);
		const double y = std::clamp(std::floor(aimY - 0.5 * side), minY, maxY);
		auto shifted = view;
		const double shiftedX = double(view.x) - x;
		const double shiftedY = double(view.y) - y;
		if (shiftedX < -32768.0 || shiftedY < -32768.0 ||
			shiftedX + view.width > 32767.0 || shiftedY + view.height > 32767.0)
			return false;
		shifted.x = static_cast<float>(shiftedX);
		shifted.y = static_cast<float>(shiftedY);
		result = { static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y), side, shifted, focus != nullptr };
		return true;
	}

	// An admitted pair leaves stencil testing and writes disabled. The clear
	// tags identify each private surface and the current arm's readback.
	struct ClearTags
	{
		std::uint8_t native{}, candidate{};
	};

	constexpr ClearTags TagsForArm(std::uint64_t arm) noexcept
	{
		const auto tag = static_cast<std::uint8_t>(arm % 127 + 1);
		return { tag, static_cast<std::uint8_t>(tag | 0x80) };
	}

	struct Comparison
	{
		std::uint32_t nativeCovered{}, candidateCovered{}, coverageMismatches{};
		std::uint32_t depthMismatches{}, maxDepthDelta{};
		std::uint32_t stencilMismatches{}, stencilChanged{};
		std::uint32_t nativeTagErrors{}, candidateTagErrors{};
	};

	enum class Verdict
	{
		Invalid, Verified, Mismatch, NoCoverage
	};

	inline Verdict Compare(const void* native, std::size_t nativePitch, const void* candidate,
		std::size_t candidatePitch, std::uint32_t side, std::uint32_t minimum, Comparison& result,
		ClearTags tags = { kStencil, kStencil }) noexcept
	{
		result = {};
		constexpr auto largestPitch = std::size_t(-1) / kMaxSide;
		if (!native || !candidate || !side || side > kMaxSide || !minimum || minimum > side * side ||
			!tags.native || !tags.candidate || nativePitch < side * 4 || candidatePitch < side * 4 ||
			nativePitch > largestPitch || candidatePitch > largestPitch)
			return Verdict::Invalid;
		const auto* left = static_cast<const std::byte*>(native);
		const auto* right = static_cast<const std::byte*>(candidate);
		for (std::uint32_t y = 0; y < side; ++y) {
			for (std::uint32_t x = 0; x < side; ++x) {
				std::uint32_t a{}, b{};
				std::memcpy(&a, left + y * nativePitch + x * 4, 4);
				std::memcpy(&b, right + y * candidatePitch + x * 4, 4);
				const auto aDepth = a & kFarD24;
				const auto bDepth = b & kFarD24;
				const bool aCovered = aDepth != kFarD24;
				const bool bCovered = bDepth != kFarD24;
				result.nativeCovered += aCovered;
				result.candidateCovered += bCovered;
				result.coverageMismatches += aCovered != bCovered;
				result.depthMismatches += aDepth != bDepth;
				result.maxDepthDelta = (std::max)(result.maxDepthDelta,
					aDepth > bDepth ? aDepth - bDepth : bDepth - aDepth);
				const auto aStencil = (a >> 24) ^ tags.native;
				const auto bStencil = (b >> 24) ^ tags.candidate;
				result.stencilMismatches += aStencil != bStencil;
				result.stencilChanged += aStencil != 0 || bStencil != 0;
				result.nativeTagErrors += aStencil != 0;
				result.candidateTagErrors += bStencil != 0;
			}
		}
		if (result.depthMismatches || result.stencilChanged)
			return Verdict::Mismatch;
		return result.nativeCovered >= minimum ? Verdict::Verified : Verdict::NoCoverage;
	}
}
