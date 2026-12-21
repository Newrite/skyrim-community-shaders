#ifndef FRAME_PIPELINE_LIGHTING_CONSTANTS
#define FRAME_PIPELINE_LIGHTING_CONSTANTS

// Mirrors Materials::Constants. A qualified consumer declares its own SRV slot.
struct LightingMaterialConstants
{
	uint4 Vertex[3];
	uint4 Pixel[18];
};

#endif
