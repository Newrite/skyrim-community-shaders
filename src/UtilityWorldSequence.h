#pragma once

#include <array>
#include <cstdint>

namespace UtilityWorldCapture
{
	enum class Step : std::uint8_t { Idle, Setup, Mapped, Affine, Copied, Unmapped, Pending };

	struct Sequence
	{
		Step step{};

		void Reset() noexcept { step = Step::Idle; }
		void Begin() noexcept { step = Step::Setup; }

		bool Advance(Step previous, Step next) noexcept
		{
			if (step != previous) {
				Reset();
				return false;
			}
			step = next;
			return true;
		}

		bool Take() noexcept
		{
			const bool pending = step == Step::Pending;
			Reset();
			return pending;
		}
	};

	constexpr std::array<std::uint32_t, 16> Transpose(const std::array<std::uint32_t, 16>& source) noexcept
	{
		std::array<std::uint32_t, 16> out{};
		for (unsigned row = 0; row < 4; ++row)
			for (unsigned col = 0; col < 4; ++col)
				out[row * 4 + col] = source[col * 4 + row];
		return out;
	}
}
