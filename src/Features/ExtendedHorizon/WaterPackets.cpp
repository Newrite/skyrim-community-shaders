#include "WaterPackets.h"

#include <bit>
#include <cstring>
#include <utility>

namespace WaterPackets
{
	namespace
	{
		constexpr uint32_t MinInstances = 1;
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
		if (FAILED(input->QueryInterface(IID_PPV_ARGS(context.GetAddressOf()))) || context.Get() != input)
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

		ComPtr<ID3D11Buffer> parameters;
		Stream tiles, membership, order, arguments;
		std::array<ComPtr<ID3D11ShaderResourceView>, 2> phaseOrder;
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
		std::array<uint32_t, Capacity> identity{};
		for (uint32_t i = 0; i < Capacity; ++i)
			identity[i] = i;
		D3D11_SUBRESOURCE_DATA init{ identity.data() };
		desc.ByteWidth = sizeof(identity);
		desc.Usage = D3D11_USAGE_IMMUTABLE;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = sizeof(uint32_t);
		ComPtr<ID3D11Buffer> idBuffer;
		ComPtr<ID3D11ShaderResourceView> idView;
		if (FAILED(device->CreateBuffer(&desc, &init, idBuffer.GetAddressOf())) ||
			FAILED(device->CreateShaderResourceView(idBuffer.Get(), nullptr, idView.GetAddressOf())))
			return false;
		desc = {};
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
		device_ = std::move(base);
		tiles_ = std::move(tiles);
		membership_ = std::move(membership);
		order_ = std::move(order);
		phaseOrder_ = std::move(phaseOrder);
		identity_ = std::move(idView);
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
		directRange_ = {};
		counts_ = {};
	}

	bool Backend::Prepare(uint64_t token, DrawRange range, std::span<const Tile> tiles,
		std::span<const uint32_t> membership, uint32_t phaseMask, bool certified, bool direct)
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
			if ((mask & ~phaseMask) || (direct && mask != phaseMask)) {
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
		if (!device_ || !context_) {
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
			(!direct && (!upload(membership_.buffer.Get(), membership.data(), membership.size_bytes()) ||
				!upload(parameters_.Get(), &params, sizeof(params))))) {
			++stats_.mappingFailure;
			return false;
		}

		// Keep the graphics pipeline live. These UAVs are private, and both
		// destination slots must be idle. Reject predication and linkage.
		if (FAILED(device_->GetDeviceRemovedReason())) {
			++stats_.badDevice;
			return false;
		}
		ComPtr<ID3D11Predicate> predicate;
		BOOL predicated{};
		context_->GetPredication(predicate.GetAddressOf(), &predicated);
		ComPtr<ID3D11UnorderedAccessView> u0, u1;
		context_->CSGetUnorderedAccessViews(0, 1, u0.GetAddressOf());
		context_->CSGetUnorderedAccessViews(1, 1, u1.GetAddressOf());
		if (u0 || u1 || predicate) {
			++stats_.busyCompute;
			return false;
		}
		// Dense control. Bind an immutable ordinal stream and pass the
		// known instance count to IA without issuing a compute dispatch.
		if (direct) {
			token_ = token;
			directRange_ = range;
			counts_ = count;
			pending_ = phaseMask;
			return true;
		}
		ComPtr<ID3D11ComputeShader> oldShader;
		ComPtr<ID3D11Buffer> oldCB;
		ComPtr<ID3D11ShaderResourceView> oldSRV;
		UINT interfaces{}, first{}, length{};
		context_->CSGetShader(oldShader.GetAddressOf(), nullptr, &interfaces);
		if (interfaces) {
			++stats_.busyCompute;
			return false;
		}
		context_->CSGetConstantBuffers1(0, 1, oldCB.GetAddressOf(), &first, &length);
		context_->CSGetShaderResources(0, 1, oldSRV.GetAddressOf());
		auto* argsCB = parameters_.Get();
		ID3D11UnorderedAccessView* outputs[]{ order_.uav.Get(), arguments_.uav.Get() };
		auto* selection = membership_.srv.Get();
		context_->CSSetShader(compute_.Get(), nullptr, 0);
		context_->CSSetConstantBuffers(0, 1, &argsCB);
		context_->CSSetShaderResources(0, 1, &selection);
		context_->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
		context_->Dispatch(1, 1, 1);
		ID3D11UnorderedAccessView* clear[2]{};
		context_->CSSetUnorderedAccessViews(0, 2, clear, nullptr);
		context_->CSSetShaderResources(0, 1, oldSRV.GetAddressOf());
		if (oldCB && (first || length != D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT))
			context_->CSSetConstantBuffers1(0, 1, oldCB.GetAddressOf(), &first, &length);
		else
			context_->CSSetConstantBuffers(0, 1, oldCB.GetAddressOf());
		context_->CSSetShader(oldShader.Get(), nullptr, 0);
		++stats_.dispatches;
		token_ = token;
		counts_ = count;
		pending_ = phaseMask;
		return true;
	}

	bool Backend::CheckArguments(uint64_t token, Phase phase, DrawRange expected)
	{
		const auto index = static_cast<uint32_t>(phase);
		if (directRange_.indexCount || !device_ || index >= 2 || !token || token != token_ || !(pending_ & (1u << index)))
			return false;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 2 * ArgumentBytes;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		ComPtr<ID3D11Buffer> read;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(device_->CreateBuffer(&desc, nullptr, read.GetAddressOf()))) {
			++stats_.badReadback;
			Invalidate();
			return false;
		}
		context_->CopyResource(read.Get(), arguments_.buffer.Get());
		if (FAILED(context_->Map(read.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
			++stats_.badReadback;
			Invalidate();
			return false;
		}
		const std::array<uint32_t, 5> reference{ expected.indexCount, counts_[index], expected.startIndex,
			std::bit_cast<uint32_t>(expected.baseVertex), 0 };
		const bool valid = std::memcmp(static_cast<uint32_t*>(mapped.pData) + index * 5, reference.data(), ArgumentBytes) == 0;
		context_->Unmap(read.Get(), 0);
		if (valid)
			++stats_.verifiedArgs;
		else {
			++stats_.badReadback;
			Invalidate();
		}
		return valid;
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
		ID3D11ShaderResourceView* inputs[]{ tiles_.srv.Get(), directRange_.indexCount ? identity_.Get() : phaseOrder_[index].Get() };
		context_->VSSetShader(vs, nullptr, 0);
		context_->PSSetShader(ps, nullptr, 0);
		context_->VSSetShaderResources(MatrixRegister, 2, inputs);
		context_->PSSetShaderResources(MatrixRegister, 1, inputs);
		if (directRange_.indexCount) {
			context_->DrawIndexedInstanced(directRange_.indexCount, counts_[index], directRange_.startIndex, directRange_.baseVertex, 0);
			++stats_.directDraws;
		} else {
			context_->DrawIndexedInstancedIndirect(arguments_.buffer.Get(), index * ArgumentBytes);
		}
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
