#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace LabInverseSkip::Ambient
{
	using Address = std::uintptr_t;
	inline constexpr Address site = 0x12F375D;
	inline constexpr Address constant = 0x1E0DFCC;
	using Source = std::array<std::uint8_t, 11>;
	using Jump = std::array<std::uint8_t, 14>;
	using Body = std::array<std::uint8_t, 72>;

	inline bool Branch(const Source& code, Address from, Address& target) noexcept
	{
		constexpr std::uint8_t tail[]{ 0, 0, 0, 2, 0, 0 };
		if (code[0] != 0xE9 || std::memcmp(code.data() + 5, tail, sizeof(tail)))
			return false;
		std::int32_t displacement{};
		std::memcpy(&displacement, code.data() + 1, sizeof(displacement));
		target = static_cast<Address>(static_cast<std::int64_t>(from + 5) + displacement);
		return target != 0;
	}

	inline bool Relay(const Jump& code, Address& target) noexcept
	{
		constexpr std::uint8_t jmp[]{ 0xFF, 0x25, 0, 0, 0, 0 };
		if (std::memcmp(code.data(), jmp, sizeof(jmp)))
			return false;
		std::memcpy(&target, code.data() + 6, sizeof(target));
		return target != 0;
	}

	inline bool Valid(const Body& code, Address base) noexcept
	{
		// Exact SE Engine Fixes implementation. No inverse scratch operand.
		constexpr std::uint8_t head[]{
			0x41, 0xF7, 0x85, 0x94, 0, 0, 0, 0, 0, 2, 0, 0x74, 0x22, 0x50, 0x52, 0x48, 0xB8
		};
		constexpr std::uint8_t middle[]{
			0x0F, 0x10, 0, 0x48, 0x8B, 0x44, 0x24, 0x60, 0x0F, 0xB6, 0x50, 0x46, 0x49, 0x8B, 0x47, 8,
			0x0F, 0x11, 4, 0x90, 0x5A, 0x58, 0x41, 0xF7, 0x85, 0x94, 0, 0, 0, 0, 2, 0, 0,
			0xFF, 0x25, 0, 0, 0, 0
		};
		static_assert(sizeof(head) + 8 + sizeof(middle) + 8 == Body{}.size());
		Address data{}, resume{};
		std::memcpy(&data, code.data() + sizeof(head), 8);
		std::memcpy(&resume, code.data() + 64, 8);
		return !std::memcmp(code.data(), head, sizeof(head)) &&
		       !std::memcmp(code.data() + sizeof(head) + 8, middle, sizeof(middle)) &&
		       data == base + constant && resume == base + site + 11;
	}
}
