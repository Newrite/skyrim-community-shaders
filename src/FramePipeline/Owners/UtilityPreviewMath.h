#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <immintrin.h>

namespace FramePipeline::Owners
{
	using RawWorld = std::array<std::uint32_t, 13>;
	using WorldOrigin = std::array<std::uint32_t, 3>;
	using WorldWords = std::array<std::uint32_t, 16>;

	[[nodiscard]] inline std::uint32_t PreviewControls() noexcept { return _mm_getcsr() & ~0x3Fu; }

	[[nodiscard]] inline bool OrdinaryWord(std::uint32_t bits) noexcept
	{
		const auto magnitude = bits & 0x7FFFFFFFu;
		return !magnitude || (magnitude >= 0x00800000u && magnitude < 0x7F800000u);
	}

	/** @brief Copy the native affine/transpose result, preserving caller MXCSR. */
	[[nodiscard]] inline bool PreviewWorld(const RawWorld& raw, const WorldOrigin& origin,
		std::uint32_t controls, WorldWords& world) noexcept
	{
		const auto status = _mm_getcsr();
		if ((controls & ~0x8040u) != 0x1F80u || (status & ~0x3Fu) != controls)
			return false;
		for (const auto word : raw) {
			if (!OrdinaryWord(word))
				return false;
		}
		for (const auto word : origin) {
			if (!OrdinaryWord(word))
				return false;
		}
		const auto number = [](std::uint32_t word) noexcept { return _mm_set_ss(std::bit_cast<float>(word)); };
		const auto bits = [](__m128 value) noexcept { return std::bit_cast<std::uint32_t>(_mm_cvtss_f32(value)); };
		const auto scale = number(raw[12]);
		WorldWords out{};
		for (std::size_t axis = 0; axis < 3; ++axis) {
			for (std::size_t col = 0; col < 3; ++col)
				out[4 * axis + col] = bits(_mm_mul_ss(number(raw[3 * axis + col]), scale));
			out[4 * axis + 3] = bits(_mm_sub_ss(number(raw[9 + axis]), number(origin[axis])));
		}
		out[15] = 0x3F800000u;
		_mm_setcsr(status);
		for (const auto word : out) {
			if (!OrdinaryWord(word))
				return false;
		}
		world = out;
		return true;
	}
}
