#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>

namespace FramePipeline
{
	/** @brief Ordered EVENT retirement for one immediate context. Never waits or forces a flush. */
	class Timeline
	{
	public:
		using Serial = std::uint64_t;
		static constexpr std::size_t kSlots = 3;
		enum class Poll : std::uint8_t { Pending, Ready, Error };

		struct Ticket
		{
			Serial serial{};
			std::size_t slot{};
			explicit operator bool() const noexcept { return serial != 0; }
			friend bool operator==(const Ticket&, const Ticket&) = default;
		};

		struct Counters
		{
			Serial issued{}, completed{}, saturated{}, late{}, empty{}, polls{};
		};

		/** @brief Poll the oldest query first. A pending result stops all further work on this boundary. */
		template <class Read>
		[[nodiscard]] bool Collect(Read&& read) noexcept
		{
			if (blocked || active)
				return false;
			while (pending) {
				const auto& head = entries[first];
				++stats.polls;
				switch (read(head)) {
				case Poll::Ready:
					stats.completed = head.serial;
					first = (first + 1) % kSlots;
					--pending;
					break;
				case Poll::Pending:
					++stats.late;
					return true;
				default:
					return Fail();
				}
			}
			return true;
		}

		/** @brief No free slot means the application must use its original commands for this frame. */
		[[nodiscard]] Ticket Begin() noexcept
		{
			if (blocked || active || stats.issued == (std::numeric_limits<Serial>::max)())
				return {};
			if (pending == kSlots) {
				++stats.saturated;
				return {};
			}
			active = { stats.issued + 1, (first + pending) % kSlots };
			used = false;
			return active;
		}

		/** @brief Mark before the first upload, read or resource lease, even if the later draw fails. */
		[[nodiscard]] bool Use(Ticket ticket) noexcept
		{
			if (blocked || !ticket || ticket != active)
				return false;
			used = true;
			return true;
		}

		/** @brief Seal every used slot with exactly one event. An unprovable event quarantines the ring. */
		template <class Signal>
		[[nodiscard]] bool Finish(Ticket ticket, Signal&& signal) noexcept
		{
			if (blocked || !ticket || ticket != active)
				return false;
			active = {};
			stats.issued = ticket.serial;
			if (!used) {
				++stats.empty;
				return true;
			}
			if (!signal(ticket))
				return Fail();
			entries[ticket.slot] = ticket;
			++pending;
			return true;
		}

		[[nodiscard]] const Counters& Status() const noexcept { return stats; }
		[[nodiscard]] bool Healthy() const noexcept { return !blocked; }
		[[nodiscard]] bool Drained() const noexcept { return !active && !pending && !blocked; }

	private:
		bool Fail() noexcept
		{
			blocked = true;
			return false;
		}

		std::array<Ticket, kSlots> entries{};
		std::size_t first{}, pending{};
		Ticket active{};
		Counters stats{};
		bool used{}, blocked{};
	};
}
