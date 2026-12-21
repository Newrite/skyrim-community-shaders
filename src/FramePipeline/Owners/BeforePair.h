#pragma once

#include <cstdint>

namespace FramePipeline::Owners::BeforeObserve
{
	struct Counts
	{
#define CS_UTILITY_BEFORE_COUNTERS(F) \
	F(scopes) F(raw) F(noSuccessor) F(outsidePrefix) F(callMismatch) F(unquiet) \
	F(missingSource) F(missingResident) F(budgetExhausted) F(sampled) \
	F(changedBefore) F(readyBefore) F(alphaOnReady) F(key202BReady) F(firstDraw) F(secondReached) F(secondSetup) \
	F(secondDraw) F(noSecond) F(firstIncomplete) F(secondIncomplete) \
	F(nonalignedDraw) F(joined) F(iaOnlyJoined) F(alphaOffJoined) F(key202BJoined) \
	F(settledReady) F(settledLostAtSecond) F(settledJoined) F(settledIaOnlyJoined)
#define CS_FIELD(name) std::uint64_t name{};
		CS_UTILITY_BEFORE_COUNTERS(CS_FIELD)
#undef CS_FIELD

		Counts& operator+=(const Counts& other) noexcept
		{
#define CS_ADD(name) name += other.name;
			CS_UTILITY_BEFORE_COUNTERS(CS_ADD)
#undef CS_ADD
			return *this;
		}

		template <class Visitor>
		void Visit(Visitor&& visit) const
		{
#define CS_VISIT(name) visit(#name, name);
			CS_UTILITY_BEFORE_COUNTERS(CS_VISIT)
#undef CS_VISIT
		}
#undef CS_UTILITY_BEFORE_COUNTERS
	};

	inline constexpr std::uint64_t kSamplesPerScope = 64;

	struct Pair
	{
		std::uintptr_t head{}, tail{};
		std::uint32_t firstOrdinal{}, secondOrdinal{};
		bool firstRestore{}, firstIA{}, second{}, secondIA{};

		explicit operator bool() const noexcept { return head != 0; }

		void Start(std::uintptr_t first, std::uintptr_t next, Counts& counts) noexcept
		{
			*this = { first, next };
			++counts.readyBefore;
		}

		// Returns true for an already sampled tail so it is never sampled again as a head.
		bool Enter(std::uintptr_t pass, bool callMatches, Counts& counts) noexcept
		{
			if (!*this)
				return false;
			if (second || pass != tail || !callMatches) {
				Close(counts);
				return false;
			}
			second = true;
			++counts.secondReached;
			return true;
		}

		void Setup(std::uintptr_t pass, Counts& counts) const noexcept
		{
			if (second && pass == tail)
				++counts.secondSetup;
		}

		void Draw(std::uintptr_t pass, std::uint32_t ordinal, bool exact, bool iaOnly, Counts& counts) noexcept
		{
			if (!exact || !ordinal)
				return;
			if (!second && head == pass) {
				firstOrdinal = ordinal;
				firstIA = iaOnly;
				++counts.firstDraw;
			} else if (second && tail == pass) {
				secondOrdinal = ordinal;
				secondIA = iaOnly;
				++counts.secondDraw;
			}
		}

		void Restored(std::uintptr_t pass, Counts& counts) noexcept
		{
			if (!second && head == pass) {
				firstRestore = true;
			} else if (second && tail == pass) {
				if (!firstRestore || !firstOrdinal) {
					++counts.firstIncomplete;
				} else if (!secondOrdinal) {
					++counts.secondIncomplete;
				} else if (secondOrdinal <= firstOrdinal || secondOrdinal - firstOrdinal != 1) {
					++counts.nonalignedDraw;
				} else {
					++counts.joined;
					if (firstIA && secondIA)
						++counts.iaOnlyJoined;
				}
				*this = {};
			}
		}

		void Close(Counts& counts) noexcept
		{
			if (*this) {
				if (second)
					++counts.secondIncomplete;
				else
					++counts.noSecond;
			}
			*this = {};
		}
	};
}
