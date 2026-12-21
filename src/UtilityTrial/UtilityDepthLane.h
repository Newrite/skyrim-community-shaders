#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace UtilityDepthLane
{
    inline constexpr std::uint32_t worldSrvSlot = 63;
    inline constexpr std::uint32_t frameConstantSlot = 12;
    inline constexpr std::size_t nativeWorldOffset = 16;
    inline constexpr std::size_t frameViewProjectionOffset = 128;
    inline constexpr std::size_t worldSize = 64;

    struct alignas(16) WorldRecord
    {
        std::array<std::byte, worldSize> rows{};
    };

    static_assert(sizeof(WorldRecord) == worldSize);
    static_assert(alignof(WorldRecord) == 16);

    // The span starts at the effective b2 window and refers to trusted CPU data.
    // Capture from the producer before upload, preserving the original row bytes.
    inline bool CopyWorld(std::span<const std::byte> nativeB2, WorldRecord& record) noexcept
    {
        if (nativeB2.size() < nativeWorldOffset + worldSize) {
            return false;
        }
        std::memmove(record.rows.data(), nativeB2.data() + nativeWorldOffset, worldSize);
        return true;
    }

    // Buffer and view creation must separately verify stride, format and capacity.
    constexpr bool FitsView(std::uint32_t bufferElements, std::uint32_t firstElement,
                            std::uint32_t viewElements, std::uint32_t drawInstances) noexcept
    {
        return drawInstances > 0 && drawInstances <= viewElements &&
               firstElement <= bufferElements && viewElements <= bufferElements - firstElement;
    }
}
