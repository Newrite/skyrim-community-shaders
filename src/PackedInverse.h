#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <immintrin.h>

namespace PackedInverse
{
	// SE 1.5.97, D42C50 mode 0 only. The caller verifies the two disjoint
	// ranges and the helper bodies. Every load fits in the 52-byte source.
	// Duplicate Z in lane 3 so no extra arithmetic can alter MXCSR.
	[[nodiscard]] inline bool Build(const void* source, void* destination) noexcept
	{
		const auto* src = static_cast<const std::byte*>(source);
		auto* dst = static_cast<std::byte*>(destination);
		std::uint32_t scale{};
		std::memcpy(&scale, src + 48, 4);
		const auto exp = scale & 0x7F800000u;
		if (exp == 0 || exp == 0x7F800000u || (_mm_getcsr() & 0x1F80u) != 0x1F80u)
			return false;

		const auto row = [&](int offset) {
			__m128 r;
			std::memcpy(&r, src + offset, 16);
			return _mm_shuffle_ps(r, r, _MM_SHUFFLE(2, 2, 1, 0));
		};
		const auto x = row(0), y = row(12), z = row(24), t = row(36);
		// Exclude infinities and NaNs without raising an FP exception.
		const auto abs = [](__m128 v) {
			return _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF));
		};
		const auto bad = [&](const __m128 v) { return _mm_cmpgt_epi32(abs(v), _mm_set1_epi32(0x7F7FFFFF)); };
		const auto nonfinite = _mm_or_si128(_mm_or_si128(bad(x), bad(y)), _mm_or_si128(bad(z), bad(t)));
		if (_mm_movemask_epi8(nonfinite))
			return false;

		const auto quotient = _mm_div_ss(_mm_set_ss(1.0f), _mm_castsi128_ps(_mm_cvtsi32_si128(static_cast<int>(scale))));
		const auto inv = _mm_shuffle_ps(quotient, quotient, 0);
		const auto neg = _mm_xor_ps(t, _mm_castsi128_ps(_mm_set1_epi32(INT32_MIN)));
		const auto tx = _mm_shuffle_ps(neg, neg, 0);
		const auto ty = _mm_shuffle_ps(neg, neg, 0x55);
		const auto tz = _mm_shuffle_ps(neg, neg, 0xAA);
		const auto xy = _mm_add_ps(_mm_mul_ps(ty, y), _mm_mul_ps(tx, x));
		const auto xyz = _mm_add_ps(xy, _mm_mul_ps(tz, z));
		const auto put = [&](int offset, __m128 r, __m128 last) {
			const auto scaled = _mm_mul_ps(r, inv);
			const auto v = _mm_or_ps(_mm_and_ps(scaled, _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1))), last);
			std::memcpy(dst + offset, &v, 16);
		};
		put(0, x, _mm_setzero_ps());
		put(16, y, _mm_setzero_ps());
		put(32, z, _mm_setzero_ps());
		put(48, xyz, _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
		return true;
	}
}
