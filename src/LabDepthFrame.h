#pragma once

#include <array>
#include <cstdint>

namespace LabDepthFrame
{
	/// LDF1, little-endian. The payload is cropWidth * cropHeight binary32
	/// depth samples at native precision after conversion from the DXGI view.
	struct Header
	{
		std::array<char, 4> magic{ 'L', 'D', 'F', '1' };
		uint32_t cropWidth = 0, cropHeight = 0;
		uint32_t textureWidth = 0, textureHeight = 0, cropX = 0, cropY = 0;
		uint32_t reverseZ = 0, dxgiFormat = 0, groups = 0, instances = 0;
		float matrix[16]{};
		float worldOrigin[3]{};
		float subpixelX = 0, subpixelY = 0, viewportWidth = 0, viewportHeight = 0;
		float minDepth = 0, maxDepth = 1, depthBias = 0, minimumPixels = 0;
	};

	static_assert(sizeof(Header) == 152);
}
