#ifndef FRAME_PIPELINE_UTILITY_VISIBILITY_HLSLI
#define FRAME_PIPELINE_UTILITY_VISIBILITY_HLSLI

// Include after the exact ordinary Utility position ABI (b12 and ComposeRow).
cbuffer UtilityVisibility : register(b1)
{
	float4 VisibilityViewport;
	float2 VisibilityDepthRange;
	uint2 VisibilityTarget;
	uint VisibilityFlags;
	uint VisibilityDirection;
	uint2 VisibilityBase;
	uint VisibilityMipCount;
	uint3 VisibilityReserved;
};

Texture2D<float> VisibilityPyramid : register(t3);

static const uint VisibilitySide = 1u;
static const uint VisibilityDepth = 2u;
static const uint VisibilityForward = 1u;
static const uint VisibilityReversed = 2u;
static const float VisibilityGuard = 1.03125f;
static const float VisibilityAllowance = 0.000244140625f; // 2^-12

bool VisibilityNormal(float4 value)
{
	const uint4 magnitude = asuint(value) & 0x7fffffffu;
	return all((magnitude == 0u || magnitude >= 0x00800000u) && magnitude <= 0x4e800000u);
}

float VisibilityMass(float4 camera, UtilityWorldRecord world, float4 extent)
{
	const float4 weights = abs(camera);
	precise float4 columns = weights.x * abs(world.row0);
	columns = columns + weights.y * abs(world.row1);
	columns = columns + weights.z * abs(world.row2);
	columns = columns + weights.w * abs(world.row3);
	precise float result = columns.x * extent.x;
	result = result + columns.y * extent.y;
	result = result + columns.z * extent.z;
	result = result + columns.w;
	return result;
}

float VisibilityUpper(float4 row, float3 low, float3 high)
{
	const float3 support = float3(row.x < 0.0f ? low.x : high.x,
		row.y < 0.0f ? low.y : high.y, row.z < 0.0f ? low.z : high.z);
	precise float upper = row.x * support.x;
	upper = upper + row.y * support.y;
	upper = upper + row.z * support.z;
	upper = upper + row.w;
	return upper;
}

float VisibilityError(float mass)
{
	return VisibilityAllowance * max(1.0f, mass);
}

bool VisibilityNegative(float4 plane, float3 low, float3 high, float mass)
{
	return VisibilityUpper(plane, low, high) < -VisibilityError(mass);
}

float2 VisibilityInterval(float4 row, float3 low, float3 high, float mass)
{
	const float error = VisibilityError(mass);
	precise float least = -VisibilityUpper(-row, low, high) - error;
	precise float greatest = VisibilityUpper(row, low, high) + error;
	return float2(least, greatest);
}

float2 VisibilityQuotient(float2 range, float2 positiveW)
{
	const float2 lo = range.xx / positiveW;
	const float2 hi = range.yy / positiveW;
	return float2(min(lo.x, lo.y), max(hi.x, hi.y));
}

bool VisibilityOcclusion(float2 clipX, float2 clipY, float2 clipZ, float2 clipW,
	float2 clipFarResidual)
{
	if (clipW.x <= 0.0f || VisibilityMipCount == 0u || any(VisibilityTarget == 0u) ||
		(VisibilityDirection != VisibilityForward && VisibilityDirection != VisibilityReversed))
		return false;
	uint actualWidth, actualHeight, levels;
	VisibilityPyramid.GetDimensions(0, actualWidth, actualHeight, levels);
	if (any(uint2(actualWidth, actualHeight) != VisibilityBase) || levels != VisibilityMipCount)
		return false;

	const float2 ndcX = VisibilityQuotient(clipX, clipW);
	const float2 ndcY = VisibilityQuotient(clipY, clipW);
	// Round outward through projection, sample positioning and subpixel snapping.
	const float2 safeLo = max(float2(ndcX.x, -ndcY.y), -1.0f);
	const float2 safeHi = min(float2(ndcX.y, -ndcY.x), 1.0f);
	if (any(safeLo > safeHi))
		return false;
	const float2 minPx = VisibilityViewport.xy + (safeLo * 0.5f + 0.5f) * VisibilityViewport.zw - 2.0f;
	const float2 maxPx = VisibilityViewport.xy + (safeHi * 0.5f + 0.5f) * VisibilityViewport.zw + 2.0f;
	const float2 targetLast = float2(VisibilityTarget - 1u);
	const uint2 tileLo = uint2(clamp(floor(minPx), 0.0f, targetLast)) >> 2u;
	const uint2 tileHi = uint2(clamp(floor(maxPx), 0.0f, targetLast)) >> 2u;
	const uint2 size = tileHi - tileLo + 1u;
	// Try the finer aligned footprint first. Coarsening it once is sufficient
	// when either dimension spans three cells. Both paths still read at most 2x2.
	const uint longest = max(size.x, size.y);
	uint level = uint(firstbithigh((longest - 1u) | 1u));
	uint2 lo = tileLo >> level;
	uint2 hi = tileHi >> level;
	if (any(hi - lo > 1u)) {
		++level;
		lo >>= 1u;
		hi >>= 1u;
	}
	if (level >= VisibilityMipCount)
		return false;
	const float4 samples = float4(VisibilityPyramid.Load(int3(lo, level)),
		VisibilityPyramid.Load(int3(hi.x, lo.y, level)),
		VisibilityPyramid.Load(int3(lo.x, hi.y, level)),
		VisibilityPyramid.Load(int3(hi, level)));
	if (!all(isfinite(samples)) || any(samples < VisibilityDepthRange.x) || any(samples > VisibilityDepthRange.y))
		return false;

	const float2 depth = VisibilityQuotient(clipZ, clipW);
	// The separate z and w intervals lose perspective correlation. Bound
	// z/w = 1 + (z - w)/w with the existing clip-plane error allowance and
	// intersect the two valid enclosures before applying the device-depth bias.
	precise float2 anchored = 1.0f + VisibilityQuotient(clipFarResidual, clipW);
	const float2 tightDepth = float2(max(depth.x, anchored.x), min(depth.y, anchored.y));
	if (!all(isfinite(depth)) || !all(isfinite(anchored)) || tightDepth.x > tightDepth.y)
		return false;
	const float2 device = VisibilityDepthRange.x + tightDepth * (VisibilityDepthRange.y - VisibilityDepthRange.x);
	// Covers division, viewport depth mapping and quantized depth comparison.
	if (VisibilityDirection == VisibilityForward) {
		const float farthest = max(max(samples.x, samples.y), max(samples.z, samples.w));
		return farthest < VisibilityDepthRange.y && device.x > farthest + VisibilityAllowance;
	}
	const float farthest = min(min(samples.x, samples.y), min(samples.z, samples.w));
	return farthest > VisibilityDepthRange.x && device.y < farthest - VisibilityAllowance;
}

bool IsHidden(float3 low, float3 high, UtilityWorldRecord world)
{
	if ((VisibilityFlags & (VisibilitySide | VisibilityDepth)) == 0u)
		return false;
	if (!VisibilityNormal(float4(low, 0.0f)) || !VisibilityNormal(float4(high, 0.0f)) || any(low > high) ||
		!VisibilityNormal(world.row0) || !VisibilityNormal(world.row1) ||
		!VisibilityNormal(world.row2) || !VisibilityNormal(world.row3) ||
		!VisibilityNormal(CameraRow0) || !VisibilityNormal(CameraRow1) ||
		!VisibilityNormal(CameraRow2) || !VisibilityNormal(CameraRow3))
		return false;

	const float4 extent = float4(max(abs(low), abs(high)), 1.0f);
	precise float4 w = ComposeRow(CameraRow3, world);
	const float wm = VisibilityMass(CameraRow3, world, extent);
	if (!VisibilityNegative(-w, low, high, wm))
		return false;

	precise float4 guardedW = VisibilityGuard * w;
	precise float4 x = ComposeRow(CameraRow0, world);
	const float xm = VisibilityMass(CameraRow0, world, extent);
	[branch] if (VisibilityFlags & VisibilitySide) {
		precise float4 left = guardedW + x;
		precise float4 right = guardedW - x;
		if (VisibilityNegative(left, low, high, VisibilityGuard * wm + xm) || VisibilityNegative(right, low, high, VisibilityGuard * wm + xm))
			return true;
	}

	precise float4 y = ComposeRow(CameraRow1, world);
	const float ym = VisibilityMass(CameraRow1, world, extent);
	[branch] if (VisibilityFlags & VisibilitySide) {
		precise float4 bottom = guardedW + y;
		precise float4 top = guardedW - y;
		if (VisibilityNegative(bottom, low, high, VisibilityGuard * wm + ym) || VisibilityNegative(top, low, high, VisibilityGuard * wm + ym))
			return true;
	}
	// XY rejection does not need the z clip interval. The depth path still
	// needs the whole expanded box strictly inside both z planes.
	[branch] if (VisibilityFlags & VisibilityDepth) {
		precise float4 z = ComposeRow(CameraRow2, world);
		const float zm = VisibilityMass(CameraRow2, world, extent);
		precise float4 farPlane = z - w;
		if (!VisibilityNegative(-z, low, high, zm) ||
			!VisibilityNegative(farPlane, low, high, zm + wm))
			return false;
		return VisibilityOcclusion(VisibilityInterval(x, low, high, xm), VisibilityInterval(y, low, high, ym),
			VisibilityInterval(z, low, high, zm), VisibilityInterval(w, low, high, wm),
			VisibilityInterval(farPlane, low, high, zm + wm));
	}
	return false;
}

#endif
