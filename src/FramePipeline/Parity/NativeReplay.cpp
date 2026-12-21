#include "NativeReplay.h"

#include "FramePipeline/Owners/UtilityWorldRows.h"
#include "Utils/D3D.h"

namespace FramePipeline::Parity
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Owners::WorldRows;
		constexpr UINT kWorldSlot = 2;
		constexpr UINT kWorldBytes = MaxReplayOwners * sizeof(WorldRows::Row);
		static_assert(MaxReplayOwners <= WorldRows::Capacity);

		struct Bindings
		{
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11Buffer> vertex, index, world;
			DXGI_FORMAT format{};
			UINT stride{}, vertexOffset{}, indexOffset{}, firstConstant{}, numConstants{};

			explicit Bindings(ID3D11DeviceContext1& context) noexcept
			{
				context.IAGetInputLayout(layout.GetAddressOf());
				context.IAGetVertexBuffers(0, 1, vertex.GetAddressOf(), &stride, &vertexOffset);
				context.IAGetIndexBuffer(index.GetAddressOf(), &format, &indexOffset);
				context.VSGetConstantBuffers1(kWorldSlot, 1, world.GetAddressOf(), &firstConstant, &numConstants);
			}

			bool Matches(const ReplayOwner& row) const noexcept
			{
				return layout.Get() == row.layout && vertex.Get() == row.vertex && index.Get() == row.index &&
				       stride == row.stride && !vertexOffset && !indexOffset && format == DXGI_FORMAT_R16_UINT;
			}

			bool Restored(const Bindings& other) const noexcept
			{
				return layout.Get() == other.layout.Get() && vertex.Get() == other.vertex.Get() && index.Get() == other.index.Get() &&
				       world.Get() == other.world.Get() && format == other.format && stride == other.stride &&
				       vertexOffset == other.vertexOffset && indexOffset == other.indexOffset &&
				       firstConstant == other.firstConstant && numConstants == other.numConstants;
			}
		};

		bool ValidOwner(const ReplayOwner& row, ID3D11Device* device) noexcept
		{
			if (!row.layout || !row.vertex || !row.index || row.stride < 16 ||
				!utility_oracle::AllowedCount(row.count, utility_oracle::kMaxIndices))
				return false;
			const auto sameDevice = [&](ID3D11DeviceChild* object) {
				ComPtr<ID3D11Device> actual;
				object->GetDevice(actual.GetAddressOf());
				return actual.Get() == device;
			};
			if (!sameDevice(row.layout) || !sameDevice(row.vertex) || !sameDevice(row.index))
				return false;
			D3D11_BUFFER_DESC vb{}, ib{};
			row.vertex->GetDesc(&vb);
			row.index->GetDesc(&ib);
			return (vb.BindFlags & D3D11_BIND_VERTEX_BUFFER) && (ib.BindFlags & D3D11_BIND_INDEX_BUFFER) &&
			       vb.ByteWidth >= row.stride && ib.ByteWidth / 2 >= row.count &&
			       vb.Usage != D3D11_USAGE_DYNAMIC && ib.Usage != D3D11_USAGE_DYNAMIC;
		}
	}

	bool NativeReplay::Initialize(ID3D11DeviceContext1* context) noexcept
	{
		if (context_ || !context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return false;
		ComPtr<ID3D11Device> device;
		context->GetDevice(device.GetAddressOf());
		D3D11_FEATURE_DATA_D3D11_OPTIONS options{};
		if (!device || device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &options, sizeof(options)) != S_OK ||
			!options.ConstantBufferOffsetting)
			return false;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = kWorldBytes;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (device->CreateBuffer(&desc, nullptr, world_.GetAddressOf()) != S_OK || !world_)
			return false;
		Util::SetResourceName(world_.Get(), "FramePipeline::Private Native Replay World Rows");
		context_ = context;
		owner_ = GetCurrentThreadId();
		return true;
	}

	ReplayResult NativeReplay::Issue(const PrivateDraw& privateDraw, const ReplayRequest& request) noexcept
	{
		const ReplayResult rejected{ 0, 0, true, false };
		if (!context_ || context_.Get() != privateDraw.context || owner_ != GetCurrentThreadId() ||
			request.owners.size() < 2 || request.owners.size() > MaxReplayOwners ||
			request.owners.size() != privateDraw.expectedNativeDraws || !request.native || request.native != privateDraw.native ||
			!request.current || !request.authority || !privateDraw.Current())
			return rejected;
		auto& context = *context_.Get();
		const UINT owners = static_cast<UINT>(request.owners.size());
		const auto current = [&](UINT row) {
			return privateDraw.Current() && request.current(request.authority, row);
		};
		if (!current(owners - 1))
			return rejected;
		const Bindings original(context);
		if (!original.world || !original.Matches(request.owners.back()) ||
			original.layout.Get() != privateDraw.original.layout || original.index.Get() != privateDraw.original.indices ||
			!privateDraw.original.shader || original.firstConstant || original.numConstants < 5 ||
			original.numConstants > D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT)
			return rejected;
		D3D11_BUFFER_DESC originalWorld{};
		original.world->GetDesc(&originalWorld);
		if (originalWorld.ByteWidth < 80 || original.world.Get() == world_.Get())
			return rejected;
		const bool whole = original.numConstants == D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT ||
			original.numConstants == originalWorld.ByteWidth / 16;
		if (!whole && original.numConstants % WorldRows::ConstantsPerRow)
			return rejected;

		ComPtr<ID3D11Device> device;
		world_->GetDevice(device.GetAddressOf());
		WorldRows rows;
		UINT indices{};
		for (UINT i = 0; i < owners; ++i) {
			const auto& owner = request.owners[i];
			if (!current(i) || !ValidOwner(owner, device.Get()) || !rows.Append(owner.world))
				return rejected;
			indices += owner.count;
		}
		if (indices != privateDraw.expectedNativeIndices)
			return rejected;
		context.UpdateSubresource(world_.Get(), 0, nullptr, rows.Data(), 0, 0);
		const auto apply = [&](UINT i) {
			if (!current(i))
				return false;
			const auto& row = request.owners[i];
			static constexpr UINT zero{}, window = WorldRows::ConstantsPerRow;
			const UINT start = i * window;
			context.IASetInputLayout(row.layout);
			context.IASetVertexBuffers(0, 1, &row.vertex, &row.stride, &zero);
			context.IASetIndexBuffer(row.index, DXGI_FORMAT_R16_UINT, 0);
			context.VSSetConstantBuffers1(kWorldSlot, 1, world_.GetAddressOf(), &start, &window);
			const Bindings bound(context);
			return bound.Matches(row) && bound.world.Get() == world_.Get() && bound.firstConstant == start && bound.numConstants == window;
		};
		const auto issue = [&](UINT i) {
			if (!current(i))
				return UINT{ 0 };
			const auto count = request.owners[i].count;
			request.native(context_.Get(), count, 0, 0);
			return count;
		};
		const auto restore = [&] {
			if (!whole)
				context.VSSetConstantBuffers1(kWorldSlot, 1, original.world.GetAddressOf(), &original.firstConstant, &original.numConstants);
			else
				context.VSSetConstantBuffers(kWorldSlot, 1, original.world.GetAddressOf());
			context.IASetIndexBuffer(original.index.Get(), original.format, original.indexOffset);
			context.IASetVertexBuffers(0, 1, original.vertex.GetAddressOf(), &original.stride, &original.vertexOffset);
			context.IASetInputLayout(original.layout.Get());
			return original.Restored(Bindings(context));
		};
		const auto result = ReplaySequence(owners, apply, issue, restore);
		return { result.draws, result.indices, result.restored, result.accepted && current(owners - 1) };
	}
}
