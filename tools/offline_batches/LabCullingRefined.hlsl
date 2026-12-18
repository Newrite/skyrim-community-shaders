struct Bounds { float4 lower; float4 upper; };
struct Group { Bounds bounds; };
struct Instance { Bounds bounds; uint group; uint draw; uint2 pad; };
struct Draw { uint indexCount; uint startIndex; int baseVertex; uint visibleBase; uint visibleCapacity; };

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
	float4 ViewportRect;  // Fractional crop offset xy and raster viewport size zw.
	uint2 DepthOrigin;
	float2 DepthRange;
};

cbuffer ReductionFrame : register(b1)
{
	uint2 SourceSize;
	uint2 TargetSize;
};

StructuredBuffer<Group> GroupData : register(t0);
StructuredBuffer<Instance> InstanceData : register(t1);
StructuredBuffer<Draw> DrawData : register(t2);
StructuredBuffer<uint> GroupVisibility : register(t3);
Texture2D<float> Pyramid : register(t4);
Texture2D<float> SourceDepth : register(t5);

RWByteAddressBuffer Arguments : register(u0);
RWStructuredBuffer<uint> GroupResults : register(u1);
RWStructuredBuffer<uint> VisibleIndices : register(u2);
RWTexture2D<float> TargetDepth : register(u3);

bool ValidDepth(float value)
{
	return (asuint(value) & 0x7f800000) != 0x7f800000 && value >= 0.0 && value <= 1.0;
}

[numthreads(8, 8, 1)]
void CopyDepth(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= ViewSize))
		return;

	float2 center = float2(id.xy) + 0.5;
	bool inside = all(center >= ViewportRect.xy) && all(center < ViewportRect.xy + ViewportRect.zw);
	float depth = inside ? SourceDepth.Load(int3(id.xy + DepthOrigin, 0)) : (ReverseZ ? 0.0 : 1.0);
	TargetDepth[id.xy] = ValidDepth(depth) && depth >= DepthRange.x && depth <= DepthRange.y ? depth : (ReverseZ ? 0.0 : 1.0);
}

[numthreads(8, 8, 1)]
void ReduceDepth(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= TargetSize))
		return;

	uint2 begin = id.xy * 2;
	uint2 end = min(begin + 2, SourceSize);
	// A conventional mip chain rounds down. Fold an odd edge into the last texel.
	if (id.x + 1 == TargetSize.x)
		end.x = SourceSize.x;
	if (id.y + 1 == TargetSize.y)
		end.y = SourceSize.y;

	float depth = ReverseZ ? 1.0 : 0.0;
	for (uint y = begin.y; y < end.y; ++y)
		for (uint x = begin.x; x < end.x; ++x)
		{
			float sampleDepth = SourceDepth.Load(int3(x, y, 0));
			depth = ReverseZ ? min(depth, sampleDepth) : max(depth, sampleDepth);
		}
	TargetDepth[id.xy] = depth;
}


// Visit only the unresolved overlapping children of a coarse tile. The fixed
// budgets keep pathological silhouettes bounded and preserve visibility on exit.
bool RefineVisible(uint2 first, uint2 last, uint startMip, float nearest, float bias)
{
	const uint Budget = 64;
	const uint StackCapacity = 48;
	uint3 pending[StackCapacity];
	uint count = 0;
	uint2 dimensions = max(ViewSize >> startMip, 1);
	uint2 low = min(first >> startMip, dimensions - 1);
	uint2 high = min(last >> startMip, dimensions - 1);
	for (uint y = low.y; y <= high.y; ++y)
		for (uint x = low.x; x <= high.x; ++x)
			pending[count++] = uint3(x, y, startMip);

	for (uint sampled = 0; sampled < Budget && count; ++sampled)
	{
		uint3 tile = pending[--count];
		float depth = Pyramid.Load(int3(tile));
		if (ValidDepth(depth) && (ReverseZ ? nearest < depth - bias : nearest > depth + bias))
			continue;
		if (tile.z == 0)
			return true;

		uint childMip = tile.z - 1;
		uint2 childSize = max(ViewSize >> childMip, 1);
		uint2 parentSize = max(ViewSize >> tile.z, 1);
		uint2 childFirst = tile.xy * 2;
		uint2 childLast = min(childFirst + 1, childSize - 1);
		if (tile.x + 1 == parentSize.x)
			childLast.x = childSize.x - 1;
		if (tile.y + 1 == parentSize.y)
			childLast.y = childSize.y - 1;

		// Match ReduceDepth's folding of an odd edge into the final mip texel.
		uint2 begin = max(childFirst, min(first >> childMip, childSize - 1));
		uint2 end = min(childLast, min(last >> childMip, childSize - 1));
		for (uint y = begin.y; y <= end.y; ++y)
			for (uint x = begin.x; x <= end.x; ++x)
			{
				if (count >= StackCapacity)
					return true;
				pending[count++] = uint3(x, y, childMip);
			}
	}
	return count != 0;
}

bool Visible(Bounds box, bool refine)
{
	uint outside = 63;
	bool clamped = false;
	float2 lo = 1.0;
	float2 hi = -1.0;
	float nearest = ReverseZ ? 0.0 : 1.0;
	[unroll] for (uint corner = 0; corner < 8; ++corner)
	{
		float3 p = float3(corner & 1 ? box.upper.x : box.lower.x,
			corner & 2 ? box.upper.y : box.lower.y,
			corner & 4 ? box.upper.z : box.lower.z);
		float4 clip = mul(float4(p - WorldOrigin.xyz, 1), WorldToClip);
		if (any((asuint(clip) & 0x7f800000) == 0x7f800000))
			return true;

		float epsilon = 1e-5 * max(abs(clip.w), 1.0);
		uint flags = 0;
		flags |= clip.x < -clip.w - epsilon ? 1 : 0;
		flags |= clip.x >  clip.w + epsilon ? 2 : 0;
		flags |= clip.y < -clip.w - epsilon ? 4 : 0;
		flags |= clip.y >  clip.w + epsilon ? 8 : 0;
		flags |= clip.z < -epsilon ? 16 : 0;
		flags |= clip.z > clip.w + epsilon ? 32 : 0;
		outside &= flags;

		if (clip.w <= epsilon || clip.z <= epsilon || clip.z >= clip.w - epsilon)
			clamped = true;
		else
		{
			float3 ndc = clip.xyz / clip.w;
			float2 xy = float2(ndc.x, -ndc.y);
			lo = min(lo, xy);
			hi = max(hi, xy);
			nearest = ReverseZ ? max(nearest, ndc.z) : min(nearest, ndc.z);
		}
	}
	if (outside)
		return false;
	if (clamped || any(lo <= -1.0) || any(hi >= 1.0))
		return true;

	float2 pixelLo = (lo * 0.5 + 0.5) * ViewportRect.zw + ViewportRect.xy;
	float2 pixelHi = (hi * 0.5 + 0.5) * ViewportRect.zw + ViewportRect.xy;
	float2 size = pixelHi - pixelLo;
	if (max(size.x, size.y) + 1e-3 < MinimumPixels)
		return false;
	if (MipCount == 0)
		return true;

	uint2 first = uint2(max(0.0, floor(pixelLo) - 1.0));
	uint2 last = min(uint2(ceil(pixelHi) + 1.0), ViewSize - 1);
	uint mip = 0;
	while (mip + 1 < MipCount && any((last >> mip) - (first >> mip) > 1))
		++mip;


	nearest = lerp(DepthRange.x, DepthRange.y, nearest);
	float bias = max(DepthBias, 1e-5);
	if (refine)
		return RefineVisible(first, last, mip, nearest, bias);

	uint2 dimensions = max(ViewSize >> mip, 1);
	first = min(first >> mip, dimensions - 1);
	last = min(last >> mip, dimensions - 1);

	float furthest = ReverseZ ? 1.0 : 0.0;
	for (uint y = first.y; y <= last.y; ++y)
		for (uint x = first.x; x <= last.x; ++x)
		{
			float depth = Pyramid.Load(int3(x, y, mip));
			if (!ValidDepth(depth))
				return true;
			furthest = ReverseZ ? min(furthest, depth) : max(furthest, depth);
		}

	return ReverseZ ? nearest >= furthest - bias : nearest <= furthest + bias;
}

[numthreads(64, 1, 1)]
void ResetDraws(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= DrawCount)
		return;
	Draw draw = DrawData[id.x];
	uint offset = id.x * 20;
	Arguments.Store4(offset, uint4(draw.indexCount, 0, draw.startIndex, asuint(draw.baseVertex)));
	Arguments.Store(offset + 16, 0);
}

[numthreads(64, 1, 1)]
void CullGroups(uint3 id : SV_DispatchThreadID)
{
	if (id.x < GroupCount)
		GroupResults[id.x] = Visible(GroupData[id.x].bounds, false);
}

[numthreads(64, 1, 1)]
void CullInstances(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= InstanceCount)
		return;
	Instance instance = InstanceData[id.x];
	if (GroupVisibility[instance.group] == 0)
		return;
	// Full frustum containment never bypasses Hi-Z or a pixel-size policy.
	if ((GroupVisibility[instance.group] != 2 || MipCount != 0 || MinimumPixels > 0) && !Visible(instance.bounds, true))
		return;

	Draw draw = DrawData[instance.draw];
	uint slot;
	Arguments.InterlockedAdd(instance.draw * 20 + 4, 1, slot);
	VisibleIndices[draw.visibleBase + slot] = id.x;
}
