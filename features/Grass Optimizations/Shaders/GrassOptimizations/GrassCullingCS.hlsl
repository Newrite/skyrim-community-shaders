#include "Common/GrassInstance.hlsli"
#include "Common/Random.hlsli"

cbuffer CullParams : register(b0)
{
	float4 FrustumPlanes[6];

	// Retain the main projection when shadow passes replace PerFrame.
	float4 CameraViewProj[4];
	float4 CameraPos;

	float MinPixelSize;
	float FullDetailPixelSize;
	float LODMinKeep;
	float LODFadeBand;

	float MeshCostBias;
	float ProjScale;
	float MaxDistSq;
	float EdgeFadeStart;

	float AlphaParam1;
	float AlphaParam2;
	float FadeNow;
	float FadeInTimeRcp;

	float InvisibleFadeCull;
	float SimpleShadingPixelSize;
	float CollisionDistSq;
	float MidLODPixelSize;

	float MeshLODBandPx;
	float HiZEnabled;
	float2 HiZSize;

	float ProjectionWLength;
	float HiZMipCount;
	// Separation behind an occluder as a fraction of its view depth.
	float OcclusionDepthBias;
	float CostBiasStartDist;

	float FarLODPixelSize;
	// Precomputed sqrt(MaxDistSq) for edge fading.
	float MaxDist;
	// Values below 1 shrink the occlusion sphere for more aggressive culling.
	float OcclusionTightness;
	// Perspective depth is NDCDepthAtInfinity + NDCDepthNumerator / w.
	float NDCDepthAtInfinity;

	float NDCDepthNumerator;
	float3 _pad0;
};

// CullBucketCB fields followed by the dispatch range.
struct CullBucket
{
	uint GroupCount;
	uint SliceTableOffset;
	uint SliceCount;
	uint GroupBase;
	uint TierStride;
	uint OutputOffset;
	uint ArgsOffset;
	float OcclusionRadius;
	float BoundExtent;
	float ModelRadius;
	float DistScale;
	float MinPixelScale;
	float MidLODEnabled;
	float FarLODEnabled;
	float ComplexThreshold;
	float MidLODMeshCost;
	float WavePeriod;
	float TimeBase;
	float PrevTimeBase;
	float FarLODMeshCost;
	float3 CanopyHeights;
	// Lowest alpha threshold among depth-writing draws.
	float AlphaTestRef;
#if defined(GRASS_ADAPTIVE_LOD)
	float AdaptiveMidPx;
	float AdaptiveFarPx;
#else
	uint2 _entryPad0;
#endif
	// Buckets are sorted by DispatchStart for lookup.
	uint DispatchStart;
#if defined(GRASS_ADAPTIVE_LOD)
	float AdaptiveBandPx;
#else
	uint _entryPad1;
#endif
};
StructuredBuffer<CullBucket> Buckets : register(t4);

cbuffer DispatchParams : register(b1)
{
	uint BucketCount;
	uint DispatchGroupCount;
	uint DispatchRowWidth;
#ifdef GRASS_INLINE_CULL_INPUTS
	uint InlineCullInputs;
#else
	uint _dispatchPad;
#endif
};

// All threads in a group share one bucket.
static CullBucket Bucket;

ByteAddressBuffer Instances : register(t0);
StructuredBuffer<GrassInstance::CullGroup> Groups : register(t1);
Texture2D<float> HiZ : register(t2);
// x and y are the run's first source and dispatch group indices.
StructuredBuffer<uint2> SliceTable : register(t3);

// RunGrass resolves each output record against its source instance and group.
RWByteAddressBuffer Compacted : register(u0);
// Each tier's DrawIndexedInstanced arguments store the instance count at byte offset 4.
RWByteAddressBuffer Args : register(u1);

static const uint TierCount = 3;
static const uint ArgsStride = 20;
static const uint TierCulled = TierCount;

// Reserve output once per occupied tier to reduce global atomics.
groupshared uint GroupTierCount[TierCount];
groupshared uint GroupTierBase[TierCount];

float RandFloat(uint bits)
{
	const uint mantissaMask = 0x007FFFFFu;
	const uint one = 0x3F800000u;

	bits &= mantissaMask;
	bits |= one;

	return asfloat(bits) - 1.0;
}

float4 ProjectDirection(float3 v)
{
	return float4(dot(CameraViewProj[0].xyz, v), dot(CameraViewProj[1].xyz, v), dot(CameraViewProj[2].xyz, v), dot(CameraViewProj[3].xyz, v));
}

// Invalid clip W must not occlude grass.
float HiZViewDepth(float ndcDepth)
{
	const float w = NDCDepthNumerator / (ndcDepth - NDCDepthAtInfinity);
	return w > 0.0 ? w : 3.402823466e+38;
}

bool OccludedSphere(float3 centerDV, float radius)
{
	const float4 clipC = ProjectDirection(centerDV) + float4(CameraViewProj[0].w, CameraViewProj[1].w, CameraViewProj[2].w, CameraViewProj[3].w);
	const float minW = clipC.w - radius * ProjectionWLength;

	// Keep camera-plane intersections visible. [branch] causes fxc X4000 here.
	if (minW <= 1e-4)
		return false;

	const float3 ndc = clipC.xyz / clipC.w;
	// Bound projected extents using the projection gradient and nearest positive W.
	const float gradientX = length(CameraViewProj[0].xyz - ndc.x * CameraViewProj[3].xyz);
	const float gradientY = length(CameraViewProj[1].xyz - ndc.y * CameraViewProj[3].xyz);
	const float gradientZ = length(CameraViewProj[2].xyz - ndc.z * CameraViewProj[3].xyz);

	const float3 extent = (radius / minW) * float3(gradientX, gradientY, gradientZ);
	const float3 ndcLo = ndc - extent - 1e-5;
	const float3 ndcHi = ndc + extent + 1e-5;

	[branch] if (ndcLo.z <= 0.0) return false;

	const float2 tcLo = saturate(float2(ndcLo.x, -ndcHi.y) * 0.5 + 0.5) * HiZSize;
	const float2 tcHi = saturate(float2(ndcHi.x, -ndcLo.y) * 0.5 + 0.5) * HiZSize;

	// This mip covers the footprint with at most 2x2 texels.
	const float wantLevel = ceil(log2(max(max(tcHi.x - tcLo.x, tcHi.y - tcLo.y), 1.0)));

	[branch] if (wantLevel > HiZMipCount - 1.0) return false;

	const float scale = exp2(wantLevel);
	const int level = (int)wantLevel;
	const int2 dimL = max(int2(ceil(HiZSize / scale)), int2(1, 1));
	const int2 lo = clamp(int2(floor(tcLo / scale)), int2(0, 0), dimL - 1);
	const int2 hi = clamp(int2(floor(tcHi / scale)), int2(0, 0), dimL - 1);
	const float tileMax = max(max(HiZ.Load(int3(lo, level)), HiZ.Load(int3(hi.x, lo.y, level))),
		max(HiZ.Load(int3(lo.x, hi.y, level)), HiZ.Load(int3(hi, level))));

	// View-space bias stays proportional to occluder depth.
	if (minW > HiZViewDepth(tileMax) * (1.0 + OcclusionDepthBias))
		return true;

	// Refining by two mips covers at most 5x5 texels and requires a negative inverse-depth coefficient.
	[branch] if (wantLevel < 2.0 || NDCDepthNumerator >= 0.0) return false;

	// Compare in NDC to avoid a division for each texel.
	const float ndcLimit = NDCDepthAtInfinity + NDCDepthNumerator * (1.0 + OcclusionDepthBias) / minW;
	const int fineLevel = level - 2;
	const float fineScale = scale * 0.25;

	const int2 dimF = max(int2(ceil(HiZSize / fineScale)), int2(1, 1));
	const int2 fineLo = clamp(int2(floor(tcLo / fineScale)), int2(0, 0), dimF - 1);
	const int2 fineHi = clamp(int2(floor(tcHi / fineScale)), int2(0, 0), dimF - 1);

	[loop] for (int y = fineLo.y; y <= fineHi.y; ++y)
	{
		[loop] for (int x = fineLo.x; x <= fineHi.x; ++x)
		{
			if (HiZ.Load(int3(x, y, fineLevel)) >= ndcLimit)
				return false;
		}
	}
	return true;
}

uint CullInstance(uint idx, GrassInstance::CullGroup group, out float2 wind, out float fade, out uint flags
#ifdef GRASS_INLINE_CULL_INPUTS
	, out uint4 packed
#endif
)
{
	wind = 0.0;
	fade = 0.0;
	flags = 0;

	float4 data1, data2, data3, data4;
#ifdef GRASS_INLINE_CULL_INPUTS
	packed = Instances.Load4(idx * GrassInstance::Stride);
	GrassInstance::Decode(packed, data1, data2, data3, data4);
#else
	GrassInstance::Decode(Instances.Load4(idx * GrassInstance::Stride), data1, data2, data3, data4);
#endif

	const float3 world = data1.xyz + group.Origin;

	const float3 dv = world - CameraPos.xyz;
	const float distSq = dot(dv, dv);
	if (distSq > MaxDistSq)
		return TierCulled;

	// Frustum bounds include the mesh offset, scaling and deformation.
	const float sizeVariance = data4.y;
	const float boundsRadius = Bucket.BoundExtent * max(1.0, abs(1.0 + sizeVariance)) + 128.0;

	[unroll] for (uint p = 0; p < 6; ++p)
	{
		if (dot(FrustumPlanes[p].xyz, world) - FrustumPlanes[p].w < -boundsRadius)
			return TierCulled;
	}

	const float dist = sqrt(distSq);

	// Conservatively bound the vertex shader's size variation.
	const float instanceRadius = Bucket.ModelRadius * (1.0 + max(sizeVariance, 0.0));

	// Use view depth to keep projected size consistent across the image.
	const float clipW = dot(CameraViewProj[3].xyz, dv) + CameraViewProj[3].w;
	const float projPx = (instanceRadius * ProjectionWLength / max(clipW, 1e-4)) * ProjScale;

	// Seed from world position so compaction cannot change density or LOD choices.
	const uint2 rand = Random::pcg2d(asuint(world.xy) ^ asuint(world.z));

	const float h = RandFloat(rand.y);
#if defined(GRASS_ADAPTIVE_LOD)
	uint tier = 0;
	// Protect either tier that still uses its configured threshold.
	const float midBand = Bucket.AdaptiveMidPx > MidLODPixelSize ? Bucket.AdaptiveBandPx : MeshLODBandPx;
	const float farBand = Bucket.AdaptiveFarPx > FarLODPixelSize ? Bucket.AdaptiveBandPx : MeshLODBandPx;
	if (Bucket.MidLODEnabled > 0.5 && h < saturate((Bucket.AdaptiveMidPx + midBand * 0.5 - projPx) * (1.0 / max(midBand, 1e-4))))
		tier = 1;
	if (Bucket.FarLODEnabled > 0.5 && h < saturate((Bucket.AdaptiveFarPx + farBand * 0.5 - projPx) * (1.0 / max(farBand, 1e-4))))
		tier = 2;
#else
	const float halfBand = MeshLODBandPx * 0.5;
	const float bandRcp = 1.0 / max(MeshLODBandPx, 1e-4);

	uint tier = 0;
	if (Bucket.MidLODEnabled > 0.5 && h < saturate((MidLODPixelSize + halfBand - projPx) * bandRcp))
		tier = 1;
	if (Bucket.FarLODEnabled > 0.5 && h < saturate((FarLODPixelSize + halfBand - projPx) * bandRcp))
		tier = 2;
#endif

	const float meshCost = tier == 1 ? Bucket.MidLODMeshCost : (tier == 2 ? Bucket.FarLODMeshCost : Bucket.MinPixelScale);
	const float costRamp = saturate((dist - CostBiasStartDist) / max(CostBiasStartDist, 1e-4));

	const float effCostBias = MeshCostBias * costRamp;
	const float dScale = lerp(1.0, tier == 0 ? Bucket.DistScale : rcp(meshCost), effCostBias);
	const float effMaxDistSq = MaxDistSq * dScale * dScale;

	if (distSq > effMaxDistSq)
		return TierCulled;

	const float pxScale = lerp(1.0, meshCost, effCostBias);
	const float effMinPx = MinPixelSize * pxScale;

	if (projPx < effMinPx)
		return TierCulled;

	float lodFade = 1.0;
	const float effFullPx = FullDetailPixelSize * pxScale;

	if (projPx < effFullPx) {
		const float ratio = saturate((effFullPx - projPx) / max(effFullPx - effMinPx, 1e-4));
		const float keep = lerp(1.0, LODMinKeep, ratio);
		const float densityRandom = RandFloat(rand.x);

		// Scale the fade band with density to avoid retaining too many fading instances.
		const float cutoff = keep * (1.0 + LODFadeBand);
		if (densityRandom > cutoff)
			return TierCulled;

		lodFade = saturate((cutoff - densityRandom) / max(keep * LODFadeBand, 1e-4));
	}

	const float maxDist = MaxDist * abs(dScale);
	const float edgeStart = maxDist * EdgeFadeStart;
	const float edgeFade = saturate((maxDist - dist) / max(maxDist - edgeStart, 1e-4));

	const float4 clipOffset = float4(CameraViewProj[0].w, CameraViewProj[1].w, CameraViewProj[2].w, CameraViewProj[3].w);
	const float4 clip = ProjectDirection(dv) + clipOffset;
	const float distFade = 1.0 - saturate((length(clip.xyz) - AlphaParam1) / AlphaParam2);
	const float spawnFade = saturate((FadeNow - group.FadeStart) * FadeInTimeRcp);

	fade = distFade * spawnFade * lodFade * edgeFade;
	if (fade <= InvisibleFadeCull)
		return TierCulled;

	// Match the vertex shader's 9-bit fade and allow for interpolation rounding.
	const float storedFade = round(saturate(fade) * GrassInstance::RecordFadeMask) / GrassInstance::RecordFadeMask;
	if (storedFade < Bucket.AlphaTestRef - 1e-3)
		return TierCulled;

	// Occlusion uses the canopy sphere without frustum deformation padding.
	[branch] if (HiZEnabled > 0.5)
	{
		const float canopyMid = 0.5 * abs(tier == 0 ? Bucket.CanopyHeights.x : (tier == 1 ? Bucket.CanopyHeights.y : Bucket.CanopyHeights.z));
		const float3 canopyOffset = canopyMid * (1.0 + sizeVariance) * float3(data2.z, data3.z, data3.w);

		const float3 occCenter = dv + canopyOffset;
		const float occRadius = Bucket.OcclusionRadius * max(1.0, abs(1.0 + sizeVariance));

		if (OccludedSphere(occCenter, occRadius * OcclusionTightness))
			return TierCulled;
	}

	flags = tier << GrassInstance::FlagTierShift;
	if (distSq < CollisionDistSq)
		flags |= GrassInstance::FlagCollision;

	if (SimpleShadingPixelSize > 0.0 && projPx < SimpleShadingPixelSize)
		flags |= GrassInstance::FlagSimpleShading;

	wind = float2(GrassInstance::WindScalar(data1.xy, Bucket.TimeBase * Bucket.WavePeriod), GrassInstance::WindScalar(data1.xy, Bucket.PrevTimeBase * Bucket.WavePeriod));

	return tier;
}

#ifdef GRASS_SHARED_LOOKUP
static const uint InvalidBucket = 0xffffffffu;
groupshared uint2 SharedGroupLocation;

uint2 ResolveGroup(uint3 groupId)
{
	const uint dispatchIdx = groupId.y * DispatchRowWidth + groupId.x;
	bool activeGroup = dispatchIdx < DispatchGroupCount;
	uint groupIdx = 0;
	uint bucketIndex = InvalidBucket;
	uint groupIndex = 0;

	if (activeGroup) {
		uint first = 0;
		uint last = BucketCount - 1;
		[loop] while (first < last)
		{
			const uint mid = (first + last + 1) >> 1;
			if (Buckets[mid].DispatchStart <= dispatchIdx)
				first = mid;
			else
				last = mid - 1;
		}

		bucketIndex = first;
		Bucket = Buckets[first];
		groupIdx = dispatchIdx - Bucket.DispatchStart;
		activeGroup = groupIdx < Bucket.GroupCount;
	}

	if (activeGroup) {
		uint lo = 0;
		uint hi = Bucket.SliceCount - 1;
		[loop] while (lo < hi)
		{
			const uint mid = (lo + hi + 1) >> 1;
			if (SliceTable[Bucket.SliceTableOffset + mid].y <= groupIdx)
				lo = mid;
			else
				hi = mid - 1;
		}

		const uint2 run = SliceTable[Bucket.SliceTableOffset + lo];
		groupIndex = run.x + (groupIdx - run.y);
	}
	return uint2(activeGroup ? bucketIndex : InvalidBucket, groupIndex);
}
#endif

[numthreads(64, 1, 1)] void main(uint3 groupId : SV_GroupID, uint threadIdx : SV_GroupIndex) {
	if (threadIdx < TierCount)
		GroupTierCount[threadIdx] = 0;

#ifdef GRASS_SHARED_LOOKUP
	if (threadIdx == 0)
		SharedGroupLocation = ResolveGroup(groupId);
#endif
	GroupMemoryBarrierWithGroupSync();

	uint tier = TierCulled;
	uint groupIndex = 0;
	float2 wind = 0.0;
	float fade = 0.0;
	uint flags = 0;
#ifdef GRASS_INLINE_CULL_INPUTS
	uint4 packed = 0;
#endif

	GrassInstance::CullGroup group = (GrassInstance::CullGroup)0;
#ifdef GRASS_SHARED_LOOKUP
	const uint2 location = SharedGroupLocation;
	const bool activeGroup = location.x != InvalidBucket;
	if (activeGroup) {
		Bucket = Buckets[location.x];
		groupIndex = location.y;
		group = Groups[Bucket.GroupBase + groupIndex];
	}
#else
	const uint dispatchIdx = groupId.y * DispatchRowWidth + groupId.x;
	bool activeGroup = dispatchIdx < DispatchGroupCount;
	uint groupIdx = 0;

	if (activeGroup) {
		uint first = 0;
		uint last = BucketCount - 1;
		[loop] while (first < last)
		{
			const uint mid = (first + last + 1) >> 1;
			if (Buckets[mid].DispatchStart <= dispatchIdx)
				first = mid;
			else
				last = mid - 1;
		}

		Bucket = Buckets[first];
		groupIdx = dispatchIdx - Bucket.DispatchStart;
		activeGroup = groupIdx < Bucket.GroupCount;
	}

	if (activeGroup) {
		uint lo = 0;
		uint hi = Bucket.SliceCount - 1;
		[loop] while (lo < hi)
		{
			const uint mid = (lo + hi + 1) >> 1;
			if (SliceTable[Bucket.SliceTableOffset + mid].y <= groupIdx)
				lo = mid;
			else
				hi = mid - 1;
		}

		const uint2 run = SliceTable[Bucket.SliceTableOffset + lo];
		groupIndex = run.x + (groupIdx - run.y);
		group = Groups[Bucket.GroupBase + groupIndex];
	}

#endif

	if (activeGroup && threadIdx < group.Count)
		tier = CullInstance(group.SourceStart + threadIdx, group, wind, fade, flags
#ifdef GRASS_INLINE_CULL_INPUTS
			, packed
#endif
		);

	uint localSlot = 0;
	if (tier != TierCulled)
		InterlockedAdd(GroupTierCount[tier], 1, localSlot);

	GroupMemoryBarrierWithGroupSync();

	if (threadIdx < TierCount && GroupTierCount[threadIdx] != 0) {
		uint base;
		Args.InterlockedAdd(Bucket.ArgsOffset + threadIdx * ArgsStride + 4, GroupTierCount[threadIdx], base);
		GroupTierBase[threadIdx] = base;
	}

	GroupMemoryBarrierWithGroupSync();

	if (tier == TierCulled)
		return;

	const uint slot = Bucket.OutputOffset + tier * Bucket.TierStride + GroupTierBase[tier] + localSlot;
	// Instance indices are absolute, while group indices are relative to the bucket.
	const uint sourceIndex = group.SourceStart + threadIdx;
	const uint4 record = uint4(sourceIndex, GrassInstance::PackRecord(groupIndex, fade, flags), asuint(wind));
#ifdef GRASS_INLINE_CULL_INPUTS
	const uint recordAddress = slot * GrassInstance::RecordStride;
	Compacted.Store4(recordAddress, record);
	[branch] if (InlineCullInputs) {
		Compacted.Store4(recordAddress + GrassInstance::InlinePackedOffset, packed);
		Compacted.Store4(recordAddress + GrassInstance::InlineOriginOffset, uint4(asuint(group.Origin), 0));
	}
#else
	Compacted.Store4(slot * GrassInstance::RecordStride, record);
#endif
}

#if defined(GRASS_DEPTH_ORDER)
// Optional entry point after GrassCullingCS. Dispatch (buckets, 3, blocks).
// All inputs are read-only here, including the argument and compacted UAVs.
RWByteAddressBuffer DepthRecords : register(u2);
static const uint DepthBlockSize = 4096;
static const uint DepthBinCount = 64;
static const uint DepthThreads = 256;
groupshared uint DepthSlot[DepthBlockSize];
groupshared uint DepthHistogram[DepthBinCount];
groupshared uint DepthCount;

#if defined(GRASS_WIDE_ORDER)
RWByteAddressBuffer DepthBlocks : register(u3);

uint DepthAddress(uint bucket, uint tier, uint block, uint bin)
{
	return (((block * BucketCount + bucket) * TierCount + tier) * DepthBinCount + bin) * 4;
}
#endif

[numthreads(256, 1, 1)]
void DepthOrder(uint3 id : SV_GroupID, uint threadIdx : SV_GroupIndex)
{
	if (id.x >= BucketCount || id.y >= TierCount)
		return;

	const CullBucket b = Buckets[id.x];
	const uint first = id.z * DepthBlockSize;
	if (threadIdx == 0)
		DepthCount = Args.Load(b.ArgsOffset + id.y * ArgsStride + 4);
	if (threadIdx < DepthBinCount)
		DepthHistogram[threadIdx] = 0;
	GroupMemoryBarrierWithGroupSync();
	const uint count = DepthCount;
#if defined(GRASS_WIDE_COUNTS)
	if (count <= DepthBlockSize)
		return;
#endif
	if (first >= count)
		return;

	const uint start = b.OutputOffset + id.y * b.TierStride + first;
	const uint n = min(count - first, DepthBlockSize);
	[loop] for (uint j = threadIdx; j < n; j += DepthThreads) {
		const uint2 record = Compacted.Load2((start + j) * GrassInstance::RecordStride);
		const float3 origin = Groups[b.GroupBase + (record.y & GrassInstance::RecordGroupMask)].Origin;
		const uint2 raw = Instances.Load2(record.x * GrassInstance::Stride);
		const float3 position = float3(f16tof32(raw.x), f16tof32(raw.x >> 16), f16tof32(raw.y)) + origin;
		const float depth = dot(CameraViewProj[3].xyz, position - CameraPos.xyz) + CameraViewProj[3].w;
		const uint bin = min((uint)(saturate(depth / 12288.0) * DepthBinCount), DepthBinCount - 1);
		uint slot;
		InterlockedAdd(DepthHistogram[bin], 1, slot);
#if !defined(GRASS_WIDE_COUNTS)
		DepthSlot[j] = (bin << 16) | slot;
#endif
	}
	GroupMemoryBarrierWithGroupSync();

#if defined(GRASS_WIDE_COUNTS)
	// First dispatch. Never depend on block execution order or previous data.
	if (threadIdx < DepthBinCount)
		DepthBlocks.Store(DepthAddress(id.x, id.y, id.z, threadIdx), DepthHistogram[threadIdx]);
#else
	uint earlier = 0;
#if defined(GRASS_WIDE_ORDER)
	// Second dispatch. Sum the histograms from all populated blocks in
	// this tier only. Retain the previous block order within each bin.
	const uint blocks = (count + DepthBlockSize - 1) / DepthBlockSize;
	if (blocks > 1 && threadIdx < DepthBinCount) {
		uint total = 0;
		[loop] for (uint block = 0; block < blocks; ++block) {
			const uint size = DepthBlocks.Load(DepthAddress(id.x, id.y, block, threadIdx));
			if (block < id.z)
				earlier += size;
			total += size;
		}
		DepthHistogram[threadIdx] = total;
	}
	GroupMemoryBarrierWithGroupSync();
#endif

	// Never rely on wave size or on the order in which the thread groups run.
	uint prefix = 0;
	if (threadIdx < DepthBinCount) {
		[loop] for (uint i = 0; i < threadIdx; ++i)
			prefix += DepthHistogram[i];
	}
	GroupMemoryBarrierWithGroupSync();
	if (threadIdx < DepthBinCount)
		DepthHistogram[threadIdx] = prefix + earlier;
	GroupMemoryBarrierWithGroupSync();

#if defined(GRASS_WIDE_ORDER)
	const uint outputBase = start - first;
#else
	const uint outputBase = start;
#endif
	[loop] for (uint k = threadIdx; k < n; k += DepthThreads) {
		const uint slot = DepthSlot[k];
		const uint dest = DepthHistogram[slot >> 16] + (slot & 0xFFFF);
#ifdef GRASS_INLINE_CULL_INPUTS
		const uint source = (start + k) * GrassInstance::RecordStride;
		const uint target = (outputBase + dest) * GrassInstance::RecordStride;
		DepthRecords.Store4(target, Compacted.Load4(source));
		[branch] if (InlineCullInputs) {
			DepthRecords.Store4(target + GrassInstance::InlinePackedOffset, Compacted.Load4(source + GrassInstance::InlinePackedOffset));
			DepthRecords.Store4(target + GrassInstance::InlineOriginOffset, Compacted.Load4(source + GrassInstance::InlineOriginOffset));
		}
#else
		const uint4 record = Compacted.Load4((start + k) * GrassInstance::RecordStride);
		DepthRecords.Store4((outputBase + dest) * GrassInstance::RecordStride, record);
#endif
	}
#endif
}
#endif
