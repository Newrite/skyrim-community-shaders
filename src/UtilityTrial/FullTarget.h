#pragma once

#include "UtilityOraclePolicy.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace utility_oracle::FullTarget
{
	inline constexpr std::uint32_t kMaxAxis = 4096;
	inline constexpr std::uint64_t kMaxSurfaceBytes = 80ull * 1024 * 1024;
	inline constexpr std::uint32_t kReadbackPresents = 96;
	inline constexpr std::uint32_t kEventPresents = 12;
	inline constexpr std::uint32_t kMinArmSpacing = 120;
	inline constexpr std::uint32_t kRowsPerPoll = 96;
	inline constexpr std::uint32_t kRowsPerClockCheck = 4;

	struct Extent
	{
		std::uint32_t width{}, height{};
		[[nodiscard]] constexpr std::uint64_t Pixels() const noexcept { return std::uint64_t{ width } * height; }
		[[nodiscard]] constexpr bool Valid() const noexcept
		{
			// Two D24 render targets and two D24 staging allocations.
			return width && height && width <= kMaxAxis && height <= kMaxAxis && Pixels() <= kMaxSurfaceBytes / 16u;
		}
		[[nodiscard]] constexpr bool Requested() const noexcept { return width || height; }
		bool operator==(const Extent&) const = default;
	};

	[[nodiscard]] inline bool AdmitViewport(Extent extent, Viewport view) noexcept
	{
		return extent.Valid() && std::isfinite(view.x) && std::isfinite(view.y) &&
		       std::isfinite(view.width) && std::isfinite(view.height) &&
		       std::isfinite(view.minDepth) && std::isfinite(view.maxDepth) &&
		       view.x >= 0 && view.y >= 0 && view.width > 0 && view.height > 0 &&
		       double(view.x) + double(view.width) <= extent.width &&
		       double(view.y) + double(view.height) <= extent.height &&
		       view.minDepth >= 0 && view.maxDepth <= 1 && view.minDepth < view.maxDepth;
	}

	struct Report
	{
		Extent extent;
		std::uint32_t rows{}, pixels{};
		[[nodiscard]] bool Complete() const noexcept
		{
			return extent.Valid() && rows == extent.height && pixels == extent.Pixels();
		}
	};

	/** @brief Compare a contiguous prefix of the remaining rows of two mapped staging images. */
	[[nodiscard]] inline bool CompareRows(Report& report, Comparison& result, ClearTags tags,
		const void* native, std::size_t nativePitch, const void* candidate, std::size_t candidatePitch,
		std::uint32_t rows) noexcept
	{
		const auto extent = report.extent;
		const auto pitchLimit = (std::numeric_limits<std::size_t>::max)() / kMaxAxis;
		const auto rowBytes = std::size_t{ extent.width } * sizeof(std::uint32_t);
		if (!extent.Valid() || report.rows >= extent.height || report.pixels != report.rows * extent.width ||
			!rows || rows > extent.height - report.rows || !native || !candidate ||
			nativePitch < rowBytes || candidatePitch < rowBytes || nativePitch > pitchLimit || candidatePitch > pitchLimit ||
			!tags.native || tags.native >= 128 || tags.candidate != (tags.native | 128u))
			return false;
		const auto* left = static_cast<const std::byte*>(native);
		const auto* right = static_cast<const std::byte*>(candidate);
		for (std::uint32_t y = report.rows; y < report.rows + rows; ++y) {
			const auto* aRow = left + std::size_t{ y } * nativePitch;
			const auto* bRow = right + std::size_t{ y } * candidatePitch;
			for (std::uint32_t x = 0; x < extent.width; ++x) {
				std::uint32_t a{}, b{};
				std::memcpy(&a, aRow + std::size_t{ x } * 4, 4);
				std::memcpy(&b, bRow + std::size_t{ x } * 4, 4);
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
		report.rows += rows;
		report.pixels += rows * extent.width;
		return true;
	}

	[[nodiscard]] constexpr bool HasMismatch(const Comparison& result) noexcept
	{
		return result.nativeCovered != result.candidateCovered || result.coverageMismatches || result.depthMismatches ||
		       result.maxDepthDelta || result.stencilMismatches || result.stencilChanged || result.nativeTagErrors ||
		       result.candidateTagErrors;
	}

	[[nodiscard]] inline Verdict Grade(const Report& report, const Comparison& result, std::uint32_t minimum) noexcept
	{
		if (!report.Complete() || !minimum || minimum > report.pixels ||
			result.nativeCovered > report.pixels || result.candidateCovered > report.pixels)
			return Verdict::Invalid;
		if (HasMismatch(result))
			return Verdict::Mismatch;
		return result.nativeCovered >= minimum ? Verdict::Verified : Verdict::NoCoverage;
	}

	struct Cadence
	{
		std::uint64_t present{}, ticks{}, lastAttempt{};
		std::uint32_t healthy{};

		void Observe(std::uint64_t serial, std::uint64_t now, std::uint64_t frequency) noexcept
		{
			const bool clean = serial && serial > present && serial - present == 1 && ticks && now > ticks &&
			                   frequency && now - ticks <= frequency / 20;  // 50 ms.
			healthy = clean ? (std::min)(healthy + 1, 4u) : 0u;
			present = serial;
			ticks = now;
		}

		[[nodiscard]] bool Headroom() const noexcept { return healthy == 4; }

		[[nodiscard]] bool Available(std::uint64_t serial) const noexcept
		{
			return Headroom() && serial >= present && serial - present <= 1 &&
			       (!lastAttempt || (serial > lastAttempt && serial - lastAttempt >= kMinArmSpacing));
		}

		[[nodiscard]] bool Claim(std::uint64_t serial) noexcept
		{
			if (!Available(serial))
				return false;
			lastAttempt = serial;
			return true;
		}
	};
}
