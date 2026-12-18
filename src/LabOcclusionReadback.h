#pragma once

#include <array>
#include <bitset>
#include <cstdint>
#include <vector>
#include <d3d11.h>
#include <wrl/client.h>
#include <nlohmann/json.hpp>

namespace LabIndirect
{
	using HiddenMask = std::bitset<4096>;

	// The receipt is for this exact submission, not the most recently completed
	// frame. Even when the GPU falls behind there is no waiting and no prediction.
	class OcclusionReadback
	{
		using Args = D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS;
		struct Receipt
		{
			Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
			Microsoft::WRL::ComPtr<ID3D11Query> event;
			bool pending{};
		};
		std::array<Receipt, 4> ring;
		unsigned cursor{};
		Receipt* current{};
		uint64_t epoch{};
		uint32_t issued{}, polls{}, available{}, late{}, errors{}, invalid{}, allHidden{};

		static bool Allocate(Receipt& item, ID3D11DeviceContext* context, UINT bytes) noexcept
		{
			Microsoft::WRL::ComPtr<ID3D11Device> device;
			context->GetDevice(&device);
			const D3D11_BUFFER_DESC desc{ bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			const D3D11_QUERY_DESC query{ D3D11_QUERY_EVENT, 0 };
			return SUCCEEDED(device->CreateBuffer(&desc, nullptr, &item.buffer)) &&
			       SUCCEEDED(device->CreateQuery(&query, &item.event));
		}

		bool Signalled(Receipt& item, ID3D11DeviceContext* context) noexcept
		{
			BOOL done = FALSE;
			const auto hr = context->GetData(item.event.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (FAILED(hr))
				++errors;
			return hr == S_OK && done;
		}

	public:
		void DiscardScene() noexcept
		{
			// Keep trial totals and any validation failure across tile changes.
			// Slots, sizes and GPU receipts belong to the previous publication.
			current = nullptr;
			epoch = cursor = 0;
			ring = {};
		}

		void Issue(ID3D11DeviceContext* context, ID3D11Buffer* args, uint64_t frame, size_t count) noexcept
		{
			current = nullptr;
			epoch = 0;
			if (errors || invalid || !args || !frame || !count || count > 4096)
				return;
			D3D11_BUFFER_DESC desc{};
			args->GetDesc(&desc);
			if (desc.ByteWidth != sizeof(Args) * count) {
				++errors;
				return;
			}
			auto& item = ring[cursor++ % ring.size()];
			if (item.pending && !Signalled(item, context)) {
				++late;
				return;
			}
			if (!item.buffer && !Allocate(item, context, desc.ByteWidth)) {
				++errors;
				return;
			}
			// A scene change clears the ring, even if the new list is the same size.
			context->CopyResource(item.buffer.Get(), args);
			context->End(item.event.Get());
			item.pending = true;
			epoch = frame;
			current = &item;
			++issued;
		}

		template <class Packet>
		bool TryRead(ID3D11DeviceContext* context, uint64_t frame, const std::vector<Packet>& packets,
			const std::vector<uint32_t>& counts, HiddenMask& hidden) noexcept
		{
			if (errors || invalid || !current || frame != epoch || !current->pending || counts.size() != packets.size())
				return false;
			++polls;
			if (!Signalled(*current, context))
				return false;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			const auto hr = context->Map(current->buffer.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
			if (hr != S_OK) {
				if (hr != DXGI_ERROR_WAS_STILL_DRAWING)
					++errors;
				return false;
			}
			const auto* args = static_cast<const Args*>(mapped.pData);
			HiddenMask result;
			for (size_t i = 0; i < counts.size(); ++i) {
				const auto& a = args[i];
				const auto n = a.IndexCountPerInstance;
				const auto first = a.StartIndexLocation;
				if (packets[i].slot >= result.size() || a.BaseVertexLocation || a.StartInstanceLocation ||
				    a.InstanceCount != (n ? 1u : 0u) || first % 3 || n % 3 || first > counts[i] ||
				    n > counts[i] - first || (!n && first)) {
					++invalid;
					break;
				}
				if (!n)
					result[packets[i].slot] = true;
			}
			context->Unmap(current->buffer.Get(), 0);
			current->pending = false;
			if (invalid)
				return false;
			hidden = result;
			allHidden += static_cast<uint32_t>(result.count());
			++available;
			return true;
		}

		nlohmann::json Report() const
		{
			return { { "issued", issued }, { "polls", polls }, { "available", available }, { "late", late },
				{ "errors", errors }, { "invalid", invalid }, { "hiddenResident", allHidden } };
		}
	};
}
