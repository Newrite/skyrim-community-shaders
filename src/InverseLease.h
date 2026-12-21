#pragma once

#include <cstddef>
#include <cstdint>

namespace InverseLease
{
	constexpr std::size_t trampolineBytes = 14;
	inline constexpr std::uint32_t frames = 1800;
	inline constexpr std::uint64_t millis = 90000;

	enum class Mode : std::uint8_t { off, refused, observe, stock, apply };
	enum class Admission : std::uint8_t { idle, open, frameLimit, wallLimit };

	struct Markers
	{
		bool observe{}, stock{}, apply{}, transforms{}, worldPack{}, lightColor{};
	};

	constexpr Mode Select(Markers inputs) noexcept
	{
		const auto count = unsigned(inputs.observe) + unsigned(inputs.stock) + unsigned(inputs.apply);
		if (!count)
			return Mode::off;
		if (count != 1 || inputs.transforms || inputs.worldPack || inputs.lightColor)
			return Mode::refused;
		return inputs.observe ? Mode::observe : inputs.stock ? Mode::stock : Mode::apply;
	}

	struct Window
	{
		std::uint64_t start{};
		std::uint32_t admitted{};

		constexpr bool WallExpired(std::uint64_t now) const noexcept
		{
			return admitted && (now < start || now - start >= millis);
		}

		constexpr Admission Check(std::uint64_t now, bool eligible) const noexcept
		{
			if (WallExpired(now))
				return Admission::wallLimit;
			if (admitted == frames)
				return Admission::frameLimit;
			if (!eligible)
				return Admission::idle;
			return Admission::open;
		}

		constexpr Admission Begin(std::uint64_t now, bool eligible) noexcept
		{
			const auto decision = Check(now, eligible);
			if (decision != Admission::open)
				return decision;
			if (!admitted)
				start = now;
			++admitted;
			return Admission::open;
		}
	};

	constexpr bool Current(std::uint32_t local, std::uint32_t published) noexcept
	{
		return local != 0 && local == published;
	}
}
