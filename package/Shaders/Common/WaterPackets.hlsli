#ifndef EXTENDED_HORIZON_WATER_PACKETS_HLSLI
#define EXTENDED_HORIZON_WATER_PACKETS_HLSLI

struct WaterPacketTile
{
	float4 World[4];
	float4 PreviousWorld[4];
	float4 WorldViewProjection[4];
	float4 TextureProjection[4];
	float4 ObjectUV;
	float4 CellTexCoord;
};
StructuredBuffer<WaterPacketTile> WaterPacketTiles : register(t107);
#if defined(VSHADER)
StructuredBuffer<uint> WaterPacketOrder : register(t108);
#endif

#endif
