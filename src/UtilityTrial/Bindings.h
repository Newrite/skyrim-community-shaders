#pragma once

#include "Policy.h"
#include "FramePipeline/Sources/StaticSources.h"
#include "UtilityTrial.h"
#include "UtilityWorldCapture.h"
#include "UtilityIdentity.h"
#include "UtilityFrame.h"
#include "UtilityOracle.h"
#include "UtilityDepthLane.h"
#include "Utils/D3D.h"

#include <wrl/client.h>
#include <array>
#include <cstring>

namespace UtilityTrial
{
	using Context = ID3D11DeviceContext;
	using Context1 = ID3D11DeviceContext1;
	using Record = UtilityWorldCapture::Pending;
	template <class T>
	using Ref = Microsoft::WRL::ComPtr<T>;
	constexpr auto slot = UtilityDepthLane::worldSrvSlot;
	static_assert(slot == 63 && UtilityDepthLane::worldSize == sizeof(Record::words));

	struct Resources
	{
		Ref<ID3D11Device> device;
		Ref<Context1> extended;
		Ref<ID3D11VertexShader> variant;
		Ref<ID3D11Buffer> buffer;
		Ref<ID3D11ShaderResourceView> view;

		[[nodiscard]] bool Attach(Context* context) noexcept
		{
			if (!context || context != globals::d3d::context || context->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return false;
			if (device || extended)
				return extended.Get() == context && globals::d3d::device == device.Get();
			Ref<Context1> next;
			Ref<ID3D11Device> owner;
			context->GetDevice(owner.GetAddressOf());
			if (owner.Get() != globals::d3d::device || !owner ||
				FAILED(context->QueryInterface(IID_PPV_ARGS(next.GetAddressOf()))) || next.Get() != context)
				return false;
			extended = std::move(next);
			device = std::move(owner);
			return true;
		}

		[[nodiscard]] bool Prepare() noexcept
		{
			if (variant && buffer && view)
				return true;
			if (!device)
				return false;
			static constexpr unsigned char object[] = {
#include "UtilitySingle.inl"
			};
			static_assert(sizeof(object) == 2296);
			Ref<ID3D11VertexShader> shader;
			if (device->CreateVertexShader(object, sizeof(object), nullptr, shader.GetAddressOf()) != S_OK)
				return false;
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = UtilityDepthLane::worldSize;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = desc.ByteWidth;
			Ref<ID3D11Buffer> backing;
			if (device->CreateBuffer(&desc, nullptr, backing.GetAddressOf()) != S_OK)
				return false;
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = 1;
			Ref<ID3D11ShaderResourceView> resource;
			if (device->CreateShaderResourceView(backing.Get(), &srv, resource.GetAddressOf()) != S_OK)
				return false;
			Util::SetResourceName(shader.Get(), "Utility trial single World VS");
			Util::SetResourceName(backing.Get(), "Utility trial World");
			Util::SetResourceName(resource.Get(), "Utility trial World SRV");
			variant = std::move(shader);
			buffer = std::move(backing);
			view = std::move(resource);
			return true;
		}
	};

	struct BindingReuseReport
	{
		std::uint64_t sourcePairs{}, proofWidthHits{}, widthHits{}, widthReads{};
		bool enabled{};
	};

	// Only immutable description metadata is reusable. Every lookup receives
	// the newly observed and pinned physical buffer object.
	class BindingWidths
	{
	public:
		void Reset() noexcept { world = {}; frame = {}; }

		[[nodiscard]] UINT Read(ID3D11Buffer* buffer, bool camera, BindingReuseReport& report) noexcept
		{
			const auto address = reinterpret_cast<std::uintptr_t>(buffer);
			auto& entry = camera ? frame : world[((address >> 4) ^ (address >> 10)) & (world.size() - 1)];
			if (entry.buffer.Get() == buffer) {
				++report.widthHits;
				return entry.byteWidth;
			}
			++report.widthReads;
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			if (desc.ByteWidth) {
				entry.buffer = buffer;
				entry.byteWidth = desc.ByteWidth;
			}
			return desc.ByteWidth;
		}

	private:
		struct Entry
		{
			Ref<ID3D11Buffer> buffer;
			UINT byteWidth{};
		};
		std::array<Entry, 16> world;
		Entry frame;
	};

	// Comparison keys hold references until the trial is discarded. Raw pointer
	// equality across two frames would let allocator reuse fake a certified draw.
	struct Binding
	{
		Ref<ID3D11VertexShader> vs;
		Ref<ID3D11InputLayout> layout;
		Ref<ID3D11Buffer> vertex, index, frame, world;
		Ref<ID3D11DepthStencilView> depth;
		UINT count{}, stride{}, cameraFirst{}, cameraCount{}, worldWidth{}, frameWidth{};
		std::uint64_t shaderEpoch{};

		[[nodiscard]] bool Same(const Binding& other) const noexcept
		{
			return vs && vs.Get() == other.vs.Get() && layout.Get() == other.layout.Get() &&
			       vertex.Get() == other.vertex.Get() && index.Get() == other.index.Get() &&
			       frame.Get() == other.frame.Get() && world.Get() == other.world.Get() &&
			       depth.Get() == other.depth.Get() && count == other.count && stride == other.stride &&
			       shaderEpoch == other.shaderEpoch;
		}

		[[nodiscard]] Result Inspect(Context1* c, const Record& p) noexcept
		{
			return InspectPhysical(c, p, nullptr, nullptr, nullptr);
		}

		template <class Describe>
		[[nodiscard]] Result InspectSource(Context1* c, const Record& p, BindingWidths& widths, BindingReuseReport& report,
			const FramePipeline::Sources::Snapshot& source, const UtilityQueryObserver::DrawGuard& guard,
			FramePipeline::Sources::DrawWitness& witness, bool& sourceValid, const Binding* prior, Describe describe) noexcept
		{
			sourceValid = false;
			const auto result = InspectPhysical(c, p, &widths, &report, prior);
			if (result == Result::Ready) {
				witness = describe(p, *this);
				// The active source proves immutable native descriptions at
				// enrollment. Its identity is rechecked after the final getter.
				sourceValid = FramePipeline::Sources::ValidateDraw(source, witness, guard);
				report.sourcePairs += sourceValid;
			}
			return result;
		}

	private:
		[[nodiscard]] static UINT ByteWidth(ID3D11Buffer* buffer, bool camera, BindingWidths* widths,
			BindingReuseReport* report, const Binding* prior) noexcept
		{
			if (prior) {
				const auto& retained = camera ? prior->frame : prior->world;
				const auto byteWidth = camera ? prior->frameWidth : prior->worldWidth;
				if (buffer == retained.Get() && byteWidth) {
					++report->proofWidthHits;
					return byteWidth;
				}
			}
			if (widths)
				return widths->Read(buffer, camera, *report);
			D3D11_BUFFER_DESC desc{};
			buffer->GetDesc(&desc);
			return desc.ByteWidth;
		}

		[[nodiscard]] Result InspectPhysical(Context1* c, const Record& p, BindingWidths* widths,
			BindingReuseReport* report, const Binding* prior) noexcept
		{
			shaderEpoch = UtilityIdentity::Generation();
			UINT instances = 0;
			c->VSGetShader(vs.GetAddressOf(), nullptr, &instances);
			if (!vs || vs.Get() != p.gpuVS || instances)
				return Result::Shader;
			if (!UtilityIdentity::Matches(vs.Get()) || UtilityIdentity::Generation() != shaderEpoch)
				return Result::Bytecode;
			Ref<ID3D11PixelShader> ps;
			Ref<ID3D11GeometryShader> gs;
			Ref<ID3D11HullShader> hs;
			Ref<ID3D11DomainShader> ds;
			c->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
			c->GSGetShader(gs.GetAddressOf(), nullptr, nullptr);
			c->HSGetShader(hs.GetAddressOf(), nullptr, nullptr);
			c->DSGetShader(ds.GetAddressOf(), nullptr, nullptr);
			if (ps || gs || hs || ds)
				return Result::Stages;
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			c->IAGetPrimitiveTopology(&topology);
			c->IAGetInputLayout(layout.GetAddressOf());
			DXGI_FORMAT format{};
			UINT vbOffset{}, ibOffset{};
			c->IAGetIndexBuffer(index.GetAddressOf(), &format, &ibOffset);
			c->IAGetVertexBuffers(0, 1, vertex.GetAddressOf(), &stride, &vbOffset);
			count = p.indexCount;
			if (topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST || !layout ||
				!index || !vertex || index.Get() != p.indexBuffer || vertex.Get() != p.vertexBuffer ||
				format != DXGI_FORMAT_R16_UINT || ibOffset || vbOffset || !stride ||
				!utility_oracle::AllowedCount(count, 12288))
				return Result::IA;
			if (!widths) {
				D3D11_BUFFER_DESC ib{}, vb{};
				index->GetDesc(&ib);
				vertex->GetDesc(&vb);
				if (ib.ByteWidth / 2 < count || vb.ByteWidth < stride ||
					!(ib.BindFlags & D3D11_BIND_INDEX_BUFFER) || !(vb.BindFlags & D3D11_BIND_VERTEX_BUFFER) ||
					ib.Usage == D3D11_USAGE_DYNAMIC || vb.Usage == D3D11_USAGE_DYNAMIC)
					return Result::IA;
			}
			c->OMGetRenderTargets(0, nullptr, depth.GetAddressOf());
			if (!depth || depth.Get() != p.expectedMainDSV)
				return Result::Output;
			Ref<ID3D11Predicate> predicate;
			BOOL value{};
			c->GetPredication(predicate.GetAddressOf(), &value);
			if (predicate)
				return Result::Predicate;
			UINT start{}, span{};
			c->VSGetConstantBuffers1(2, 1, world.GetAddressOf(), &start, &span);
			if (!world || world.Get() != p.worldBuffer)
				return Result::World;
			worldWidth = ByteWidth(world.Get(), false, widths, report, prior);
			if (worldWidth != p.worldBytes || !WholeRange(start, span, worldWidth, 80))
				return Result::World;
			c->VSGetConstantBuffers1(12, 1, frame.GetAddressOf(), &start, &span);
			if (!frame)
				return Result::FrameBuffer;
			frameWidth = ByteWidth(frame.Get(), true, widths, report, prior);
			if (!WholeRange(start, span, frameWidth, 192))
				return Result::FrameBuffer;
			cameraFirst = start;
			cameraCount = span;
			if (!UtilityFrame::Matches(c, frame.Get()))
				return Result::FrameSource;
			Ref<ID3D11ShaderResourceView> srv;
			c->VSGetShaderResources(slot, 1, srv.GetAddressOf());
			if (srv)
				return Result::Occupied;
			return Result::Ready;
		}
	};

	[[nodiscard]] inline bool Bound(Context* ctx, ID3D11VertexShader* shader, ID3D11ShaderResourceView* srv) noexcept
	{
		Ref<ID3D11VertexShader> actual;
		Ref<ID3D11ShaderResourceView> view;
		UINT instances{};
		ctx->VSGetShader(actual.GetAddressOf(), nullptr, &instances);
		ctx->VSGetShaderResources(slot, 1, view.GetAddressOf());
		return !instances && actual.Get() == shader && view.Get() == srv;
	}
}
