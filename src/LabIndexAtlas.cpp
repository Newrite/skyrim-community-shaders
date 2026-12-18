#include "LabIndirect.h"
#include "LabCulling.h"

#include <d3dcompiler.h>
#include <algorithm>
#include <array>
#include <utility>
#include <vector>

#pragma comment(lib, "d3dcompiler.lib")

namespace Util
{
	void SetResourceName(ID3D11DeviceChild*, const char*, ...);
}

namespace LabIndirect
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		constexpr uint32_t MaxSlots = 4096;
		constexpr UINT ArgumentBytes = sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS);
		static_assert(ArgumentBytes == 20);
	}

	struct PersistentIndices::Data
	{
		struct Packet { UINT sourceIndex, destinationIndex, firstMember, memberCount; };
		struct Range { UINT firstIndex, indexCount; };
		struct Native
		{
			ComPtr<ID3D11Buffer> buffer;
			UINT count = 0;
			uint64_t fullMask = 0;
		};
		static_assert(sizeof(Packet) == 16 && sizeof(Range) == 8);

		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext> context;
		ComPtr<ID3D11ComputeShader> shader, visibleShader;
		size_t members{};
		bool spanOnly{};
		ComPtr<ID3D11Buffer> masks, compacted, drawArgs;
		std::array<ComPtr<ID3D11ShaderResourceView>, 4> inputs;
		std::array<ComPtr<ID3D11UnorderedAccessView>, 2> outputs;
		std::vector<Native> packets;
		std::vector<uint64_t> preparedMasks;
		ViewToken view;
	};

	namespace
	{
		bool CreateIndexBuffer(ID3D11Device* device, const char* name, UINT bytes, UINT bindings, UINT flags, UINT stride,
			const void* initial, ID3D11Buffer** out)
		{
			const D3D11_BUFFER_DESC desc{ bytes, initial ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT,
				bindings, 0, flags, stride };
			const D3D11_SUBRESOURCE_DATA content{ initial, 0, 0 };
			if (FAILED(device->CreateBuffer(&desc, initial ? &content : nullptr, out)))
				return false;
			Util::SetResourceName(*out, "LabIndirect::%s", name);
			return true;
		}

		bool StructuredIndexSRV(ID3D11Device* device, const char* name, UINT bytes, UINT stride, const void* initial,
			ID3D11ShaderResourceView** out)
		{
			ComPtr<ID3D11Buffer> buffer;
			if (!CreateIndexBuffer(device, name, bytes, D3D11_BIND_SHADER_RESOURCE,
					D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride, initial, &buffer) ||
				FAILED(device->CreateShaderResourceView(buffer.Get(), nullptr, out)))
				return false;
			Util::SetResourceName(*out, "LabIndirect::%s SRV", name);
			return true;
		}

		bool RawIndexSRV(ID3D11Device* device, ID3D11Buffer* buffer, UINT bytes, ID3D11ShaderResourceView** out)
		{
			D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_R32_TYPELESS;
			desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			desc.BufferEx.NumElements = bytes / 4;
			desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
			if (FAILED(device->CreateShaderResourceView(buffer, &desc, out)))
				return false;
			Util::SetResourceName(*out, "LabIndirect::Native index atlas SRV");
			return true;
		}

		bool RawIndexUAV(ID3D11Device* device, const char* name, ID3D11Buffer* buffer, UINT bytes, ID3D11UnorderedAccessView** out)
		{
			D3D11_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_R32_TYPELESS;
			desc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			desc.Buffer.NumElements = bytes / 4;
			desc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			if (FAILED(device->CreateUnorderedAccessView(buffer, &desc, out)))
				return false;
			Util::SetResourceName(*out, "LabIndirect::%s UAV", name);
			return true;
		}

		struct CompactState
		{
			explicit CompactState(ID3D11DeviceContext* ctx) : context(ctx)
			{
				context->CSGetShader(&shader, classes.data(), &classCount);
				context->CSGetShaderResources(0, static_cast<UINT>(inputs.size()), inputs.data());
				context->CSGetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data());
			}

			~CompactState()
			{
				context->CSSetShader(shader.Get(), classes.data(), classCount);
				context->CSSetShaderResources(0, static_cast<UINT>(inputs.size()), inputs.data());
				context->CSSetUnorderedAccessViews(0, static_cast<UINT>(outputs.size()), outputs.data(), nullptr);
				for (auto* srv : inputs) if (srv) srv->Release();
				for (auto* uav : outputs) if (uav) uav->Release();
				for (UINT i = 0; i < classCount; ++i) if (classes[i]) classes[i]->Release();
			}

			ID3D11DeviceContext* context;
			ComPtr<ID3D11ComputeShader> shader;
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
			UINT classCount = static_cast<UINT>(classes.size());
			std::array<ID3D11ShaderResourceView*, 5> inputs{};
			std::array<ID3D11UnorderedAccessView*, 2> outputs{};
		};
	}

	PersistentIndices::PersistentIndices() = default;
	PersistentIndices::~PersistentIndices() = default;

	bool PersistentIndices::Load(ID3D11DeviceContext* context, std::span<const IndexSource> sources, const wchar_t* shaderPath,
		IndexMode mode)
	try {
		if (data_)
			data_->view = {};
		if (!context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !shaderPath ||
			sources.empty() || sources.size() > MaxSlots)
			return false;

		if (mode != IndexMode::NativeSpan && mode != IndexMode::Compact)
			return false;
		auto next = std::make_unique<Data>();
		next->spanOnly = mode == IndexMode::NativeSpan;
		next->context = context;
		context->GetDevice(&next->device);
		if (!next->device || next->device->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
			return false;

		const auto packetCount = static_cast<UINT>(sources.size());
		std::vector<Data::Packet> packets;
		std::vector<Data::Range> ranges;
		UINT atlasIndexCount = 0;
		for (const auto& source : sources) {
			if (!source.nativeIndexBuffer || source.memberIndexCounts.empty() || source.memberIndexCounts.size() > 64)
				return false;
			ComPtr<ID3D11Device> owner;
			source.nativeIndexBuffer->GetDevice(&owner);
			D3D11_BUFFER_DESC desc{};
			source.nativeIndexBuffer->GetDesc(&desc);
			if (owner.Get() != next->device.Get() || !(desc.BindFlags & D3D11_BIND_INDEX_BUFFER) ||
				(desc.Usage != D3D11_USAGE_DEFAULT && desc.Usage != D3D11_USAGE_IMMUTABLE))
				return false;

			const auto members = static_cast<UINT>(source.memberIndexCounts.size());
			packets.push_back({ atlasIndexCount, atlasIndexCount, static_cast<UINT>(ranges.size()), members });
			UINT indices = 0;
			for (const auto count : source.memberIndexCounts) {
				if (count == 0 || count % 3 != 0 || count > 65535u * 3u - indices)
					return false;
				ranges.push_back({ indices, count });
				indices += count;
			}
			const UINT padded = (indices + 1u) & ~1u;
			constexpr UINT MaxAtlasIndices = 1u << 25;
			if (indices * 2 > desc.ByteWidth || (!next->spanOnly && padded > MaxAtlasIndices - atlasIndexCount))
				return false;
			if (!next->spanOnly)
				atlasIndexCount += padded;
			const uint64_t mask = members == 64 ? ~0ull : (1ull << members) - 1;
			next->packets.push_back({ ComPtr<ID3D11Buffer>(source.nativeIndexBuffer), indices, mask });
		}

		const UINT bytes = atlasIndexCount * 2;
		const UINT argsBytes = packetCount * ArgumentBytes;
		const UINT masksBytes = packetCount * 8;
		constexpr UINT Raw = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		auto* device = next->device.Get();
		next->members = ranges.size();
		const auto compile = [&](ID3D11ComputeShader** out, const D3D_SHADER_MACRO* macros) {
			ComPtr<ID3DBlob> code, diagnostics;
			if (FAILED(D3DCompileFromFile(shaderPath, macros, nullptr, next->spanOnly ? "SpanR16" : "CompactR16", "cs_5_0",
					D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
					0, &code, &diagnostics))) {
				if (diagnostics)
					OutputDebugStringA(static_cast<const char*>(diagnostics->GetBufferPointer()));
				return false;
			}
			return SUCCEEDED(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, out));
		};
		constexpr D3D_SHADER_MACRO visible[] = { { "LAB_VISIBLE_MEMBERS", "1" }, { nullptr, nullptr } };
		if (!compile(next->visibleShader.GetAddressOf(), visible) ||
			!CreateIndexBuffer(device, "Packet arguments", argsBytes, D3D11_BIND_UNORDERED_ACCESS,
				Raw | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0, nullptr, &next->drawArgs) ||
			!StructuredIndexSRV(device, "Packets", packetCount * sizeof(Data::Packet), sizeof(Data::Packet),
				packets.data(), &next->inputs[0]) ||
			!StructuredIndexSRV(device, "Members", static_cast<UINT>(ranges.size() * sizeof(Data::Range)), sizeof(Data::Range),
				ranges.data(), &next->inputs[1]) ||
			!RawIndexUAV(device, "Packet arguments", next->drawArgs.Get(), argsBytes, &next->outputs[1]))
			return false;
		Util::SetResourceName(next->visibleShader.Get(), next->spanOnly ? "LabIndirect::SpanR16" : "LabIndirect::CompactVisibleR16");
		next->preparedMasks.resize(packetCount);

		if (!next->spanOnly) {
			ComPtr<ID3D11Buffer> nativeAtlas;
			if (!compile(next->shader.GetAddressOf(), nullptr) ||
				!CreateIndexBuffer(device, "Native index atlas", bytes, D3D11_BIND_SHADER_RESOURCE, Raw, 0, nullptr, &nativeAtlas) ||
				!CreateIndexBuffer(device, "Compacted index atlas", bytes, D3D11_BIND_INDEX_BUFFER | D3D11_BIND_UNORDERED_ACCESS,
					Raw, 0, nullptr, &next->compacted) ||
				!CreateIndexBuffer(device, "View masks", masksBytes, D3D11_BIND_SHADER_RESOURCE,
					D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 8, nullptr, &next->masks) ||
				FAILED(device->CreateShaderResourceView(next->masks.Get(), nullptr, &next->inputs[2])) ||
				!RawIndexSRV(device, nativeAtlas.Get(), bytes, &next->inputs[3]) ||
				!RawIndexUAV(device, "Compacted index atlas", next->compacted.Get(), bytes, &next->outputs[0]))
				return false;
			Util::SetResourceName(next->shader.Get(), "LabIndirect::CompactR16");
			Util::SetResourceName(next->inputs[2].Get(), "LabIndirect::View masks SRV");

			for (size_t i = 0; i < packets.size(); ++i) {
				const auto& source = next->packets[i];
				const D3D11_BOX range{ 0, 0, 0, source.count * 2, 1, 1 };
				context->CopySubresourceRegion(nativeAtlas.Get(), 0, packets[i].sourceIndex * 2, 0, 0,
					source.buffer.Get(), 0, &range);
			}
		}
		data_ = std::move(next);
		return true;
	} catch (const std::bad_alloc&) {
		return false;
	}

	bool PersistentIndices::Prepare(ID3D11DeviceContext* context, ViewToken view, std::span<const uint64_t> masks) noexcept
	{
		return Dispatch(context, view, masks, nullptr);
	}

	bool PersistentIndices::PrepareVisible(ID3D11DeviceContext* context, ViewToken view, std::span<const uint64_t> masks,
		const LabCulling::Culling& culling) noexcept
	{
		if (!data_)
			return false;
		data_->view = {};
		auto* visibility = culling.MemberVisibility(view.epoch, view.pass, data_->members);
		if (!visibility)
			return false;
		ComPtr<ID3D11Device> owner;
		visibility->GetDevice(&owner);
		return owner.Get() == data_->device.Get() && Dispatch(context, view, masks, visibility);
	}

	bool PersistentIndices::Dispatch(ID3D11DeviceContext* context, ViewToken view, std::span<const uint64_t> masks,
		ID3D11ShaderResourceView* visibility) noexcept
	{
		if (!data_)
			return false;
		auto& data = *data_;
		data.view = {};
		if (context != data.context.Get() || !view.epoch || !view.pass || masks.size() != data.packets.size())
			return false;
		if (data.spanOnly && !visibility)
			return false;
		for (size_t i = 0; i < masks.size(); ++i) {
			const auto full = data.packets[i].fullMask;
			if ((masks[i] & ~full) != 0 || (data.spanOnly && masks[i] && masks[i] != full))
				return false;
		}

		if (!data.spanOnly)
			context->UpdateSubresource(data.masks.Get(), 0, nullptr, masks.data(), 0, 0);
		const CompactState saved(context);
		ID3D11ShaderResourceView* inputs[]{ data.inputs[0].Get(), data.inputs[1].Get(),
			data.inputs[2].Get(), data.inputs[3].Get(), visibility };
		ID3D11UnorderedAccessView* outputs[]{ data.outputs[0].Get(), data.outputs[1].Get() };
		context->CSSetShader(visibility ? data.visibleShader.Get() : data.shader.Get(), nullptr, 0);
		context->CSSetShaderResources(0, 5, inputs);
		context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
		const auto count = static_cast<UINT>(data.packets.size());
		context->Dispatch(data.spanOnly ? (count + 63) / 64 : count, 1, 1);
		ID3D11ShaderResourceView* clearInputs[5]{};
		ID3D11UnorderedAccessView* clearOutputs[2]{};
		context->CSSetShaderResources(0, 5, clearInputs);
		context->CSSetUnorderedAccessViews(0, 2, clearOutputs, nullptr);

		std::copy(masks.begin(), masks.end(), data.preparedMasks.begin());
		data.view = view;
		return true;
	}

	void PersistentIndices::DiscardView(ViewToken view) noexcept
	{
		if (data_ && view == data_->view)
			data_->view = {};
	}

	ID3D11Buffer* PersistentIndices::DrawArguments(ViewToken view) const noexcept
	{
		return data_ && view.epoch && view.pass && data_->view == view ? data_->drawArgs.Get() : nullptr;
	}

	bool PersistentIndices::TryDrawPrepared(ID3D11DeviceContext* context, ViewToken view, uint32_t slot, uint32_t count,
		uint32_t first, int32_t base) noexcept
	{
		if (!data_ || context != data_->context.Get() || !view.epoch || !view.pass || view != data_->view ||
			slot >= data_->packets.size() || data_->preparedMasks[slot] == 0 || first != 0 || base != 0 ||
			count != data_->packets[slot].count)
			return false;

		ComPtr<ID3D11Buffer> original;
		DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
		UINT offset = 0;
		context->IAGetIndexBuffer(&original, &format, &offset);
		if (original.Get() != data_->packets[slot].buffer.Get() || format != DXGI_FORMAT_R16_UINT || offset != 0)
			return false;

		if (!data_->spanOnly)
			context->IASetIndexBuffer(data_->compacted.Get(), DXGI_FORMAT_R16_UINT, 0);
		context->DrawIndexedInstancedIndirect(data_->drawArgs.Get(), slot * ArgumentBytes);
		if (!data_->spanOnly)
			context->IASetIndexBuffer(original.Get(), format, offset);
		return true;
	}
}
