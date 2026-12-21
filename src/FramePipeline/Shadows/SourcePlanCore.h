#pragma once

#include <bit>
#include <cstdint>
#include <immintrin.h>

namespace FramePipeline::Shadows::SourceDetail
{
	inline constexpr uint32_t NativePlaneMask = 0x3F;

	struct Sphere
	{
		float x, y, z, radius;
	};

	struct Plane
	{
		float x, y, z, offset;
	};

	[[nodiscard]] inline bool PositiveNormal(float radius) noexcept
	{
		const auto bits = std::bit_cast<uint32_t>(radius);
		return bits >= 0x00800000u && bits < 0x7F800000u;
	}

	[[nodiscard]] inline bool MaskedExceptions(uint32_t mxcsr) noexcept
	{
		return (mxcsr & 0x1F80u) == 0x1F80u;
	}

#if defined(_MSC_VER)
#pragma float_control(precise, on, push)
#pragma fenv_access(on)
#endif
	// Match each native operation and its association. The three products
	// are independent, and both evaluated adds are scalar SSE.
	[[nodiscard]] inline __m128 Distance(const Sphere& sphere, const Plane& plane) noexcept
	{
		const auto x = _mm_mul_ss(_mm_set_ss(plane.x), _mm_set_ss(sphere.x));
		const auto z = _mm_mul_ss(_mm_set_ss(sphere.z), _mm_set_ss(plane.z));
		const auto y = _mm_mul_ss(_mm_set_ss(plane.y), _mm_set_ss(sphere.y));
		return _mm_sub_ss(_mm_add_ss(_mm_add_ss(y, x), z), _mm_set_ss(plane.offset));
	}

	// Preconditions: positive normal radius, MXCSR exceptions masked, and
	// exclusive synchronous ownership by the stock directional worker.
	// CMPNGE is the unordered-or-less signaling comparison.
	template <class ReadPlane, class WriteMask>
	[[nodiscard]] bool NonContained(const Sphere& sphere, uint32_t mask, ReadPlane read, WriteMask write) noexcept
	{
		const auto radius = _mm_set_ss(sphere.radius);
		while (const auto active = mask & NativePlaneMask) {
			const auto i = std::countr_zero(active);
			const auto distance = Distance(sphere, read(i));
			if (_mm_movemask_ps(_mm_cmpnge_ss(distance, radius)) & 1)
				return true;
			mask &= ~(1u << i);
			write(mask);
		}
		return false;
	}
#if defined(_MSC_VER)
#pragma fenv_access(off)
#pragma float_control(pop)
#endif
}
