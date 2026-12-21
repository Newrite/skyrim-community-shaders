#pragma once

#include <array>
#include <cstdint>

namespace UtilityFrame
{
	using Words = std::array<std::uint32_t, 16>;

	[[nodiscard]] inline constexpr bool Finite(const Words& words) noexcept
	{
		for (const auto word : words)
			if ((word & 0x7F800000u) == 0x7F800000u)
				return false;
		return true;
	}

	struct Sequence
	{
		enum class Phase { Idle, Mapping, Mapped, Unmapping, Published };
		Phase phase{};
		std::uint64_t token{};
		bool finite{};

		[[nodiscard]] bool InFlight() const noexcept
		{
			return phase == Phase::Mapping || phase == Phase::Mapped || phase == Phase::Unmapping;
		}

		void Reset() noexcept { *this = {}; }

		[[nodiscard]] std::uint64_t BeginMap(std::uint64_t change, bool eligible, bool finiteInput) noexcept
		{
			const bool reentered = InFlight();
			Reset();
			if (!change || reentered || !eligible)
				return 0;
			phase = Phase::Mapping;
			token = change;
			finite = finiteInput;
			return token;
		}

		void FinishMap(std::uint64_t ticket, std::uint64_t epoch, bool valid) noexcept
		{
			if (!ticket || phase != Phase::Mapping || token != ticket)
				return;
			if (ticket != epoch || !valid) {
				Reset();
				return;
			}
			phase = Phase::Mapped;
		}

		[[nodiscard]] std::uint64_t BeginUnmap(std::uint64_t before, std::uint64_t change, bool eligible) noexcept
		{
			if (phase != Phase::Mapped || token != before || !change || !eligible) {
				Reset();
				return 0;
			}
			phase = Phase::Unmapping;
			token = change;
			return token;
		}

		void FinishUnmap(std::uint64_t ticket, std::uint64_t epoch, bool valid) noexcept
		{
			if (!ticket || phase != Phase::Unmapping || token != ticket)
				return;
			if (ticket != epoch || !valid) {
				Reset();
				return;
			}
			phase = Phase::Published;
		}

		[[nodiscard]] bool Matches(std::uint64_t epoch) const noexcept
		{
			return phase == Phase::Published && token && token == epoch && finite;
		}
	};
}
