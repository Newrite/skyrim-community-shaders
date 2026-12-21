#ifndef FRAME_PIPELINE_UTILITY_HLSLI
#define FRAME_PIPELINE_UTILITY_HLSLI

struct UtilityWorldRecord
{
	float4 row0;
	float4 row1;
	float4 row2;
	float4 row3;
};

StructuredBuffer<UtilityWorldRecord> UtilityWorlds : register(t63);
cbuffer UtilityFrameView : register(b12)
{
	float4 CameraRow0 : packoffset(c8);
	float4 CameraRow1 : packoffset(c9);
	float4 CameraRow2 : packoffset(c10);
	float4 CameraRow3 : packoffset(c11);
};

// Match the ordered operations of the exact 0x2000 Utility depth bytecode.
float4 ComposeRow(float4 camera, UtilityWorldRecord world)
{
	precise float4 row = camera.x * world.row0;
	row = row + camera.y * world.row1;
	row = row + camera.z * world.row2;
	row = row + camera.w * world.row3;
	return row;
}

float4 ClipPosition(float3 position, uint worldIndex)
{
	UtilityWorldRecord world = UtilityWorlds[worldIndex];
	float4 local = float4(position, 1.0f);
	return float4(dot(ComposeRow(CameraRow0, world), local),
	              dot(ComposeRow(CameraRow1, world), local),
	              dot(ComposeRow(CameraRow2, world), local),
	              dot(ComposeRow(CameraRow3, world), local));
}

#endif
