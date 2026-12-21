#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace FramePipeline::Transport::OwnerDepth
{
	using Word = std::uint32_t;
	constexpr Word kMaxRows = 4096;
	constexpr Word kSelectThreads = 64;

	struct Bounds
	{
		std::array<float, 3> low;
		Word count;
		std::array<float, 3> high;
		Word firstIndex;
	};

	struct Instance
	{
		Word positionBase;
		Word world;
	};

	struct Arguments
	{
		Word indexCount, instanceCount, firstIndex;
		std::int32_t baseVertex;
		Word firstInstance;
	};

	struct Controls
	{
		Word rows;
		Word rejectOutside;
		Word reserved0{};
		Word reserved1{};
	};

	static_assert(sizeof(Bounds) == 32 && offsetof(Bounds, count) == 12 && offsetof(Bounds, firstIndex) == 28);
	static_assert(sizeof(Instance) == 8 && sizeof(Controls) == 16);
	static_assert(sizeof(Arguments) == 20 && offsetof(Arguments, firstInstance) == 16);
	static_assert(std::is_trivially_copyable_v<Bounds> && std::is_trivially_copyable_v<Instance>);

	[[nodiscard]] constexpr bool Fits(Word first, Word count, Word capacity) noexcept
	{
		return count && first < capacity && count <= capacity - first;
	}

	[[nodiscard]] constexpr bool TriangleSpan(const Bounds& bounds, Word availableIndices) noexcept
	{
		return !(bounds.count % 3) && Fits(bounds.firstIndex, bounds.count, availableIndices);
	}

	[[nodiscard]] constexpr Word ArgumentOffset(Word owner) noexcept
	{
		return owner * static_cast<Word>(sizeof(Arguments));
	}

	[[nodiscard]] constexpr Word DispatchCount(Word count) noexcept
	{
		return (count + kSelectThreads - 1) / kSelectThreads;
	}

	[[nodiscard]] constexpr Arguments Command(Bounds bounds, Word owner, bool keep) noexcept
	{
		return { bounds.count, static_cast<Word>(keep), bounds.firstIndex, 0, owner };
	}
}
