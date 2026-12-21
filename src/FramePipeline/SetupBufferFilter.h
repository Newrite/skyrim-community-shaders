#pragma once

#include <array>
#include <bit>
#include <cstdint>

namespace FramePipeline
{
	/** @brief Negative-only census of the buffer pairs already pinned by a Pilot's exact proofs. */
	class SetupBufferFilter
	{
	public:
		void Add(std::uintptr_t vertex, std::uintptr_t index) noexcept
		{
			const auto hash = Hash(vertex, index);
			Set(static_cast<unsigned>(hash) & kMask);
			Set(static_cast<unsigned>(hash >> 32) & kMask);
		}

		[[nodiscard]] bool MightContain(std::uintptr_t vertex, std::uintptr_t index) const noexcept
		{
			const auto hash = Hash(vertex, index);
			return Test(static_cast<unsigned>(hash) & kMask) && Test(static_cast<unsigned>(hash >> 32) & kMask);
		}

	private:
		static constexpr unsigned kMask = 1023;
		std::array<std::uint64_t, (kMask + 1) / 64> bits{};

		static std::uint64_t Hash(std::uintptr_t vertex, std::uintptr_t index) noexcept
		{
			const auto mixed = (std::uint64_t{ vertex } >> 4) ^ std::rotl(std::uint64_t{ index } >> 4, 29);
			return (mixed ^ (mixed >> 21)) * 0x9E3779B185EBCA87ull;
		}
		void Set(unsigned bit) noexcept { bits[bit / 64] |= std::uint64_t{ 1 } << (bit % 64); }
		bool Test(unsigned bit) const noexcept { return (bits[bit / 64] >> (bit % 64)) & 1u; }
	};
}
