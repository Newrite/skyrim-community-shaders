#include "ClipRows.h"
#include "../GpuPage.h"
#include "Bytecode.h"

#include <span>
#include <utility>

namespace FramePipeline::Hoist
{
	namespace
	{
		using Microsoft::WRL::ComPtr;

		bool SameWindow(Transport::ConstantWindow a, Transport::ConstantWindow b) noexcept
		{
			return a.buffer == b.buffer && a.first == b.first && a.count == b.count;
		}
	}

	bool Kernels::Initialize(ID3D11Device* device) noexcept
	{
		if (!device || prepare)
			return false;
		Kernels next;
		using Blob = std::span<const unsigned char>;
		const std::array<std::array<Blob, 2>, static_cast<std::size_t>(VertexLayout::Count)> shaders{
			std::array<Blob, 2>{ Bytecode::SinglePosition, Bytecode::SinglePositionClamped },
			std::array<Blob, 2>{ Bytecode::NativePosition, Bytecode::NativePositionClamped },
			std::array<Blob, 2>{ Bytecode::ResidentPosition, Bytecode::ResidentPositionClamped },
			std::array<Blob, 2>{ Bytecode::TaggedPosition, Bytecode::TaggedPositionClamped }
		};
		if (FAILED(device->CreateComputeShader(Bytecode::PrepareOwners, sizeof(Bytecode::PrepareOwners),
				nullptr, next.prepare.GetAddressOf())))
			return false;
		if (FAILED(device->CreateComputeShader(Bytecode::SelectOwnersHoisted, sizeof(Bytecode::SelectOwnersHoisted),
				nullptr, next.residentSelect.GetAddressOf())))
			return false;
		for (std::size_t layout = 0; layout < shaders.size(); ++layout) {
			for (std::size_t effect = 0; effect < shaders[layout].size(); ++effect) {
				const auto code = shaders[layout][effect];
				if (FAILED(device->CreateVertexShader(code.data(), code.size(), nullptr,
						next.vertices[layout][effect].GetAddressOf())))
					return false;
			}
		}
		*this = std::move(next);
		return true;
	}

	bool ClipRowsPage::EnsureCapacity(const DrawScope& scope, std::uint32_t capacity, std::size_t slot) noexcept
	{
		if (device_)
			return capacity <= capacity_ && slot == slot_;
		if (!scope.Current())
			return false;
		ComPtr<ID3D11Device> owner;
		scope.context->GetDevice(owner.GetAddressOf());
		return Allocate(owner.Get(), capacity, slot);
	}

	ID3D11VertexShader* Kernels::Vertex(VertexLayout layout, Effect effect) const noexcept
	{
		const auto index = static_cast<std::size_t>(layout);
		if (index >= vertices.size() || (effect != Effect::Ordinary && effect != Effect::Clamp))
			return nullptr;
		return vertices[index][effect == Effect::Clamp ? 1 : 0].Get();
	}

	bool ClipRowsPage::Allocate(ID3D11Device* device, std::uint32_t capacity, std::size_t slot) noexcept
	{
		if (!device || device_ || !Groups(capacity) || slot >= Timeline::kSlots)
			return false;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = capacity * RowStride;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = RowStride;

		ComPtr<ID3D11Buffer> rows;
		ComPtr<ID3D11ShaderResourceView> read;
		ComPtr<ID3D11UnorderedAccessView> write;
		ComPtr<ID3D11Buffer> controls;
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.NumElements = capacity;
		D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uav.Buffer.NumElements = capacity;
		if (FAILED(device->CreateBuffer(&desc, nullptr, rows.GetAddressOf())) ||
			FAILED(device->CreateShaderResourceView(rows.Get(), &srv, read.GetAddressOf())) ||
			FAILED(device->CreateUnorderedAccessView(rows.Get(), &uav, write.GetAddressOf())))
			return false;

		D3D11_BUFFER_DESC constant{};
		constant.ByteWidth = 16;
		constant.Usage = D3D11_USAGE_DEFAULT;
		constant.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		if (FAILED(device->CreateBuffer(&constant, nullptr, controls.GetAddressOf())))
			return false;
		device_ = device;
		rows_.Swap(rows);
		controls_.Swap(controls);
		read_.Swap(read);
		write_.Swap(write);
		capacity_ = capacity;
		slot_ = slot;
		return true;
	}

	bool ClipRowsPage::Authorize(const DrawScope& scope, const Input& input) const noexcept
	{
		if (!device_ || !scope.Current() || !input.publication.Valid() || input.publication.ticket.slot != slot_ ||
			input.publication.ownerCount > capacity_ || !input.worldRows || !scope.camera.buffer ||
			!input.certifiedOriginal || input.certifiedOriginal != scope.original.shader ||
			(context_ && context_.Get() != scope.context) || scope.context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
			return false;

		ComPtr<ID3D11Device> owner;
		scope.context->GetDevice(owner.ReleaseAndGetAddressOf());
		if (owner.Get() != device_.Get())
			return false;
		ComPtr<ID3D11Predicate> predicate;
		BOOL predicateValue{};
		scope.context->GetPredication(predicate.GetAddressOf(), &predicateValue);
		if (predicate)
			return false;
		ComPtr<ID3D11Buffer> cameraBuffer;
		Transport::ConstantWindow liveCamera{};
		scope.context->VSGetConstantBuffers1(12, 1, cameraBuffer.GetAddressOf(), &liveCamera.first, &liveCamera.count);
		liveCamera.buffer = cameraBuffer.Get();
		if (!SameWindow(scope.camera, liveCamera))
			return false;
		scope.camera.buffer->GetDevice(owner.ReleaseAndGetAddressOf());
		if (owner.Get() != device_.Get())
			return false;
		input.worldRows->GetDevice(owner.ReleaseAndGetAddressOf());
		if (owner.Get() != device_.Get())
			return false;
		D3D11_BUFFER_DESC camera{};
		scope.camera.buffer->GetDesc(&camera);
		if (!(camera.BindFlags & D3D11_BIND_CONSTANT_BUFFER) ||
			!ValidWindow(scope.camera.first, scope.camera.count, camera.ByteWidth))
			return false;

		D3D11_SHADER_RESOURCE_VIEW_DESC view{};
		input.worldRows->GetDesc(&view);
		if (view.ViewDimension != D3D11_SRV_DIMENSION_BUFFER || view.Format != DXGI_FORMAT_UNKNOWN ||
			view.Buffer.NumElements < input.publication.ownerCount)
			return false;
		ComPtr<ID3D11Resource> data;
		ComPtr<ID3D11Buffer> world;
		input.worldRows->GetResource(data.GetAddressOf());
		if (!data || FAILED(data.As(&world)) || world.Get() == rows_.Get())
			return false;
		D3D11_BUFFER_DESC desc{};
		world->GetDesc(&desc);
		if (!(desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) || desc.StructureByteStride != RowStride)
			return false;
		const auto elements = desc.ByteWidth / RowStride;
		return view.Buffer.FirstElement <= elements && view.Buffer.NumElements <= elements - view.Buffer.FirstElement;
	}

	bool ClipRowsPage::Matches(const DrawScope& scope, const Input& input) const noexcept
	{
		return ready_.input.publication.Valid() && scope.Current() && context_.Get() == scope.context &&
			ready_.input.publication == input.publication && ready_.input.worldRows == input.worldRows &&
			ready_.input.certifiedOriginal == input.certifiedOriginal && scope.original.shader == input.certifiedOriginal &&
			SameWindow(ready_.camera, scope.camera);
	}

	void ClipRowsPage::Publish(const DrawScope& scope, const Input& input) noexcept
	{
		context_ = scope.context;
		ready_ = { input, scope.camera };
	}

	CommandResult ClipRowsPage::Prepare(const DrawScope& scope, const Kernels& programs, const Input& input) noexcept
	{
		if (Matches(scope, input))
			return { CommandStatus::Dispatched };
		ready_ = {};
		if (!programs.prepare || !Authorize(scope, input))
			return { CommandStatus::Unready };

		auto* context = scope.context;
		Transport::ImmediateDepth state;
		if (!state.Begin(context, scope.original.shader, &scope.original))
			return { CommandStatus::Scope };
		const Transport::ComputeBindings chosen{
			programs.prepare.Get(), {}, input.worldRows, { controls_.Get(), nullptr }, { write_.Get(), nullptr }
		};
		if (!state.Select(chosen, scope.camera) || !state.MatchesCompute(chosen, scope.camera))
			return FinishDepth(state, scope, CommandStatus::Binding, true);
		const std::array<std::uint32_t, 4> count{ input.publication.ownerCount, 0, 0, 0 };
		context->UpdateSubresource(controls_.Get(), 0, nullptr, count.data(), 0, 0);
		if (!scope.Current())
			return FinishDepth(state, scope, CommandStatus::Authority, true);
		context->Dispatch(Groups(count[0]), 1, 1);
		const auto result = FinishDepth(state, scope, CommandStatus::Dispatched, scope.verify);
		if (result.restoreFailed || result.restoredAfterFailure)
			return result;
		if (!scope.Current())
			return { CommandStatus::Authority };
		Publish(scope, input);
		return result;
	}

	CommandResult ClipRowsPage::PrepareFused(const DrawScope& scope, const Input& input,
		FusedSelector selector, void* cookie) noexcept
	{
		ready_ = {};
		if (!selector || !Authorize(scope, input))
			return { CommandStatus::Unready };
		const auto result = selector(cookie, write_.Get());
		if (result.status != CommandStatus::Dispatched || result.issued || result.restoreFailed)
			return result;
		if (!scope.Current())
			return { CommandStatus::Authority };
		Publish(scope, input);
		return result;
	}

	bool ClipRowsPage::BindForDraw(const DrawScope& scope, const Kernels& programs, const Input& input,
		VertexLayout layout, Transport::DepthBindings& candidate) const noexcept
	{
		auto* shader = programs.Vertex(layout, input.publication.effect);
		if (!shader || !Matches(scope, input) ||
			(layout == VertexLayout::Single && input.publication.ownerCount != 1))
			return false;
		candidate.shader = shader;
		candidate.inputs[2] = read_.Get();
		return true;
	}
}
