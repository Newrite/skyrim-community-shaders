#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace WaterGridProof
{
	// Equality witnesses only. No engine object or pass is retained or
	// dereferenced from a previous frame. Recompute the payload at submission.
	struct Member
	{
		uintptr_t geometry{}, property{}, material{}, data{};
		bool operator==(const Member&) const = default;
	};

	template <class Counts>
	bool Positive(const Counts& c)
	{
		return c.layers >= 2 && c.compared == c.layers && c.width && c.height && !c.failures &&
		       c.written == c.tested &&
		       std::ranges::any_of(c.written, [](auto n) { return n != 0; }) &&
		       std::ranges::none_of(c.different, [](auto n) { return n != 0; });
	}

	template <std::size_t Capacity, std::size_t Slots = 8>
	class Ledger
	{
	public:
		void Clear() { size = 0; }
		std::size_t Count() const { return size; }

		bool Remember(uint32_t frame, uint32_t flags, std::span<const Member> members)
		{
			if (members.size() < 2 || members.size() > Capacity ||
				std::ranges::any_of(members, [](auto& v) { return !v.geometry || !v.property || !v.material || !v.data; }))
				return false;
			auto i = Find(members.front().geometry);
			if (i >= Slots)
				return false;
			if (i == size)
				++size;
			auto& row = rows[i];
			row.flags = flags;
			row.frame = frame;
			row.n = static_cast<uint32_t>(members.size());
			std::ranges::copy(members, row.keys.begin());
			return true;
		}

		uint32_t Length(uint32_t frame, uint32_t flags, uintptr_t geometry) const
		{
			const auto i = Find(geometry);
			if (i == size || flags != rows[i].flags || frame - rows[i].frame > 36000u)
				return 0;
			return rows[i].n;
		}

		bool Matches(uint32_t frame, uint32_t flags, std::span<const Member> members) const
		{
			if (members.empty() || Length(frame, flags, members.front().geometry) != members.size())
				return false;
			const auto& row = rows[Find(members.front().geometry)];
			return std::equal(members.begin(), members.end(), row.keys.begin());
		}

	private:
		struct Entry
		{
			uint32_t frame{}, flags{}, n{};
			std::array<Member, Capacity> keys{};
		};
		std::array<Entry, Slots> rows{};
		std::size_t size{};

		std::size_t Find(uintptr_t geometry) const
		{
			for (std::size_t i = 0; i < size; ++i)
				if (rows[i].keys[0].geometry == geometry)
					return i;
			return size;
		}
	};
}
