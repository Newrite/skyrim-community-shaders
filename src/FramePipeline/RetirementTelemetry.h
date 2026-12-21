#pragma once

#include "Timeline.h"

#include <algorithm>

namespace FramePipeline
{
	class RetirementTelemetry
	{
	public:
		using Serial = Timeline::Serial;
		using Ages = std::array<Serial, 4>;  // 0, 1, 2, 3 or more owner Present boundaries

		struct Counters
		{
			Serial arm{}, sealed{}, retired{}, inheritedRetired{}, inheritedAtStart{}, pending{};
			Serial depthSamples{}, depthSum{}, maxDepth{}, ageSamples{}, ageSum{}, maxAge{};
			Serial sealedAfterPendingPoll{}, invalidSamples{};
			Ages firstPollAge{}, retireAge{}, readyWithoutPendingAge{}, readyAfterPendingAge{}, lastPendingAge{};
		};

		void Start(Serial arm) noexcept
		{
			stats_ = {};
			stats_.arm = arm;
			stats_.pending = stats_.inheritedAtStart = stats_.maxDepth = count_;
			sampledBoundary_ = polledBoundary_ = 0;
			pendingPoll_ = false;
		}

		void Collect(Serial boundary) noexcept
		{
			polledBoundary_ = boundary;
			pendingPoll_ = false;
			if (!boundary || boundary == sampledBoundary_)
				return;
			sampledBoundary_ = boundary;
			++stats_.depthSamples;
			stats_.depthSum += count_;
			for (const auto& event : events_) {
				if (!event.serial)
					continue;
				if (boundary < event.sealedAt) {
					++stats_.invalidSamples;
					continue;
				}
				const auto age = boundary - event.sealedAt;
				++stats_.ageSamples;
				stats_.ageSum += age;
				stats_.maxAge = (std::max)(stats_.maxAge, age);
			}
		}

		void Seal(Timeline::Ticket ticket, Serial boundary) noexcept
		{
			if (!ticket || ticket.slot >= events_.size() || events_[ticket.slot].serial || !boundary) {
				++stats_.invalidSamples;
				return;
			}
			events_[ticket.slot] = { ticket.serial, stats_.arm, boundary };
			++stats_.sealed;
			stats_.pending = ++count_;
			stats_.maxDepth = (std::max)(stats_.maxDepth, count_);
			stats_.sealedAfterPendingPoll += pendingPoll_ && polledBoundary_ == boundary;
		}

		void Observe(Timeline::Ticket ticket, Serial boundary, Timeline::Poll result) noexcept
		{
			if (!ticket || ticket.slot >= events_.size() || result == Timeline::Poll::Error) {
				++stats_.invalidSamples;
				return;
			}
			auto& event = events_[ticket.slot];
			if (event.serial != ticket.serial || boundary < event.sealedAt) {
				++stats_.invalidSamples;
				return;
			}
			const auto age = boundary - event.sealedAt;
			const bool own = event.arm == stats_.arm;
			if (!event.polled) {
				event.polled = true;
				if (own)
					++stats_.firstPollAge[Bucket(age)];
			}
			if (result == Timeline::Poll::Pending) {
				event.lastPendingAt = boundary;
				pendingPoll_ = true;
				return;
			}
			if (own) {
				++stats_.retired;
				++stats_.retireAge[Bucket(age)];
				if (event.lastPendingAt) {
					++stats_.readyAfterPendingAge[Bucket(age)];
					++stats_.lastPendingAge[Bucket(event.lastPendingAt - event.sealedAt)];
				} else {
					++stats_.readyWithoutPendingAge[Bucket(age)];
				}
			} else {
				++stats_.inheritedRetired;
			}
			event = {};
			stats_.pending = --count_;
		}

		[[nodiscard]] const Counters& Status() const noexcept { return stats_; }

	private:
		struct Event
		{
			Serial serial{}, arm{}, sealedAt{}, lastPendingAt{};
			bool polled{};
		};

		static std::size_t Bucket(Serial age) noexcept { return static_cast<std::size_t>((std::min)(age, Serial{ 3 })); }

		std::array<Event, Timeline::kSlots> events_{};
		Counters stats_{};
		Serial count_{}, sampledBoundary_{}, polledBoundary_{};
		bool pendingPoll_{};
	};
}
