#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace UtilityQueryObserver
{
	enum class Phase : std::uint8_t { Disabled, Requested, Tracking, Certified, Rejected, Revoked };
	enum class Route : std::uint8_t { Unknown, Vanilla, UpscalingNative, StreamlineBackend, FrameGenProxy };
	enum class Denial : std::uint8_t
	{
		StreamlineBackend, FrameGenProxy, ConflictingProfile, MissedFactory, IndirectFactory, InvalidContext,
		DeviceAlias, ContextAlias, ForeignTable, ForeignCode, Protection, Publication, LateOwner, ReplacedDevice,
		UnknownQuery, QueryMismatch, QueryCapacity, SensitiveQuery, CommandList, Reentrant, IndexedEndpoint,
		FrameGenSetting, Count
	};
	enum class QueryKind : std::uint8_t { Event, Instant, Timing, Sensitive, Unknown };

	struct Report
	{
		Phase phase{ Phase::Disabled };
		Route route{ Route::Unknown };
		std::array<std::uint64_t, static_cast<std::size_t>(Denial::Count)> denials{};
		std::uint64_t begins{}, ends{}, admissions{}, eventEndsInScope{}, profilerEndsInScope{};
		std::uint32_t activeQueries{};
		bool indexedAvailable{}, nativeIndexed{};
		bool waterBridge{};
	};

	class Policy
	{
	public:
		static constexpr std::size_t capacity = 32;
		static constexpr std::size_t noSlot = capacity;

		const Report& Read() const noexcept { return report_; }

		void Request() noexcept
		{
			if (report_.phase == Phase::Disabled)
				report_.phase = Phase::Requested;
		}

		void SetRoute(Route route) noexcept
		{
			if (report_.phase != Phase::Disabled && report_.route == Route::Unknown)
				report_.route = route;
		}

		void Publish() noexcept
		{
			if (report_.phase == Phase::Requested)
				report_.phase = Phase::Tracking;
		}

		void Claim() noexcept
		{
			if (report_.phase == Phase::Tracking)
				report_.phase = Phase::Certified;
		}

		void Indexed(bool available, bool native) noexcept
		{
			report_.indexedAvailable = available;
			report_.nativeIndexed = native;
		}

		void Deny(Denial reason) noexcept
		{
			++report_.denials[static_cast<std::size_t>(reason)];
		}

		void Reject(Denial reason) noexcept
		{
			Deny(reason);
			report_.nativeIndexed = false;
			if (report_.phase == Phase::Requested)
				report_.phase = Phase::Rejected;
			else if (Observing())
				report_.phase = Phase::Revoked;
		}

		bool Observing() const noexcept
		{
			return report_.phase == Phase::Tracking || report_.phase == Phase::Certified;
		}

		bool Admit() noexcept
		{
			if (report_.phase != Phase::Certified || !report_.nativeIndexed)
				return false;
			if (report_.activeQueries) {
				Deny(Denial::SensitiveQuery);
				return false;
			}
			++report_.admissions;
			return true;
		}

		bool ProfilerTimestamp(const void* query, QueryKind type) noexcept
		{
			if (!query || type != QueryKind::Instant || report_.phase != Phase::Certified ||
			    !report_.nativeIndexed || report_.activeQueries)
				return false;
			++report_.ends;
			++report_.profilerEndsInScope;
			return true;
		}

		bool InScope(bool begin, const void* query, QueryKind type) noexcept
		{
			if (!begin && query && type == QueryKind::Event && report_.phase == Phase::Certified &&
			    report_.nativeIndexed && !report_.activeQueries) {
				++report_.eventEndsInScope;
				++report_.ends;
				return true;
			}
			Reject(Denial::Reentrant);
			return false;
		}

		std::size_t Begin(const void* query, QueryKind type) noexcept
		{
			if (!Observing())
				return noSlot;
			++report_.begins;
			if (query && type == QueryKind::Timing)
				return noSlot;
			if (!query || type != QueryKind::Sensitive) {
				Reject(Denial::UnknownQuery);
				return noSlot;
			}
			auto free = noSlot;
			for (std::size_t i = 0; i < queries_.size(); ++i) {
				if (queries_[i] == query) {
					Reject(Denial::QueryMismatch);
					return noSlot;
				}
				if (!queries_[i] && free == noSlot)
					free = i;
			}
			if (free == noSlot) {
				Reject(Denial::QueryCapacity);
				return noSlot;
			}
			queries_[free] = query;
			++report_.activeQueries;
			return free;
		}

		std::size_t End(const void* query, QueryKind type) noexcept
		{
			if (Observing())
				++report_.ends;
			if (query && type == QueryKind::Sensitive) {
				for (std::size_t i = 0; i < queries_.size(); ++i) {
					if (queries_[i] == query) {
						queries_[i] = nullptr;
						--report_.activeQueries;
						return i;
					}
				}
			}
			if (Observing() && (!query || (type != QueryKind::Timing && type != QueryKind::Event && type != QueryKind::Instant)))
				Reject(type == QueryKind::Unknown ? Denial::UnknownQuery : Denial::QueryMismatch);
			return noSlot;
		}

	private:
		Report report_;
		std::array<const void*, capacity> queries_{};
	};
}
