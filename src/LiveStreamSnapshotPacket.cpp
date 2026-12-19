#include "LiveStreamSnapshotPacket.h"

#include <array>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>

namespace GpuCasterSnapshot
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		struct Input
		{
			UINT instances, indices, first;
			INT base;
			UINT vertices, stride, readPositions, pad;
		};
		static_assert(sizeof(Input) == 32);

		bool Allocate(ID3D11Device* device, UINT bytes, UINT bind, UINT misc, UINT stride,
			ComPtr<ID3D11Buffer>& buffer)
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = bytes;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = bind;
			desc.MiscFlags = misc;
			desc.StructureByteStride = stride;
			return SUCCEEDED(device->CreateBuffer(&desc, nullptr, buffer.ReleaseAndGetAddressOf()));
		}

		struct Snapshot
		{
			ComPtr<ID3D11Buffer> buffer;
			UINT first{}, count{}, bytes{};
		};
	}

	struct Stream::Data
	{
		ComPtr<ID3D11Device> device;
		ComPtr<ID3D11DeviceContext1> context;
		ComPtr<ID3DDeviceContextState> privateState;
		ComPtr<ID3D11ComputeShader> prepare;
		ComPtr<ID3D11VertexShader> project, projectClamped;
		ComPtr<ID3D11Buffer> input, visible, arguments, positions;
		ComPtr<ID3D11ShaderResourceView> instances, packedPositions;
		ComPtr<ID3D11UnorderedAccessView> visibleOut, argumentsOut;
		std::array<Snapshot, capacity * 2> native;
		UINT captured{}, positionBytes{};
		DWORD thread{};
	};

	Stream::Stream() = default;
	Stream::~Stream() = default;

	bool Stream::Initialize(ID3D11DeviceContext* context, const wchar_t* shaderPath)
	{
		if (!context || !shaderPath || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return false;
		auto d = std::make_unique<Data>();
		ComPtr<ID3D11Device1> device1;
		context->GetDevice(d->device.GetAddressOf());
		if (!d->device || FAILED(d->device.As(&device1)) ||
			FAILED(context->QueryInterface(IID_PPV_ARGS(d->context.GetAddressOf()))))
			return false;
		const auto featureLevel = d->device->GetFeatureLevel();
		if (featureLevel < D3D_FEATURE_LEVEL_11_0 ||
			FAILED(device1->CreateDeviceContextState(0, &featureLevel, 1, D3D11_SDK_VERSION,
				__uuidof(ID3D11Device), nullptr, d->privateState.GetAddressOf())))
			return false;

		ComPtr<ID3DBlob> code;
		const auto compile = [&](const char* entry, const char* profile) {
			ComPtr<ID3DBlob> error;
			const D3D_SHADER_MACRO vertex[] = { { "SNAPSHOT_VERTEX", "1" }, {} };
			return SUCCEEDED(D3DCompileFromFile(shaderPath, profile[0] == 'v' ? vertex : nullptr, nullptr, entry, profile,
				D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0,
				code.ReleaseAndGetAddressOf(), error.GetAddressOf()));
		};
		if (!compile("Prepare", "cs_5_0") || FAILED(d->device->CreateComputeShader(
				code->GetBufferPointer(), code->GetBufferSize(), nullptr, d->prepare.GetAddressOf())) ||
			!compile("Project", "vs_5_0") || FAILED(d->device->CreateVertexShader(
				code->GetBufferPointer(), code->GetBufferSize(), nullptr, d->project.GetAddressOf())) ||
			!compile("ProjectClamped", "vs_5_0") || FAILED(d->device->CreateVertexShader(
				code->GetBufferPointer(), code->GetBufferSize(), nullptr, d->projectClamped.GetAddressOf())))
			return false;

		constexpr UINT matrixBytes = 16 * sizeof(float);
		auto* device = d->device.Get();
		if (!Allocate(device, sizeof(Input), D3D11_BIND_CONSTANT_BUFFER, 0, 0, d->input) ||
			!Allocate(device, capacity * matrixBytes, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, matrixBytes, d->visible) ||
			!Allocate(device, 5 * sizeof(UINT), D3D11_BIND_UNORDERED_ACCESS,
				D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, d->arguments))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = capacity;
		if (FAILED(device->CreateShaderResourceView(d->visible.Get(), &srv, d->instances.GetAddressOf())))
			return false;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = capacity;
		if (FAILED(device->CreateUnorderedAccessView(d->visible.Get(), &uav, d->visibleOut.GetAddressOf())))
			return false;
		uav.Format = DXGI_FORMAT_R32_TYPELESS;
		uav.Buffer.NumElements = 5;
		uav.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(device->CreateUnorderedAccessView(d->arguments.Get(), &uav, d->argumentsOut.GetAddressOf())))
			return false;

		d->thread = GetCurrentThreadId();
		data_ = std::move(d);
		return true;
	}

	bool Stream::Ready(ID3D11DeviceContext* ctx) const noexcept
	{
		return data_ && data_->thread == GetCurrentThreadId() && data_->context.Get() == ctx;
	}

	bool Stream::Capture(uint32_t slot, Range world, Range view) noexcept
	{
		auto* data = data_.get();
		if (!data || data->thread != GetCurrentThreadId() || slot >= capacity || (slot && slot != data->captured))
			return false;
		const auto prepare = [data](Range source, UINT required, Snapshot& dest) {
			if (!source.source || source.firstConstant > 0x1000000 || source.constantCount < required ||
				uint64_t(source.firstConstant + required) * 16 > source.byteWidth ||
				source.byteWidth > 2 * 1024 * 1024)
				return false;
			if (dest.bytes != source.byteWidth || !dest.buffer) {
				if (!Allocate(data->device.Get(), source.byteWidth, D3D11_BIND_CONSTANT_BUFFER, 0, 0, dest.buffer))
					return false;
				dest.bytes = source.byteWidth;
			}
			dest.first = source.firstConstant;
			dest.count = source.constantCount;
			return true;
		};
		auto& w = data->native[slot];
		auto& v = data->native[slot + capacity];
		if (!prepare(world, 5, w) || !prepare(view, 12, v))
			return false;
		data->context->CopyResource(w.buffer.Get(), world.source);
		data->context->CopyResource(v.buffer.Get(), view.source);
		data->captured = slot + 1;
		return true;
	}

	ID3D11Buffer* Stream::CapturedWorld(uint32_t slot) const noexcept
	{
		return data_ && slot < data_->captured ? data_->native[slot].buffer.Get() : nullptr;
	}

	ID3D11Buffer* Stream::CapturedView(uint32_t slot) const noexcept
	{
		return data_ && slot < data_->captured ? data_->native[slot + capacity].buffer.Get() : nullptr;
	}

	bool Stream::Prepare(uint32_t instances, ID3D11Buffer* positions, uint32_t stride,
		uint32_t vertexCount, uint32_t indices, uint32_t first, int32_t base, bool cull, bool* scannedPositions, ScanRejection* unavailable) noexcept
	{
		if (scannedPositions)
			*scannedPositions = false;
		if (unavailable)
			*unavailable = ScanRejection::None;
		const auto rejectScan = [&](ScanRejection reason) {
			cull = false;
			if (unavailable)
				*unavailable = reason;
		};
		auto* d = data_.get();
		if (!d || d->thread != GetCurrentThreadId() || instances < 2 || instances != d->captured ||
			!indices || indices % 3 || first % 3)
			return false;
		auto* context = d->context.Get();
		D3D11_BUFFER_DESC vb{};
		if (cull) {
			if (!positions || stride < 16 || stride % 4)
				rejectScan(ScanRejection::InvalidStride);
			else {
				positions->GetDesc(&vb);
				// Cover every addressable vertex in the native slot. Never
				// truncate the scan at an allocation budget or partial stride.
				if (vb.ByteWidth > 1024 * 1024)
					rejectScan(ScanRejection::Budget);
				else if (!vertexCount || vb.ByteWidth % stride || vb.ByteWidth < uint64_t(vertexCount) * stride)
					rejectScan(ScanRejection::Range);
			}
		}
		if (cull && (d->positionBytes != vb.ByteWidth || !d->packedPositions)) {
			d->packedPositions.Reset();
			if (Allocate(d->device.Get(), vb.ByteWidth, D3D11_BIND_SHADER_RESOURCE, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, d->positions)) {
				D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
				desc.Format = DXGI_FORMAT_R32_TYPELESS;
				desc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
				desc.BufferEx.NumElements = vb.ByteWidth / 4;
				desc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
				if (FAILED(d->device->CreateShaderResourceView(d->positions.Get(), &desc, d->packedPositions.GetAddressOf())))
					rejectScan(ScanRejection::ViewAllocation);
			} else {
				rejectScan(ScanRejection::BufferAllocation);
			}
			d->positionBytes = cull ? vb.ByteWidth : 0;
		}
		ComPtr<ID3DDeviceContextState> native;
		context->SwapDeviceContextState(d->privateState.Get(), native.GetAddressOf());
		if (cull)
			context->CopyResource(d->positions.Get(), positions);
		const Input input{ instances, indices, first, base, cull ? vb.ByteWidth / stride : 0u, stride, cull ? 1u : 0u, 0 };
		context->UpdateSubresource(d->input.Get(), 0, nullptr, &input, 0, 0);
		std::array<ID3D11Buffer*, capacity * 2> buffers{};
		std::array<UINT, capacity * 2> offsets{}, counts{};
		for (UINT i = 0; i < instances; ++i) {
			for (UINT slot : { i, i + capacity }) {
				buffers[slot] = d->native[slot].buffer.Get();
				offsets[slot] = d->native[slot].first;
				counts[slot] = d->native[slot].count;
			}
		}
		std::array uavs{ d->visibleOut.Get(), d->argumentsOut.Get() };
		auto* raw = cull ? d->packedPositions.Get() : nullptr;
		auto* cb = d->input.Get();
		context->CSSetShader(d->prepare.Get(), nullptr, 0);
		context->CSSetConstantBuffers1(0, static_cast<UINT>(buffers.size()), buffers.data(), offsets.data(), counts.data());
		context->CSSetConstantBuffers(12, 1, &cb);
		context->CSSetShaderResources(1, 1, &raw);
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
		context->Dispatch(1, 1, 1);
		context->ClearState();
		context->SwapDeviceContextState(native.Get(), nullptr);
		if (scannedPositions)
			*scannedPositions = cull;
		return true;
	}

	void Stream::Draw(bool clampDepth) noexcept
	{
		auto* d = data_.get();
		auto* shader = clampDepth ? d->projectClamped.Get() : d->project.Get();
		d->context->VSSetShader(shader, nullptr, 0);
		auto* srv = d->instances.Get();
		d->context->VSSetShaderResources(0, 1, &srv);
		d->context->DrawIndexedInstancedIndirect(d->arguments.Get(), 0);
	}
}
