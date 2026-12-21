#pragma once

#include "UtilityVisibility.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace FramePipeline::Visibility
{
	[[nodiscard]] constexpr bool IsSuffixSelection(Word required, Word effective) noexcept
	{
		return (required == Side || required == (Side | HierarchicalDepth)) && effective == required;
	}

	struct SuffixKey
	{
		std::uint64_t token{}, frame{}, planFrame{}, depthEpoch{}, ticket{};
		Word cut{}, flags{};
		bool operator==(const SuffixKey&) const = default;
	};

	struct SuffixTotals
	{
		bool sealed{};
		std::uint32_t events{}, scanStart{}, scanTotal{}, scanExamined{};
		std::uint32_t issued{}, issuedIndices{}, ambiguousCalls{}, repeatedCalls{};
		std::uint32_t uniqueOwners{}, uniqueIndices{}, zeroedOwners{}, zeroedIndices{};
	};

	template <std::size_t Capacity>
	class SuffixRows
	{
	public:
		void Reset() noexcept { key_ = {}; }

		bool Begin(SuffixKey key, std::uint32_t count) noexcept
		{
			Reset();
			if (!key.token || !key.ticket || !key.cut || !key.planFrame || key.planFrame >= key.frame ||
			    !key.depthEpoch || !IsSuffixSelection(key.flags, key.flags) || !count || count > Capacity)
				return false;
			key_ = key;
			count_ = count;
			totals_ = {};
			last_ = key.cut;
			for (std::uint32_t i = 0; i < count; ++i)
				rows_[i] = State::Empty;
			return true;
		}

		[[nodiscard]] bool Capturing(SuffixKey key) const noexcept
		{
			return key_.token && key_ == key && !totals_.sealed;
		}

		void Ambiguous(std::uint32_t index) noexcept
		{
			if (key_.token && index < count_)
				rows_[index] = State::Ambiguous;
		}

		void Issued(SuffixKey key, std::uint32_t ordinal, std::uint32_t index, std::uint32_t indices) noexcept
		{
			if (!Capturing(key) || ordinal <= last_ || index >= count_ || !indices)
				return;
			last_ = ordinal;
			++totals_.issued;
			totals_.issuedIndices += indices;
			auto& row = rows_[index];
			if (row == State::Ambiguous) {
				++totals_.ambiguousCalls;
			} else if (row == State::Empty) {
				row = State::Once;
			} else {
				row = State::Repeated;
				++totals_.repeatedCalls;
			}
		}

		void Close(SuffixKey key, bool valid, std::uint32_t ordinal, std::uint32_t scanStart,
			std::uint32_t scanTotal, std::uint32_t scanExamined) noexcept
		{
			if (!Capturing(key))
				return;
			if (!valid || ordinal < last_) {
				Reset();
				return;
			}
			totals_.sealed = true;
			totals_.events = ordinal - key_.cut;
			totals_.scanStart = scanStart;
			totals_.scanTotal = scanTotal;
			totals_.scanExamined = scanExamined;
		}

		[[nodiscard]] SuffixTotals StartResult() const noexcept
		{
			return key_.token && totals_.sealed ? totals_ : SuffixTotals{};
		}

		void RowResult(SuffixTotals& result, std::uint32_t index, std::uint32_t resident, std::uint32_t retained) const noexcept
		{
			if (!result.sealed || index >= count_ || rows_[index] != State::Once || !resident)
				return;
			++result.uniqueOwners;
			result.uniqueIndices += resident;
			if (!retained) {
				++result.zeroedOwners;
				result.zeroedIndices += resident;
			}
		}

	private:
		enum class State : std::uint8_t { Empty, Ambiguous, Once, Repeated };
		std::array<State, Capacity> rows_{};
		SuffixKey key_;
		SuffixTotals totals_;
		std::uint32_t count_{}, last_{};
	};
}
