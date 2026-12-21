#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace FramePipeline::Owners::OrdinaryFastCode
{
	static_assert(sizeof(std::uintptr_t) == 8);
	using Alpha = std::array<std::uint8_t, 37>;
	using TriShape = std::array<std::uint8_t, 69>;

	// No stack change. The indirect tail call receives the original native
	// return address and live vtable slot, including every installed wrapper.
	[[nodiscard]] inline Alpha AlphaCode(std::uintptr_t original) noexcept
	{
		Alpha code{
			0x41, 0xF6, 0xC1, 0x04,              // test r9b, 4
			0x75, 0x11,                          // jne stock
			0x45, 0x84, 0xC0,                    // test r8b, r8b
			0x75, 0x0C,                          // jne stock
			0x48, 0x8B, 0x02,                    // mov rax, [rdx]
			0x45, 0x89, 0xC8,                    // mov r8d, r9d
			0x48, 0x87, 0xD1,                    // xchg rcx, rdx
			0xFF, 0x60, 0x30,                    // jmp [rax+30h]
			0xFF, 0x25, 0x00, 0x00, 0x00, 0x00  // stock: jmp [rip]
		};
		std::memcpy(code.data() + 29, &original, sizeof(original));
		return code;
	}

	// The type-3 projection retains the original renderer and its lower
	// immediate-context endpoints. It never mutates the pass or geometry.
	[[nodiscard]] inline TriShape TriShapeCode(std::uintptr_t renderer, std::uintptr_t emit, std::uintptr_t original) noexcept
	{
		TriShape code{
			0x48, 0x8B, 0x41, 0x10,                         // mov rax, [rcx+10h]
			0x80, 0xB8, 0x50, 0x01, 0x00, 0x00, 0x03,       // cmp byte ptr [rax+150h], 3
			0x75, 0x2A,                                     // jne stock
			0x44, 0x0F, 0xB7, 0x88, 0x58, 0x01, 0x00, 0x00,  // movzx r9d, word ptr [rax+158h]
			0x48, 0x8B, 0x90, 0x38, 0x01, 0x00, 0x00,       // mov rdx, [rax+138h]
			0x45, 0x31, 0xC0,                               // xor r8d, r8d
			0x48, 0xB9,                                     // mov rcx, renderer
			0, 0, 0, 0, 0, 0, 0, 0,
			0xFF, 0x25, 0x00, 0x00, 0x00, 0x00,             // jmp [rip]
			0, 0, 0, 0, 0, 0, 0, 0,
			0xFF, 0x25, 0x00, 0x00, 0x00, 0x00              // stock: jmp [rip]
		};
		std::memcpy(code.data() + 33, &renderer, sizeof(renderer));
		std::memcpy(code.data() + 47, &emit, sizeof(emit));
		std::memcpy(code.data() + 61, &original, sizeof(original));
		return code;
	}
}
