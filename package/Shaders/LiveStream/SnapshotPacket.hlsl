struct ClipMatrix
{
	row_major float4x4 Value;
};

#ifndef SNAPSHOT_VERTEX
// Six complete native world and view ranges fit alongside one compute input
// buffer. Each clone retains the source placement of b2[c1] and b12[c8].
#define MATRICES(n, wslot, vslot) \
	cbuffer WorldBuffer##n : register(wslot) { row_major float4x4 World##n : packoffset(c1); }; \
	cbuffer ViewBuffer##n : register(vslot) { row_major float4x4 View##n : packoffset(c8); };
MATRICES(0, b0, b6)
MATRICES(1, b1, b7)
MATRICES(2, b2, b8)
MATRICES(3, b3, b9)
MATRICES(4, b4, b10)
MATRICES(5, b5, b11)
#undef MATRICES

cbuffer Packet : register(b12)
{
	uint InstanceCount;
	uint IndexCount;
	uint FirstIndex;
	int BaseVertex;
	uint VertexCount;
	uint Stride;
	uint ReadPositions;
}

ByteAddressBuffer Positions : register(t1);

RWStructuredBuffer<ClipMatrix> Visible : register(u0);
RWByteAddressBuffer Arguments : register(u1);
groupshared float3 Low[64];
groupshared float3 High[64];
groupshared uint Bad[64];

void Matrices(uint index, out row_major float4x4 world, out row_major float4x4 view)
{
	switch (index) {
	case 0: world = World0; view = View0; break;
	case 1: world = World1; view = View1; break;
	case 2: world = World2; view = View2; break;
	case 3: world = World3; view = View3; break;
	case 4: world = World4; view = View4; break;
	default: world = World5; view = View5; break;
	}
}

bool MayReachViewport(float3 minimum, float3 maximum, row_major float4x4 clipFromLocal)
{
	uint outside[4] = { 0, 0, 0, 0 };
	[unroll] for (uint corner = 0; corner < 8; ++corner) {
		const float4 p = float4(
			(corner & 1) != 0 ? maximum.x : minimum.x,
			(corner & 2) != 0 ? maximum.y : minimum.y,
			(corner & 4) != 0 ? maximum.z : minimum.z, 1.0);
		precise float cx = dot(clipFromLocal[0], p);
		precise float cy = dot(clipFromLocal[1], p);
		precise float cw = dot(clipFromLocal[3], p);
		const float sx = dot(abs(clipFromLocal[0]), abs(p));
		const float sy = dot(abs(clipFromLocal[1]), abs(p));
		const float sw = dot(abs(clipFromLocal[3]), abs(p));
		const float2 epsilon = 1e-5 * max(float2(sx, sy) + sw, 1.0);
		const float4 distances = float4(cx + cw, cw - cx, cy + cw, cw - cy);
		if (!all(isfinite(distances)) || !all(isfinite(epsilon)))
			return true;
		outside[0] += distances.x < -epsilon.x ? 1 : 0;
		outside[1] += distances.y < -epsilon.x ? 1 : 0;
		outside[2] += distances.z < -epsilon.y ? 1 : 0;
		outside[3] += distances.w < -epsilon.y ? 1 : 0;
	}
	return outside[0] != 8 && outside[1] != 8 && outside[2] != 8 && outside[3] != 8;
}

[numthreads(64, 1, 1)]
void Prepare(uint lane : SV_GroupIndex)
{
	if (ReadPositions != 0) {
		// Include zero as a conservative input even for an unaddressable index.
		float3 minimum = 0.0;
		float3 maximum = 0.0;
		uint bad = 0;
		for (uint i = lane; i < VertexCount; i += 64) {
			const float3 vertex = asfloat(Positions.Load3(i * Stride));
			if (all(isfinite(vertex))) {
				minimum = min(minimum, vertex);
				maximum = max(maximum, vertex);
			} else {
				bad = 1;
			}
		}
		Low[lane] = minimum;
		High[lane] = maximum;
		Bad[lane] = bad;
		GroupMemoryBarrierWithGroupSync();
		for (uint step = 32; step != 0; step >>= 1) {
			if (lane < step) {
				Low[lane] = min(Low[lane], Low[lane + step]);
				High[lane] = max(High[lane], High[lane + step]);
				Bad[lane] |= Bad[lane + step];
			}
			GroupMemoryBarrierWithGroupSync();
		}
	}
	if (lane != 0)
		return;

	uint count = 0;
	for (uint i = 0; i < min(InstanceCount, 6u); ++i) {
		row_major float4x4 world, view;
		Matrices(i, world, view);
		precise float4x4 transform = mul(view, world);
		bool visible = true;
		if (ReadPositions != 0 && Bad[0] == 0)
			visible = MayReachViewport(Low[0], High[0], transform);
		if (visible) {
			Visible[count].Value = transform;
			++count;
		}
	}
	Arguments.Store4(0, uint4(IndexCount, count, FirstIndex, asuint(BaseVertex)));
	Arguments.Store(16, 0);
}

#else
StructuredBuffer<ClipMatrix> Instances : register(t0);

float4 Project(float4 position : POSITION0, uint index : SV_InstanceID) : SV_Position
{
	return mul(Instances[index].Value, float4(position.xyz, 1.0));
}

float4 ProjectClamped(float4 position : POSITION0, uint index : SV_InstanceID) : SV_Position
{
	float4 clip = Project(position, index);
	clip.z = max(clip.z, 0.0);
	return clip;
}
#endif
