// Alternative group stage only. Each lane owns at most 64 contiguous slots.
// InstanceData still uses the original draw order and visible instance IDs.
struct Node
{
	float3 lower;
	uint begin;
	float3 upper;
	uint end;
	uint next;
	uint internal;
	uint2 padding;
};

cbuffer CullingFrame : register(b0)
{
	row_major float4x4 WorldToClip;
	uint2 ViewSize;
	float MinimumPixels;
	float DepthBias;
	uint GroupCount;
	uint InstanceCount;
	uint DrawCount;
	uint ReverseZ;
	uint MipCount;
	uint3 FramePadding;
	float4 WorldOrigin;
	float4 ViewportRect;
	uint2 DepthOrigin;
	float2 DepthRange;
};

StructuredBuffer<Node> Nodes : register(t0);
RWStructuredBuffer<uint> Flags : register(u1);

uint Classify(Node box)
{
	uint outside = 63;
	bool inside = true;
	[unroll] for (uint corner = 0; corner < 8; ++corner)
	{
		float3 p = float3(corner & 1 ? box.upper.x : box.lower.x,
			corner & 2 ? box.upper.y : box.lower.y,
			corner & 4 ? box.upper.z : box.lower.z);
		float4 clip = mul(float4(p - WorldOrigin.xyz, 1), WorldToClip);
		if (any((asuint(clip) & 0x7f800000) == 0x7f800000))
			return 1;
		float e = 2e-5 * max(abs(clip.w), 1.0);
		uint planes = 0;
		planes |= clip.x < -clip.w - e ? 1 : 0;
		planes |= clip.x >  clip.w + e ? 2 : 0;
		planes |= clip.y < -clip.w - e ? 4 : 0;
		planes |= clip.y >  clip.w + e ? 8 : 0;
		planes |= clip.z < -e ? 16 : 0;
		planes |= clip.z > clip.w + e ? 32 : 0;
		outside &= planes;
		inside = inside && all(abs(clip.xy) < clip.w - e) && clip.z > e && clip.z < clip.w - e;
	}
	return outside ? 0 : (inside ? 2 : 1);
}

[numthreads(64, 1, 1)]
void CullRegions(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= GroupCount)
		return;
	Node header = Nodes[id.x];
	uint i = header.begin;
	[loop] while (i < header.end)
	{
		Node node = Nodes[i];
		// Avoid repeating a leaf test for sparse cells of one or two members.
		uint state = node.end - node.begin <= 2 ? 1 : Classify(node);
		if (state == 1 && node.internal)
			++i;
		else
		{
			[loop] for (uint slot = node.begin; slot < node.end; ++slot)
				Flags[slot] = state;
			i = node.next;
		}
	}
}
