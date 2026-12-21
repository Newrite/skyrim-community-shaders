#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace FramePipeline::Owners
{
	static_assert(sizeof(std::uintptr_t) == 8);
	inline constexpr std::array<std::uint8_t, 7> StockPassLoop{ 0x41, 0x8B, 0x55, 0, 0x45, 0x8B, 0xCC };
	using HintStub = std::array<std::uint8_t, 34>;

	/** @brief Recognize the SE SRO pass-hint relay and return its callback address. */
	[[nodiscard]] inline std::uintptr_t HintCallback(const HintStub& code, std::uintptr_t resume) noexcept
	{
		const auto at = [&]<std::size_t N>(std::size_t offset, std::array<std::uint8_t, N> bytes) noexcept {
			return std::memcmp(code.data() + offset, bytes.data(), N) == 0;
		};
		if ((!at(0, std::array<std::uint8_t, 3>{ 0x48, 0x89, 0xD9 }) &&
		     !at(0, std::array<std::uint8_t, 3>{ 0x48, 0x8B, 0xCB })) ||
		    !at(3, std::array<std::uint8_t, 2>{ 0x48, 0xB8 }) ||
		    !at(13, std::array<std::uint8_t, 6>{ 0xFF, 0xD0, 0x41, 0x8B, 0x55, 0 }) ||
		    (!at(19, std::array<std::uint8_t, 3>{ 0x45, 0x8B, 0xCC }) &&
		     !at(19, std::array<std::uint8_t, 3>{ 0x45, 0x89, 0xE1 })) ||
		    !at(22, std::array<std::uint8_t, 2>{ 0x48, 0xB8 }) ||
		    !at(32, std::array<std::uint8_t, 2>{ 0xFF, 0xE0 }))
			return 0;
		std::uintptr_t target{}, callback{};
		std::memcpy(&callback, code.data() + 5, sizeof(callback));
		std::memcpy(&target, code.data() + 24, sizeof(target));
		return target == resume ? callback : 0;
	}
}
