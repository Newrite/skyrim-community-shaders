#pragma once

#include "ImmediateDepth.h"
#include "OwnerDepthWire.h"

#include <span>
#include <utility>
#include <vector>

namespace FramePipeline::Transport::OwnerDepth
{
	using Microsoft::WRL::ComPtr;

	enum class Submission
	{
		Rejected, Submitted, ExtensionFault
	};

	enum class Preparation
	{
		Rejected, Ready, RestoreFault
	};

	enum class IndexSource
	{
		Resident, Native
	};

	// Match the declared NVIDIA runtime API. Adapter and extension ownership
	// are certified by the caller before this optional function is supplied.
	using NvMultiDraw = int(__cdecl*)(ID3D11DeviceContext*, UINT, ID3D11Buffer*, UINT, UINT);

	struct GeometryBindings
	{
		ID3D11VertexShader* shader{};
		ID3D11InputLayout* layout{};
		ID3D11ShaderResourceView* positions{};
		ID3D11ShaderResourceView* worlds{};
		ID3D11Buffer* residentIndices{};
		DXGI_FORMAT residentFormat{ DXGI_FORMAT_R16_UINT };
	};

	struct NativeArguments
	{
		Word count, first;
		std::int32_t base;
	};

	[[nodiscard]] inline HRESULT CreateLayout(ID3D11Device* device, IndexSource source,
		std::span<const unsigned char> shader, ID3D11InputLayout** result) noexcept
	{
		if (!device || !result || shader.empty())
			return E_INVALIDARG;
		constexpr D3D11_INPUT_ELEMENT_DESC owner{
			"OWNER", 0, DXGI_FORMAT_R32G32_UINT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1
		};
		constexpr D3D11_INPUT_ELEMENT_DESC native[]{
			{ "POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, owner
		};
		const bool physical = source == IndexSource::Native;
		return device->CreateInputLayout(physical ? native : &owner, physical ? 2 : 1,
			shader.data(), shader.size(), result);
	}

	class Page
	{
	public:
		Page() = default;
		Page(const Page&) = delete;
		Page& operator=(const Page&) = delete;

		// Prepare immutable packet metadata away from the submission boundary.
		// Residency/native-source certification separately proves every index and
		// POSITION range and retains all owners until the packet retires.
		[[nodiscard]] HRESULT Create(ID3D11Device* device, IndexSource source,
			std::span<const Bounds> bounds, std::span<const Instance> instances,
			Word residentIndexCapacity, bool rejectOutside) noexcept
		{
			if (!device || bounds.empty() || bounds.size() > kMaxRows || bounds.size() != instances.size() || arguments_)
				return E_INVALIDARG;
			for (Word i = 0; i < bounds.size(); ++i) {
				if (instances[i].world != i || !bounds[i].count || bounds[i].count % 3)
					return E_INVALIDARG;
				if (source == IndexSource::Resident && !TriangleSpan(bounds[i], residentIndexCapacity))
					return E_INVALIDARG;
				if (source == IndexSource::Native && (bounds[i].firstIndex || instances[i].positionBase))
					return E_INVALIDARG;
			}
			const auto rows = static_cast<Word>(bounds.size());
			Page next;
			next.rows_ = rows;
			next.source_ = source;
			next.indexCapacity_ = residentIndexCapacity;
			if (source == IndexSource::Native) {
				try {
					next.nativeCounts_.reserve(rows);
					for (const auto& bound : bounds)
						next.nativeCounts_.push_back(bound.count);
				} catch (...) {
					return E_OUTOFMEMORY;
				}
			}
			const Controls controls{ rows, static_cast<Word>(rejectOutside) };
			auto hr = MakeBuffer(device, sizeof(controls), D3D11_BIND_CONSTANT_BUFFER, 0, 0, &controls, next.controls_);
			if (FAILED(hr))
				return hr;
			hr = MakeBuffer(device, static_cast<UINT>(instances.size_bytes()), D3D11_BIND_VERTEX_BUFFER, 0, 0,
				instances.data(), next.instances_);
			if (FAILED(hr))
				return hr;
			hr = MakeBuffer(device, static_cast<UINT>(bounds.size_bytes()), D3D11_BIND_SHADER_RESOURCE,
				D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, sizeof(Bounds), bounds.data(), next.bounds_);
			if (FAILED(hr))
				return hr;
			D3D11_SHADER_RESOURCE_VIEW_DESC boundsView{};
			boundsView.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			boundsView.Buffer.NumElements = rows;
			hr = device->CreateShaderResourceView(next.bounds_.Get(), &boundsView, next.boundsView_.GetAddressOf());
			if (FAILED(hr))
				return hr;
			hr = MakeBuffer(device, ArgumentOffset(rows), D3D11_BIND_UNORDERED_ACCESS,
				D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS | D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS,
				0, nullptr, next.arguments_);
			if (FAILED(hr))
				return hr;
			D3D11_UNORDERED_ACCESS_VIEW_DESC argsView{};
			argsView.Format = DXGI_FORMAT_R32_TYPELESS;
			argsView.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			argsView.Buffer.NumElements = ArgumentOffset(rows) / sizeof(Word);
			argsView.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			hr = device->CreateUnorderedAccessView(next.arguments_.Get(), &argsView, next.argumentsView_.GetAddressOf());
			if (SUCCEEDED(hr))
				*this = std::move(next);
			return hr;
		}

		[[nodiscard]] explicit operator bool() const noexcept { return arguments_.Get() != nullptr; }
		[[nodiscard]] Word Rows() const noexcept { return rows_; }
		[[nodiscard]] Word Groups() const noexcept { return DispatchCount(rows_); }
		[[nodiscard]] ID3D11Buffer* ArgumentBuffer() const noexcept { return arguments_.Get(); }

		// The caller holds Atlas authority, bound the verified selector from
		// its own bytecode, and opened this preparation scope on the same context.
		[[nodiscard]] Preparation Prepare(ID3D11DeviceContext1* context, ImmediateDepth& scope,
			ID3D11ComputeShader* selector, ID3D11ShaderResourceView* world, ConstantWindow frame,
			std::uint64_t epoch, bool verify) noexcept
		{
			preparedEpoch_ = 0;
			if (!arguments_ || !scope.Uses(context) || !selector || !world || !epoch)
				return Preparation::Rejected;
			const ComputeBindings state{ selector, { boundsView_.Get() }, world, { controls_.Get() }, { argumentsView_.Get() } };
			if (!scope.Select(state, frame))
				return Preparation::Rejected;
			context->Dispatch(Groups(), 1, 1);
			if (!scope.Restore(verify))
				return Preparation::RestoreFault;
			preparedEpoch_ = epoch;
			return Preparation::Ready;
		}

		// Run once before the draw scope, while the certified producer has the
		// private replica and the real D3D buffer capacity available to inspect.
		[[nodiscard]] bool VerifyResidentIndexBuffer(const GeometryBindings& geometry) const noexcept
		{
			if (source_ != IndexSource::Resident || !geometry.residentIndices)
				return false;
			UINT width;
			switch (geometry.residentFormat) {
			case DXGI_FORMAT_R16_UINT: width = 2; break;
			case DXGI_FORMAT_R32_UINT: width = 4; break;
			default: return false;
			}
			D3D11_BUFFER_DESC desc{};
			geometry.residentIndices->GetDesc(&desc);
			return (desc.BindFlags & D3D11_BIND_INDEX_BUFFER) &&
			       !(desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) && desc.StructureByteStride == 0 &&
			       indexCapacity_ <= desc.ByteWidth / width;
		}

		[[nodiscard]] DepthBindings Draw(const GeometryBindings& geometry) const noexcept
		{
			if (!arguments_ || !geometry.shader || !geometry.layout || !geometry.worlds)
				return {};
			const bool native = source_ == IndexSource::Native;
			if (!native && (!geometry.positions || !geometry.residentIndices))
				return {};
			return { geometry.shader, { native ? nullptr : geometry.positions, nullptr, geometry.worlds },
				native ? nullptr : geometry.residentIndices, geometry.residentFormat,
				geometry.layout, instances_.Get(), sizeof(Instance), native, this };
		}

		// The caller holds native authority, attests selected argument bytes and
		// guards the current candidate bindings. Resident run proof must cover
		// the entire ordered interval with no intervening native effects.
		[[nodiscard]] Submission Submit(ID3D11DeviceContext1* context, const ImmediateDepth& scope,
			std::uint64_t epoch, Word first, Word count,
			bool signedTogether, NvMultiDraw extension = nullptr, const NativeArguments* native = nullptr) noexcept
		{
			if (!scope.Uses(context) || !scope.DrawFor(this) || !arguments_ ||
			    !epoch || epoch != preparedEpoch_ || !Fits(first, count, rows_) ||
			    (count != 1 && (source_ == IndexSource::Native || !signedTogether)))
				return Submission::Rejected;
			if (source_ == IndexSource::Native &&
			    (!native || native->first || native->base || native->count != nativeCounts_[first]))
				return Submission::Rejected;
			if (extension && count > 1) {
				const auto status = extension(context, count, arguments_.Get(), ArgumentOffset(first), sizeof(Arguments));
				if (status != 0) {
					preparedEpoch_ = 0;
					return Submission::ExtensionFault;
				}
				return Submission::Submitted;
			}
			for (Word i = 0; i < count; ++i)
				context->DrawIndexedInstancedIndirect(arguments_.Get(), ArgumentOffset(first + i));
			return Submission::Submitted;
		}

	private:
		Page& operator=(Page&&) = default;

		static HRESULT MakeBuffer(ID3D11Device* device, UINT bytes, UINT flags, UINT misc, UINT stride,
			const void* initial, ComPtr<ID3D11Buffer>& result) noexcept
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = bytes;
			desc.Usage = initial ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
			desc.BindFlags = flags;
			desc.MiscFlags = misc;
			desc.StructureByteStride = stride;
			const D3D11_SUBRESOURCE_DATA data{ initial, 0, 0 };
			return device->CreateBuffer(&desc, initial ? &data : nullptr, result.GetAddressOf());
		}

		Word rows_{}, indexCapacity_{};
		std::uint64_t preparedEpoch_{};
		IndexSource source_{};
		ComPtr<ID3D11Buffer> bounds_, controls_, instances_, arguments_;
		ComPtr<ID3D11ShaderResourceView> boundsView_;
		ComPtr<ID3D11UnorderedAccessView> argumentsView_;
		std::vector<Word> nativeCounts_;
	};
}
