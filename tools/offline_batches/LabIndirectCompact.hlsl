struct Packet
{
	uint sourceIndex;
	uint outputIndex;
	uint firstMember;
	uint memberCount;
};

struct Range { uint firstIndex; uint indexCount; };
StructuredBuffer<Packet> Packets : register(t0);
StructuredBuffer<Range> Members : register(t1);
StructuredBuffer<uint2> Masks : register(t2);
ByteAddressBuffer NativeIndices : register(t3);
#ifdef LAB_VISIBLE_MEMBERS
ByteAddressBuffer VisibleArguments : register(t4);
#endif

RWByteAddressBuffer CompactIndices : register(u0);
RWByteAddressBuffer Arguments : register(u1);

#ifdef LAB_VISIBLE_MEMBERS
// Cull only a zero instance count with the exact native member range.
// Malformed records retain that member in either backend.
bool Hidden(uint id, Range range)
{
	const uint address = id * 20;
	const uint4 record = VisibleArguments.Load4(address);
	return all(record == uint4(range.indexCount, 0, range.firstIndex, 0)) &&
		VisibleArguments.Load(address + 16) == 0;
}

// Native IB mode requires an already authorized *full* packet. Keep the
// interior holes to avoid copying or changing even one R16 index. All offsets
// remain relative to the original bound index buffer, including odd starts.
[numthreads(64, 1, 1)]
void SpanR16(uint3 id : SV_DispatchThreadID)
{
	uint packetCount, stride;
	Packets.GetDimensions(packetCount, stride);
	if (id.x >= packetCount)
		return;
	const Packet packet = Packets[id.x];
	uint first = 0;
	uint end = 0;
	[loop] for (uint k = 0; k < packet.memberCount; ++k)
	{
		const uint i = packet.firstMember + k;
		const Range range = Members[i];
		if (!Hidden(i, range))
		{
			if (end == 0)
				first = range.firstIndex;
			end = range.firstIndex + range.indexCount;
		}
	}
	const uint dst = id.x * 20;
	Arguments.Store4(dst, uint4(end - first, end != 0 ? 1 : 0, first, 0));
	Arguments.Store(dst + 16, 0);
}
#endif

groupshared uint Sources[64];
groupshared uint Ends[64];
groupshared uint Kept;
groupshared uint IndexCount;

uint ReadIndex(uint source)
{
	const uint word = NativeIndices.Load((source >> 1) * 4);
	return (word >> ((source & 1u) * 16)) & 0xffffu;
}

uint Remap(uint output, uint member, uint sourceBase)
{
	const uint begin = member == 0 ? 0 : Ends[member - 1];
	return ReadIndex(sourceBase + Sources[member] + output - begin);
}

[numthreads(64, 1, 1)]
void CompactR16(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	const uint slot = group.x;
	const Packet packet = Packets[slot];
	if (thread == 0)
	{
		uint2 mask = Masks[slot];
		Kept = 0;
		IndexCount = 0;
		for (uint member = 0; member < packet.memberCount; ++member)
		{
			if ((mask[member >> 5] & (1u << (member & 31u))) == 0)
				continue;
			const Range range = Members[packet.firstMember + member];
#ifdef LAB_VISIBLE_MEMBERS
			if (Hidden(packet.firstMember + member, range))
				continue;
#endif
			Sources[Kept] = range.firstIndex;
			IndexCount += range.indexCount;
			Ends[Kept++] = IndexCount;
		}
		const uint args = slot * 20;
		Arguments.Store4(args, uint4(IndexCount, IndexCount == 0 ? 0 : 1, packet.outputIndex, 0));
		Arguments.Store(args + 16, 0);
	}

	GroupMemoryBarrierWithGroupSync();
	uint member = 0;
	for (uint i = thread * 2; i < IndexCount; i += 128)
	{
		while (i >= Ends[member])
			++member;
		uint pair = Remap(i, member, packet.sourceIndex);
		if (i + 1 < IndexCount)
		{
			const uint next = member + (i + 1 == Ends[member] ? 1 : 0);
			pair |= Remap(i + 1, next, packet.sourceIndex) << 16;
		}
		CompactIndices.Store((packet.outputIndex + i) * 2, pair);
	}
}
