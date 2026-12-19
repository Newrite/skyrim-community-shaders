#include "WaterPackets.h"

#include <bit>
#include <cstring>
#include <utility>

namespace WaterPackets
{
	namespace
	{
		constexpr uint32_t MinInstances = 2;
		constexpr uint32_t ArgumentBytes = 5 * sizeof(uint32_t);
		struct alignas(16) Parameters
		{
			uint32_t tileCount;
			uint32_t indexCount;
			uint32_t startIndex;
			uint32_t baseVertexBits;
		};
		static_assert(sizeof(Parameters) == 16);
	}

	bool Backend::Initialize(ID3D11DeviceContext* input, ID3D11ComputeShader* compute)
	{
		if (!input || input->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !compute)
			return false;
		ComPtr<ID3D11DeviceContext1> context;
		if (FAILED(input->QueryInterface(IID_PPV_ARGS(context.GetAddressOf()))))
			return false;
		ComPtr<ID3D11Device> base;
		input->GetDevice(base.GetAddressOf());
		ComPtr<ID3D11Device1> device;
		if (!base || FAILED(base.As(&device)))
			return false;

		ComPtr<ID3D11Device> shaderDevice;
		compute->GetDevice(shaderDevice.GetAddressOf());
		if (shaderDevice.Get() != base.Get())
			return false;

		ComPtr<ID3DDeviceContextState> scratch;
		ComPtr<ID3D11Buffer> parameters;
		Stream tiles, membership, order, arguments;
		std::array<ComPtr<ID3D11ShaderResourceView>, 2> phaseOrder;
		constexpr auto level = D3D_FEATURE_LEVEL_11_0;
		if (FAILED(device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
				__uuidof(ID3D11Device), nullptr, scratch.GetAddressOf())))
			return false;

		auto structured = [&](Stream& result, uint32_t size, uint32_t stride, bool output) {
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = size * stride;
			desc.Usage = output ? D3D11_USAGE_DEFAULT : D3D11_USAGE_DYNAMIC;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			if (output)
				desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
			else
				desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = stride;
			return SUCCEEDED(device->CreateBuffer(&desc, nullptr, result.buffer.GetAddressOf())) &&
			       SUCCEEDED(device->CreateShaderResourceView(result.buffer.Get(), nullptr, result.srv.GetAddressOf())) &&
			       (!output || SUCCEEDED(device->CreateUnorderedAccessView(result.buffer.Get(), nullptr, result.uav.GetAddressOf())));
		};

		if (!structured(tiles, Capacity, sizeof(Tile), false) ||
			!structured(membership, Capacity, sizeof(uint32_t), false) ||
			!structured(order, 2 * Capacity, sizeof(uint32_t), true))
			return false;
		D3D11_SHADER_RESOURCE_VIEW_DESC orderView{};
		orderView.Format = DXGI_FORMAT_UNKNOWN;
		orderView.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		orderView.Buffer.NumElements = Capacity;
		for (uint32_t phase = 0; phase < phaseOrder.size(); ++phase) {
			orderView.Buffer.FirstElement = phase * Capacity;
			if (FAILED(device->CreateShaderResourceView(order.buffer.Get(), &orderView, phaseOrder[phase].GetAddressOf())))
				return false;
		}

		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 2 * ArgumentBytes;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
		view.Format = DXGI_FORMAT_R32_TYPELESS;
		view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		view.Buffer.NumElements = desc.ByteWidth / sizeof(uint32_t);
		view.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
		if (FAILED(device->CreateBuffer(&desc, nullptr, arguments.buffer.GetAddressOf())) ||
			FAILED(device->CreateUnorderedAccessView(arguments.buffer.Get(), &view, arguments.uav.GetAddressOf())))
			return false;

		desc = {};
		desc.ByteWidth = sizeof(Parameters);
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(device->CreateBuffer(&desc, nullptr, parameters.GetAddressOf())))
			return false;

		Invalidate();
		context_ = std::move(context);
		compute_ = compute;
		scratch_ = std::move(scratch);
		tiles_ = std::move(tiles);
		membership_ = std::move(membership);
		order_ = std::move(order);
		phaseOrder_ = std::move(phaseOrder);
		arguments_ = std::move(arguments);
		parameters_ = std::move(parameters);
		return true;
	}

	void Backend::SetMode(Mode mode)
	{
		if (mode_ != mode)
			Invalidate();
		mode_ = mode;
	}

	void Backend::Invalidate()
	{
		pending_ = 0;
		token_ = 0;
		counts_ = {};
	}

	bool Backend::Prepare(uint64_t token, DrawRange range, std::span<const Tile> tiles,
		std::span<const uint32_t> membership, uint32_t phaseMask, bool certified)
	{
		Invalidate();
		++stats_.inspected;
		if (mode_ == Mode::Off) {
			++stats_.modeFallback;
			return false;
		}
		if (!certified || !token || range.indexCount != 6 || phaseMask == 0 || phaseMask > 3) {
			++stats_.unsupported;
			return false;
		}
		if (tiles.size() > Capacity) {
			++stats_.overflow;
			return false;
		}
		if (tiles.size() != membership.size()) {
			++stats_.invalidSelection;
			return false;
		}
		std::array<uint32_t, 2> count{};
		for (uint32_t mask : membership) {
			if (mask & ~phaseMask) {
				++stats_.invalidSelection;
				return false;
			}
			count[0] += mask & 1;
			count[1] += (mask >> 1) & 1;
		}
		for (uint32_t phase = 0; phase < count.size(); ++phase) {
			if ((phaseMask & (1u << phase)) && count[phase] < MinInstances) {
				++stats_.underMinimum;
				return false;
			}
		}
		++stats_.accepted;
		if (mode_ == Mode::Observe) {
			++stats_.modeFallback;
			return false;
		}
		if (!scratch_) {
			++stats_.resourcesUnavailable;
			return false;
		}

		const Parameters params{ static_cast<uint32_t>(tiles.size()), range.indexCount,
			range.startIndex, std::bit_cast<uint32_t>(range.baseVertex) };
		const auto upload = [&](ID3D11Buffer* buffer, const void* data, size_t size) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(context_->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)))
				return false;
			std::memcpy(mapped.pData, data, size);
			context_->Unmap(buffer, 0);
			return true;
		};
		if (!upload(tiles_.buffer.Get(), tiles.data(), tiles.size_bytes()) ||
			!upload(membership_.buffer.Get(), membership.data(), membership.size_bytes()) ||
			!upload(parameters_.Get(), &params, sizeof(params))) {
			++stats_.mappingFailure;
			return false;
		}

		// Isolate compute resources, UAV aliases, predicates and any native UAV
		// counters. This is one switch pair per packet, outside per-tile setup.
		ComPtr<ID3DDeviceContextState> native;
		context_->SwapDeviceContextState(scratch_.Get(), native.GetAddressOf());
		auto* argsCB = parameters_.Get();
		ID3D11UnorderedAccessView* outputs[]{ order_.uav.Get(), arguments_.uav.Get() };
		auto* selection = membership_.srv.Get();
		context_->CSSetShader(compute_.Get(), nullptr, 0);
		context_->CSSetConstantBuffers(0, 1, &argsCB);
		context_->CSSetShaderResources(0, 1, &selection);
		context_->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
		context_->Dispatch(1, 1, 1);
		context_->ClearState();
		context_->SwapDeviceContextState(native.Get(), nullptr);
		++stats_.dispatches;
		token_ = token;
		counts_ = count;
		pending_ = phaseMask;
		return true;
	}

	bool Backend::Draw(uint64_t token, Phase phase, ID3D11VertexShader* vs, ID3D11PixelShader* ps)
	{
		const auto index = static_cast<uint32_t>(phase);
		if (index >= counts_.size() || token != token_ || !vs || !ps ||
			!(pending_ & (1u << index))) {
			++stats_.staleOrDuplicateDraw;
			return false;
		}

		ComPtr<ID3D11VertexShader> nativeVS;
		ComPtr<ID3D11PixelShader> nativePS;
		ComPtr<ID3D11ShaderResourceView> oldMatrices, oldOrder, oldPS;
		std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
		auto release = [&](UINT count) {
			for (UINT i = 0; i < count; ++i)
				if (classes[i])
					classes[i]->Release();
		};
		UINT numVS = static_cast<UINT>(classes.size());
		context_->VSGetShader(nativeVS.GetAddressOf(), classes.data(), &numVS);
		release(numVS);
		classes.fill(nullptr);
		UINT numPS = static_cast<UINT>(classes.size());
		context_->PSGetShader(nativePS.GetAddressOf(), classes.data(), &numPS);
		release(numPS);
		if (!nativeVS || !nativePS || numVS || numPS) {
			++stats_.unsupported;
			return false;
		}
		context_->VSGetShaderResources(MatrixRegister, 1, oldMatrices.GetAddressOf());
		context_->VSGetShaderResources(OrderRegister, 1, oldOrder.GetAddressOf());
		context_->PSGetShaderResources(MatrixRegister, 1, oldPS.GetAddressOf());
		// A hooked permutation may use these slots. Certify the replacement
		// shader bindings too, before installing them alongside native state.
		if (oldMatrices || oldOrder || oldPS) {
			++stats_.unsupported;
			return false;
		}

		pending_ &= ~(1u << index);
		ID3D11ShaderResourceView* inputs[]{ tiles_.srv.Get(), phaseOrder_[index].Get() };
		context_->VSSetShader(vs, nullptr, 0);
		context_->PSSetShader(ps, nullptr, 0);
		context_->VSSetShaderResources(MatrixRegister, 2, inputs);
		context_->PSSetShaderResources(MatrixRegister, 1, inputs);
		context_->DrawIndexedInstancedIndirect(arguments_.buffer.Get(), index * ArgumentBytes);
		ID3D11ShaderResourceView* clear[2]{};
		context_->VSSetShaderResources(MatrixRegister, 2, clear);
		context_->PSSetShaderResources(MatrixRegister, 1, clear);
		context_->VSSetShader(nativeVS.Get(), nullptr, 0);
		context_->PSSetShader(nativePS.Get(), nullptr, 0);
		++stats_.draws[index];
		stats_.represented[index] += counts_[index];
		return true;
	}
}
