#include "LiveStream.h"

#include "Globals.h"
#include "LabShadow.h"
#include "LiveStreamUtilityCode.h"
#include "LiveStreamSnapshotPacket.h"
#include "State.h"
#include "Util.h"

#include <array>
#include <atomic>
#include <cstring>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <span>
#include <wrl/client.h>

#pragma comment(lib, "d3dcompiler.lib")

namespace LiveStream
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Json = nlohmann::json;
		constexpr UINT capacity = 16;
		constexpr UINT matrixBytes = 64;
		constexpr uint64_t positionOnly = 0xffull | (1ull << 44) | (1ull << 54);
		enum class Mode : uint32_t { Off, Audit, Apply, Snapshot, SnapshotCull };
		constexpr bool UsesSnapshot(Mode m) { return m == Mode::Snapshot || m == Mode::SnapshotCull; }
		constexpr bool Applies(Mode m) { return m == Mode::Apply || UsesSnapshot(m); }
		enum Counter : size_t {
			Seen, WrongPass, Geometry, LooseCandidates, LoosePairs, Shader, Pipeline, Constants,
			Resources, Eligible, Groups, GroupMembers, NativeReplays, StreamDraws, SavedCalls,
			Frames, DrawsOutside, ShaderVariant, ShaderCode, PipelineStages, PipelineStreamOutput,
			PipelineOutput, PipelineDepthState, PipelineRasterState, PipelineInput, PipelineBoundIdentity,
			SnapshotCopies, SnapshotDispatches, SnapshotPositionScans, SnapshotGroupFallbacks, SnapshotNoFollowing,
			SnapshotLegacyShape, SnapshotLegacyVertex, SnapshotLegacyPrecision, SnapshotLayoutUnobserved,
			SnapshotLayoutUnsupported, SnapshotInvalidVertexStride, SnapshotVertexBufferBudget,
			SnapshotVertexRange, SnapshotPositionBufferAllocation, SnapshotPositionViewAllocation, Count
		};
		constexpr std::array names{
			"seen", "outsideOpaqueUtility", "ineligibleGeometry", "looseCandidates", "looseAdjacentPairs",
			"ineligibleShader", "ineligiblePipeline", "ineligibleConstants", "allocationOrCompileFailures",
			"eligible", "groupsOfTwoOrMore", "groupMembers", "nativeSingletonReplays", "indirectDraws",
			"omittedDrawIndexed", "completedFrames", "outsideCascade", "shaderVariant", "shaderBytecode",
			"pipelineStagesOrPredication", "pipelineStreamOutput", "pipelineOutput", "pipelineDepthState",
			"pipelineRasterState", "pipelineInput", "pipelineBoundIdentity",
			"snapshotCopies", "snapshotDispatches", "snapshotPositionScans", "snapshotGroupFallbacks", "snapshotNoFollowingGeometry",
			"snapshotLegacyShapeRejected", "snapshotLegacyVertexRejected", "snapshotLegacyFullPrecisionRejected",
			"snapshotLayoutUnobserved", "snapshotLayoutUnsupported", "snapshotInvalidVertexStride", "snapshotVertexBufferBudget",
			"snapshotVertexRange", "snapshotPositionBufferAllocation", "snapshotPositionViewAllocation"
		};
		static_assert(names.size() == Count);
		std::array<std::atomic<uint64_t>, Count> counters{};
		std::atomic<Mode> request{ Mode::Off };
		std::atomic<Mode> active{ Mode::Off };
		std::atomic<uint32_t> remaining{};
		std::atomic<uint32_t> renderThread{};
		std::mutex controlMutex;

		enum class PositionLayout : uint32_t { Unobserved, Unsupported, SlotZeroFloat4 };
		constexpr GUID positionLayoutTag{ 0x924ad61b, 0x393a, 0x4af5, { 0x91, 0x73, 0x37, 0x1e, 0x42, 0x51, 0x9f, 0x46 } };
		bool layoutWitnessInstalled{};

		struct CreateObservedInputLayout
		{
			static HRESULT WINAPI thunk(ID3D11Device* device, const D3D11_INPUT_ELEMENT_DESC* elements,
				UINT count, const void* shader, SIZE_T shaderBytes, ID3D11InputLayout** result)
			{
				const auto hr = func(device, elements, count, shader, shaderBytes, result);
				if (SUCCEEDED(hr) && elements && result && *result) {
					auto proof = PositionLayout::Unsupported;
					for (UINT i = 0; i < count; ++i) {
						const auto& e = elements[i];
						if (!e.SemanticName || _stricmp(e.SemanticName, "POSITION") || e.SemanticIndex)
							continue;
						if (e.Format == DXGI_FORMAT_R32G32B32A32_FLOAT && !e.InputSlot && !e.AlignedByteOffset &&
							e.InputSlotClass == D3D11_INPUT_PER_VERTEX_DATA && !e.InstanceDataStepRate)
							proof = PositionLayout::SlotZeroFloat4;
						break;
					}
					(*result)->SetPrivateData(positionLayoutTag, sizeof(proof), &proof);
				}
				return hr;
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		PositionLayout ReadLayoutWitness(ID3D11InputLayout* layout) noexcept
		{
			PositionLayout proof{};
			UINT bytes = sizeof(proof);
			const auto result = layout->GetPrivateData(positionLayoutTag, &bytes, &proof);
			return SUCCEEDED(result) && bytes == sizeof(proof) ? proof : PositionLayout::Unobserved;
		}

		struct ConstantsRange
		{
			ComPtr<ID3D11Buffer> buffer;
			UINT offset{}, size{}, bytes{};
		};

		struct DrawState
		{
			ComPtr<ID3D11Buffer> vertex, index;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11DepthStencilView> depth;
			ComPtr<ID3D11DepthStencilState> test;
			ComPtr<ID3D11RasterizerState> raster;
			ConstantsRange world, view;
			D3D11_VIEWPORT viewport{};
			D3D11_RECT scissor{};
			UINT stride{}, scissorCount{}, stencil{}, count{}, first{}, cascade{}, descriptor{}, vertexCount{};
			PositionLayout positionLayout{};
			bool legacyTriShape{}, legacyVertex{}, legacyFullPrecision{};
			INT base{};
			DXGI_FORMAT format{};
			bool SamePacket(const DrawState& other) const noexcept
			{
				return vertex == other.vertex && index == other.index && count == other.count && first == other.first &&
					base == other.base && stride == other.stride && format == other.format && layout == other.layout &&
					vs == other.vs && depth == other.depth && test == other.test && stencil == other.stencil &&
					raster == other.raster && cascade == other.cascade && descriptor == other.descriptor &&
					vertexCount == other.vertexCount && positionLayout == other.positionLayout &&
					scissorCount == other.scissorCount &&
					!std::memcmp(&viewport, &other.viewport, sizeof(viewport)) &&
					!std::memcmp(&scissor, &other.scissor, sizeof(scissor));
			}
		};

		struct LooseGeometry
		{
			const void* vertex{}, *index{};
			UINT count{}, cascade{};
			bool operator==(const LooseGeometry&) const = default;
		};

		struct ResourcesOwner
		{
			ComPtr<ID3D11DeviceContext1> context;
			ComPtr<ID3D11Device> device;
			ComPtr<ID3DDeviceContextState> scratch;
			ComPtr<ID3D11ComputeShader> capture;
			ComPtr<ID3D11VertexShader> project, projectClamped;
			ComPtr<ID3D11Buffer> matrices, indirect, singletonWorld, singletonView;
			ComPtr<ID3D11ShaderResourceView> instances;
			std::array<ComPtr<ID3D11UnorderedAccessView>, capacity> matrixSlots;
			bool initializationFailed{};
		};

		ResourcesOwner gpu;
		GpuCasterSnapshot::Stream snapshotStream;
		ComPtr<ID3D11DeviceContext1> snapshotFailedContext;
		std::array<std::array<UINT, 4>, GpuCasterSnapshot::capacity> snapshotRanges;
		ID3D11DeviceContext* immediate{};
		DrawState queued;
		IndexedCall nativeCall{};
		LooseGeometry previousLoose;
		UINT groupSize{};
		bool internal{};

		bool KnownUtilityCode(const RE::BSGraphics::VertexShader& shader) noexcept
		{
			// Compare executable DXBC only. Debug information or different cache names
			// must not make a reviewed program ineligible.
			const auto code = std::span(shader.rawBytecode, shader.byteCodeSize);
			const auto expected = shader.id == 0xc000 ?
				std::span<const uint32_t>(UtilityCode::clamped) : std::span<const uint32_t>(UtilityCode::plain);
			if (code.size() < 32 || std::memcmp(code.data(), "DXBC", 4))
				return false;
			const auto read = [&code](size_t offset) {
				uint32_t n{};
				std::memcpy(&n, code.data() + offset, sizeof(n));
				return n;
			};
			const size_t chunks = read(28);
			if (read(24) != code.size() || chunks > (code.size() - 32) / 4)
				return false;
			for (size_t i = 0; i < chunks; ++i) {
				const size_t offset = read(32 + 4 * i);
				if (offset > code.size() - 8)
					return false;
				if (std::memcmp(code.data() + offset, "SHEX", 4) && std::memcmp(code.data() + offset, "SHDR", 4))
					continue;
				const size_t bytes = read(offset + 4);
				return bytes == expected.size_bytes() && bytes <= code.size() - offset - 8 &&
					!std::memcmp(code.data() + offset + 8, expected.data(), bytes);
			}
			return false;
		}

		void Inc(Counter name, uint64_t amount = 1) noexcept
		{
			counters[name].fetch_add(amount, std::memory_order_relaxed);
		}

		bool Current(ID3D11DeviceContext* ctx) noexcept
		{
			return renderThread.load(std::memory_order_relaxed) == GetCurrentThreadId() && !internal && ctx == immediate;
		}

		bool GetRange(ID3D11DeviceContext1* ctx, UINT slot, UINT required, ConstantsRange& out) noexcept
		{
			ctx->VSGetConstantBuffers1(slot, 1, out.buffer.GetAddressOf(), &out.offset, &out.size);
			if (!out.buffer || out.size < required || out.offset > 0x1000000)
				return false;
			D3D11_BUFFER_DESC desc{};
			out.buffer->GetDesc(&desc);
			out.bytes = desc.ByteWidth;
			return desc.BindFlags == D3D11_BIND_CONSTANT_BUFFER && !desc.MiscFlags &&
				uint64_t(out.offset + required) * 16 <= out.bytes && out.bytes <= 2 * 1024 * 1024;
		}

		bool Init(ID3D11DeviceContext* ctx) noexcept
		{
			if (gpu.context.Get() == ctx)
				return !gpu.initializationFailed;
			gpu = {};
			if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(gpu.context.GetAddressOf()))))
				return false;
			gpu.initializationFailed = true;
			ctx->GetDevice(gpu.device.GetAddressOf());
			ComPtr<ID3D11Device1> device1;
			if (!gpu.device || FAILED(gpu.device.As(&device1)) || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE)
				return false;
			constexpr auto level = D3D_FEATURE_LEVEL_11_0;
			if (FAILED(device1->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION,
					__uuidof(ID3D11Device), nullptr, gpu.scratch.GetAddressOf())))
				return false;
			const auto compile = [](const char* entry, const char* target, ComPtr<ID3DBlob>& code) {
				ComPtr<ID3DBlob> diagnostics;
				if (SUCCEEDED(D3DCompileFromFile(L"Data/Shaders/LiveStream/Caster.hlsl", nullptr, nullptr, entry, target,
						D3DCOMPILE_OPTIMIZATION_LEVEL3 | D3DCOMPILE_ENABLE_STRICTNESS, 0,
						code.ReleaseAndGetAddressOf(), diagnostics.GetAddressOf())))
					return true;
				logger::warn("[LiveStream] Could not compile {}: {}", entry,
					diagnostics ? static_cast<const char*>(diagnostics->GetBufferPointer()) : "missing shader or compiler error");
				return false;
			};
			ComPtr<ID3DBlob> code;
			if (!compile("Capture", "cs_5_0", code) ||
				FAILED(gpu.device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, gpu.capture.GetAddressOf())) ||
				!compile("Project", "vs_5_0", code) ||
				FAILED(gpu.device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, gpu.project.GetAddressOf())) ||
				!compile("ProjectClamped", "vs_5_0", code) ||
				FAILED(gpu.device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, gpu.projectClamped.GetAddressOf())))
				return false;
			D3D11_BUFFER_DESC matrixDesc{};
			matrixDesc.ByteWidth = capacity * matrixBytes;
			matrixDesc.Usage = D3D11_USAGE_DEFAULT;
			matrixDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			matrixDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			matrixDesc.StructureByteStride = matrixBytes;
			if (FAILED(gpu.device->CreateBuffer(&matrixDesc, nullptr, gpu.matrices.GetAddressOf())) ||
				FAILED(gpu.device->CreateShaderResourceView(gpu.matrices.Get(), nullptr, gpu.instances.GetAddressOf())))
				return false;
			D3D11_UNORDERED_ACCESS_VIEW_DESC viewDesc{};
			viewDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			viewDesc.Buffer.NumElements = 1;
			for (UINT i = 0; i < capacity; ++i) {
				viewDesc.Buffer.FirstElement = i;
				if (FAILED(gpu.device->CreateUnorderedAccessView(gpu.matrices.Get(), &viewDesc, gpu.matrixSlots[i].GetAddressOf())))
					return false;
			}
			D3D11_BUFFER_DESC indirectDesc{};
			indirectDesc.ByteWidth = 5 * sizeof(uint32_t);
			indirectDesc.Usage = D3D11_USAGE_DEFAULT;
			indirectDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
			if (FAILED(gpu.device->CreateBuffer(&indirectDesc, nullptr, gpu.indirect.GetAddressOf())))
				return false;
			gpu.initializationFailed = false;
			return true;
		}

		bool SnapshotNative(ID3D11DeviceContext* ctx, const DrawState& state) noexcept
		{
			const auto copy = [ctx](const ConstantsRange& source, ComPtr<ID3D11Buffer>& destination) {
				D3D11_BUFFER_DESC desc{};
				if (destination)
					destination->GetDesc(&desc);
				if (desc.ByteWidth != source.bytes) {
					desc.ByteWidth = source.bytes;
					desc.Usage = D3D11_USAGE_DEFAULT;
					desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
					if (FAILED(gpu.device->CreateBuffer(&desc, nullptr, destination.ReleaseAndGetAddressOf())))
						return false;
				}
				ctx->CopyResource(destination.Get(), source.buffer.Get());
				return true;
			};
			return copy(state.world, gpu.singletonWorld) && copy(state.view, gpu.singletonView);
		}

		void CaptureMatrices(const DrawState& state, UINT slot) noexcept
		{
			auto* ctx = gpu.context.Get();
			ComPtr<ID3DDeviceContextState> native;
			internal = true;
			ctx->SwapDeviceContextState(gpu.scratch.Get(), native.GetAddressOf());
			std::array buffers{ state.world.buffer.Get(), state.view.buffer.Get() };
			const std::array first{ state.world.offset, state.view.offset }, count{ state.world.size, state.view.size };
			ctx->CSSetConstantBuffers1(0, static_cast<UINT>(buffers.size()), buffers.data(), first.data(), count.data());
			ctx->CSSetShader(gpu.capture.Get(), nullptr, 0);
			auto* output = gpu.matrixSlots[slot].Get();
			ctx->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
			ctx->Dispatch(1, 1, 1);
			ctx->ClearState();
			ctx->SwapDeviceContextState(native.Get(), nullptr);
			internal = false;
		}

		void FlushPacket(ID3D11DeviceContext* ctx) noexcept
		{
			if (!groupSize)
				return;
			const auto mode = active.load(std::memory_order_relaxed);
			if (groupSize > 1) {
				Inc(Groups);
				Inc(GroupMembers, groupSize);
			}
			if (Applies(mode)) {
				auto* c = gpu.context.Get();
				internal = true;
				bool snapshotReady = false;
				if (UsesSnapshot(mode) && groupSize > 1) {
					bool scanned = false;
					const bool culling = mode == Mode::SnapshotCull;
					if (culling) {
						if (!queued.legacyTriShape)
							Inc(SnapshotLegacyShape);
						if (!queued.legacyVertex)
							Inc(SnapshotLegacyVertex);
						if (!queued.legacyFullPrecision)
							Inc(SnapshotLegacyPrecision);
					}
					using Scan = GpuCasterSnapshot::ScanRejection;
					Scan denial{};
					snapshotReady = snapshotStream.Prepare(groupSize, queued.vertex.Get(), queued.stride,
						queued.vertexCount, queued.count, queued.first, queued.base,
						culling && queued.positionLayout == PositionLayout::SlotZeroFloat4, &scanned, &denial);
					if (culling && snapshotReady && !scanned) {
						if (queued.positionLayout == PositionLayout::Unobserved)
							Inc(SnapshotLayoutUnobserved);
						else if (queued.positionLayout == PositionLayout::Unsupported)
							Inc(SnapshotLayoutUnsupported);
						else if (denial == Scan::InvalidStride)
							Inc(SnapshotInvalidVertexStride);
						else if (denial == Scan::Budget)
							Inc(SnapshotVertexBufferBudget);
						else if (denial == Scan::Range)
							Inc(SnapshotVertexRange);
						else if (denial == Scan::BufferAllocation)
							Inc(SnapshotPositionBufferAllocation);
						else if (denial == Scan::ViewAllocation)
							Inc(SnapshotPositionViewAllocation);
					}
					if (snapshotReady)
						Inc(SnapshotDispatches);
					else
						Inc(SnapshotGroupFallbacks);
					if (scanned)
						Inc(SnapshotPositionScans);
				}
				ComPtr<ID3DDeviceContextState> native;
				c->SwapDeviceContextState(gpu.scratch.Get(), native.GetAddressOf());
				auto* vertex = queued.vertex.Get();
				const UINT zero = 0;
				c->IASetVertexBuffers(0, 1, &vertex, &queued.stride, &zero);
				c->IASetIndexBuffer(queued.index.Get(), queued.format, 0);
				c->IASetInputLayout(queued.layout.Get());
				c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				c->OMSetRenderTargets(0, nullptr, queued.depth.Get());
				c->OMSetDepthStencilState(queued.test.Get(), queued.stencil);
				c->RSSetState(queued.raster.Get());
				c->RSSetViewports(1, &queued.viewport);
				c->RSSetScissorRects(queued.scissorCount, &queued.scissor);
				if (UsesSnapshot(mode)) {
					if (snapshotReady) {
						snapshotStream.Draw(queued.descriptor == 0xc000);
						Inc(StreamDraws);
						Inc(SavedCalls, groupSize - 1);
					} else {
						c->VSSetShader(queued.vs.Get(), nullptr, 0);
						for (UINT i = 0; i < groupSize; ++i) {
							auto* world = snapshotStream.CapturedWorld(i);
							auto* view = snapshotStream.CapturedView(i);
							const auto& range = snapshotRanges[i];
							c->VSSetConstantBuffers1(2, 1, &world, &range[0], &range[1]);
							c->VSSetConstantBuffers1(12, 1, &view, &range[2], &range[3]);
							nativeCall(ctx, queued.count, queued.first, queued.base);
							Inc(NativeReplays);
						}
					}
				} else if (groupSize == 1) {
					c->VSSetShader(queued.vs.Get(), nullptr, 0);
					auto* world = gpu.singletonWorld.Get();
					auto* view = gpu.singletonView.Get();
					c->VSSetConstantBuffers1(2, 1, &world, &queued.world.offset, &queued.world.size);
					c->VSSetConstantBuffers1(12, 1, &view, &queued.view.offset, &queued.view.size);
					nativeCall(ctx, queued.count, queued.first, queued.base);
					Inc(NativeReplays);
				} else {
					auto* shader = queued.descriptor == 0xc000 ? gpu.projectClamped.Get() : gpu.project.Get();
					c->VSSetShader(shader, nullptr, 0);
					auto* input = gpu.instances.Get();
					c->VSSetShaderResources(0, 1, &input);
					const std::array args{ queued.count, groupSize, queued.first, static_cast<UINT>(queued.base), 0u };
					c->UpdateSubresource(gpu.indirect.Get(), 0, nullptr, args.data(), 0, 0);
					c->DrawIndexedInstancedIndirect(gpu.indirect.Get(), 0);
					Inc(StreamDraws);
					Inc(SavedCalls, groupSize - 1);
				}
				c->ClearState();
				c->SwapDeviceContextState(native.Get(), nullptr);
				internal = false;
			}
			queued = {};
			groupSize = 0;
		}

		Counter ReadState(ID3D11DeviceContext* ctx, DrawState& out) noexcept
		{
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11GeometryShader> gs;
			ComPtr<ID3D11HullShader> hs;
			ComPtr<ID3D11DomainShader> ds;
			ComPtr<ID3D11Predicate> predicate;
			BOOL predication{};
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
			UINT classCount = static_cast<UINT>(classes.size());
			ctx->VSGetShader(out.vs.GetAddressOf(), classes.data(), &classCount);
			for (UINT i = 0; i < classCount; ++i)
				if (classes[i])
					classes[i]->Release();
			ctx->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
			ctx->GSGetShader(gs.GetAddressOf(), nullptr, nullptr);
			ctx->HSGetShader(hs.GetAddressOf(), nullptr, nullptr);
			ctx->DSGetShader(ds.GetAddressOf(), nullptr, nullptr);
			ctx->GetPredication(predicate.GetAddressOf(), &predication);
			if (!out.vs || classCount || ps || gs || hs || ds || predicate)
				return PipelineStages;
			std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> outputs{};
			ctx->SOGetTargets(static_cast<UINT>(outputs.size()), outputs.data());
			bool streamOut = false;
			for (auto* object : outputs) {
				if (object) {
					object->Release();
					streamOut = true;
				}
			}
			if (streamOut)
				return PipelineStreamOutput;
			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
			ctx->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), out.depth.GetAddressOf());
			bool color = false;
			for (auto* object : targets) {
				if (object) {
					object->Release();
					color = true;
				}
			}
			if (color || !out.depth)
				return PipelineOutput;
			D3D11_DEPTH_STENCIL_VIEW_DESC dsvDesc{};
			out.depth->GetDesc(&dsvDesc);
			if (dsvDesc.Format != DXGI_FORMAT_D16_UNORM || dsvDesc.Flags ||
				dsvDesc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2DARRAY || dsvDesc.Texture2DArray.ArraySize != 1)
				return PipelineOutput;
			ctx->OMGetDepthStencilState(out.test.GetAddressOf(), &out.stencil);
			ComPtr<ID3D11BlendState> blend;
			std::array<float, 4> blendFactor{};
			UINT sampleMask{};
			ctx->OMGetBlendState(blend.GetAddressOf(), blendFactor.data(), &sampleMask);
			if (!(sampleMask & 1u))
				return PipelineOutput;
			if (!out.test)
				return PipelineDepthState;
			D3D11_DEPTH_STENCIL_DESC depth{};
			out.test->GetDesc(&depth);
			if (!depth.DepthEnable || depth.DepthWriteMask != D3D11_DEPTH_WRITE_MASK_ALL || depth.StencilEnable ||
				(depth.DepthFunc != D3D11_COMPARISON_LESS && depth.DepthFunc != D3D11_COMPARISON_LESS_EQUAL))
				return PipelineDepthState;
			ctx->RSGetState(out.raster.GetAddressOf());
			UINT viewCount = 0;
			ctx->RSGetViewports(&viewCount, nullptr);
			ctx->RSGetScissorRects(&out.scissorCount, nullptr);
			if (viewCount != 1 || out.scissorCount > 1 || !out.raster)
				return PipelineRasterState;
			ctx->RSGetViewports(&viewCount, &out.viewport);
			if (out.scissorCount)
				ctx->RSGetScissorRects(&out.scissorCount, &out.scissor);
			UINT offset{}, indexOffset{};
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			ctx->IAGetVertexBuffers(0, 1, out.vertex.GetAddressOf(), &out.stride, &offset);
			ctx->IAGetIndexBuffer(out.index.GetAddressOf(), &out.format, &indexOffset);
			ctx->IAGetInputLayout(out.layout.GetAddressOf());
			ctx->IAGetPrimitiveTopology(&topology);
			if (!out.vertex || !out.index || !out.layout || offset || indexOffset || out.stride < 16 ||
				(out.format != DXGI_FORMAT_R16_UINT && out.format != DXGI_FORMAT_R32_UINT) ||
				topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST)
				return PipelineInput;
			D3D11_BUFFER_DESC vertex{}, index{};
			out.vertex->GetDesc(&vertex);
			out.index->GetDesc(&index);
			const auto staticBuffer = [](const D3D11_BUFFER_DESC& b, UINT bind) {
				return (b.Usage == D3D11_USAGE_IMMUTABLE || b.Usage == D3D11_USAGE_DEFAULT) &&
					!b.CPUAccessFlags && !b.MiscFlags && b.BindFlags == bind;
			};
			return staticBuffer(vertex, D3D11_BIND_VERTEX_BUFFER) && staticBuffer(index, D3D11_BIND_INDEX_BUFFER) ?
				Eligible : PipelineInput;
		}
	}

	void InstallLayoutWitness(ID3D11DeviceContext* ctx)
	{
		if (!ctx || layoutWitnessInstalled ||
			!std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\LiveStream.enable)"))
			return;
		ComPtr<ID3D11Device> device;
		ctx->GetDevice(device.GetAddressOf());
		if (device) {
			stl::detour_vfunc<11, CreateObservedInputLayout>(device.Get());
			layoutWitnessInstalled = true;
		}
	}

	bool Enabled() noexcept { return active.load(std::memory_order_relaxed) != Mode::Off; }
	bool Busy() noexcept { return request.load(std::memory_order_acquire) != Mode::Off || Enabled(); }

	void BeginFrame(ID3D11DeviceContext* ctx) noexcept
	{
		if (!ctx)
			return;
		const auto wanted = request.load(std::memory_order_acquire);
		if (wanted == Mode::Off)
			return;
		immediate = ctx;
		renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		active.store(wanted, std::memory_order_release);
	}

	void EndFrame(ID3D11DeviceContext* ctx) noexcept
	{
		if (!Enabled() || !Current(ctx))
			return;
		Flush(ctx);
		Inc(Frames);
		if (request.load(std::memory_order_relaxed) == Mode::Off || remaining.fetch_sub(1) <= 1)
			request.store(Mode::Off, std::memory_order_release);
		active.store(Mode::Off, std::memory_order_release);
		immediate = nullptr;
	}

	void Flush(ID3D11DeviceContext* ctx) noexcept
	{
		if (Enabled() && Current(ctx)) {
			FlushPacket(ctx);
			previousLoose = {};
		}
	}

	bool TryIndexed(ID3D11DeviceContext* ctx, const RE::BSRenderPass* pass, uint32_t count,
		uint32_t first, int32_t base, IndexedCall original) noexcept
	{
		if (!Enabled() || !Current(ctx))
			return false;
		const auto fail = [&](Counter reason) {
			Inc(reason);
			Flush(ctx);
			return false;
		};
		Inc(Seen);
		const auto cascade = LabShadow::CurrentCascade();
		if (!cascade)
			return fail(DrawsOutside);
		const auto* state = globals::state;
		if (!pass || !pass->geometry || !original || !pass->shader ||
			pass->shader->shaderType.get() != RE::BSShader::Type::Utility || !state ||
			state->currentShader != pass->shader || state->currentPixelDescriptor != 0x2000)
			return fail(WrongPass);
		auto* shape = pass->geometry->AsTriShape();
		const auto* ref = shape ? shape->GetUserData() : nullptr;
		const auto* object = ref ? ref->GetBaseObject() : nullptr;
		if (!shape || !object || object->GetFormType() != RE::FormType::Static ||
			!shape->parent || shape->controllers || first || base || !count ||
			count != 3u * shape->GetTrishapeRuntimeData().triangleCount)
			return fail(Geometry);
		const auto& geo = shape->GetGeometryRuntimeData();
		if (geo.skinInstance || (geo.alphaProperty &&
				(geo.alphaProperty->GetAlphaTesting() || geo.alphaProperty->GetAlphaBlending())) ||
			!geo.rendererData || !geo.rendererData->vertexBuffer || !geo.rendererData->indexBuffer)
			return fail(Geometry);
		const LooseGeometry loose{ geo.rendererData->vertexBuffer, geo.rendererData->indexBuffer, count, *cascade };
		Inc(LooseCandidates);
		if (loose == previousLoose)
			Inc(LoosePairs);
		previousLoose = loose;

		const auto reject = [&](Counter reason) {
			Inc(reason);
			FlushPacket(ctx);
			return false;
		};
		const auto mode = active.load(std::memory_order_relaxed);
		const auto hasMatchingFollower = [&]() noexcept {
			const auto* next = pass->passGroupNext;
			if (!next || next == pass || next->shader != pass->shader || !next->geometry)
				return false;
			auto* nextShape = next->geometry->AsTriShape();
			if (!nextShape || 3u * nextShape->GetTrishapeRuntimeData().triangleCount != count)
				return false;
			const auto& nextGeometry = nextShape->GetGeometryRuntimeData();
			return nextGeometry.rendererData && !nextGeometry.skinInstance &&
				nextGeometry.rendererData->vertexBuffer == geo.rendererData->vertexBuffer &&
				nextGeometry.rendererData->indexBuffer == geo.rendererData->indexBuffer;
		};
		// Looking ahead is a workload gate only. It never authorizes or
		// substitutes a future pass, and the next actual draw must still match.
		if (UsesSnapshot(mode) && !groupSize && !hasMatchingFollower())
			return reject(SnapshotNoFollowing);
		const auto* vs = state->customVertexShader;
		const auto descriptor = state->modifiedVertexDescriptor;
		if (!vs || vs->id != descriptor || vs->vertexDesc != positionOnly ||
			(descriptor != 0x2000 && descriptor != 0x4000 && descriptor != 0xc000)) {
			Inc(ShaderVariant);
			return reject(Shader);
		}
		if (!KnownUtilityCode(*vs)) {
			Inc(ShaderCode);
			return reject(Shader);
		}
		DrawState draw;
		draw.descriptor = descriptor;
		draw.count = count;
		draw.first = first;
		draw.base = base;
		draw.cascade = *cascade;
		draw.vertexCount = shape->GetTrishapeRuntimeData().vertexCount;
		using Vertex = RE::BSGraphics::Vertex;
		draw.legacyTriShape = shape->GetType().get() == RE::BSGeometry::Type::kTriShape;
		draw.legacyVertex = geo.vertexDesc.HasFlag(Vertex::VF_VERTEX);
		draw.legacyFullPrecision = geo.vertexDesc.HasFlag(Vertex::VF_FULLPREC);
		const auto pipelineResult = ReadState(ctx, draw);
		if (pipelineResult != Eligible) {
			Inc(pipelineResult);
			return reject(Pipeline);
		}
		if (reinterpret_cast<const void*>(vs->shader) != draw.vs.Get() ||
			draw.vertex.Get() != REX::W32::AsReal(geo.rendererData->vertexBuffer) ||
			draw.index.Get() != REX::W32::AsReal(geo.rendererData->indexBuffer)) {
			Inc(PipelineBoundIdentity);
			return reject(Pipeline);
		}
		if (mode == Mode::SnapshotCull)
			draw.positionLayout = ReadLayoutWitness(draw.layout.Get());
		if (!gpu.context || gpu.context.Get() != ctx) {
			if (mode == Mode::Audit) {
				gpu = {};
				if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(gpu.context.GetAddressOf()))))
					return reject(Resources);
				gpu.initializationFailed = true;
			}
		}
		if (Applies(mode) && gpu.context && !gpu.device)
			gpu = {};
		if (Applies(mode) && !Init(ctx))
			return reject(Resources);
		if (UsesSnapshot(mode) && !snapshotStream.Ready(ctx)) {
			if (snapshotFailedContext.Get() == ctx)
				return reject(Resources);
			bool available = false;
			try {
				available = snapshotStream.Initialize(ctx, L"Data/Shaders/LiveStream/SnapshotPacket.hlsl");
			} catch (...) {
				available = false;
			}
			if (!available) {
				snapshotFailedContext = gpu.context.Get();
				return reject(Resources);
			}
		}
		if (!GetRange(gpu.context.Get(), 2, 5, draw.world) || !GetRange(gpu.context.Get(), 12, 12, draw.view))
			return reject(Constants);
		const auto limit = UsesSnapshot(mode) ? GpuCasterSnapshot::capacity : capacity;
		if (groupSize && (groupSize == limit || !queued.SamePacket(draw)))
			FlushPacket(ctx);
		if (UsesSnapshot(mode)) {
			if (!groupSize && !hasMatchingFollower())
				return reject(SnapshotNoFollowing);
			const auto range = [](const ConstantsRange& r) {
				return GpuCasterSnapshot::Range{ r.buffer.Get(), r.offset, r.size, r.bytes };
			};
			if (!snapshotStream.Capture(groupSize, range(draw.world), range(draw.view)))
				return reject(Resources);
			snapshotRanges[groupSize] = { draw.world.offset, draw.world.size, draw.view.offset, draw.view.size };
			Inc(SnapshotCopies, 2);
		} else if (mode == Mode::Apply) {
			if (!groupSize && !SnapshotNative(ctx, draw))
				return reject(Resources);
			if (groupSize == 1)
				CaptureMatrices(queued, 0);
			if (groupSize)
				CaptureMatrices(draw, groupSize);
		}
		if (!groupSize) {
			queued = std::move(draw);
			nativeCall = original;
			if (mode == Mode::Apply) {
				queued.world.buffer = gpu.singletonWorld;
				queued.view.buffer = gpu.singletonView;
			}
		}
		++groupSize;
		Inc(Eligible);
		return Applies(mode);
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args["action"].is_string()))
			return { { "error", "Expected an object with an action" } };
		const auto action = args.value("action", "status");
		const std::scoped_lock lock(controlMutex);
		if (action == "arm") {
			if (Enabled() || request.load(std::memory_order_acquire) != Mode::Off)
				return { { "error", "LiveStream is already running" } };
			if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 ||
				!std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\LiveStream.enable)"))
				return { { "error", "Skyrim SE 1.5.97 and LiveStream.enable required" } };
			if ((args.contains("frames") && !args["frames"].is_number_integer()) ||
				(args.contains("mode") && !args["mode"].is_string()))
				return { { "error", "Expected integer frames and a mode string" } };
			const auto frames = args.value("frames", 4);
			const auto mode = args.value("mode", "audit");
			if (mode != "audit")
				return { { "error", "Indirect submissions quarantined after a device reset" } };
			if (frames < 1 || frames > 6000 || (mode != "apply" && mode != "audit" &&
					mode != "snapshot" && mode != "snapshot-cull"))
				return { { "error", "Use 1–6000 frames with audit, apply, snapshot or snapshot-cull" } };
			for (auto& count : counters)
				count.store(0, std::memory_order_relaxed);
			remaining.store(frames, std::memory_order_relaxed);
			request.store(mode == "apply" ? Mode::Apply : mode == "snapshot" ? Mode::Snapshot :
				mode == "snapshot-cull" ? Mode::SnapshotCull : Mode::Audit, std::memory_order_release);
			return { { "state", "armed" }, { "mode", mode }, { "frames", frames } };
		}
		if (action == "cancel") {
			request.store(Mode::Off, std::memory_order_release);
			return { { "state", "cancel requested" } };
		}
		if (action != "status")
			return { { "error", "Expected arm, status or cancel" } };
		const auto mode = request.load(std::memory_order_acquire);
		Json out = { { "state", mode != Mode::Off ? "armed or running" : Enabled() ? "finishing" : "idle" },
			{ "mode", mode == Mode::Apply ? "apply" : mode == Mode::Snapshot ? "snapshot" :
				mode == Mode::SnapshotCull ? "snapshot-cull" : mode == Mode::Audit ? "audit" : "off" },
			{ "framesRemaining", mode == Mode::Off ? 0u : remaining.load(std::memory_order_relaxed) } };
		for (size_t i = 0; i < Count; ++i)
			out[names[i]] = counters[i].load(std::memory_order_relaxed);
		return out;
	}
}
