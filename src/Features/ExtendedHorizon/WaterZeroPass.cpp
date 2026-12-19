#include "WaterZeroPass.h"

#include <array>
#include <cstring>
#include <d3d11shader.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace WaterZeroPass
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		constexpr GUID PixelProof{ 0xe7d714b3, 0x7d7a, 0x4ab8, { 0x82, 0x18, 0xa2, 0xe3, 0x63, 0x6f, 0xfb, 0x90 } };
		constexpr GUID VertexProof{ 0xc06dc50a, 0xef06, 0x4b3b, { 0x9d, 0x53, 0xcf, 0x62, 0x69, 0x81, 0x02, 0x4b } };
		constexpr uint32_t Proof = 1;
		constexpr uint32_t SHEX = 0x58454853;
		constexpr uint32_t SHDR = 0x52444853;
		// ps_5_0, dcl_globalFlags, dcl_output, mov o0,(0,0,0,1), ret.
		constexpr std::array<uint32_t, 15> ConstantZeroRGB{
			0x00000050, 0x0000000f, 0x0100086a,
			0x03000065, 0x001020f2, 0x00000000,
			0x08000036, 0x001020f2, 0x00000000, 0x00004002,
			0, 0, 0, 0x3f800000,
			0x0100003e
		};

		uint32_t Word(std::span<const std::byte> bytes, size_t offset)
		{
			uint32_t result;
			std::memcpy(&result, bytes.data() + offset, sizeof(result));
			return result;
		}

		bool ConstantPixel(std::span<const std::byte> bytes)
		{
			if (bytes.size() < 32 || std::memcmp(bytes.data(), "DXBC", 4) != 0 ||
				Word(bytes, 24) != bytes.size())
				return false;
			const uint32_t chunks = Word(bytes, 28);
			if (chunks > (bytes.size() - 32) / sizeof(uint32_t))
				return false;
			bool found = false;
			for (uint32_t i = 0; i < chunks; ++i) {
				const size_t offset = Word(bytes, 32 + i * sizeof(uint32_t));
				if (offset > bytes.size() - 8)
					return false;
				const uint32_t id = Word(bytes, offset);
				const uint32_t length = Word(bytes, offset + 4);
				if (length > bytes.size() - offset - 8)
					return false;
				if (id != SHEX && id != SHDR)
					continue;
				if (found || length != sizeof(ConstantZeroRGB) ||
					std::memcmp(bytes.data() + offset + 8, ConstantZeroRGB.data(), sizeof(ConstantZeroRGB)) != 0)
					return false;
				found = true;
			}
			return found;
		}

		bool Marked(ID3D11DeviceChild* shader, const GUID& key)
		{
			uint32_t value{};
			UINT size = sizeof(value);
			return shader && SUCCEEDED(shader->GetPrivateData(key, &size, &value)) &&
			       size == sizeof(value) && value == Proof;
		}

		bool KeepStencil(const D3D11_DEPTH_STENCILOP_DESC& state)
		{
			return state.StencilFailOp == D3D11_STENCIL_OP_KEEP &&
			       state.StencilDepthFailOp == D3D11_STENCIL_OP_KEEP &&
			       state.StencilPassOp == D3D11_STENCIL_OP_KEEP;
		}
	}

	bool CertifyPixelShader(ID3D11PixelShader* shader, std::span<const std::byte> bytes)
	{
		return shader && ConstantPixel(bytes) && SUCCEEDED(shader->SetPrivateData(PixelProof, sizeof(Proof), &Proof));
	}

	const char* Name(Verdict result)
	{
		switch (result) {
		case Verdict::Identity: return "identity";
		case Verdict::WrongDraw: return "wrongDraw";
		case Verdict::UnverifiedPixelShader: return "pixelShader";
		case Verdict::UnverifiedVertexShader: return "vertexShader";
		case Verdict::OtherStageOrStreamOutput: return "otherStageOrStreamOutput";
		case Verdict::Target: return "target";
		case Verdict::ColorBlend: return "colorBlend";
		case Verdict::AlphaBlend: return "alphaBlend";
		case Verdict::DepthWrite: return "depthWrite";
		case Verdict::StencilWrite: return "stencilWrite";
		}
		return "unknown";
	}

	bool CertifyVertexShader(ID3D11VertexShader* shader, std::span<const std::byte> bytes)
	{
		ComPtr<ID3D11ShaderReflection> reflection;
		if (!shader || FAILED(D3DReflect(bytes.data(), bytes.size(), __uuidof(ID3D11ShaderReflection),
				reinterpret_cast<void**>(reflection.GetAddressOf()))))
			return false;
		D3D11_SHADER_DESC desc{};
		if (FAILED(reflection->GetDesc(&desc)))
			return false;
		for (UINT i = 0; i < desc.BoundResources; ++i) {
			D3D11_SHADER_INPUT_BIND_DESC binding{};
			if (FAILED(reflection->GetResourceBindingDesc(i, &binding)))
				return false;
			switch (binding.Type) {
			case D3D_SIT_CBUFFER:
			case D3D_SIT_TBUFFER:
			case D3D_SIT_TEXTURE:
			case D3D_SIT_SAMPLER:
			case D3D_SIT_STRUCTURED:
			case D3D_SIT_BYTEADDRESS:
				break;
			default:
				return false;
			}
		}
		return SUCCEEDED(shader->SetPrivateData(VertexProof, sizeof(Proof), &Proof));
	}

	Verdict Inspect(ID3D11DeviceContext* context, const Draw& draw, Witness* witness)
	{
		if (!context || draw.technique != 0x5C003073 || draw.pixelDescriptor != 0x3002 ||
			draw.indexCount != 6 || !draw.ownedSkirt || !draw.mainWorld || !draw.queryFree)
			return Verdict::WrongDraw;
		ComPtr<ID3D11PixelShader> ps;
		context->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
		if (!Marked(ps.Get(), PixelProof))
			return Verdict::UnverifiedPixelShader;
		ComPtr<ID3D11VertexShader> vs;
		context->VSGetShader(vs.GetAddressOf(), nullptr, nullptr);
		if (!Marked(vs.Get(), VertexProof))
			return Verdict::UnverifiedVertexShader;

		ComPtr<ID3D11GeometryShader> gs;
		ComPtr<ID3D11HullShader> hs;
		ComPtr<ID3D11DomainShader> ds;
		context->GSGetShader(gs.GetAddressOf(), nullptr, nullptr);
		context->HSGetShader(hs.GetAddressOf(), nullptr, nullptr);
		context->DSGetShader(ds.GetAddressOf(), nullptr, nullptr);
		std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> streams{};
		context->SOGetTargets(static_cast<UINT>(streams.size()), streams.data());
		bool streamOutput = false;
		for (auto* buffer : streams) {
			if (buffer) {
				streamOutput = true;
				buffer->Release();
			}
		}
		if (gs || hs || ds || streamOutput)
			return Verdict::OtherStageOrStreamOutput;
		ComPtr<ID3D11RenderTargetView> target;
		ComPtr<ID3D11DepthStencilView> depth;
		std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
		context->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), depth.GetAddressOf());
		target.Attach(targets[0]);
		bool additional = false;
		for (size_t i = 1; i < targets.size(); ++i) {
			if (targets[i]) {
				targets[i]->Release();
				additional = true;
			}
		}
		if (additional)
			return Verdict::Target;
		D3D11_RENDER_TARGET_VIEW_DESC targetDesc{};
		if (!target)
			return Verdict::Target;
		target->GetDesc(&targetDesc);

		Witness state{};
		state.format = targetDesc.Format;
		ComPtr<ID3D11BlendState> blend;
		ComPtr<ID3D11DepthStencilState> depthStencil;
		float blendFactors[4]{};
		context->OMGetBlendState(blend.GetAddressOf(), blendFactors, &state.sampleMask);
		context->OMGetDepthStencilState(depthStencil.GetAddressOf(), &state.stencilReference);
		if (blend)
			blend->GetDesc(&state.blend);
		if (depthStencil)
			depthStencil->GetDesc(&state.depthStencil);
		if (witness)
			*witness = state;
		const bool validFormat = state.format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
		                         state.format == DXGI_FORMAT_R11G11B10_FLOAT;
		if (!validFormat)
			return Verdict::Target;

		if (depth) {
			if (!depthStencil ||
				(state.depthStencil.DepthEnable && state.depthStencil.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ZERO))
				return Verdict::DepthWrite;
			if (state.depthStencil.StencilEnable && state.depthStencil.StencilWriteMask &&
				(!KeepStencil(state.depthStencil.FrontFace) || !KeepStencil(state.depthStencil.BackFace)))
				return Verdict::StencilWrite;
		}
		const auto& targetBlend = state.blend.RenderTarget[0];
		if (!blend)
			return Verdict::ColorBlend;
		ComPtr<ID3D11BlendState1> blend1;
		if (SUCCEEDED(blend.As(&blend1))) {
			D3D11_BLEND_DESC1 desc1{};
			blend1->GetDesc1(&desc1);
			if (desc1.RenderTarget[0].LogicOpEnable)
				return Verdict::ColorBlend;
		}
		const auto rgb = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		if ((targetBlend.RenderTargetWriteMask & rgb) &&
			(!targetBlend.BlendEnable || targetBlend.BlendOp != D3D11_BLEND_OP_ADD ||
			 targetBlend.DestBlend != D3D11_BLEND_ONE ||
			 (targetBlend.SrcBlend != D3D11_BLEND_ZERO && targetBlend.SrcBlend != D3D11_BLEND_ONE &&
			  targetBlend.SrcBlend != D3D11_BLEND_SRC_ALPHA)))
			return Verdict::ColorBlend;
		if (state.format == DXGI_FORMAT_R16G16B16A16_FLOAT &&
			(targetBlend.RenderTargetWriteMask & D3D11_COLOR_WRITE_ENABLE_ALPHA) &&
			(!targetBlend.BlendEnable || targetBlend.BlendOpAlpha != D3D11_BLEND_OP_ADD ||
			 targetBlend.SrcBlendAlpha != D3D11_BLEND_ZERO || targetBlend.DestBlendAlpha != D3D11_BLEND_ONE))
			return Verdict::AlphaBlend;
		return Verdict::Identity;
	}
}
