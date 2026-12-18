// Standalone per-view selector. Tables are immutable for a scene revision.
// The caller supplies one LOD history buffer per view/cascade, zero-initialized,
// and a packet-local R16 atlas containing original and alternative index sets.
// Only an already validated visible list can set authorized=1. A bad metric
// keeps the original range. This stage never grants new visibility.
struct Object
{
	float3 center;
	float radius;  // world units
	float scale;   // local to world
	uint revision;
	uint firstLevel;
	uint levelCount;
	uint approvalMask;
	uint originalIndex;
	uint originalCount;
	int baseVertex;
	uint authorized;
	uint3 padding;
};

struct Level
{
	uint passes;
	float error;
	uint firstIndex;
	uint indexCount;
};

cbuffer View : register(b0)
{
	row_major float4x4 WorldToClip;
	float3 WorldOrigin;
	float Tolerance;
	float2 Viewport;
	uint ObjectCount;
	uint LevelCount;
	uint PassKind;     // 1 shadow, 2 reflection
	uint ViewRevision; // reset history on cut, projection mode or atlas change
	uint IndexCapacity;
	uint Padding;
};

StructuredBuffer<Object> Objects : register(t0);
StructuredBuffer<Level> Levels : register(t1);
RWStructuredBuffer<uint4> History : register(u0);
RWByteAddressBuffer Arguments : register(u1);

bool Finite(float value)
{
	return (asuint(value) & 0x7f800000) != 0x7f800000;
}

// Bound the xy projection Jacobian over a sphere in homogeneous coordinates.
// For orthographic shadow projections w is constant, giving exact scale.
float PixelsPerUnit(Object obj)
{
	const float3 cameraSpace = obj.center - WorldOrigin;
	const float4 clip = mul(float4(cameraSpace, 1), WorldToClip);
	const float3 gx = float3(WorldToClip[0][0], WorldToClip[1][0], WorldToClip[2][0]);
	const float3 gy = float3(WorldToClip[0][1], WorldToClip[1][1], WorldToClip[2][1]);
	const float3 gz = float3(WorldToClip[0][2], WorldToClip[1][2], WorldToClip[2][2]);
	const float3 gw = float3(WorldToClip[0][3], WorldToClip[1][3], WorldToClip[2][3]);
	const float spread = length(gw) * obj.radius;
	const float minW = clip.w - spread;
	if (!(minW > 1e-4) || !(obj.radius > 0) || !(obj.scale > 0) ||
		!(clip.z > obj.radius * length(gz)) || !(clip.w-clip.z > obj.radius * length(gw-gz)) ||
		any((asuint(clip) & 0x7f800000) == 0x7f800000) || !Finite(obj.radius) || !Finite(obj.scale) ||
		!Finite(Viewport.x) || !Finite(Viewport.y) || any(Viewport <= 0))
		return 0;
	const float3 u = (gx - gw * (clip.x / clip.w)) * (0.5 * Viewport.x);
	const float3 v = (gy - gw * (clip.y / clip.w)) * (0.5 * Viewport.y);
	const float a = dot(u, u);
	const float b = dot(u, v);
	const float d = dot(v, v);
	const float maxSingular = sqrt(0.5 * (a + d + length(float2(a - d, 2*b))));
	return maxSingular * (1 + spread / minW) / minW * obj.scale;
}

bool InRange(uint first, uint count)
{
	return count > 0 && count % 3 == 0 && count <= IndexCapacity && first <= IndexCapacity - count;
}

[numthreads(64, 1, 1)]
void SelectViewLOD(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= ObjectCount)
		return;
	const Object obj = Objects[id.x];
	uint selected = 0;
	uint count = obj.originalCount;
	uint first = obj.originalIndex;
	const bool native = obj.authorized == 1 && InRange(first, count);
	const float projected = PixelsPerUnit(obj);
	if (native && ViewRevision && obj.revision && (PassKind == 1 || PassKind == 2) &&
		projected > 0 && Finite(projected) && Tolerance > 0 && Finite(Tolerance) &&
		obj.levelCount <= 8 && obj.levelCount <= LevelCount && obj.firstLevel <= LevelCount - obj.levelCount)
	{
		const uint4 history = History[id.x];
		uint previous = 0;
		if (history.x == obj.revision && history.y == ViewRevision && history.z == PassKind &&
			history.w > 0 && history.w <= obj.levelCount)
		{
			const uint k = history.w - 1;
			const Level last = Levels[obj.firstLevel + k];
			if ((last.passes & PassKind) && (obj.approvalMask & (1u << k)))
				previous = history.w;
		}
		[loop] for (uint level = obj.levelCount; level > 0; --level)
		{
			const Level range = Levels[obj.firstLevel + level - 1];
			if ((range.passes & PassKind) && (obj.approvalMask & (1u << (level - 1))) &&
				Finite(range.error) && range.error > 0 && range.indexCount < obj.originalCount &&
				InRange(range.firstIndex, range.indexCount) &&
				range.error * projected <= Tolerance * (level > previous ? 0.8 : 1.0))
			{
				selected = level;
				first = range.firstIndex;
				count = range.indexCount;
				break;
			}
		}
	}
	History[id.x] = uint4(obj.revision, ViewRevision, PassKind, selected);
	uint address = id.x * 20;
	Arguments.Store4(address, native ? uint4(count, 1, first, asuint(obj.baseVertex)) : uint4(0,0,0,0));
	Arguments.Store(address + 16, 0);
}
