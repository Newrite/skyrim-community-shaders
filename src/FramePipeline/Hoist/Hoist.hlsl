#if defined(FRAME_HOIST_PREPARE)

#include "Compose.hlsli"

cbuffer HoistControl : register(b0)
{
	uint OwnerCount;
	uint3 Reserved;
};

RWStructuredBuffer<UtilityWorldRecord> ClipRows : register(u0);

[numthreads(64, 1, 1)]
void PrepareOwners(uint3 thread : SV_DispatchThreadID)
{
	if (thread.x < OwnerCount)
		ClipRows[thread.x] = PrepareClipRows(thread.x);
}

#else

struct ClipRecord
{
	float4 row0;
	float4 row1;
	float4 row2;
	float4 row3;
};

StructuredBuffer<ClipRecord> ClipRows : register(t63);

float4 ClipPositionFromRows(float3 position, uint owner)
{
	const ClipRecord rows = ClipRows[owner];
	const float4 local = float4(position, 1.0f);
	float4 result = float4(dot(rows.row0, local), dot(rows.row1, local),
		dot(rows.row2, local), dot(rows.row3, local));
#if defined(FRAME_HOIST_CLAMP)
	result.z = max(result.z, 0.0f);
#endif
	return result;
}

#if defined(FRAME_HOIST_TAGGED)

StructuredBuffer<float3> Positions : register(t61);
StructuredBuffer<uint4> Instances : register(t62);

float4 TaggedPosition(uint vertexID : SV_VertexID) : SV_Position
{
	const uint4 instance = Instances[vertexID >> 16];
	return ClipPositionFromRows(Positions[instance.x + (vertexID & 65535u)], instance.y);
}

#elif defined(FRAME_HOIST_RESIDENT)

StructuredBuffer<float3> ResidentPositions : register(t61);

float4 ResidentPosition(uint vertexID : SV_VertexID, uint2 owner : OWNER0) : SV_Position
{
	return ClipPositionFromRows(ResidentPositions[owner.x + vertexID], owner.y);
}

#elif defined(FRAME_HOIST_NATIVE)

float4 NativePosition(float4 position : POSITION0, uint2 owner : OWNER0) : SV_Position
{
	return ClipPositionFromRows(position.xyz, owner.y);
}

#else

float4 SinglePosition(float4 position : POSITION0) : SV_Position
{
	return ClipPositionFromRows(position.xyz, 0u);
}

#endif
#endif
