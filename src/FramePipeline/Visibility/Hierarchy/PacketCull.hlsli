#ifndef FRAME_PIPELINE_PACKET_CULL_HLSLI
#define FRAME_PIPELINE_PACKET_CULL_HLSLI

struct PacketRoot
{
	float3 low;
	uint first;
	float3 high;
	uint count;
	float3 mass;
	uint ready;
};

StructuredBuffer<PacketRoot> PacketRoots : register(t2);

bool PacketRootOutside(uint packet, uint4 range)
{
	uint elements, stride;
	PacketRoots.GetDimensions(elements, stride);
	if (packet >= elements || stride != 48u)
		return false;
	const PacketRoot root = PacketRoots[packet];
	if (root.ready != 1u || root.first != range.x || root.count != range.y ||
		!VisibilityNormal(float4(root.low, 0.0f)) || !VisibilityNormal(float4(root.high, 0.0f)) ||
		!VisibilityNormal(float4(root.mass, 0.0f)) || any(root.low > root.high) ||
		any(root.mass < max(abs(root.low), abs(root.high))) ||
		!VisibilityNormal(CameraRow0) || !VisibilityNormal(CameraRow1) ||
		!VisibilityNormal(CameraRow2) || !VisibilityNormal(CameraRow3))
		return false;

	// Absolute native World-products cover rounding in the actual composed VS matrix,
	// even when signed terms cancel to a small world-space endpoint in this root.
	const float4 m = float4(root.mass, 1.0f);
	const float wm = dot(abs(CameraRow3), m);
	if (!VisibilityNegative(-CameraRow3, root.low, root.high, wm))
		return false;

	precise float4 guarded = VisibilityGuard * CameraRow3;
	const float xm = dot(abs(CameraRow0), m);
	[branch] if (VisibilityFlags & VisibilitySide) {
		if (VisibilityNegative(guarded + CameraRow0, root.low, root.high, VisibilityGuard * wm + xm) ||
			VisibilityNegative(guarded - CameraRow0, root.low, root.high, VisibilityGuard * wm + xm))
			return true;
	}
	const float ym = dot(abs(CameraRow1), m);
	[branch] if (VisibilityFlags & VisibilitySide) {
		if (VisibilityNegative(guarded + CameraRow1, root.low, root.high, VisibilityGuard * wm + ym) ||
			VisibilityNegative(guarded - CameraRow1, root.low, root.high, VisibilityGuard * wm + ym))
			return true;
	}
	[branch] if (VisibilityFlags & VisibilityDepth) {
		const float zm = dot(abs(CameraRow2), m);
		precise float4 farPlane = CameraRow2 - CameraRow3;
		if (!VisibilityNegative(-CameraRow2, root.low, root.high, zm) ||
			!VisibilityNegative(farPlane, root.low, root.high, zm + wm))
			return false;
		return VisibilityOcclusion(VisibilityInterval(CameraRow0, root.low, root.high, xm),
			VisibilityInterval(CameraRow1, root.low, root.high, ym), VisibilityInterval(CameraRow2, root.low, root.high, zm),
			VisibilityInterval(CameraRow3, root.low, root.high, wm),
			VisibilityInterval(farPlane, root.low, root.high, zm + wm));
	}
	return false;
}

#if defined(FRAME_PACKET_ROOT_LANE0)
groupshared uint PacketRootHidden;
#endif

bool RejectPacketRoot(uint packet, uint4 range, uint lane)
{
	if ((VisibilityFlags & (VisibilitySide | VisibilityDepth)) == 0u || range.y < 8u || range.y > 32u ||
		range.x >= InstanceCount || range.y > InstanceCount - range.x)
		return false;
#if defined(FRAME_PACKET_ROOT_LANE0)
	if (lane == 0u)
		PacketRootHidden = uint(PacketRootOutside(packet, range));
	GroupMemoryBarrierWithGroupSync();
	return PacketRootHidden != 0u;
#else
	// All inputs are packet-uniform. Every lane obtains the same conclusion without
	// subgroup extensions or any new synchronizing barrier on a surviving packet.
	return PacketRootOutside(packet, range);
#endif
}

#endif
