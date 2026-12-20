#pragma once

#include <cstdint>
#include <cstring>
#include <d3d11.h>
#include <utility>
#include <wrl/client.h>

// One pending depth-only comparison. Retain the three staging copies,
// never the game's depth resource. Only accept 32 bits of defined data.
namespace GrassDepthOrder
{
	enum class Evidence
	{
		Pending,
		Unchanged,
		Positive,
		Mismatch,
		Unavailable
	};

	class DepthEvidence
	{
		using Context = ID3D11DeviceContext;
		using Texture = ID3D11Texture2D;
		using Copy = Microsoft::WRL::ComPtr<Texture>;

		struct Mapping
		{
			Context* ctx;
			Texture* tex;
			D3D11_MAPPED_SUBRESOURCE data{};
			HRESULT status;
			Mapping(Context* c, Texture* t) :
				ctx(c), tex(t), status(c->Map(t, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &data))
			{}
			~Mapping()
			{
				if (SUCCEEDED(status))
					ctx->Unmap(tex, 0);
			}
			const uint8_t* Row(uint32_t y) const { return static_cast<const uint8_t*>(data.pData) + y * data.RowPitch; }
		};

		Copy before, native, sorted;
		uint32_t width{}, height{}, row{}, writes{}, waits{};

	public:
		bool Pending() const { return before.Get() != nullptr; }
		uint32_t Written() const { return writes; }

		template <class Layer>
		bool Queue(Context* ctx, Layer& src)
		{
			if (Pending() || !src.width || !src.height || src.width > 4096 || src.height > 2304 ||
				src.bytes != 4 || src.valid != 4 || !src.before || !src.native || !src.packet || !src.original || !src.scratch)
				return false;
			ctx->CopyResource(src.native.Get(), src.original.Get());
			ctx->CopyResource(src.packet.Get(), src.scratch.Get());
			before = std::move(src.before);
			native = std::move(src.native);
			sorted = std::move(src.packet);
			width = src.width;
			height = src.height;
			row = writes = waits = 0;
			return true;
		}

		Evidence Poll(Context* ctx)
		{
			if (!Pending())
				return Evidence::Unavailable;
			Mapping a(ctx, before.Get()), b(ctx, native.Get()), c(ctx, sorted.Get());
			bool waiting = false;
			for (const Mapping* m : { &a, &b, &c }) {
				if (m->status == DXGI_ERROR_WAS_STILL_DRAWING)
					waiting = true;
				else if (FAILED(m->status) || !m->data.pData || m->data.RowPitch < width * 4)
					return Evidence::Unavailable;
			}
			if (waiting)
				return ++waits < 120 ? Evidence::Pending : Evidence::Unavailable;

			// Limit CPU traffic to 32 scanlines of each copy per update.
			for (uint32_t i = 0; i < 32 && row < height; ++i, ++row) {
				const auto *one = a.Row(row), *two = b.Row(row);
				if (std::memcmp(two, c.Row(row), width * 4))
					return Evidence::Mismatch;
				if (std::memcmp(one, two, width * 4)) {
					for (uint32_t x = 0; x < width; ++x)
						writes += std::memcmp(one + x * 4, two + x * 4, 4) != 0;
				}
			}
			if (row < height)
				return Evidence::Pending;
			return writes ? Evidence::Positive : Evidence::Unchanged;
		}
	};
}
