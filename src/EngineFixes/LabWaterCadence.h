#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>

namespace LabWater
{
	enum class Reset { Scene, Target, Weather, Lighting, Motion, Gap, Menu, Count };
	enum class Keep { Startup, Untracked, Invalid, Stale, Deferred, Coverage, Motion, Lighting, Count };

	struct View
	{
		std::array<const void*, 3> scene{};
		std::array<const void*, 8> targets{};
		std::array<const void*, 2> weather{};
		std::array<float, 3> position{};
		// Unit sun direction, then ambient terms.
		std::array<float, 21> light{};
		std::uint64_t clearEpoch{};
		float weatherPct{};
		float gameHour{};
		float flash{};
		bool exterior{};
		bool menu{};
		bool valid{};
	};

	struct Cadence
	{
		static constexpr double hardWindowMs = 180.0;
		std::array<std::uint32_t, static_cast<std::size_t>(Reset::Count)> resets{};
		std::array<std::uint32_t, static_cast<std::size_t>(Keep::Count)> keeps{};
		std::uint32_t skippedFaces{}, servicedFaces{}, appliedSkippedFaces{};
		std::uint32_t resetCount{}, latePaybacks{};
		double maxSkippedAgeMs{}, maxWindowMs{}, maxPaybackAgeMs{};

		std::uint32_t Select(const View& a_view, std::uint32_t a_frame, double a_now, std::uint32_t a_requested)
		{
			auto restart = GetReset(a_view, a_frame, a_now);
			const bool newFrame = !observed || frame != a_frame;
			if (restart != Reset::Count) {
				++resets[static_cast<std::size_t>(restart)];
				++resetCount;
				faces = {};
				expectedIntervalMs = 0;
				jitterMs = 0;
				motionRate = 0;
				hold = 6;
				updatedThisFrame = 0;
			} else if (newFrame) {
				const double interval = a_now - frameStart;
				if (expectedIntervalMs)
					jitterMs = 0.75 * jitterMs + 0.25 * std::abs(interval - expectedIntervalMs);
				expectedIntervalMs = expectedIntervalMs ? 0.8 * expectedIntervalMs + 0.2 * interval : interval;
				motionRate = interval > 0 ? Distance(a_view.position, last.position) / interval : 0;
				if (hold)
					--hold;
				updatedThisFrame = 0;
			}
			if (newFrame)
				frameStart = a_now;
			observed = a_view.valid && !a_view.menu;
			last = a_view;
			frame = a_frame;
			lastCall = a_now;

			const double window = (std::min)(hardWindowMs, 7.0 * expectedIntervalMs);
			maxWindowMs = (std::max)(maxWindowMs, window);
			const auto count = std::popcount(a_requested);
			std::uint32_t output = a_requested;
			// A stalled or reordered native request can miss its predicted
			// deadline. Do not incur new debt until those sides are serviced.
			const bool overdue = std::any_of(faces.begin(), faces.end(), [a_now](const auto& face) {
				return face.deferred && a_now > face.deadline;
			});
			// Retain the oldest eligible side of a pair, and never defer two
			// sides on the same frame.
			if (observed && !hold && !overdue && (count == 2 || (count == 1 && updatedThisFrame && !(updatedThisFrame & a_requested)))) {
				int best = -1;
				for (int index = 0; index < 6; ++index) {
					const auto bit = 1u << index;
					if (!(a_requested & bit) || (updatedThisFrame & bit) || omittedThisFrame)
						continue;
					if (Check(a_view, a_now, window, faces[index]) == Keep::Coverage &&
						(best == -1 || faces[index].updatedAt > faces[best].updatedAt))
						best = index;
				}
				if (best >= 0) {
					output &= ~(1u << best);
				}
			}

			for (int index = 0; index < 6; ++index) {
				const auto bit = 1u << index;
				if (!(a_requested & bit))
					continue;
				auto& face = faces[index];
				if (!(output & bit)) {
					face.deferred = true;
					face.deadline = face.updatedAt + window;
					omittedThisFrame = true;
					++skippedFaces;
					maxSkippedAgeMs = (std::max)(maxSkippedAgeMs, a_now - face.updatedAt);
				} else {
					++servicedFaces;
					if (face.deferred) {
						maxPaybackAgeMs = (std::max)(maxPaybackAgeMs, a_now - face.updatedAt);
						latePaybacks += a_now > face.deadline;
					}
					const auto reason = !observed ? Keep::Invalid : hold ? Keep::Startup :
					                    count > 2 ? Keep::Untracked : overdue && !face.deferred ? Keep::Stale :
					                    Check(a_view, a_now, window, face);
					++keeps[static_cast<std::size_t>(reason)];
					face.view = a_view;
					face.updatedAt = a_now;
					face.valid = observed;
					face.deferred = false;
				}
				if (face.requested && face.requestFrame != a_frame) {
					face.requestIntervals[face.nextInterval] = a_now - face.requestedAt;
					face.nextInterval = (face.nextInterval + 1) % face.requestIntervals.size();
				}
				face.requested = observed;
				face.requestedAt = a_now;
				face.requestFrame = a_frame;
			}
			if (overdue)
				hold = 6;
			updatedThisFrame |= output;
			return output;
		}

	private:
		struct Face
		{
			View view{};
			std::array<double, 3> requestIntervals{};
			double updatedAt{}, requestedAt{}, deadline{};
			std::size_t nextInterval{};
			std::uint32_t requestFrame{};
			bool valid{}, deferred{}, requested{};
		};
		std::array<Face, 6> faces{};
		View last{};
		double frameStart{}, lastCall{}, expectedIntervalMs{}, jitterMs{}, motionRate{};
			std::uint32_t frame{}, updatedThisFrame{}, hold{};
		bool observed{}, omittedThisFrame{};

		template <std::size_t N>
		static float SquaredDistance(const std::array<float, N>& a, const std::array<float, N>& b)
		{
			float sum = 0;
			for (std::size_t index = 0; index < N; ++index) {
				const float delta = a[index] - b[index];
				sum += delta * delta;
			}
			return sum;
		}

		static float Distance(const std::array<float, 3>& a, const std::array<float, 3>& b)
		{
			return std::sqrt(SquaredDistance(a, b));
		}

		Reset GetReset(const View& a_view, std::uint32_t a_frame, double a_now)
		{
			if (!observed || frame != a_frame)
				omittedThisFrame = false;
			if (a_view.menu)
				return Reset::Menu;
			if (!observed || !a_view.valid || last.scene != a_view.scene || last.exterior != a_view.exterior)
				return Reset::Scene;
			if (last.targets != a_view.targets || last.clearEpoch != a_view.clearEpoch)
				return Reset::Target;
			if (last.weather != a_view.weather)
				return Reset::Weather;
			if (SquaredDistance(last.position, a_view.position) > 36.f)
				return Reset::Motion;
			if (LightingChanged(last, a_view))
				return Reset::Lighting;
			if (a_frame - frame > 1 || a_now - lastCall > 80.0 || a_now < lastCall)
				return Reset::Gap;
			return Reset::Count;
		}

		static bool LightingChanged(const View& a, const View& b)
		{
			return std::abs(a.weatherPct - b.weatherPct) > 0.025f ||
			       std::abs(std::remainder(a.gameHour - b.gameHour, 24.f)) > 1.f / 60.f ||
			       std::abs(a.flash - b.flash) > 0.02f || SquaredDistance(a.light, b.light) > 0.025f * 0.025f;
		}

		Keep Check(const View& a_view, double a_now, double a_window, const Face& a_face) const
		{
			if (!a_face.valid)
				return Keep::Invalid;
			if (a_face.deferred)
				return Keep::Deferred;
			const double observedRecurrence = *std::max_element(a_face.requestIntervals.begin(), a_face.requestIntervals.end());
			const double recurrence = (std::max)({ observedRecurrence, a_now - a_face.requestedAt, 3.0 * expectedIntervalMs });
			const double horizon = recurrence + (std::max)(0.5 * expectedIntervalMs, 2.0 * jitterMs);
			if (Distance(a_view.position, a_face.view.position) + motionRate * horizon > 12.0)
				return Keep::Motion;
			if (LightingChanged(a_view, a_face.view))
				return Keep::Lighting;
			// Pay back on the next native request. Include its observed
			// recurrence and a fractional frame as a prediction margin.
			if (observedRecurrence <= 0 ||
				a_now - a_face.updatedAt + horizon > a_window)
				return Keep::Stale;
			return Keep::Coverage;
		}
	};
}
