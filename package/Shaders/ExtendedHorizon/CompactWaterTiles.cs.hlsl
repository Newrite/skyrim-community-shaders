// One thread group builds both packet commands. Within each phase the output
// order is the supplied native order, independent of lane execution order.
#define LANES 128
#define CAPACITY 4096

StructuredBuffer<uint> Membership : register(t0);
RWStructuredBuffer<uint> Order : register(u0);
RWByteAddressBuffer Arguments : register(u1);
cbuffer DrawParameters : register(b0)
{
	uint TileCount;
	uint IndexCount;
	uint StartIndex;
	uint BaseVertexBits;
};

groupshared uint2 Prefix[LANES];

[numthreads(LANES, 1, 1)]
void main(uint lane : SV_GroupIndex)
{
	const uint block = (TileCount + LANES - 1) / LANES;
	const uint begin = min(block * lane, TileCount);
	const uint end = min(begin + block, TileCount);
	uint2 own = 0;
	for (uint i = begin; i < end; ++i) {
		const uint flags = Membership[i];
		own += uint2(flags & 1, (flags >> 1) & 1);
	}
	Prefix[lane] = own;
	GroupMemoryBarrierWithGroupSync();

	for (uint stride = 1; stride < LANES; stride <<= 1) {
		uint2 prior = 0;
		if (lane >= stride)
			prior = Prefix[lane - stride];
		GroupMemoryBarrierWithGroupSync();
		Prefix[lane] += prior;
		GroupMemoryBarrierWithGroupSync();
	}

	uint2 write = Prefix[lane] - own;
	for (uint j = begin; j < end; ++j) {
		const uint flags = Membership[j];
		if (flags & 1)
			Order[write.x++] = j;
		if (flags & 2)
			Order[CAPACITY + write.y++] = j;
	}

	if (lane == LANES - 1) {
		const uint2 total = Prefix[lane];
		Arguments.Store4(0, uint4(IndexCount, total.x, StartIndex, BaseVertexBits));
		Arguments.Store(16, 0);
		Arguments.Store4(20, uint4(IndexCount, total.y, StartIndex, BaseVertexBits));
		Arguments.Store(36, 0);
	}
}
