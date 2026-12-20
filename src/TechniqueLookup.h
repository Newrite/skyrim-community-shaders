#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace TechniqueLookup
{
	// SE 1.5.97 uses BSTSet<Shader*>. The set's hash and equality both
	// use the descriptor stored at offset zero in the wrapper. Keep two
	// numeric hints per pair, never pointers into an old map or shader.
	using Byte = std::byte;

	template <class T>
	[[nodiscard]] inline T Read(const Byte* base, size_t offset)
	{
		T result;
		std::memcpy(&result, base + offset, sizeof(T));
		return result;
	}

	struct View
	{
		const Byte* entries;
		uint32_t capacity;

		explicit View(const Byte* table, uint32_t size) :
			entries(table), capacity(size)
		{}

		[[nodiscard]] static View Map(const void* owner, size_t offset)
		{
			const auto* s = static_cast<const Byte*>(owner) + offset;
			return View(Read<const Byte*>(s, 0x28), Read<uint32_t>(s, 0x0C));
		}

		[[nodiscard]] bool Valid() const
		{
			return entries && capacity <= (1u << 24) && std::has_single_bit(capacity);
		}

		[[nodiscard]] const Byte* Match(uint32_t slot, uint32_t key) const
		{
			if (!Valid() || slot >= capacity)
				return nullptr;
			const auto* entry = entries + (size_t(slot) << 4);
			// A freed entry may still contain the last wrapper bits.
			if (!Read<uintptr_t>(entry, 8))
				return nullptr;
			const auto* value = Read<const Byte*>(entry, 0);
			return value && Read<uint32_t>(value, 0) == key ? value : nullptr;
		}

		// Only learn from the positive result of the original path. Clip
		// pathological chains, and validate every link before following it.
		[[nodiscard]] bool Learn(uint32_t key, const void* value, uint32_t& slot, uint32_t& steps) const
		{
			if (!value || !Valid())
				return false;
			uint32_t index = key & (capacity - 1);
			for (uint32_t count = 0; count < 4096 && count < capacity; ++count) {
				const auto* entry = entries + (size_t(index) << 4);
				const auto next = Read<uintptr_t>(entry, 8);
				if (!next)
					return false;
				if (Read<const void*>(entry, 0) == value) {
					if (Read<uint32_t>(static_cast<const Byte*>(value), 0) != key)
						return false;
					slot = index;
					steps = count + 1;
					return true;
				}
				const auto delta = next - reinterpret_cast<uintptr_t>(entries);
				if ((delta & 15u) || (delta >> 4) >= capacity)
					return false;
				index = static_cast<uint32_t>(delta >> 4);
			}
			return false;
		}
	};

	struct Hint
	{
		uint32_t vertexKey{}, pixelKey{};
		uint32_t vertexIndex{}, pixelIndex{};
		uint32_t vertexLength{}, pixelLength{};

		[[nodiscard]] bool Matches(uint32_t vs, uint32_t ps) const
		{
			return vertexLength && pixelLength && vertexKey == vs && pixelKey == ps;
		}
	};

	struct Hints
	{
		struct alignas(64) Chain
		{
			std::array<Hint, 2> hints{};
			uint32_t victim{};
			std::array<uint32_t, 3> padding{};
		};

		static_assert(sizeof(Chain) == 64);
		std::array<Chain, 1024> pairs{};

		Hint& Get(uint32_t vs, uint32_t ps)
		{
			// Many lighting techniques share the low descriptor bits.
			const auto mixed = (vs * 0x85ebca6bu) ^ std::rotl(ps * 0xc2b2ae35u, 11);
			auto& pair = pairs[mixed >> 22];
			if (pair.hints[0].Matches(vs, ps))
				return pair.hints[0];
			if (pair.hints[1].Matches(vs, ps))
				return pair.hints[1];
			// Limit descriptor collisions to this set. A cold negative
			// lookup never replaces the contents of either hint.
			const auto index = pair.victim;
			pair.victim ^= 1;
			return pair.hints[index];
		}
	};
}
