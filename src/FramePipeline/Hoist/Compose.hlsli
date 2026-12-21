#ifndef FRAME_PIPELINE_HOIST_COMPOSE_HLSLI
#define FRAME_PIPELINE_HOIST_COMPOSE_HLSLI

#include "../Shaders/Utility.hlsli"

// Utility.hlsli pins b12 c8–c11 and the existing ordered, precise row formula.
// The same 64-byte wire layout describes raw World rows and composed clip rows.
UtilityWorldRecord PrepareClipRows(uint owner)
{
	UtilityWorldRecord world = UtilityWorlds[owner];
	UtilityWorldRecord clip;
	clip.row0 = ComposeRow(CameraRow0, world);
	clip.row1 = ComposeRow(CameraRow1, world);
	clip.row2 = ComposeRow(CameraRow2, world);
	clip.row3 = ComposeRow(CameraRow3, world);
	return clip;
}

#endif
