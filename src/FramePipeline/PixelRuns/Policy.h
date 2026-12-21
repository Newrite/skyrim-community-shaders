#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

namespace PixelRuns
{
	enum class Mode : std::uint8_t { Stock, Census, Check, Pilot, Measure };

	[[nodiscard]] constexpr bool RequiresDirectOwner(Mode mode) noexcept
	{
		return mode != Mode::Stock && mode != Mode::Census;
	}

	struct Range
	{
		std::uint32_t first{};
		std::uint32_t count{};
		std::uint32_t bits{};
		[[nodiscard]] constexpr std::size_t Index() const noexcept { return first * 16 + count - 1; }
		[[nodiscard]] constexpr bool Mergeable() const noexcept { return count > 1; }
	};

	/** @brief Select only the first uninterrupted dirty range. Preserve the native loop for all remaining bits. */
	[[nodiscard]] constexpr Range Prefix(std::uint32_t bits) noexcept
	{
		if (!bits || (bits >> 16))
			return {};
		const auto low = static_cast<std::uint32_t>(std::countr_zero(bits));
		const auto count = static_cast<std::uint32_t>(std::countr_one(bits >> low));
		return { low, count, ((1u << count) - 1u) << low };
	}

	[[nodiscard]] constexpr unsigned RangeCount(std::uint32_t bits) noexcept
	{
		return static_cast<unsigned>(std::popcount(bits & ~(bits << 1)));
	}

	struct Proof
	{
		static constexpr std::uint16_t threshold = 8;
		std::uint16_t native{};
		std::uint16_t merged{};
		[[nodiscard]] constexpr bool Ready(Mode mode) const noexcept
		{
			switch (mode) {
			case Mode::Check: return true;
			case Mode::Pilot: return native >= threshold;
			case Mode::Measure: return native >= threshold && merged >= threshold;
			default: return false;
			}
		}

		constexpr void Accept(Mode mode) noexcept
		{
			if (mode == Mode::Check && native < threshold)
				++native;
			if (mode == Mode::Pilot && Ready(mode) && merged < threshold)
				++merged;
		}
	};

	template <class View>
	[[nodiscard]] constexpr bool Same(const View* a, const View* b, unsigned count) noexcept
	{
		for (unsigned i = 0; i < count; ++i)
			if (a[i] != b[i])
				return false;
		return true;
	}
}
