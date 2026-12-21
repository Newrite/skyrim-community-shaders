#include "../Shaders/Utility.hlsli"

#if defined(FRAME_RESIDENT_SELECT)
#if defined(FRAME_RESIDENT_HOIST)
#include "../Hoist/Compose.hlsli"
#else
#include "../Visibility/UtilityVisibility.hlsli"
#endif

cbuffer ResidentControls : register(b0)
{
	uint InstanceCount;
	uint NativeIndices;
	uint2 Reserved;
};

struct Bound
{
	float3 low;
	uint count;
	float3 high;
	uint first;
};

StructuredBuffer<Bound> DrawBounds : register(t0);
RWByteAddressBuffer Arguments : register(u0);
#if defined(FRAME_RESIDENT_HOIST)
RWStructuredBuffer<UtilityWorldRecord> ClipRows : register(u1);
#endif

[numthreads(64, 1, 1)]
void SelectOwners(uint3 thread : SV_DispatchThreadID)
{
	uint owner = thread.x;
	if (owner >= InstanceCount)
		return;

	Bound box = DrawBounds[owner];
	bool keep = box.count != 0;
#if defined(FRAME_RESIDENT_HOIST)
	ClipRows[owner] = PrepareClipRows(owner);
#else
	[branch]
	if (keep && VisibilityFlags != 0u)
		keep = !IsHidden(box.low, box.high, UtilityWorlds[owner]);
#endif

	uint address = owner * 20u;
	uint start = NativeIndices != 0u ? 0u : box.first;
	Arguments.Store4(address, uint4(box.count, keep ? 1u : 0u, start, 0u));
	Arguments.Store(address + 16u, owner);
}

#elif defined(FRAME_RESIDENT_NATIVE)

float4 NativePosition(float4 position : POSITION0, uint2 owner : OWNER0) : SV_Position
{
	return ClipPosition(position.xyz, owner.y);
}

#else

StructuredBuffer<float3> ResidentPositions : register(t61);

float4 ResidentPosition(uint vertexID : SV_VertexID, uint2 owner : OWNER0) : SV_Position
{
	return ClipPosition(ResidentPositions[owner.x + vertexID], owner.y);
}

#endif
