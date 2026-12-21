#pragma once

#include "ResourceWriteFilter.h"

namespace FramePipeline::Sources
{
	/** @brief One-sided index of published renderer keys. Positive results still require the store. */
	class RendererPublicationFilter
	{
	public:
		static constexpr std::size_t MaxChanges = 32768;

		// The store mutex serializes publishers. Add before making a source
		// available. Retiring a source leaves a harmless stale positive.
		void Publish(const void* renderer) noexcept
		{
			if (saturated_.load(std::memory_order_relaxed))
				return;
			const auto key = ResourceWriteFilter::Locate(renderer);
			auto& word = visible_[key.block];
			const auto prior = word.load(std::memory_order_relaxed);
			const auto next = prior | key.Mask();
			if (next == prior)
				return;
			word.store(next, std::memory_order_release);
			if (++changes_ == MaxChanges)
				saturated_.store(true, std::memory_order_release);
		}

		[[nodiscard]] bool MayContain(const void* renderer) const noexcept
		{
			const auto key = ResourceWriteFilter::Locate(renderer);
			const auto bits = visible_[key.block].load(std::memory_order_acquire);
			return (bits & key.Mask()) == key.Mask() || saturated_.load(std::memory_order_acquire);
		}

	private:
		std::array<std::atomic_uint64_t, ResourceWriteFilter::Blocks> visible_{};
		std::size_t changes_{};
		std::atomic_bool saturated_{};
	};
}
