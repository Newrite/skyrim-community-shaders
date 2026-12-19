#pragma once

#include <d3d11.h>
#include <wrl/client.h>
#include <array>
#include <cstdint>
#include <cstring>

namespace WaterProof
{
	using Microsoft::WRL::ComPtr;
	using Context = ID3D11DeviceContext;
	using RTV = ID3D11RenderTargetView;
	using DSV = ID3D11DepthStencilView;
	using Texture = ID3D11Texture2D;

	struct Counts
	{
		std::array<uint32_t, 9> format{}, written{}, different{}, tested{};
		uint32_t width{}, height{}, layers{}, failures{}, compared{};
	};

	struct Layer
	{
		ComPtr<Texture> original, scratch, before, native, packet;
		uint32_t width{}, height{}, bytes{}, valid{};

		bool Copy(ID3D11Device* device, Context* ctx, ID3D11View* view, bool depth, uint32_t& format, uint64_t& total)
		{
			ComPtr<ID3D11Resource> src;
			view->GetResource(src.GetAddressOf());
			if (!src || FAILED(src.As(&original)))
				return false;
			D3D11_TEXTURE2D_DESC desc{};
			original->GetDesc(&desc);
			width = desc.Width;
			height = desc.Height;
			if (width > 4096 || height > 2304 || desc.MipLevels != 1 || desc.ArraySize != 1 ||
				desc.SampleDesc.Count != 1 || desc.Usage != D3D11_USAGE_DEFAULT)
				return false;
			format = static_cast<uint32_t>(desc.Format);
			switch (desc.Format) {
			case DXGI_FORMAT_R8_UNORM:
			case DXGI_FORMAT_R8_UINT: bytes = valid = 1; break;
			case DXGI_FORMAT_R8G8_UNORM:
			case DXGI_FORMAT_R16_TYPELESS:
			case DXGI_FORMAT_R16_FLOAT:
			case DXGI_FORMAT_R16_UNORM: bytes = valid = 2; break;
			case DXGI_FORMAT_R11G11B10_FLOAT:
			case DXGI_FORMAT_R10G10B10A2_UNORM:
			case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_R16G16_FLOAT:
			case DXGI_FORMAT_R16G16_UNORM:
			case DXGI_FORMAT_R16G16_SNORM:
			case DXGI_FORMAT_R24G8_TYPELESS:
			case DXGI_FORMAT_D24_UNORM_S8_UINT:
			case DXGI_FORMAT_D32_FLOAT:
			case DXGI_FORMAT_R32_TYPELESS:
			case DXGI_FORMAT_R32_UINT:
			case DXGI_FORMAT_R32_FLOAT: bytes = valid = 4; break;
			case DXGI_FORMAT_R16G16B16A16_FLOAT:
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			case DXGI_FORMAT_R16G16B16A16_UNORM:
			case DXGI_FORMAT_R32G32_FLOAT: bytes = valid = 8; break;
			case DXGI_FORMAT_R32G8X24_TYPELESS:
			case DXGI_FORMAT_D32_FLOAT_S8X24_UINT: bytes = 8; valid = 5; break;
			case DXGI_FORMAT_R32G32B32A32_FLOAT: bytes = valid = 16; break;
			default: return false;
			}
			total += uint64_t{ 4 } * width * height * bytes;
			if (total > 448ull * 1024 * 1024)
				return false;
			desc.MiscFlags = 0;
			desc.CPUAccessFlags = 0;
			desc.BindFlags = depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, scratch.GetAddressOf())))
				return false;
			desc.Usage = D3D11_USAGE_STAGING;
			desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			desc.BindFlags = 0;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, before.GetAddressOf())) ||
				FAILED(device->CreateTexture2D(&desc, nullptr, native.GetAddressOf())) ||
				FAILED(device->CreateTexture2D(&desc, nullptr, packet.GetAddressOf())))
				return false;
			ctx->CopyResource(scratch.Get(), original.Get());
			ctx->CopyResource(before.Get(), original.Get());
			return true;
		}

		struct Map
		{
			Context* ctx;
			Texture* tex;
			D3D11_MAPPED_SUBRESOURCE data{};
			Map(Context* c, Texture* t) : ctx(c), tex(t)
			{
				if (FAILED(ctx->Map(tex, 0, D3D11_MAP_READ, 0, &data)))
					data.pData = nullptr;
			}
			~Map() { if (data.pData) ctx->Unmap(tex, 0); }
			const uint8_t* Row(uint32_t y) const { return static_cast<const uint8_t*>(data.pData) + y * data.RowPitch; }
		};
		bool Compare(Context* ctx, Counts& result, size_t i)
		{
			Map a(ctx, before.Get()), b(ctx, native.Get()), c(ctx, packet.Get());
			if (!a.data.pData || !b.data.pData || !c.data.pData)
				return false;
			for (uint32_t y = 0; y < height; ++y) {
				const auto *one = a.Row(y), *two = b.Row(y), *three = c.Row(y);
				if (!std::memcmp(one, two, width * bytes) && !std::memcmp(two, three, width * bytes))
					continue;
				for (uint32_t off = 0; off < width * bytes; off += bytes) {
					result.written[i] += std::memcmp(one + off, two + off, valid) != 0;
					result.tested[i] += std::memcmp(one + off, three + off, valid) != 0;
					result.different[i] += std::memcmp(two + off, three + off, valid) != 0;
				}
			}
			++result.compared;
			return true;
		}
	};

	// Only the diagnostic draw sees the scratch outputs. Never write into a
	// game texture. Forward each native call once with its original targets.
	struct Targets
	{
		std::array<Layer, 9> layers{};
		std::array<ComPtr<RTV>, 8> views{};
		ComPtr<DSV> dsv;
		uint32_t count{};

		bool Init(ID3D11Device* dev, Context* ctx, const std::array<RTV*, 8>& targets, DSV* depth, Counts& result)
		{
			uint64_t bytes{};
			if (!targets[0])
				return false;
			for (size_t i = 0; i < targets.size(); ++i) {
				if (!targets[i])
					continue;
				D3D11_RENDER_TARGET_VIEW_DESC desc{};
				targets[i]->GetDesc(&desc);
				if (desc.ViewDimension != D3D11_RTV_DIMENSION_TEXTURE2D || desc.Texture2D.MipSlice != 0 ||
					!layers[i].Copy(dev, ctx, targets[i], false, result.format[i], bytes) ||
					FAILED(dev->CreateRenderTargetView(layers[i].scratch.Get(), &desc, views[i].GetAddressOf())))
					return false;
				count = static_cast<uint32_t>(i) + 1;
				++result.layers;
			}
			result.width = layers[0].width;
			result.height = layers[0].height;
			if (depth) {
				D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
				depth->GetDesc(&desc);
				if (desc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || desc.Texture2D.MipSlice != 0 ||
					!layers[8].Copy(dev, ctx, depth, true, result.format[8], bytes) ||
					FAILED(dev->CreateDepthStencilView(layers[8].scratch.Get(), &desc, dsv.GetAddressOf())))
					return false;
				++result.layers;
			}
			return true;
		}

		void Bind(Context* ctx) const
		{
			std::array<RTV*, 8> ptr{};
			for (size_t i = 0; i < count; ++i)
				ptr[i] = views[i].Get();
			ctx->OMSetRenderTargets(count, ptr.data(), dsv.Get());
		}
		void Restore(Context* ctx, const std::array<RTV*, 8>& targets, DSV* depth) const
		{
			ctx->OMSetRenderTargets(count, targets.data(), depth);
		}
		bool Compare(Context* ctx, Counts& result)
		{
			for (auto& layer : layers) {
				if (layer.original) {
					ctx->CopyResource(layer.native.Get(), layer.original.Get());
					ctx->CopyResource(layer.packet.Get(), layer.scratch.Get());
				}
			}
			for (size_t i = 0; i < layers.size(); ++i)
				if (layers[i].original && !layers[i].Compare(ctx, result, i))
					return false;
			return result.layers && result.compared == result.layers;
		}
	};
}
