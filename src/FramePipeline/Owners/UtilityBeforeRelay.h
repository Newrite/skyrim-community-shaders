#pragma once

#include <array>
#include <cstdint>
#include <cstring>

namespace UtilityBeforeRelay
{
	// Win64 native loop home space is already reserved at RVA 13082C0.
	using Code = std::array<std::uint8_t, 45>;
	inline constexpr Code kCode{
		0x48, 0x89, 0xD9,                   // mov rcx, rbx
		0x41, 0x8B, 0x55, 0x00,             // mov edx, [r13]
		0x44, 0x0F, 0xB6, 0xC7,             // movzx r8d, dil
		0x45, 0x89, 0xE1,                   // mov r9d, r12d
		0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, callback
		0xFF, 0xD0,                         // call rax
		0x41, 0x8B, 0x55, 0x00,             // replay native technique
		0x45, 0x89, 0xE1,                   // replay native flags
		0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, // mov rax, native continuation
		0xFF, 0xE0                          // jmp rax
	};
	inline constexpr std::size_t kCallback = 16, kResume = 35;
	static_assert(sizeof(std::uintptr_t) == 8);

	[[nodiscard]] inline Code Make(std::uintptr_t callback, std::uintptr_t resume) noexcept
	{
		auto code = kCode;
		std::memcpy(code.data() + kCallback, &callback, sizeof(callback));
		std::memcpy(code.data() + kResume, &resume, sizeof(resume));
		return code;
	}

	[[nodiscard]] inline std::uintptr_t Match(const Code& code, std::uintptr_t resume) noexcept
	{
		std::uintptr_t callback{}, candidate{};
		std::memcpy(&callback, code.data() + kCallback, sizeof(callback));
		std::memcpy(&candidate, code.data() + kResume, sizeof(candidate));
		return candidate == resume && code == Make(callback, resume) ? callback : 0;
	}
}
