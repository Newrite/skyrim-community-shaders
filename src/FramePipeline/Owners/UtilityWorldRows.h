#pragma once

#include "UtilitySetup.h"

namespace FramePipeline::Owners
{
	/** @brief Build CPU upload bytes for the stock VS b2 declaration. */
	class WorldRows
	{
	public:
		using World = std::array<Word, 16>;
		using Row = std::array<Word, 64>;
		static constexpr Word Capacity = 32;
		static constexpr Word ConstantsPerRow = 16;

		/** @brief Append all native World words at b2 byte offset 16. */
		[[nodiscard]] bool Append(const World& world) noexcept
		{
			if (count == Capacity)
				return false;
			for (const auto word : world) {
				const Word exponent = word & 0x7F800000;
				if (exponent == 0x7F800000 || (!exponent && (word & 0x007FFFFF)))
					return false;
			}
			for (Word i = 0; i < world.size(); ++i)
				rows[count][4 + i] = world[i];
			++count;
			return true;
		}

		/** @brief Return each 256-byte row in ordinal append order. */
		[[nodiscard]] const Row* Data() const noexcept { return rows.data(); }
		[[nodiscard]] Word Size() const noexcept { return count; }

	private:
		std::array<Row, Capacity> rows{};
		Word count{};
	};
	static_assert(sizeof(WorldRows::Row) == 256);
}
