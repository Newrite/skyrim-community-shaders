cbuffer Page : register(b0)
{
	uint InstanceCount;
	uint ChunkCount;
	uint PacketCount;
	uint TotalIndices;
};

#ifdef FRAME_PAGE_SELECT
#include "Utility.hlsli"
#include "../Visibility/UtilityVisibility.hlsli"
#ifdef FRAME_PAGE_HIERARCHY
#include "../Visibility/Hierarchy/PacketCull.hlsli"
#endif

struct Bound
{
	float3 low;
	uint count;
	float3 high;
	uint first;
};

StructuredBuffer<Bound> DrawBounds : register(t0);
StructuredBuffer<uint4> Ranges : register(t1);
RWStructuredBuffer<uint2> Offsets : register(u0);
RWByteAddressBuffer Arguments : register(u1);

groupshared uint totals[64];

void EmitCommand(uint ordinal, uint count, uint start)
{
	uint address = ordinal * 20;
	Arguments.Store4(address, uint4(count, 1u, start, 0u));
	Arguments.Store(address + 16, 0u);
}

// A stable inclusive scan per run. Both the individual commands and the
// whole-run command point to the same reserved region in the compact IB.
[numthreads(32, 1, 1)]
void PageSelect(uint3 id : SV_GroupID, uint lane : SV_GroupIndex)
{
	if (id.x >= PacketCount)
		return;
	uint4 range = Ranges[id.x];
	uint owner = range.x + lane;
	bool valid = lane < range.y && owner < InstanceCount;
#ifdef FRAME_PAGE_HIERARCHY
	[branch] if (RejectPacketRoot(id.x, range, lane)) {
		if (valid) {
			Offsets[owner] = uint2(range.z, 0u);
			EmitCommand(owner, 0u, range.z);
		}
		if (!lane)
			EmitCommand(InstanceCount + id.x, 0u, range.z);
		return;
	}
#endif
	uint count = 0;
	[branch]
	if (valid) {
		Bound box = DrawBounds[owner];
		count = box.count;
#if !defined(FRAME_PAGE_HIERARCHY) || !defined(FRAME_PACKET_ROOTS_ONLY)
		[branch]
		if (VisibilityFlags != 0u && IsHidden(box.low, box.high, UtilityWorlds[owner]))
			count = 0;
#endif
	}

	totals[lane] = count;
	GroupMemoryBarrierWithGroupSync();
	uint bank = 0;
	[unroll]
	for (uint distance = 1; distance < 32; distance <<= 1) {
		uint next = totals[bank + lane];
		[branch]
		if (lane >= distance)
			next += totals[bank + lane - distance];
		bank ^= 32;
		totals[bank + lane] = next;
		GroupMemoryBarrierWithGroupSync();
	}

	if (valid) {
		uint first = range.z + totals[bank + lane] - count;
		Offsets[owner] = uint2(first, count);
		EmitCommand(owner, count, first);
	}
	if (!lane)
		EmitCommand(InstanceCount + id.x, totals[bank + 31], range.z);
}
#else
StructuredBuffer<uint4> Chunks : register(t0);
#if defined(FRAME_TYPED_16)
Buffer<uint> LocalIndices : register(t1);
#else
StructuredBuffer<uint> LocalIndices : register(t1);
#endif
StructuredBuffer<uint2> Offsets : register(t2);
RWByteAddressBuffer Compacted : register(u0);

[numthreads(128, 1, 1)]
void Scatter(uint3 id : SV_GroupID, uint lane : SV_GroupIndex)
{
	if (id.x >= ChunkCount)
		return;
	uint4 tile = Chunks[id.x];
	uint2 span = Offsets[tile.x];
	[branch]
	if (lane < tile.z && span.y) {
		uint output = span.x + tile.y + lane;
		uint index = LocalIndices[tile.w + lane];
		Compacted.Store(output * 4, (tile.x << 16) | index);
	}
}
#endif
