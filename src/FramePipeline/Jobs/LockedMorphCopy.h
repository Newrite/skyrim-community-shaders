#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <utility>

namespace FramePipeline::Jobs::Morph
{
	inline constexpr std::size_t kSourceStride = 12;
	inline constexpr std::size_t kDestinationStride = 16;

	struct Scratch
	{
		const void* source{};
		const void* returnSlot{};
		std::size_t bytes{};

		[[nodiscard]] static Scratch From(const void* ptr, const void* slot, std::size_t size, std::size_t align) noexcept
		{
			if (!ptr || !slot || align != 8 || !size || size % kSourceStride ||
				size / kSourceStride > (std::numeric_limits<std::uint16_t>::max)())
				return {};
			return { ptr, slot, size };
		}

		/** A certificate belongs to one native invocation and is consumed even on a mismatch. */
		[[nodiscard]] Scratch Take(const void* ptr, const void* slot) noexcept
		{
			const auto old = std::exchange(*this, {});
			return old.source == ptr && old.returnSlot == slot ? old : Scratch{};
		}
	};

	enum class Reason : std::uint8_t
	{
		Ready, NoScratch, Count, Stride, Destination, Alias, Unlocked
	};

	struct Copy
	{
		std::byte* destination{};
		const std::byte* source{};
		std::uint16_t vertices{};
	};

	inline bool Fits(const void* pointer, std::size_t bytes) noexcept
	{
		return pointer && bytes && reinterpret_cast<std::uintptr_t>(pointer) <= UINTPTR_MAX - bytes;
	}

	/** @brief Admit only the exact full-count scratch transaction under the inherited lock. */
	[[nodiscard]] inline Reason Admit(Scratch receipt, std::byte* destination, std::size_t destinationBytes,
		std::uint16_t vertices, std::uint32_t stride, std::uint32_t tid, std::uint32_t lockOwner,
		std::uint32_t lockDepth, Copy& copy) noexcept
	{
		copy = {};
		const auto readBytes = std::size_t{ vertices } * kSourceStride;
		const auto reservedBytes = std::size_t{ vertices } * kDestinationStride;
		if (!receipt.source || !receipt.returnSlot)
			return Reason::NoScratch;
		if (!vertices || receipt.bytes != readBytes || !Fits(receipt.source, readBytes))
			return Reason::Count;
		if (stride != kDestinationStride)
			return Reason::Stride;
		if (destinationBytes < reservedBytes || !Fits(destination, reservedBytes))
			return Reason::Destination;
		if (!tid || tid != lockOwner || lockDepth != 1)
			return Reason::Unlocked;
		const auto src = reinterpret_cast<std::uintptr_t>(receipt.source);
		const auto dst = reinterpret_cast<std::uintptr_t>(destination);
		// Prefer a fully disjoint destination allocation, including the fourth word.
		if (dst > src ? dst - src < readBytes : src - dst < reservedBytes)
			return Reason::Alias;
		copy = { destination, static_cast<const std::byte*>(receipt.source), vertices };
		return Reason::Ready;
	}

	/** @brief Copy XYZ bit patterns while the caller still owns both ranges and the shape lock. */
	inline void Execute(Copy copy) noexcept
	{
		for (std::size_t i = 0; i < copy.vertices; ++i)
			std::memcpy(copy.destination + i * kDestinationStride, copy.source + i * kSourceStride, kSourceStride);
	}
}
