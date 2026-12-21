#include "Utility.hlsli"

StructuredBuffer<float3> Positions : register(t61);
StructuredBuffer<uint4> Instances : register(t62);

// Tagged indices are valid R32 IA inputs. A single IB carries both draw forms.
float4 TaggedDepth(uint vertexID : SV_VertexID) : SV_Position
{
	uint4 instance = Instances[vertexID >> 16];
	uint local = vertexID & 65535u;
	return ClipPosition(Positions[instance.x + local], instance.y);
}
