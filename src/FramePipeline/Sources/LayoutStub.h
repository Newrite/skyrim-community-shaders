#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <limits>

namespace FramePipeline::Sources::Layout
{
	inline constexpr std::uintptr_t CallSite = 0xD71481;
	inline constexpr std::uintptr_t CallReturn = 0xD7148D;
	inline constexpr std::array<std::uint8_t, 12> Stock{
		0x4C, 0x8B, 0x11, 0x48, 0x89, 0x44, 0x24, 0x20, 0x41, 0xFF, 0x52, 0x58
	};
	inline constexpr std::array<std::uint8_t, 12> Replacement{
		0x48, 0x89, 0x44, 0x24, 0x20, 0x90, 0xFF, 0x15, 0, 0, 0, 0
	};
	inline constexpr std::array<std::uint8_t, 51> Leaf{
		0x4C, 0x8B, 0x11,                           // mov r10, [rcx]
		0x4D, 0x8B, 0x5A, 0x58,                     // mov r11, [r10 + 58h]
		0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0,         // mov rax, gate
		0x48, 0x39, 0x08,                           // cmp [rax], rcx (device)
		0x75, 0x12,                                 // jne original
		0x4C, 0x39, 0x58, 0x08,                     // cmp [rax + 8], r11 (original method)
		0x75, 0x0C,                                 // jne original
		0x83, 0x78, 0x10, 0x00,                     // cmp dword ptr [rax + 10h], 0 (tickets)
		0x7E, 0x06,                                 // jle original
		0xFF, 0x25, 0x03, 0, 0, 0,                   // jmp [rip + 3] (observer)
		0x41, 0xFF, 0xE3,                           // original: jmp r11
		0, 0, 0, 0, 0, 0, 0, 0                      // observer pointer
	};

	inline bool MakeCall(std::uintptr_t site, std::uintptr_t cell, std::array<std::uint8_t, Stock.size()>& out) noexcept
	{
		const auto delta = static_cast<std::int64_t>(cell) - static_cast<std::int64_t>(site + Stock.size());
		if (delta < (std::numeric_limits<std::int32_t>::min)() || delta > (std::numeric_limits<std::int32_t>::max)())
			return false;
		out = Replacement;
		const auto offset = static_cast<std::int32_t>(delta);
		std::memcpy(out.data() + 8, &offset, sizeof(offset));
		return true;
	}

	inline auto MakeLeaf(std::uintptr_t gate, std::uintptr_t observer) noexcept
	{
		static_assert(sizeof(gate) == 8);
		auto result = Leaf;
		std::memcpy(result.data() + 9, &gate, sizeof(gate));
		std::memcpy(result.data() + 43, &observer, sizeof(observer));
		return result;
	}
}
