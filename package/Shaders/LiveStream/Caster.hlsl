// The same two matrices used by the position-only CS Utility vertex shader.
cbuffer Geometry : register(b0)
{
	row_major float4x4 World : packoffset(c1);
};
cbuffer View : register(b1)
{
	row_major float4x4 ViewProjection : packoffset(c8);
};

struct Instance
{
	row_major float4x4 ClipFromLocal;
};

RWStructuredBuffer<Instance> Captured : register(u0);

[numthreads(1, 1, 1)]
void Capture(uint3 thread : SV_DispatchThreadID)
{
	precise float4x4 transform = mul(ViewProjection, World);
	Captured[thread.x].ClipFromLocal = transform;
}

StructuredBuffer<Instance> Instances : register(t0);

float4 Project(float4 position : POSITION0, uint index : SV_InstanceID) : SV_Position
{
	return mul(Instances[index].ClipFromLocal, float4(position.xyz, 1.0));
}

float4 ProjectClamped(float4 position : POSITION0, uint index : SV_InstanceID) : SV_Position
{
	float4 clip = Project(position, index);
	clip.z = max(clip.z, 0.0);
	return clip;
}
