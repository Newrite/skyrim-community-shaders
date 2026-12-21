// Base reads the witnessed physical, single-sample depth copy. Reduction reads
// a view of one completed mip. Every entry writes the entire destination mip.
Texture2D<float> InputDepth : register(t0);
RWTexture2D<float> OutputDepth : register(u0);
RWTexture2D<float> OutputDepthNext : register(u1);

cbuffer UtilityPyramidBuild : register(b0)
{
	uint2 InputExtent;
	uint2 OutputExtent;
	float4 ViewRect;
	float2 DepthRange;
	uint DepthDirection;
	uint Reserved;
};

static const uint ReversedDepth = 2u;

float FarDepth()
{
	return DepthDirection == ReversedDepth ? DepthRange.x : DepthRange.y;
}

float Farther(float a, float b)
{
	return DepthDirection == ReversedDepth ? min(a, b) : max(a, b);
}

float QualifiedDepth(float value)
{
	return !isfinite(value) || value < DepthRange.x || value > DepthRange.y ? FarDepth() : value;
}

bool BeginTile(uint2 tile, bool basePass, out uint2 input)
{
	uint2 output;
	OutputDepth.GetDimensions(output.x, output.y);
	InputDepth.GetDimensions(input.x, input.y);
	if (any(tile >= output))
		return false;
	if ((basePass ? any(input != InputExtent) || any(output != OutputExtent) : any(output != max(input >> 1u, 1u))) ||
		(DepthDirection != 1u && DepthDirection != ReversedDepth)) {
		OutputDepth[tile] = FarDepth();
		return false;
	}
	return true;
}

[numthreads(8, 8, 1)]
void BuildBase(uint3 id : SV_DispatchThreadID)
{
	uint2 input;
	if (!BeginTile(id.xy, true, input))
		return;
	float result = DepthDirection == ReversedDepth ? DepthRange.y : DepthRange.x;
	[unroll] for (uint y = 0; y < 4u; ++y) {
		[unroll] for (uint x = 0; x < 4u; ++x) {
			const uint2 pixel = id.xy * 4u + uint2(x, y);
			const float2 center = float2(pixel) + 0.5f;
			float value = FarDepth();
			[branch] if (all(pixel < input) && all(center >= ViewRect.xy) && all(center < ViewRect.xy + ViewRect.zw))
				value = QualifiedDepth(InputDepth.Load(int3(pixel, 0)));
			result = Farther(result, value);
		}
	}
	OutputDepth[id.xy] = result;
}

float ReduceTile(uint2 tile, uint2 input)
{
	const uint2 lo = min(tile * 2u, input - 1u);
	const uint2 hi = min(lo + 1u, input - 1u);
	const float a = QualifiedDepth(InputDepth.Load(int3(lo, 0)));
	const float b = QualifiedDepth(InputDepth.Load(int3(hi.x, lo.y, 0)));
	const float c = QualifiedDepth(InputDepth.Load(int3(lo.x, hi.y, 0)));
	const float d = QualifiedDepth(InputDepth.Load(int3(hi, 0)));
	return Farther(Farther(a, b), Farther(c, d));
}

[numthreads(8, 8, 1)]
void Reduce(uint3 id : SV_DispatchThreadID)
{
	uint2 input;
	if (BeginTile(id.xy, false, input))
		OutputDepth[id.xy] = ReduceTile(id.xy, input);
}

groupshared float Reduced[64];

// Every 8x8 output tile also owns its disjoint 4x4 region in the next mip.
// Inactive border lanes still populate shared memory and reach the barrier.
[numthreads(8, 8, 1)]
void ReducePair(uint3 id : SV_DispatchThreadID, uint3 local : SV_GroupThreadID, uint lane : SV_GroupIndex)
{
	uint2 input, output, next;
	InputDepth.GetDimensions(input.x, input.y);
	OutputDepth.GetDimensions(output.x, output.y);
	OutputDepthNext.GetDimensions(next.x, next.y);
	const bool valid = all(output == max(input >> 1u, 1u)) && all(next == max(output >> 1u, 1u)) &&
		(DepthDirection == 1u || DepthDirection == ReversedDepth);
	float value = FarDepth();
	if (all(id.xy < output)) {
		[branch] if (valid)
			value = ReduceTile(id.xy, input);
		OutputDepth[id.xy] = value;
	}
	Reduced[lane] = value;
	GroupMemoryBarrierWithGroupSync();
	if (all((local.xy & 1u) == 0u)) {
		const uint2 nextTile = id.xy >> 1u;
		if (all(nextTile < next)) {
			const uint dx = id.x + 1u < output.x ? 1u : 0u;
			const uint dy = id.y + 1u < output.y ? 8u : 0u;
			OutputDepthNext[nextTile] = Farther(Farther(value, Reduced[lane + dx]),
				Farther(Reduced[lane + dy], Reduced[lane + dx + dy]));
		}
	}
}
