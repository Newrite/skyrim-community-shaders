#pragma once

#include <cstdint>

namespace GrassDepthOrder
{
	// An approved tail can leave all outstanding draws before the cursor.
	// Rewind after a complete miss. Frames spent polling a readback or
	// waiting for the cooldown leave the next candidate unchanged.
	struct ProbeCursor
	{
		uint32_t next{};
		bool selected{}, missed{};

		bool Begin()
		{
			const bool wrap = missed;
			if (wrap)
				next = 0;
			selected = missed = false;
			return wrap;
		}

		bool Take(uint32_t draw)
		{
			if (selected)
				return false;
			if (draw < next) {
				missed = true;
				return false;
			}
			next = draw + 1;
			selected = true;
			missed = false;
			return true;
		}
	};
}
