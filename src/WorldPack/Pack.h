#pragma once

#include <bit>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

#if defined(_MSC_VER)
#	pragma float_control(precise, on, push)
#endif

namespace SetupGeometryPack
{
	namespace Detail
	{
		template <int Axis>
		inline void StoreRow(float* destination, const unsigned char* coefficients, __m128 scale, __m128 translation, __m128 xyz) noexcept
		{
			// The engine's transform stores 9 rotation floats followed by xyz
			// translation and scale. The extra loaded lane stays inside those 52 bytes.
			__m128 rotation;
			std::memcpy(&rotation, coefficients, sizeof(rotation));
			const auto products = _mm_mul_ps(scale, _mm_and_ps(rotation, xyz));
			constexpr int spread = _MM_SHUFFLE(Axis, Axis, Axis, Axis);
			const auto column = _mm_andnot_ps(xyz, _mm_shuffle_ps(translation, translation, spread));
			_mm_storeu_ps(destination, _mm_or_ps(products, column));
		}
	}

	// SE 1.5.97 Lighting 12F4430 arithmetic. The caller validates the live
	// destination, selector, group and call owner. Inputs and output do not alias.
	// The transform is 52 bytes with floats at 0, 0x24 and 0x30.
	// On false, destination has not been written and the native helper may run.
	inline bool TryPack(float* destination, const void* transform13, const float* origin3) noexcept
	{
		const auto* bytes = static_cast<const unsigned char*>(transform13);
		float scale;
		std::memcpy(&scale, bytes + 0x30, sizeof(scale));
		// SIMD changes the order in which exceptions from separate lanes would
		// trap. Keep that case and ambiguous dual-NaN multiplication native.
		constexpr unsigned exceptionMasks = 0x1F80;
		if ((_mm_getcsr() & exceptionMasks) != exceptionMasks ||
			(std::bit_cast<std::uint32_t>(scale) & 0x7F800000u) == 0x7F800000u)
			return false;

		const auto xyz = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
		const auto scaleVector = _mm_and_ps(_mm_set1_ps(scale), xyz);
		float translation[3];
		std::memcpy(translation, bytes + 0x24, sizeof(translation));
		const auto relative = _mm_sub_ps(
			_mm_setr_ps(translation[0], translation[1], translation[2], 0.f),
			_mm_setr_ps(origin3[0], origin3[1], origin3[2], 0.f));

		Detail::StoreRow<0>(destination, bytes, scaleVector, relative, xyz);
		Detail::StoreRow<1>(destination + 4, bytes + 0xC, scaleVector, relative, xyz);
		Detail::StoreRow<2>(destination + 8, bytes + 0x18, scaleVector, relative, xyz);
		return true;
	}
}

#if defined(_MSC_VER)
#	pragma float_control(pop)
#endif
