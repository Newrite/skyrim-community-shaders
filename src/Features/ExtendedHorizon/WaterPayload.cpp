#include "WaterPayload.h"

#include <bit>
#include <immintrin.h>
#include <ranges>
#include <algorithm>

namespace WaterPackets
{
	namespace
	{
		constexpr Matrix TextureBias{ { 0.5f, 0.0f, 0.0f, 0.5f,
			0.0f, 0.5f, 0.0f, 0.5f,
			0.0f, 0.0f, 0.5f, 0.5f,
			0.0f, 0.0f, 0.0f, 1.0f } };

		// Check exponent bits. The project's /fp:fast default permits treating
		// floats as finite, so an ordinary isfinite guard may be optimized out.
		bool Finite(float value)
		{
			return (std::bit_cast<uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
		}

		Matrix Transpose(Matrix value)
		{
			auto a = _mm_load_ps(value.rows.data());
			auto b = _mm_load_ps(value.rows.data() + 4);
			auto c = _mm_load_ps(value.rows.data() + 8);
			auto d = _mm_load_ps(value.rows.data() + 12);
			_MM_TRANSPOSE4_PS(a, b, c, d);
			_mm_store_ps(value.rows.data(), a);
			_mm_store_ps(value.rows.data() + 4, b);
			_mm_store_ps(value.rows.data() + 8, c);
			_mm_store_ps(value.rows.data() + 12, d);
			return value;
		}

		void SetOrigin(Matrix& affine, const Transform& world, const std::array<float, 3>& origin)
		{
			for (size_t i = 0; i < origin.size(); ++i)
				affine.rows[12 + i] = _mm_cvtss_f32(_mm_sub_ss(_mm_set_ss(world.translation[i]), _mm_set_ss(origin[i])));
		}
	}

	bool BuildTile(Tile& destination, const Transform& world, const View& view, const std::array<float, 4>& objectUV)
	{
		if (!view.multiply || !view.multiplyTranspose || !Finite(world.scale) || world.scale <= 0 ||
			!std::ranges::all_of(world.rotation, Finite) || !std::ranges::all_of(world.translation, Finite) ||
			!std::ranges::all_of(view.origin, Finite) || !std::ranges::all_of(view.previousOrigin, Finite) ||
			!std::ranges::all_of(view.selectedNativeViewProjection.rows, Finite) ||
			!std::ranges::all_of(objectUV, Finite))
			return false;

		Matrix affine{};
		affine.rows[15] = 1.0f;
		for (size_t row = 0; row < 3; ++row) {
			for (size_t col = 0; col < 3; ++col)
				affine.rows[row * 4 + col] = _mm_cvtss_f32(_mm_mul_ss(_mm_set_ss(world.scale), _mm_set_ss(world.rotation[col * 3 + row])));
		}
		SetOrigin(affine, world, view.origin);
		destination.world = Transpose(affine).rows;

		Matrix wvp;
		Matrix projection;
		view.multiplyTranspose(&wvp, &affine, &view.selectedNativeViewProjection);
		view.multiply(&projection, &TextureBias, &wvp);
		destination.worldViewProjection = wvp.rows;
		destination.textureProjection = projection.rows;

		SetOrigin(affine, world, view.previousOrigin);
		destination.previousWorld = Transpose(affine).rows;
		destination.objectUV = objectUV;
		return std::ranges::all_of(destination.world, Finite) &&
		       std::ranges::all_of(destination.previousWorld, Finite) &&
		       std::ranges::all_of(destination.worldViewProjection, Finite) &&
		       std::ranges::all_of(destination.textureProjection, Finite);
	}
}
