#pragma once

#include "SourceData.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>

namespace FramePipeline::Sources
{
	// Copy only the exact bytes that the certified Utility shader consumes.
	// Read checks complete native spans before publishing any retained source.
	template <class Read>
	bool CopyPositions(Mesh mesh, const void* input, std::span<std::byte> output,
		std::span<std::byte> scratch, Read&& read) noexcept
	{
		const auto stride = mesh.Stride();
		if (!input || !mesh.Valid() || output.size() != std::size_t{ mesh.vertexCount } * XYZBytes ||
			scratch.size() < stride)
			return false;
		const auto width = static_cast<std::uint32_t>(scratch.size() / stride);
		const auto* bytes = static_cast<const std::byte*>(input);
		for (std::uint32_t offset = 0; offset < mesh.vertexCount;) {
			const auto count = (std::min)(width, mesh.vertexCount - offset);
			// Include the full native stride between positions. The last row
			// of each chunk needs only its first three 32-bit words.
			const auto span = std::size_t{ count - 1 } * stride + XYZBytes;
			if (!read(bytes + std::size_t{ offset } * stride, scratch.data(), span))
				return false;
			for (std::uint32_t i = 0; i < count; ++i) {
				std::memcpy(output.data() + std::size_t{ offset + i } * XYZBytes,
					scratch.data() + std::size_t{ i } * stride, XYZBytes);
			}
			offset += count;
		}
		return true;
	}

	class PositionScratch
	{
	public:
		static constexpr std::size_t SlotBytes = 32 * 1024;
		static constexpr std::size_t Slots = 4;
		static constexpr std::size_t Bytes = SlotBytes * Slots;
		enum class Result { Copied, Unreadable, Busy };

		template <class Copy>
		Result With(Copy&& copy) noexcept
		{
			for (std::size_t i = 0; i < Slots; ++i) {
				if (busy_[i].test_and_set(std::memory_order_acquire))
					continue;
				const bool okay = copy(slots_[i]);
				busy_[i].clear(std::memory_order_release);
				return okay ? Result::Copied : Result::Unreadable;
			}
			return Result::Busy;
		}

	private:
		std::array<std::atomic_flag, Slots> busy_{};
		std::array<std::array<std::byte, SlotBytes>, Slots> slots_{};
	};
}
