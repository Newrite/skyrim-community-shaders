#pragma once

#include "../Timeline.h"

#include <array>
#include <cstdint>

namespace FramePipeline::Hoist
{
	inline constexpr std::uint32_t RowStride = 64;
	inline constexpr std::uint32_t ThreadCount = 64;
	inline constexpr std::uint32_t MaxOwners = 65536;
	inline constexpr std::uint32_t ViewEndConstant = 12;

	struct ClipRecord
	{
		std::array<float, 16> words;
	};
	static_assert(sizeof(ClipRecord) == RowStride);

	enum class VertexLayout : std::uint8_t { Single, NativeOwner, ResidentOwner, Tagged, Count };
	enum class Effect : std::uint8_t { Unknown, Ordinary, Clamp };

	struct Publication
	{
		Timeline::Ticket ticket;
		std::uint64_t viewGeneration{};
		std::uint64_t worldGeneration{};
		std::uint64_t bindingGeneration{};
		std::uint32_t ownerCount{};
		Effect effect{ Effect::Unknown };

		[[nodiscard]] bool Valid() const noexcept
		{
			return ticket && ticket.slot < Timeline::kSlots && viewGeneration && worldGeneration && bindingGeneration &&
				ownerCount && ownerCount <= MaxOwners && (effect == Effect::Ordinary || effect == Effect::Clamp);
		}

		friend bool operator==(const Publication&, const Publication&) = default;
	};

	[[nodiscard]] constexpr bool ValidWindow(std::uint32_t first, std::uint32_t count,
		std::uint32_t byteWidth) noexcept
	{
		constexpr std::uint32_t limit = 4096;
		return first < limit && count >= ViewEndConstant && count <= limit - first &&
			!(first % 16) && !(count % 16) && ViewEndConstant <= limit - first &&
			first + ViewEndConstant <= byteWidth / 16;
	}

	[[nodiscard]] constexpr std::uint32_t Groups(std::uint32_t count) noexcept
	{
		return count && count <= MaxOwners ? (count + ThreadCount - 1) / ThreadCount : 0;
	}
}
