#pragma once

#include "ChildPlan.h"

#include <algorithm>
#include <cstring>

namespace FramePipeline::Lighting::Child
{
	inline constexpr Serial kPoseArrayBytes = 2 * sizeof(Transform) + 2 * sizeof(Translation);
	inline constexpr Serial kSourceRecompareBytes = kPoseArrayBytes + sizeof(Material::scalarBits);
	static_assert(kPoseArrayBytes == 128 && kSourceRecompareBytes == 200);

	struct LeanCounts
	{
		Serial nativePayloadCopies{}, sourceRecompares{}, tokenHintHits{}, classScratchClears{};
	};

	inline std::atomic<Serial> leanWorlds{}, leanNativeCopies{}, leanSourceRecompares{}, leanTokenHintHits{}, leanClassScratchClears{};

	inline void RecordLean(const LeanCounts& frame) noexcept
	{
		leanWorlds.fetch_add(1, std::memory_order_relaxed);
		leanNativeCopies.fetch_add(frame.nativePayloadCopies, std::memory_order_relaxed);
		leanSourceRecompares.fetch_add(frame.sourceRecompares, std::memory_order_relaxed);
		leanTokenHintHits.fetch_add(frame.tokenHintHits, std::memory_order_relaxed);
		leanClassScratchClears.fetch_add(frame.classScratchClears, std::memory_order_relaxed);
	}

	// D3D11 GetShader writes/references the reported class-instance range.
	// The scratch begins zeroed. A nonzero result releases the original range
	// and restores a zero scratch before the caller rejects that shader.
	template <class Interface, std::size_t Capacity, class Query>
	[[nodiscard]] bool OrdinaryClasses(std::array<Interface*, Capacity>& scratch, Query&& query, LeanCounts* counts) noexcept
	{
		unsigned found = static_cast<unsigned>(Capacity);
		query(scratch.data(), &found);
		if (found == 0) {
			if (counts)
				++counts->classScratchClears;
			return true;
		}
		for (std::size_t i = 0; i < std::min<std::size_t>(found, Capacity); ++i)
			if (scratch[i])
				scratch[i]->Release();
		if (counts)
			scratch.fill(nullptr);
		return false;
	}

	// Sources are the current render-thread-owned values, observed at the same
	// native checkpoints as baseline. No D3D11 mapped pointer is read here.
	[[nodiscard]] inline bool SamePoseInPlace(const Pose& pose, const void* current, const void* previous,
		const void* origin, const void* previousOrigin, Word mxcsr, bool useCurrentForPrevious) noexcept
	{
		return pose.mxcsr == mxcsr && pose.useCurrentForPrevious == useCurrentForPrevious &&
			std::memcmp(pose.current.data(), current, sizeof(Transform)) == 0 &&
			std::memcmp(pose.previous.data(), previous, sizeof(Transform)) == 0 &&
			std::memcmp(pose.origin.data(), origin, sizeof(Translation)) == 0 &&
			std::memcmp(pose.previousOrigin.data(), previousOrigin, sizeof(Translation)) == 0;
	}

	// Only the ordered draw receipt may use this split comparison. To reach it,
	// Before() proved the same pose and source Material as earlier, both native
	// rechecks agreed with that setup, and ObserveIndexed() copied those fields
	// from that exact setup receipt. Current IA and D3D program/resource receipts
	// are still new observations and all must match.
	[[nodiscard]] inline bool SameBindingsAfterExactSource(const PreparedRow& earlier, const RigidRow& actual) noexcept
	{
		const auto& bound = earlier.candidate.material;
		const auto& live = actual.material;
		return actual.Valid() && earlier.candidate.mesh == actual.mesh && bound.vs == live.vs && bound.ps == live.ps &&
			bound.textures == live.textures && bound.samplers == live.samplers;
	}

	[[nodiscard]] inline bool ExactReceipt(const PreparedRow& earlier, const RigidRow& actual, LeanCounts* counts) noexcept
	{
		if (!counts)
			return Exact(earlier, actual);
		++counts->sourceRecompares;
		return SameBindingsAfterExactSource(earlier, actual);
	}
}
