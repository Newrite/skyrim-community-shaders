#include "Common/GrassInstance.hlsli"

cbuffer RotationDispatch : register(b13)
{
	uint SourceFirst;
	uint SourceCount;
	uint2 Padding;
};

ByteAddressBuffer PackedInstances : register(t114);
RWByteAddressBuffer DecodedRotation : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 dispatchID : SV_DispatchThreadID)
{
	if (dispatchID.x >= SourceCount)
		return;
	const uint source = SourceFirst + dispatchID.x;
	const uint address = source * 48;
	const uint4 packed = PackedInstances.Load4(source * GrassInstance::Stride);
	float4 data1, data2, data3, data4;
	GrassInstance::Decode(packed, data1, data2, data3, data4);
	DecodedRotation.Store4(address, asuint(data2));
	DecodedRotation.Store4(address + 16, asuint(data3));
	DecodedRotation.Store4(address + 32, uint4(asuint(data4.x), packed.z, packed.w & 0x7FFF, 0x47524431));
}
