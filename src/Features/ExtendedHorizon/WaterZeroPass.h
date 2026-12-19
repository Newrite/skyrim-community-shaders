#pragma once

#include <d3d11_1.h>
#include <cstddef>
#include <cstdint>
#include <span>

namespace WaterZeroPass
{
	enum class Verdict : uint8_t
	{
		Identity,
		WrongDraw,
		UnverifiedPixelShader,
		UnverifiedVertexShader,
		OtherStageOrStreamOutput,
		Target,
		ColorBlend,
		AlphaBlend,
		DepthWrite,
		StencilWrite
	};

	struct Draw
	{
		uint32_t technique;
		uint32_t pixelDescriptor;
		uint32_t indexCount;
		bool ownedSkirt;
		bool mainWorld;
		// Exclude a scope that relies on hardware query output, for instance an
		// occlusion query that could change subsequent render admission.
		bool queryFree;
	};
	struct Witness
	{
		D3D11_BLEND_DESC blend{};
		D3D11_DEPTH_STENCIL_DESC depthStencil{};
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		UINT stencilReference{};
		UINT sampleMask{};
	};

	// Call at shader creation with the exact blob supplied to Create*Shader.
	// Certification is attached to the D3D object and follows its lifetime.
	bool CertifyPixelShader(ID3D11PixelShader*, std::span<const std::byte>);
	bool CertifyVertexShader(ID3D11VertexShader*, std::span<const std::byte>);
	Verdict Inspect(ID3D11DeviceContext*, const Draw&, Witness* = nullptr);
	const char* Name(Verdict);
}
