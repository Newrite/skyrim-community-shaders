#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>

namespace ReceiverTrial
{
	inline constexpr std::uintptr_t receiverCall = 0x12E3CC0;
	inline constexpr std::uintptr_t dispatcher = 0x1308440;
	inline constexpr std::uint32_t legacy = 0x262102;
	inline constexpr std::uint32_t lookup = 0x282102;
	inline constexpr std::uint32_t maxFrames = 240;

	using Clock = std::chrono::steady_clock;
	enum class GPU { off, pending, valid, noSlot, disjoint, invalid, timedOut };
	enum class Gate { none, drawShape, descriptor, target, predicate, unknownShader, differentShader, instrumentBusy };

	struct Fingerprint
	{
		std::uint64_t digest{};
		std::uint32_t bytes{};
		std::uint32_t descriptor{};
	};

	constexpr std::uint64_t Digest(std::span<const std::byte> bytes) noexcept
	{
		std::uint64_t hash = 14695981039346656037ull;
		for (const auto b : bytes)
			hash = (hash ^ std::to_integer<unsigned>(b)) * 1099511628211ull;
		return hash;
	}

	constexpr bool Descriptors(std::uint32_t raw, std::uint32_t effective) noexcept
	{
		return (raw == legacy || raw == lookup) && effective == lookup;
	}

	constexpr bool Shape(unsigned indexCount, unsigned first, int base) noexcept
	{
		return indexCount == 6 && !first && !base;
	}

	struct Sample
	{
		std::uint32_t nativeCalls{}, indexed{}, otherGraphics{}, matched{};
		std::uint32_t raw{}, effective{};
		Fingerprint fingerprint{};
		float width{}, height{};
		Gate gate{ Gate::none };
		GPU gpu{ GPU::off };
		double cpuMs{}, gpuMs{};

		bool Usable() const noexcept
		{
			return nativeCalls == 1 && indexed == 1 && otherGraphics == 0 && matched == 1 && gate == Gate::none;
		}
	};

	struct Lease
	{
		Clock::time_point deadline{};
		std::uint32_t frames{};

		bool CanRecord(Clock::time_point now, std::uint32_t completed) const noexcept
		{
			return now < deadline && completed < frames;
		}
	};
}
