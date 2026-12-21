#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace TerrainMeshTextureCache
{
	// The feature's locked texture table owns the interned names for the current
	// generation. Pointer keys from older generations are compared with nothing.
	class Recent
	{
	public:
		template <class Resolve>
		bool Get(const char* key, std::uint64_t generation, Resolve&& resolve)
		{
			if (!key)
				return false;
			if (generation != generation_) {
				entries_ = {};
				generation_ = generation;
			}
			if (entries_[0].key == key)
				return entries_[0].value;

			std::size_t position = 1;
			while (position != entries_.size() && entries_[position].key != key)
				++position;
			if (position == entries_.size() && !*key)
				return false;
			const bool value = position != entries_.size() ? entries_[position].value : resolve();
			if (position == entries_.size())
				--position;
			for (; position != 0; --position)
				entries_[position] = entries_[position - 1];
			entries_[0] = { key, value };
			return value;
		}

	private:
		struct Entry
		{
			const char* key{};
			bool value{};
		};

		std::array<Entry, 4> entries_{};
		std::uint64_t generation_{};
	};
}
