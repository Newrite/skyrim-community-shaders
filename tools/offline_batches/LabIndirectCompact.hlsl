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
			// A zero instance count is authoritative only for a matching
			// one-member record. Unexpected arguments leave the member intact.
			const uint argOffset = (packet.firstMember + member) * 20;
			const uint4 record = VisibleArguments.Load4(argOffset);
			if (all(record == uint4(range.indexCount, 0, range.firstIndex, 0)) &&
				VisibleArguments.Load(argOffset + 16) == 0)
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
