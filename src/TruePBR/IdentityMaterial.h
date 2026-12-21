#pragma once

#include <array>
#include <bit>
#include <cstdint>

namespace PbrMaterialVs
{
	using Transform = std::array<float, 4>;
	using Words = std::array<std::uint32_t, 4>;
	inline constexpr Words identityBits{ 0u, 0u, 0x3f800000u, 0x3f800000u };
	inline constexpr unsigned slot = 1;
	inline constexpr unsigned constantWord = 8;
	inline constexpr unsigned occupiedBytes = 48;

	[[nodiscard]] inline bool Identity(Transform transform) noexcept
	{
		return std::bit_cast<Words>(transform) == identityBits;
	}

	[[nodiscard]] inline std::array<std::uint32_t, 12> IdentityPayload() noexcept
	{
		return { 0, 0, 0, 0, 0, 0, 0, 0, identityBits[0], identityBits[1], identityBits[2], identityBits[3] };
	}

	[[nodiscard]] inline bool EligibleNativeBinding(const void* vertexBuffer, const void* pixelBuffer,
		unsigned shaderWordOffset, const void* rendererContext, const void* observedContext) noexcept
	{
		return vertexBuffer && vertexBuffer != pixelBuffer && shaderWordOffset == constantWord &&
			rendererContext && rendererContext == observedContext;
	}
}
