#pragma once

#include <array>
#include <cstdint>

namespace FramePipeline::NativeCommit
{
	enum class Mode : std::uint8_t { Stock, Observe, Fast };
	using Masks = std::array<std::uint32_t, 6>;

	struct Counts
	{
		std::uint64_t ordinary{}, empty{}, layout{}, topology{}, layoutTopology{}, mixed{}, resources{}, omitted{};
		std::uint64_t alpha{}, alphaOnly{}, changed{};

		// Native type-3 has already set layout/topology bits by this point.
		// Every independent tail mask must be clean even when the head is zero.
		[[nodiscard]] bool Decide(Mode mode, const Masks& bits) noexcept
		{
			++ordinary;
			if (mode == Mode::Stock)
				return false;
			const auto head = bits[0];
			const auto tail = bits[1] | bits[2] | bits[3] | bits[4] | bits[5];
			if ((head | tail) == 0) {
				++empty;
				omitted += mode == Mode::Fast;
				return mode == Mode::Fast;
			}

			alpha += (head & 0x300u) != 0;
			alphaOnly += !tail && (head & ~0x300u) == 0;
			if (tail)
				++resources;
			else if (head == 0x400u)
				++layout;
			else if (head == 0x800u)
				++topology;
			else if (head == 0xC00u)
				++layoutTopology;
			else
				++mixed;
			return false;
		}

		Counts& operator+=(const Counts& r) noexcept
		{
			ordinary += r.ordinary;
			empty += r.empty;
			layout += r.layout;
			topology += r.topology;
			layoutTopology += r.layoutTopology;
			mixed += r.mixed;
			resources += r.resources;
			omitted += r.omitted;
			alpha += r.alpha;
			alphaOnly += r.alphaOnly;
			changed += r.changed;
			return *this;
		}
	};
}
