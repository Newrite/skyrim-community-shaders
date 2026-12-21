#include "WaterBatch.h"

#include "DrawSurvey.h"
#include "Features/ExtendedHorizon/WaterSkirtSequence.h"

#include "Features/ExtendedHorizon/WaterGridProof.h"
#include "Features/ExtendedHorizon/WaterNative.h"
#include "Features/ExtendedHorizon/WaterOperands.h"
#include "Features/ExtendedHorizon/WaterPayload.h"
#include "Features/ExtendedHorizon/WaterZeroPass.h"
#include "Features/ExtendedHorizon/WaterTargetProof.h"
#include "Features/UnifiedWater.h"
#include "Globals.h"
#include "State.h"

#include <array>
#include <atomic>
#include <cstring>
#include <d3dcompiler.h>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <utility>

namespace SIE
{
	winrt::com_ptr<ID3DBlob> CompileWaterPacket(const RE::BSShader&, uint32_t, bool);
}

namespace WaterBatch
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using WaterPackets::Phase;
		using WaterPackets::Tile;
		using WaterNative::Payload;
		using WaterNative::Scope;
		using Json = nlohmann::json;
		using Context = ID3D11DeviceContext;
		enum class Run : uint32_t { Off, Audit, Plain, Args, Single, Mask, Both, Zero, Early, Combined, ProofMask, ProofColor, ProofZero, GridAudit, Direct, ProofDirectMask, ProofDirectColor, GridMask, GridColor, GridFlow, GridDirect };
		std::atomic<Run> request{ Run::Off };
		std::atomic_uint remaining{};
		uint32_t limit{ 2 };
		uint32_t gridMinimum{ 64 }, gridIndex{};
		thread_local uint32_t gridSkip{}, gridTechnique{}, gridCandidates{};
		std::mutex reportMutex;
		Json report{};
		thread_local Run run{};
		thread_local bool internal{};
		thread_local bool gridAudit{};
		thread_local Context* immediate{};
		thread_local uint64_t epoch{};
		thread_local uint32_t queries{};
		std::atomic_bool busy{}, cancelling{};

		constexpr uint32_t capacity = 512;
		std::array<WaterGridProof::Ledger<capacity>, 3> gridProofs;
		std::array<WaterGridProof::Member, capacity> members;

		uint32_t GridIndex(uint32_t technique)
		{
			return technique == 0x5C00006D ? 0u : (technique == 0x5C00038F ? 2u : 1u);
		}

		WaterGridProof::Member Key(const RE::BSRenderPass& pass)
		{
			return { reinterpret_cast<uintptr_t>(pass.geometry), reinterpret_cast<uintptr_t>(pass.shaderProperty),
				reinterpret_cast<uintptr_t>(pass.shaderProperty->material),
				reinterpret_cast<uintptr_t>(pass.geometry->GetGeometryRuntimeData().rendererData) };
		}

		struct Stats
		{
			WaterProof::Counts proof{};
			uint64_t gridHits{}, gridMisses{}, gridChanged{}, gridPositive{};
			std::array<uint64_t, 10> zero{};
			uint64_t zeroSkipped{}, zeroEligible{}, zeroSetup{}, zeroHeads{}, querySkips{};
			uint64_t sevenLights{}, shadowLights{}, flagBreaks{}, singletons{}, propertyBreaks{};
			std::array<uint64_t, 8> changedFlags{};
			std::array<std::array<uint32_t, 513>, 3> sizes{};
			uint64_t frames{}, scopes{}, badRange{}, shader{}, signature{}, state{}, binding{}, occupied{}, compile{};
			uint64_t mask{}, color{}, flow{}, breaks{}, runs{}, grouped{}, longest{}, replayed{}, replayPackets{};
			uint64_t predictions{}, exact{}, badView{}, failedBuild{}, badWorld{}, badPrevious{}, badClip{}, badTexture{}, badUV{}, badCell{};
			uint64_t compatible{}, sameMaterial{}, vertexMaterial{}, pixelMaterial{}, changedVS{}, changedPS{}, certified{};
			std::array<uint32_t, 56> varyingPS{};
			std::array<uint32_t, 16> linkDelta{};
			uint64_t readPS{}, changedReadPS{}, missingProgram{};
			uint64_t stopLink{}, plain{}, unqualified{}, rejectedHead{}, skippedSetup{}, brokenChain{};
			uint32_t vertexWidth{}, pixelWidth{};
			uint32_t exampleVS{}, examplePS{}, exampleStride{}, exampleFlags{};
		};
		Stats stats{};
		struct Permutation
		{
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11VertexShader> originalVS;
			ComPtr<ID3D11PixelShader> originalPS;
			uint32_t vsID{}, psID{};
			bool attempted{}, plain{}, checked{}, single{};
			uint64_t cleanRuns{};
			uint64_t pixelReads{ WaterPackets::AllMaterialWords };
		};
		constexpr GUID MaterialMaskKey{ 0xdd9696b4, 0x4ab7, 0x4b82, { 0x92, 0xed, 0xb9, 0x15, 0x04, 0x53, 0x95, 0x08 } };
		uint64_t ReadMask(ID3DBlob* blob)
		{
			ComPtr<ID3DBlob> code;
			if (!blob || FAILED(D3DDisassemble(blob->GetBufferPointer(), blob->GetBufferSize(), 0, nullptr, code.GetAddressOf())) ||
				!code || code->GetBufferSize() <= 1)
				return WaterPackets::AllMaterialWords;
			return WaterPackets::PixelMaterialReads(std::string_view(
				static_cast<const char*>(code->GetBufferPointer()), code->GetBufferSize() - 1));
		}

		struct DeviceState
		{
			ComPtr<ID3D11DeviceContext1> context;
			ComPtr<ID3D11Device1> device;
			ComPtr<ID3D11Buffer> plain;
			WaterPackets::Backend packet;
			std::array<Permutation, 6> programs;
			bool ready{};
			ComPtr<IUnknown> identity;
			bool Init(Context* ctx)
			{
				if (context.Get() == ctx && identity)
					return ready;
				ComPtr<IUnknown> key;
				if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(key.GetAddressOf()))))
					return false;
				if (identity)
					return identity.Get() == key.Get() && ready;
				identity = std::move(key);
				if (FAILED(ctx->QueryInterface(IID_PPV_ARGS(context.GetAddressOf()))))
					return false;
				ComPtr<ID3D11Device> owner;
				ctx->GetDevice(owner.GetAddressOf());
				if (FAILED(owner.As(&device)) || owner->GetFeatureLevel() < D3D_FEATURE_LEVEL_11_0)
					return false;
				const std::array<UINT, 5> reference{ 6, 1, 0, 0, 0 };
				D3D11_BUFFER_DESC args{};
				args.ByteWidth = sizeof(reference);
				args.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
				D3D11_SUBRESOURCE_DATA data{ reference.data() };
				if (FAILED(device->CreateBuffer(&args, &data, plain.GetAddressOf())))
					return false;
				ComPtr<ID3DBlob> bytecode, errors;
				ComPtr<ID3D11ComputeShader> compute;
				if (FAILED(D3DCompileFromFile(L"Data/Shaders/ExtendedHorizon/CompactWaterTiles.cs.hlsl", nullptr,
						D3D_COMPILE_STANDARD_FILE_INCLUDE, "main", "cs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
						0, bytecode.GetAddressOf(), errors.GetAddressOf())) ||
					FAILED(device->CreateComputeShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, compute.GetAddressOf())) ||
					!packet.Initialize(ctx, compute.Get())) {
					logger::warn("[Water Packets] Compute initialization failed: {}",
						errors ? static_cast<const char*>(errors->GetBufferPointer()) : "check resources");
					return false;
				}
				ready = true;
				return true;
			}
			Permutation* Find(const Scope& s, ID3D11VertexShader* vs, ID3D11PixelShader* ps)
			{
				const auto* st = globals::state;
				const auto v = st->modifiedVertexDescriptor, p = st->modifiedPixelDescriptor;
				const uint32_t index = GridIndex(s.technique);
				// Do not carry cell independence over to an unfamiliar VS.
				if ((index == 0 && v != 0x5000u) || (index == 1 && v != 0x1Au && v != 0x41Au) ||
					(index == 2 && v != 0x21Au && v != 0x61Au))
					return nullptr;
				auto& shader = programs[index + (gridAudit ? 3u : 0u)];
				if (shader.originalVS.Get() != vs || shader.originalPS.Get() != ps || shader.vsID != v || shader.psID != p) {
					if (gridAudit)
						gridProofs[index].Clear();
					shader = {};
					shader.originalVS = vs;
					shader.originalPS = ps;
					shader.vsID = v;
					shader.psID = p;
				}
				if (!shader.attempted && run == Run::Audit) {
					shader.attempted = true;
					auto a = SIE::CompileWaterPacket(*s.pass->shader, v, false);
					auto b = SIE::CompileWaterPacket(*s.pass->shader, p, true);
					if (a && b &&
						SUCCEEDED(device->CreateVertexShader(a->GetBufferPointer(), a->GetBufferSize(), nullptr, shader.vs.GetAddressOf())) &&
						SUCCEEDED(device->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, shader.ps.GetAddressOf()))) {
						if (s.phase == Phase::Color) {
							uint64_t reads{};
							UINT bytes = sizeof(reads);
							if (SUCCEEDED(ps->GetPrivateData(MaterialMaskKey, &bytes, &reads)) && bytes == sizeof(reads) && reads)
								shader.pixelReads = reads | ReadMask(b.get());
							else
								++stats.missingProgram;
						}
						logger::info("[Water Packets] Prepared {:08X} VS {:X} PS {:X}", s.technique, v, p);
					}
				}
				return shader.vs && shader.ps ? &shader : nullptr;
			}
		};
		DeviceState gpu;

		template <typename T, size_t N>
		struct Bindings
		{
			std::array<T*, N> ptr{};
			Bindings() = default;
			Bindings(const Bindings&) = delete;
			Bindings& operator=(const Bindings&) = delete;
			~Bindings() { Clear(); }
			void Clear()
			{
				for (auto*& p : ptr) {
					if (p) {
						p->Release();
						p = nullptr;
					}
				}
			}
			bool Empty() const { return std::ranges::all_of(ptr, [](auto* p) { return !p; }); }
			static constexpr UINT size = static_cast<UINT>(N);
		};

		struct Stage
		{
			Bindings<ID3D11Buffer, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> cb;
			Bindings<ID3D11ShaderResourceView, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> srv;
			Bindings<ID3D11SamplerState, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers;
			std::array<UINT, decltype(cb)::size> offsets{}, lengths{};
			bool Same(const Stage& b) const
			{
				return cb.ptr == b.cb.ptr && offsets == b.offsets && lengths == b.lengths &&
				       srv.ptr == b.srv.ptr && samplers.ptr == b.samplers.ptr;
			}
			void Clear()
			{
				cb.Clear();
				srv.Clear();
				samplers.Clear();
			}
		};

		// Audit compares native bindings at consecutive draws. Submission
		// inspects only the current head and keeps its pipeline in place.
		struct Draw
		{
			ComPtr<ID3D11Buffer> vb, ib;
			ComPtr<ID3D11InputLayout> layout;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11RasterizerState> raster;
			ComPtr<ID3D11DepthStencilState> test;
			ComPtr<ID3D11BlendState> blend;
			ComPtr<ID3D11DepthStencilView> depth;
			Bindings<ID3D11RenderTargetView, 8> targets;
			Stage vertex, pixel;
			std::array<float, 4> factors{};
			UINT stencil{}, mask{}, stride{}, offset{}, ibOffset{}, scissors{};
			DXGI_FORMAT format{};
			D3D11_RECT scissor{};
			D3D11_VIEWPORT viewport{};
			uint32_t flags{}, technique{}, frame{};
			Phase phase{};
			const RE::BSRenderPass* next{};
			std::array<float, 4> plane{};
			std::array<float, 2> projection{};
			Permutation* prepared{};

			void Clear()
			{
				vb.Reset(); ib.Reset(); layout.Reset(); vs.Reset(); ps.Reset();
				raster.Reset(); test.Reset(); blend.Reset(); depth.Reset();
				targets.Clear(); vertex.Clear(); pixel.Clear();
				prepared = nullptr;
			}
			bool Same(const Draw& b, const Scope& scope) const noexcept
			{
				return next == scope.pass && technique == b.technique && frame == b.frame && flags == b.flags &&
				       vb == b.vb && ib == b.ib && layout == b.layout && vs == b.vs && ps == b.ps &&
				       stride == b.stride && offset == b.offset && ibOffset == b.ibOffset && format == b.format &&
				       targets.ptr == b.targets.ptr && depth == b.depth && raster == b.raster && test == b.test &&
				       blend == b.blend && stencil == b.stencil && factors == b.factors && mask == b.mask &&
				       scissors == b.scissors && (!scissors || !std::memcmp(&scissor, &b.scissor, sizeof(scissor))) &&
				       !std::memcmp(&viewport, &b.viewport, sizeof(viewport)) && plane == b.plane && projection == b.projection &&
				       vertex.Same(b.vertex) && pixel.Same(b.pixel);
			}
			bool Read(const Scope& scope, const Payload& tile)
			{
				auto* c = gpu.context.Get();
				const auto* state = globals::state;
				flags = scope.flags; technique = scope.technique; phase = scope.phase; next = scope.next; frame = scope.nativeFrame;
				plane = tile.reflectionPlane; projection = tile.projectionData;
				stats.exampleVS = state->modifiedVertexDescriptor;
				stats.examplePS = state->modifiedPixelDescriptor;
				stats.exampleFlags = flags;
				const uint32_t desc = phase == Phase::Mask ? 0x5000u : (technique == 0x5C00038F ? 0x31Eu : 0x11Eu);
				if (!state->customVertexShader || !state->customPixelShader ||
					state->currentShader != scope.pass->shader || state->currentPixelDescriptor != desc) {
					++stats.shader; return false;
				}
				c->VSGetShader(vs.GetAddressOf(), nullptr, nullptr);
				c->PSGetShader(ps.GetAddressOf(), nullptr, nullptr);
				if (!vs || !ps || reinterpret_cast<const void*>(state->customVertexShader->shader) != vs.Get() ||
					reinterpret_cast<const void*>(state->customPixelShader->shader) != ps.Get()) {
					++stats.signature; return false;
				}
				ComPtr<ID3D11GeometryShader> gs;
				ComPtr<ID3D11DomainShader> ds;
				ComPtr<ID3D11HullShader> hs;
				ComPtr<ID3D11Predicate> predicate;
				BOOL predicateValue{};
				c->GSGetShader(gs.GetAddressOf(), nullptr, nullptr);
				c->DSGetShader(ds.GetAddressOf(), nullptr, nullptr);
				c->HSGetShader(hs.GetAddressOf(), nullptr, nullptr);
				c->GetPredication(predicate.GetAddressOf(), &predicateValue);
				Bindings<ID3D11Buffer, 4> stream;
				Bindings<ID3D11UnorderedAccessView, 8> uavs;
				c->SOGetTargets(stream.size, stream.ptr.data());
				c->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, uavs.size, uavs.ptr.data());
				if (gs || ds || hs || predicate || !stream.Empty() || !uavs.Empty()) {
					++stats.state; return false;
				}
				D3D11_PRIMITIVE_TOPOLOGY topology{};
				c->IAGetPrimitiveTopology(&topology);
				c->IAGetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset);
				c->IAGetIndexBuffer(ib.GetAddressOf(), &format, &ibOffset);
				c->IAGetInputLayout(layout.GetAddressOf());
				stats.exampleStride = stride;
				const auto* renderer = scope.pass->geometry->GetGeometryRuntimeData().rendererData;
				if (!vb || !ib || !layout || topology != D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST ||
					format != DXGI_FORMAT_R16_UINT || offset || ibOffset || !renderer ||
					vb.Get() != REX::W32::AsReal(renderer->vertexBuffer) ||
					ib.Get() != REX::W32::AsReal(renderer->indexBuffer)) {
					++stats.binding; return false;
				}
				UINT views{};
				c->RSGetViewports(&views, nullptr);
				c->RSGetScissorRects(&scissors, nullptr);
				if (views != 1 || scissors > 1) {
					++stats.state; return false;
				}
				c->RSGetViewports(&views, &viewport);
				if (scissors)
					c->RSGetScissorRects(&scissors, &scissor);
				c->RSGetState(raster.GetAddressOf());
				c->OMGetRenderTargets(targets.size, targets.ptr.data(), depth.GetAddressOf());
				c->OMGetDepthStencilState(test.GetAddressOf(), &stencil);
				c->OMGetBlendState(blend.GetAddressOf(), factors.data(), &mask);
				c->VSGetConstantBuffers1(0, vertex.cb.size, vertex.cb.ptr.data(), vertex.offsets.data(), vertex.lengths.data());
				c->PSGetConstantBuffers1(0, pixel.cb.size, pixel.cb.ptr.data(), pixel.offsets.data(), pixel.lengths.data());
				c->VSGetShaderResources(0, vertex.srv.size, vertex.srv.ptr.data());
				c->PSGetShaderResources(0, pixel.srv.size, pixel.srv.ptr.data());
				c->VSGetSamplers(0, vertex.samplers.size, vertex.samplers.ptr.data());
				c->PSGetSamplers(0, pixel.samplers.size, pixel.samplers.ptr.data());
				if (!targets.ptr[0] || vertex.cb.ptr[2] != tile.vsGeometry || vertex.offsets[2] ||
					(phase == Phase::Color && (pixel.cb.ptr[2] != tile.psGeometry || pixel.offsets[2]))) {
					++stats.binding; return false;
				}
				if (vertex.srv.ptr[WaterPackets::MatrixRegister] || vertex.srv.ptr[WaterPackets::OrderRegister] ||
					pixel.srv.ptr[WaterPackets::MatrixRegister]) {
					++stats.occupied; return false;
				}
				auto* program = gpu.Find(scope, vs.Get(), ps.Get());
				if (!program) {
					++stats.compile; return false;
				}
				prepared = program;
				return true;
			}
		};

		struct Group
		{
			std::array<Tile, capacity> tiles;
			std::array<uint32_t, capacity> selection;
			std::array<const RE::BSRenderPass*, capacity> passes;
			uint32_t size{};
			Draw a, b;
			Draw* first = &a;
			Draw* spare = &b;
			const RE::BSRenderPass* origin{};
			Permutation* variant{};
			Payload head{};
			bool certified{};
		};
		Group group{};
		thread_local uint32_t zeroCleanFrames{}, zeroSeen{}, zeroMatched{};
		thread_local Consumed mirror;
		WaterProof::Targets targetsForProof;

		bool Proof()
		{
			return run == Run::ProofMask || run == Run::ProofColor || run == Run::ProofDirectMask || run == Run::ProofDirectColor;
		}
		thread_local uint32_t tried{};

		bool CaptureView(WaterPackets::View& view)
		{
			// Pinned to the SE 1.5.97 sequence in BSWATER::SetupGeometry
			// and to the unconditional +30h link advance after the N=2 hook.
			static const auto base = REL::Module::get().base();
			static const bool verified = [] {
				if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
					return false;
				const auto equal = [](uintptr_t rva, std::initializer_list<uint8_t> bytes) {
					return std::memcmp(reinterpret_cast<const void*>(base + rva), bytes.begin(), bytes.size()) == 0;
				};
				return equal(0x13082D3, { 0x48, 0x8B, 0x5B, 0x30, 0x48, 0x85, 0xDB, 0x75, 0xE4 }) &&
					equal(0x12F6BC5, { 0xE8, 0x36, 0x56, 0x05, 0x00 }) &&
					equal(0x134C200, { 0xFF, 0x25, 0xC2, 0xDE, 0x1B, 0x00 }) &&
					equal(0x134C1E2, { 0xFF, 0x25, 0xE8, 0xDE, 0x1B, 0x00 });
			}();
			if (!verified)
				return false;
			const auto rva = *reinterpret_cast<const uint8_t*>(base + 0x1E103A0) ? 0x30282E0 : 0x3028360;
			std::memcpy(&view.selectedNativeViewProjection, reinterpret_cast<const void*>(base + rva), sizeof(WaterPackets::Matrix));
			std::memcpy(view.origin.data(), reinterpret_cast<const void*>(base + 0x302820C), sizeof(view.origin));
			std::memcpy(view.previousOrigin.data(), reinterpret_cast<const void*>(base + 0x3028218), sizeof(view.previousOrigin));
			view.multiplyTranspose = reinterpret_cast<WaterPackets::MatrixProduct>(base + 0x134C200);
			view.multiply = reinterpret_cast<WaterPackets::MatrixProduct>(base + 0x134C1E2);
			return true;
		}

		bool Predict(Tile& tile, const RE::BSRenderPass* pass, const WaterPackets::View& view, const Tile& head)
		{
			WaterPackets::Transform transform{};
			static_assert(sizeof(transform) == sizeof(RE::NiTransform));
			std::memcpy(&transform, &pass->geometry->world, sizeof(transform));
			auto uv = head.objectUV;
			if (pass->passEnum == 0x5C00038F) {
				const auto* prop = static_cast<const RE::BSWaterShaderProperty*>(pass->shaderProperty);
				const auto flags = std::bit_cast<uint32_t>(prop->waterFlags);
				UnifiedWater::WaterTileInputs data{};
				if ((flags & 0x8100u) != 0x8000u ||
					!globals::features::unifiedWater.DescribeWaterTile(pass->geometry, data) ||
					data.width <= 0 || data.height <= 0)
					return false;
				// SE 12F6C2F and 12F6F2F use zero-extended EAX. The
				// fourth component negates the integer before conversion.
				uv[0] = static_cast<float>(static_cast<uint32_t>(data.width));
				uv[1] = static_cast<float>(data.height);
				uv[2] = 1.0f - data.inverseScale;
				const auto row = static_cast<uint32_t>(data.width) - static_cast<uint32_t>(data.flowY) - 1u;
				const auto invertedY = std::bit_cast<int32_t>(0u - static_cast<uint32_t>(data.cellY));
				tile.cellTexCoord = { static_cast<float>(data.flowX), static_cast<float>(row),
					static_cast<float>(data.cellX), static_cast<float>(invertedY) };
			}
			return WaterPackets::BuildTile(tile, transform, view, uv);
		}

		template <class T>
		bool Exact(const T& a, const T& b)
		{
			return std::memcmp(&a, &b, sizeof(a)) == 0;
		}

		bool Verify(const Scope& scope, const Payload& tile, const WaterPackets::View& view, const Tile& head)
		{
			Tile calc{};
			++stats.predictions;
			if (!Predict(calc, scope.pass, view, head)) {
				++stats.failedBuild;
				return false;
			}
			const bool mask = scope.phase == Phase::Mask;
			const bool world = Exact(calc.world, tile.tile.world);
			const bool previous = !mask || Exact(calc.previousWorld, tile.tile.previousWorld);
			const bool clip = Exact(calc.worldViewProjection, tile.tile.worldViewProjection);
			const bool texture = mask || Exact(calc.textureProjection, tile.tile.textureProjection);
			const bool uv = mask || (scope.technique == 0x5C00038F ? Exact(calc.objectUV, tile.tile.objectUV) :
				Exact(calc.objectUV[0], tile.tile.objectUV[0]));
			const bool cell = scope.technique != 0x5C00038F || Exact(calc.cellTexCoord, tile.tile.cellTexCoord);
			stats.badWorld += !world;
			stats.badPrevious += !previous;
			stats.badClip += !clip;
			stats.badTexture += !texture;
			stats.badUV += !uv;
			stats.badCell += !cell;
			const bool same = world && previous && clip && texture && uv && cell;
			stats.exact += same;
			return same;
		}

		bool MaterialProof(const Payload& a, const Payload& b, const Draw& draw)
		{
			const bool vertex = b.materialVS && b.materialVS == draw.vertex.cb.ptr[1] && !draw.vertex.offsets[1] &&
				b.vertexBytes == b.vertexMaterial.size();
			const bool pixel = b.materialPS && b.materialPS == draw.pixel.cb.ptr[1] && !draw.pixel.offsets[1] &&
				b.pixelBytes == b.pixelMaterial.size();
			stats.vertexMaterial += vertex;
			stats.pixelMaterial += pixel;
			stats.vertexWidth = b.vertexBytes;
			stats.pixelWidth = b.pixelBytes;
			const bool sameVS = vertex && Exact(a.vertexMaterial, b.vertexMaterial);
			const bool samePS = pixel && Exact(a.pixelMaterial, b.pixelMaterial);
			stats.changedVS += vertex && !sameVS;
			stats.changedPS += pixel && !samePS;
			if (draw.phase == Phase::Mask)
				return true;
			const uint64_t reads = draw.prepared->pixelReads;
			stats.readPS |= reads;
			uint64_t changed{};
			if (pixel && !samePS) {
				for (size_t j = 0; j < stats.varyingPS.size(); ++j) {
					if (std::memcmp(a.pixelMaterial.data() + j * 4, b.pixelMaterial.data() + j * 4, 4) != 0) {
						++stats.varyingPS[j];
						changed |= uint64_t{ 1 } << j;
					}
				}
			}
			stats.changedReadPS += (reads & changed) != 0;
			return sameVS && pixel && !(reads & changed);
		}

		// Audit holds only measurements. It never queues or reconstructs a
		// pending graphics operation. The original DrawIndexed always runs.
		void Send()
		{
			if (!group.size || internal)
				return;
			stats.longest = std::max<uint64_t>(stats.longest, group.size);
			if (group.size == 1)
				++stats.singletons;
			if (group.certified && group.variant) {
				const auto variant = static_cast<size_t>(group.variant - gpu.programs.data()) % 3;
				++stats.sizes[variant][group.size];
			}
			if (group.size >= 2) {
				++stats.runs;
				stats.grouped += group.size;
				if (group.certified && group.variant) {
					++group.variant->cleanRuns;
					++stats.certified;
				} else if (group.variant) {
					group.variant->cleanRuns = 0;
				}
			}
			group.size = 0;
			group.variant = nullptr;
			group.first->Clear();
		}

		bool Replace(const Scope& scope, const Payload& payload, Draw& draw, Permutation& program)
		{
			const auto phase = scope.phase;
			const uint32_t bit = WaterPackets::PhaseBit(phase);
			if ((run == Run::Mask && phase != Phase::Mask) || (tried & bit))
				return false;
			const bool probe = run == Run::Plain || run == Run::Args || run == Run::Single;
			// Limit two is a smoke test. Submit at most one pair per phase
			// before allowing a full list of Dispatch calls.
			if (probe)
				tried |= bit;
			if (program.cleanRuns < 2) {
				++stats.unqualified;
				return false;
			}
			if (run == Run::Plain) {
				internal = true;
				immediate->DrawIndexedInstancedIndirect(gpu.plain.Get(), 0);
				internal = false;
				program.plain = true;
				++stats.plain;
				return true;
			}
			// Grid packets use only direct instancing. Each live group must
			// match a positive private draw for this exact shader pair below.
			if (!(gridAudit && (Proof() || run == Run::GridDirect)) && (!program.plain || (run != Run::Args && !program.checked) ||
				(!probe && !program.single))) {
				++stats.unqualified;
				return false;
			}
			group.tiles[0] = payload.tile;
			uint32_t count = 1;
			if (!probe) {
				WaterPackets::View view{};
				if (!CaptureView(view) || !Verify(scope, payload, view, payload.tile) ||
					!MaterialProof(payload, payload, draw)) {
					++stats.rejectedHead;
					return false;
				}
				auto* next = scope.pass->passGroupNext;
				for (; next && count < limit; next = next->passGroupNext) {
					if (!WaterNative::Compatible(scope.pass, next, scope.technique) ||
						!Predict(group.tiles[count], next, view, payload.tile)) {
						++stats.stopLink;
						break;
					}
					group.passes[count++] = next;
				}
				if (gridAudit && Proof() && (count < gridMinimum || gridCandidates++ != gridIndex)) {
					gridSkip = count - 1;
					return false;
				}
				if (count < 2)
					return false;
				if (gridAudit) {
					members[0] = Key(*scope.pass);
					for (uint32_t i = 1; i < count; ++i)
						members[i] = Key(*group.passes[i]);
					if (run == Run::GridDirect) {
						const auto& book = gridProofs[GridIndex(scope.technique)];
						if (!book.Matches(scope.nativeFrame, scope.flags, std::span(members).first(count))) {
							++stats.gridChanged;
							return false;
						}
						++stats.gridHits;
					}
				}
			}
			if (limit == 2 || Proof())
				tried |= bit;
			if (Proof() && !targetsForProof.Init(gpu.device.Get(), immediate, draw.targets.ptr, draw.depth.Get(), stats.proof)) {
				++stats.proof.failures;
				targetsForProof = {};
				return false;
			}
			std::fill_n(group.selection.begin(), count, bit);
			internal = true;
			const auto token = ++epoch;
			const WaterPackets::DrawRange range{ 6, 0, 0 };
			const bool ready = gpu.packet.Prepare(token, range, std::span(group.tiles).first(count),
				std::span(group.selection).first(count), bit, true,
				run == Run::Direct || run == Run::GridDirect || run == Run::ProofDirectMask || run == Run::ProofDirectColor);
			bool replaced = false;
			if (ready && run == Run::Args) {
				program.checked = gpu.packet.CheckArguments(token, phase, range);
			} else if (ready) {
				if (Proof())
					targetsForProof.Bind(immediate);
				replaced = gpu.packet.Draw(token, phase, program.vs.Get(), program.ps.Get());
				if (Proof())
					targetsForProof.Restore(immediate, draw.targets.ptr, draw.depth.Get());
				if (run == Run::Single)
					program.single = replaced;
			}
			gpu.packet.Invalidate();
			internal = false;
			if (Proof()) {
				if (replaced) {
					mirror = { 1, count, scope.flags, scope.technique, scope.nativeFrame };
					stats.longest = count;
				} else {
					++stats.proof.failures;
					targetsForProof = {};
				}
				// The original head must run after the diagnostic draw.
				return false;
			}
			if (!replaced)
				return false;
			stats.longest = std::max<uint64_t>(stats.longest, count);
			if (count > 1) {
				consumed = { 1, count, scope.flags, scope.technique, scope.nativeFrame };
				++stats.runs;
				stats.grouped += count;
			}
			return true;
		}

		// In this diagnostic the scratch buffer is the unchanged baseline.
		// Let each original draw run once and inspect the whole additive run.
		bool ProveZero(const Scope& scope, bool valid, uint32_t count, uint32_t first, int32_t base, IndexedCall original)
		{
			if (!mirror.count && tried)
				return false;
			auto reject = []() {
				++stats.proof.failures;
				targetsForProof = {};
				mirror = {};
				tried = 1;
				return false;
			};
			if (!valid || !original || !WaterNative::Compatible(scope.pass, scope.pass, scope.technique))
				return reject();
			if (!mirror.count) {
				tried = 1;
				uint32_t n = 0;
				for (const auto* p = scope.pass; p && n < limit; p = p->passGroupNext) {
					if (!WaterNative::Compatible(scope.pass, p, scope.technique))
						break;
					group.passes[n++] = p;
				}
				ComPtr<ID3D11Device> owner;
				immediate->GetDevice(owner.GetAddressOf());
				Bindings<ID3D11RenderTargetView, 8> targets;
				ComPtr<ID3D11DepthStencilView> depth;
				immediate->OMGetRenderTargets(targets.size, targets.ptr.data(), depth.GetAddressOf());
				if (n < 2 || !owner || !targetsForProof.Init(owner.Get(), immediate, targets.ptr, depth.Get(), stats.proof))
					return reject();
				mirror = { 0, n, scope.flags, scope.technique, scope.nativeFrame };
				stats.longest = n;
			}
			if (mirror.i >= mirror.count || group.passes[mirror.i] != scope.pass || mirror.flags != scope.flags ||
				mirror.technique != scope.technique || mirror.frame != scope.nativeFrame)
				return reject();
			if (++mirror.i != mirror.count)
				return false;
			internal = true;
			original(immediate, count, first, base);
			if (!targetsForProof.Compare(immediate, stats.proof))
				++stats.proof.failures;
			targetsForProof = {};
			mirror = {};
			internal = false;
			return true;
		}

		// Elide setup only inside a verified contiguous specular-only run.
		// Keep the first pass in place to establish and inspect the pipeline.
		bool EarlyZero(const Scope& scope)
		{
			if (limit == 2 && stats.zeroHeads >= stats.frames + 1)
				return false;
			if (zeroCleanFrames < 2 || !WaterNative::Compatible(scope.pass, scope.pass, scope.technique)) {
				++stats.unqualified;
				return false;
			}
			WaterPackets::View view{};
			if (!CaptureView(view)) {
				++stats.badView;
				return false;
			}
			uint32_t n = 1;
			for (auto* p = scope.next; p && n < limit; p = p->passGroupNext) {
				if (!WaterNative::Compatible(scope.pass, p, scope.technique))
					break;
				group.passes[n++] = p;
			}
			if (n > 1)
				consumed = { 1, n, scope.flags, scope.technique, scope.nativeFrame };
			++stats.zeroHeads;
			++stats.zeroSkipped;
			return true;
		}

		Json Result()
		{
			const auto& w = WaterNative::Stats();
			const auto& p = gpu.packet.Counters();
			Json reasons = Json::object();
			for (size_t i = 0; i < stats.zero.size(); ++i)
				reasons[WaterZeroPass::Name(static_cast<WaterZeroPass::Verdict>(i))] = stats.zero[i];
			return {
				{ "gridHits", stats.gridHits }, { "gridMisses", stats.gridMisses },
				{ "gridChanged", stats.gridChanged }, { "gridPositive", stats.gridPositive },
				{ "gridProofs", { gridProofs[0].Count(), gridProofs[1].Count(), gridProofs[2].Count() } },
				{ "gridCandidates", gridCandidates }, { "gridMinimum", gridMinimum }, { "gridIndex", gridIndex },
				{ "sevenLights", stats.sevenLights }, { "shadowLights", stats.shadowLights },
				{ "zeroEligible", stats.zeroEligible }, { "zeroSetup", stats.zeroSetup }, { "zeroHeads", stats.zeroHeads },
				{ "proof", { { "width", stats.proof.width }, { "height", stats.proof.height }, { "layers", stats.proof.layers },
					{ "format", stats.proof.format }, { "written", stats.proof.written }, { "tested", stats.proof.tested },
					{ "different", stats.proof.different }, { "failures", stats.proof.failures }, { "compared", stats.proof.compared } } },
				{ "predictions", stats.predictions }, { "exact", stats.exact }, { "badView", stats.badView },
				{ "failedBuild", stats.failedBuild }, { "badWorld", stats.badWorld }, { "badPrevious", stats.badPrevious },
				{ "badClip", stats.badClip }, { "badTexture", stats.badTexture }, { "badUV", stats.badUV }, { "badCell", stats.badCell },
				{ "readPS", stats.readPS }, { "changedReadPS", stats.changedReadPS }, { "missingProgram", stats.missingProgram },
				{ "varyingPS", stats.varyingPS }, { "linkDelta", stats.linkDelta },
				{ "compatible", stats.compatible }, { "sameMaterial", stats.sameMaterial }, { "vertexMaterial", stats.vertexMaterial },
				{ "pixelMaterial", stats.pixelMaterial }, { "changedVS", stats.changedVS }, { "changedPS", stats.changedPS },
				{ "vertexWidth", stats.vertexWidth }, { "pixelWidth", stats.pixelWidth }, { "certified", stats.certified },
				{ "plain", stats.plain }, { "verifiedArgs", p.verifiedArgs }, { "busyCompute", p.busyCompute },
				{ "stopLink", stats.stopLink }, { "unqualified", stats.unqualified }, { "rejectedHead", stats.rejectedHead },
				{ "skippedSetup", stats.skippedSetup }, { "brokenChain", stats.brokenChain }, { "limit", limit },
				{ "zero", reasons }, { "zeroSkipped", stats.zeroSkipped }, { "queries", stats.querySkips },
				{ "underRoot", w.underRoot }, { "sharedMesh", w.sharedMesh }, { "sharedBuffers", w.sharedBuffers },
				{ "frames", stats.frames }, { "seen", w.visits }, { "eligible", w.eligible },
				{ "shaderMismatch", w.shaderMismatch }, { "extraLights", w.lights }, { "invalidProperty", w.invalidProperty },
				{ "alphaProperty", w.alphaProperty }, { "skin", w.skin }, { "wrongShape", w.wrongShape }, { "wrongSize", w.wrongSize },
				{ "vertexInvalid", w.vertexInvalid }, { "pixelInvalid", w.pixelInvalid }, { "wrongResource", w.wrongResource },
				{ "wrongStorage", w.wrongStorage }, { "invalidOffset", w.invalidOffset },
				{ "exampleWidth", w.exampleWidth }, { "flags02", w.exampleFlags },
				{ "wrongView", w.wrongView }, { "property", w.property }, { "geometry", w.geometry }, { "alpha", w.alpha },
				{ "vertexUploads", w.vertexUploads }, { "pixelUploads", w.pixelUploads }, { "badUpload", w.badUpload },
				{ "incompleteScopes", w.incompleteScopes }, { "completePayloads", w.completePayloads },
				{ "acceptedMask", stats.mask }, { "acceptedColor", stats.color }, { "acceptedFlow", stats.flow },
				{ "drawRange", stats.badRange }, { "shader", stats.shader }, { "boundShader", stats.signature },
				{ "stateMismatch", stats.state }, { "binding", stats.binding }, { "occupied", stats.occupied },
				{ "notCompiled", stats.compile }, { "breaks", stats.breaks }, { "runs", stats.runs },
				{ "flagBreaks", stats.flagBreaks }, { "changedFlags", stats.changedFlags },
				{ "propertyBreaks", stats.propertyBreaks }, { "certifiedSizes", stats.sizes }, { "singletons", stats.singletons },
				{ "grouped", stats.grouped }, { "longest", stats.longest }, { "replayed", stats.replayed },
				{ "directDraws", p.directDraws }, { "dispatches", p.dispatches }, { "draws", p.draws }, { "represented", p.represented },
				{ "resourceFailures", p.mappingFailure + p.resourcesUnavailable + p.invalidSelection + p.unsupported + p.badDevice + p.badReadback },
				{ "lastVS", stats.exampleVS }, { "lastPS", stats.examplePS }, { "stride", stats.exampleStride },
				{ "flags", stats.exampleFlags }
			};
		}

		bool Automatic()
		{
			if (!DrawSurvey::WaterInstalled())
				return false;
			static const bool enabled = REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
				!DrawSurvey::EnabledAtStartup() &&
				bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\WaterSkirtAuto.enable)"));
			return enabled;
		}

		WaterSkirt::Sequence sequence;
		std::atomic<uint64_t> pauseUntil{}, bypassed{};
		struct Progress
		{
			uint64_t frames{}, audits{}, plain{}, arguments{}, singles{}, pairs{}, applied{};
			uint64_t mask{}, color{}, dispatch{}, represented{}, skipped{}, zero{}, additive{};
			uint64_t failures{}, unqualified{}, broken{};
			uint32_t phase{};
			bool disabled{};
		};
		Progress progress;

		Run StartupStep()
		{
			using WaterSkirt::Step;
			if (sequence.disabled)
				return Run::Off;
			if (globals::state->IsMainOrLoadingMenuOpen()) {
				sequence.Reset();
				zeroCleanFrames = 0;
				return Run::Off;
			}
			if (pauseUntil.load(std::memory_order_relaxed) > GetTickCount64()) {
				++bypassed;
				return Run::Off;
			}
			if (!sequence.Ready())
				return Run::Off;

			limit = sequence.step == Step::Pair ? 2 : capacity;
			switch (sequence.step) {
			case Step::Audit: return Run::Audit;
			case Step::Plain: return Run::Plain;
			case Step::Args: return Run::Args;
			case Step::Single: return Run::Single;
			case Step::Pair: return Run::Both;
			case Step::Combined: return zeroCleanFrames >= 2 ? Run::Combined : Run::Both;
			default: return Run::Off;
			}
		}

		void FinishAutomatic()
		{
			using WaterSkirt::Step;
			const auto step = sequence.step;
			const auto& p = gpu.packet.Counters();
			const auto submitted = p.draws[0] + p.draws[1];
			const auto tiles = p.represented[0] + p.represented[1];
			const bool both = p.draws[0] && p.draws[1];
			const bool observed = stats.scopes || stats.zeroHeads || zeroSeen;
			const bool bad = stats.brokenChain || stats.replayed || p.badDevice || p.badReadback ||
				p.mappingFailure || p.resourcesUnavailable || p.invalidSelection || p.staleOrDuplicateDraw ||
				tiles != submitted + stats.skippedSetup || p.dispatches != submitted + p.verifiedArgs;
			const bool clean = stats.runs >= 2 && stats.runs == stats.certified && stats.mask && stats.color &&
				stats.predictions == stats.exact && stats.predictions == stats.compatible &&
				!stats.changedReadPS && !stats.missingProgram && !stats.shader && !stats.signature && !stats.compile;
			sequence.Transition({
				bad, observed, clean, stats.plain == 2, p.verifiedArgs == 2,
				both && submitted == 2 && tiles == 2, both && submitted == 2 && stats.skippedSetup == 2,
				stats.skippedSetup != 0, stats.unqualified != 0 || stats.shader != 0 || stats.signature != 0 || stats.compile != 0 });
			std::scoped_lock lock(reportMutex);
			++progress.frames;
			progress.audits += step == Step::Audit;
			progress.plain += stats.plain;
			progress.arguments += p.verifiedArgs;
			progress.singles += step == Step::Single && both;
			progress.pairs += step == Step::Pair && both;
			progress.phase = static_cast<uint32_t>(sequence.step);
			progress.disabled = sequence.disabled;
			progress.failures += bad;
			progress.broken += stats.brokenChain;
			progress.unqualified += stats.unqualified;
			if (bad)
				logger::warn("[Water Packets] Submission check failed, disabling automatic skirt");
			if (step == Step::Combined) {
				progress.mask += p.draws[0];
				progress.color += p.draws[1];
				progress.dispatch += p.dispatches;
				progress.represented += tiles;
				progress.skipped += stats.skippedSetup;
				progress.zero += stats.zeroSkipped;
				progress.additive += stats.zeroSetup;
				if (stats.skippedSetup && ++progress.applied == 1)
					logger::info("[Water Packets] First automatic skirt, {} tiles, {} packets, {} zero draws", tiles, submitted, stats.zeroSkipped);
			}
		}

		Json AutoReport(const Json& args, const std::string& action)
		{
			if (action == "auto-pause") {
				if (!args.contains("seconds") || !args["seconds"].is_number_integer() ||
					args["seconds"] < 1 || args["seconds"] > 120)
					return { { "error", "Expected seconds in 1..120" } };
				pauseUntil = GetTickCount64() + 1000ull * args["seconds"].get<uint32_t>();
			} else if (action == "auto-resume") {
				pauseUntil = 0;
			} else if (action != "status") {
				return { { "error", "Automatic skirt active" } };
			}
			return {
				{ "state", "automatic" }, { "paused", pauseUntil > GetTickCount64() }, { "bypassed", bypassed.load() },
				{ "phase", progress.phase }, { "disabled", progress.disabled }, { "frames", progress.frames },
				{ "audits", progress.audits }, { "plain", progress.plain }, { "verifiedArgs", progress.arguments },
				{ "singles", progress.singles }, { "pairs", progress.pairs }, { "applied", progress.applied },
				{ "mask", progress.mask }, { "color", progress.color }, { "dispatches", progress.dispatch },
				{ "represented", progress.represented }, { "skippedSetup", progress.skipped },
				{ "zeroSkipped", progress.zero }, { "zeroSetup", progress.additive },
				{ "failures", progress.failures }, { "brokenChain", progress.broken }, { "unqualified", progress.unqualified }
			};
		}
	}

	void RecordPixelReads(ID3D11PixelShader* ps, ID3D10Blob* blob)
	{
		if (ps && blob) {
			const auto words = ReadMask(blob);
			ps->SetPrivateData(MaterialMaskKey, sizeof(words), &words);
		}
	}

	bool Busy() noexcept { return Automatic() || busy.load(std::memory_order_acquire) || request.load(std::memory_order_acquire) != Run::Off; }
	bool Active() noexcept { return run != Run::Off; }

	bool UtilityDisjoint(Context* context) noexcept
	{
		return !WaterNative::scopeDepth && !consumed.count && !auditDraws && !internal &&
		       !queries && !mirror.count && !gridAudit && !Proof() && run != Run::ProofZero &&
		       (!Active() || context == immediate);
	}

	void BeginFrame(Context* c)
	{
		if (!c)
			return;
		const bool automatic = Automatic();
		auto next = automatic ? StartupStep() : request.load(std::memory_order_acquire);
		if (next == Run::Off)
			return;
		if (automatic || !busy.exchange(true, std::memory_order_acq_rel)) {
			stats = {};
			WaterNative::ClearCounters();
			gpu.packet.ClearCounters();
			if (next == Run::GridAudit)
				for (auto& ledger : gridProofs)
					ledger.Clear();
		}
		// Cancelling during Present must finalize the previous window even
		// though there is no active draw between EndFrame and BeginFrame.
		if (!automatic && cancelling.load(std::memory_order_acquire)) {
			std::scoped_lock lock(reportMutex);
			report = Result();
			request.store(Run::Off, std::memory_order_release);
			busy.store(false, std::memory_order_release);
			return;
		}
		immediate = c;
		gridSkip = gridCandidates = 0;
		gridTechnique = next == Run::GridMask ? 0x5C00006Du : next == Run::GridFlow ? 0x5C00038Fu :
			next == Run::GridColor ? 0x5C00018Fu : 0u;
		gridAudit = next == Run::GridAudit || next == Run::GridDirect || gridTechnique != 0;
		if (next == Run::GridAudit)
			next = Run::Audit;
		else if (gridTechnique)
			next = next == Run::GridMask ? Run::ProofDirectMask : Run::ProofDirectColor;
		run = next;
		auditDraws = run == Run::Audit;
		tried = 0;
		zeroSeen = zeroMatched = 0;
		consumed = {};
		const auto m = next == Run::Audit ? WaterPackets::Mode::Observe : WaterPackets::Mode::Apply;
		// Native setup stays observational. The independent packet backend
		// can issue a direct draw only after checking the whole proven group.
		WaterNative::Configure(gridAudit ? WaterPackets::Mode::Observe : m, next == Run::Zero || next == Run::Early || next == Run::ProofZero, gridAudit);
		gpu.packet.SetMode(m);
	}

	void EndFrame(Context* c)
	{
		if (!Active() || c != immediate)
			return;
		Send();
		if (run == Run::Audit && !gridAudit)
			zeroCleanFrames = zeroSeen > 1 && zeroMatched == zeroSeen ? zeroCleanFrames + 1 : 0;
		if (mirror.count) {
			++stats.proof.failures;
			targetsForProof = {};
			mirror = {};
		}
		if (gridAudit && (consumed.count || stats.proof.failures || stats.brokenChain))
			for (auto& ledger : gridProofs)
				ledger.Clear();
		if (consumed.count) {
			++stats.brokenChain;
			request.store(Run::Off, std::memory_order_release);
			consumed = {};
		}
		WaterNative::Configure(WaterPackets::Mode::Off);
		++stats.frames;
		if (Automatic()) {
			FinishAutomatic();
			run = Run::Off;
			auditDraws = false;
			immediate = nullptr;
			return;
		}
		const bool done = cancelling.load(std::memory_order_acquire) ||
			request.load(std::memory_order_acquire) == Run::Off || remaining.fetch_sub(1) <= 1;
		run = Run::Off;
		auditDraws = false;
		immediate = nullptr;
		if (done) {
			std::scoped_lock lock(reportMutex);
			report = Result();
			request.store(Run::Off, std::memory_order_release);
			busy.store(false, std::memory_order_release);
		}
	}

	void Query(Context* c, bool begin)
	{
		Flush(c);
		if (begin)
			++queries;
		else if (queries)
			--queries;
	}

	void Flush(Context* c)
	{
		if (Active() && c == immediate && !internal)
			Send();
	}

	bool ConsumedPass(RE::BSRenderPass* pass, uint32_t technique, bool alpha, uint32_t flags)
	{
		if (!consumed.count)
			return false;
		if (consumed.i >= consumed.count || group.passes[consumed.i] != pass ||
			technique != consumed.technique || flags != consumed.flags || alpha ||
			globals::state->frameCount != consumed.frame || !pass || !pass->geometry) {
			++stats.brokenChain;
			consumed = {};
			request.store(Run::Off, std::memory_order_release);
			return false;
		}
		// Preserve the SE dispatcher's pass+1E -> geometry+108 assignment.
		pass->geometry->GetLODMode() = std::bit_cast<uint8_t>(pass->LODMode);
		globals::features::unifiedWater.PublishWaterTile(pass);
		if (technique == 0x5C003073) {
			++stats.zeroSetup;
			++stats.zeroSkipped;
		} else {
			++stats.skippedSetup;
		}
		if (++consumed.i == consumed.count)
			consumed = {};
		return true;
	}

	bool Indexed(Context* c, uint32_t count, uint32_t first, int32_t base, IndexedCall original)
	{
		if (!Active() || c != immediate || internal)
			return false;
		if (const auto* spec = WaterNative::Specular()) {
			Send();
			if (run != Run::Audit && run != Run::Zero && run != Run::Early && run != Run::Combined && run != Run::ProofZero)
				return false;
			const auto* st = globals::state;
			const bool mainWorld = st->inWorld && !st->IsFullScreenMenuOpen() && globals::game::shadowState &&
				globals::game::shadowState->GetRuntimeData().depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
			WaterZeroPass::Witness w{};
			const auto verdict = WaterZeroPass::Inspect(c, { 0x5C003073, st->currentPixelDescriptor, count, true,
				mainWorld, !queries && first == 0 && base == 0 }, &w);
			// Automatic mode starts a fresh Stats every frame. Report
			// each outcome once while keeping per-frame counts intact.
			static std::array<bool, std::tuple_size_v<decltype(stats.zero)>> reported{};
			const auto reason = static_cast<size_t>(verdict);
			if (++stats.zero[reason] == 1 && (!Automatic() || !std::exchange(reported[reason], true))) {
				const auto& b = w.blend.RenderTarget[0];
				logger::info("[Water Packets] Specular {} format {} mask {} blend {} {} {} alpha {} {} {} depth {} stencil {}",
					WaterZeroPass::Name(verdict), unsigned(w.format), b.RenderTargetWriteMask, unsigned(b.SrcBlend),
					unsigned(b.DestBlend), unsigned(b.BlendOp), unsigned(b.SrcBlendAlpha), unsigned(b.DestBlendAlpha),
					unsigned(b.BlendOpAlpha), unsigned(w.depthStencil.DepthWriteMask), w.depthStencil.StencilWriteMask);
			}
			if (run == Run::ProofZero)
				return ProveZero(*spec, verdict == WaterZeroPass::Verdict::Identity, count, first, base, original);
			if (run == Run::Audit) {
				++zeroSeen;
				stats.sevenLights += spec->pass->numLights == 7;
				stats.shadowLights += spec->pass->numShadowLights != 0;
				if (verdict == WaterZeroPass::Verdict::Identity && WaterNative::Compatible(spec->pass, spec->pass, spec->technique)) {
					++zeroMatched;
					++stats.zeroEligible;
				}
			}
			if ((run == Run::Early || run == Run::Combined) && verdict == WaterZeroPass::Verdict::Identity)
				return EarlyZero(*spec);
			if (run == Run::Zero && verdict == WaterZeroPass::Verdict::Identity) {
				++stats.zeroSkipped;
				return true;
			}
			return false;
		}
		if (run == Run::Zero || run == Run::Early)
			return false;
		if (queries) {
			++stats.querySkips;
			Send();
			return false;
		}
		thread_local Payload payload;
		const auto* scope = WaterNative::Current(payload);
		if (!scope) {
			Send();
			return false;
		}
		++stats.scopes;
		// activeReflections records whether the frame ran a reflection
		// prepass. Identify this draw by its committed main depth target.
		if (!globals::game::shadowState ||
			globals::game::shadowState->GetRuntimeData().depthStencil != RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN) {
			++stats.state;
			Send();
			return false;
		}
		if (count != 6 || first || base || !original) {
			++stats.badRange;
			Send();
			return false;
		}
		if (!gpu.Init(c)) {
			++stats.compile;
			Send();
			return false;
		}
		if (mirror.count) {
			if (mirror.i >= mirror.count || group.passes[mirror.i] != scope->pass || mirror.flags != scope->flags ||
				mirror.technique != scope->technique || mirror.frame != scope->nativeFrame) {
				++stats.proof.failures;
				mirror = {};
				targetsForProof = {};
				return false;
			}
			if (++mirror.i != mirror.count)
				return false;
			// Compare after the last live draw, before another pass can
			// modify the targets. No replay of a previous setup is needed.
			internal = true;
			original(c, count, first, base);
			if (!targetsForProof.Compare(c, stats.proof))
				++stats.proof.failures;
			if (gridTechnique) {
				auto& ledger = gridProofs[GridIndex(mirror.technique)];
				if (WaterGridProof::Positive(stats.proof)) {
					if (ledger.Remember(mirror.frame, mirror.flags, std::span(members).first(mirror.count)))
						++stats.gridPositive;
				} else if (stats.proof.failures || stats.proof.written != stats.proof.tested ||
				           std::ranges::any_of(stats.proof.different, [](auto n) { return n != 0; })) {
					ledger.Clear();
				}
			}
			targetsForProof = {};
			mirror = {};
			internal = false;
			return true;
		}
		if (run == Run::GridDirect) {
			const auto& ledger = gridProofs[GridIndex(scope->technique)];
			const auto n = ledger.Length(scope->nativeFrame, scope->flags, reinterpret_cast<uintptr_t>(scope->pass->geometry));
			if (!n || n > limit) {
				++stats.gridMisses;
				return false;
			}
		}
		if (gridTechnique) {
			if (!Proof() || scope->technique != gridTechnique)
				return false;
			if (gridSkip) {
				--gridSkip;
				return false;
			}
		}
		if (Proof() && (run == Run::ProofMask || run == Run::ProofDirectMask) != (scope->phase == Phase::Mask))
			return false;
		if ((run == Run::Mask && scope->phase != Phase::Mask) || (tried & WaterPackets::PhaseBit(scope->phase)))
			return false;
		gpu.packet.SetMode(run == Run::Audit ? WaterPackets::Mode::Observe : WaterPackets::Mode::Apply);
		auto* draw = group.spare;
		if (!draw->Read(*scope, payload)) {
			draw->Clear();
			Send();
			return false;
		}
		if (run != Run::Audit) {
			const auto result = Replace(*scope, payload, *draw, *draw->prepared);
			draw->Clear();
			return result;
		}
		if (group.size && (group.size >= capacity || !group.first->Same(*draw, *scope))) {
			++stats.breaks;
			Send();
		}
		// Use the same geometry boundary as the submit path. A flag
		// transition splits the linked list even if D3D state matches.
		if (group.size) {
			const auto flags = group.origin->geometry->GetFlags02() ^ scope->pass->geometry->GetFlags02();
			for (size_t bit = 0; bit < stats.changedFlags.size(); ++bit)
				stats.changedFlags[bit] += (flags >> bit) & 1;
			// For grid observations measure only the tested dispatch bit
			// at 13084EF. Keep the live skirt's strict equality gate.
			if (gridAudit ? (flags & 8) != 0 : flags != 0) {
				++stats.flagBreaks;
				Send();
			} else if (gridAudit && !WaterNative::Compatible(group.origin, scope->pass, scope->technique)) {
				++stats.propertyBreaks;
				Send();
			}
		}
		if (group.size == 0) {
			group.head = payload;
			group.origin = scope->pass;
			group.variant = draw->prepared;
			group.certified = true;
		}
		WaterPackets::View view{};
		const bool valid = CaptureView(view);
		stats.badView += !valid;
		const bool compatible = WaterNative::Compatible(group.origin, scope->pass, scope->technique);
		stats.compatible += compatible;
		if (!compatible) {
			auto* sourcePass = group.origin;
			auto* next = scope->pass;
			auto& delta = stats.linkDelta;
			const auto& a = sourcePass->geometry->GetGeometryRuntimeData();
			const auto& b = next->geometry->GetGeometryRuntimeData();
			const auto* left = static_cast<const RE::BSWaterShaderProperty*>(sourcePass->shaderProperty);
			const auto* right = static_cast<const RE::BSWaterShaderProperty*>(next->shaderProperty);
			delta[0] += sourcePass->shader != next->shader;
			delta[1] += sourcePass->passEnum != scope->technique || next->passEnum != scope->technique;
			delta[2] += next->numLights || next->numShadowLights;
			delta[3] += next->geometry->GetAppCulled();
			delta[4] += sourcePass->geometry->GetFlags02() != next->geometry->GetFlags02();
			delta[5] += a.alphaProperty.get() != b.alphaProperty.get();
			delta[6] += a.rendererData->vertexBuffer != b.rendererData->vertexBuffer;
			delta[7] += a.rendererData->indexBuffer != b.rendererData->indexBuffer;
			delta[8] += !Exact(a.vertexDesc, b.vertexDesc);
			delta[9] += left->flags != right->flags;
			delta[10] += left->waterFlags != right->waterFlags;
			delta[11] += left->cellX != right->cellX || left->cellY != right->cellY;
			delta[12] += left->flowX != right->flowX || left->flowY != right->flowY;
			delta[13] += !Exact(left->plane, right->plane);
			delta[14] += left->material != right->material;
			delta[15] += right != b.shaderProperty.get();
		}
		stats.sameMaterial += group.origin->shaderProperty->material == scope->pass->shaderProperty->material;
		const bool material = MaterialProof(group.head, payload, *draw);
		const bool exact = valid && Verify(*scope, payload, view, group.head.tile);
		group.certified &= exact && compatible && material && group.variant == draw->prepared;
		if (group.size == 0) {
			std::swap(group.first, group.spare);
		} else {
			group.first->next = scope->next;
			draw->Clear();
		}
		switch (scope->technique) {
		case 0x5C00006D: ++stats.mask; break;
		case 0x5C00018F: ++stats.color; break;
		case 0x5C00038F: ++stats.flow; break;
		}
		++group.size;
		if (!scope->next || group.size == capacity)
			Send();
		return false;
	}

	Json Control(const Json& args)
	{
		if (!args.is_object())
			return { { "error", "Expected an object" } };
		std::scoped_lock lock(reportMutex);
		auto action = args.value("action", "status");
		if (Automatic())
			return AutoReport(args, action);
		if (action == "arm") {
			if (Busy() || !std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\WaterBatch.enable)"))
				return { { "error", "Busy or WaterBatch.enable missing" } };
			const auto count = args.value("frames", 4);
			const auto mode = args.value("mode", "audit");
			Run selected{};
			if (mode == "audit")
				selected = Run::Audit;
			else if (mode == "grid-direct")
				selected = Run::GridDirect;
			else if (mode == "grid-audit")
				selected = Run::GridAudit;
			else if (mode == "grid-mask" && count == 1)
				selected = Run::GridMask;
			else if (mode == "grid-color" && count == 1)
				selected = Run::GridColor;
			else if (mode == "grid-flow" && count == 1)
				selected = Run::GridFlow;
			else if (mode == "zero")
				selected = Run::Zero;
			else if (mode == "early")
				selected = Run::Early;
			else if (mode == "combined")
				selected = Run::Combined;
			else if (mode == "plain")
				selected = Run::Plain;
			else if (mode == "arguments")
				selected = Run::Args;
			else if (mode == "single")
				selected = Run::Single;
			else if (mode == "mask")
				selected = Run::Mask;
			else if (mode == "both")
				selected = Run::Both;
			else if (mode == "direct")
				selected = Run::Direct;
			else if (mode == "proof-direct-mask" && count == 1)
				selected = Run::ProofDirectMask;
			else if (mode == "proof-direct-color" && count == 1)
				selected = Run::ProofDirectColor;
			else if (mode == "proof-zero" && count == 1)
				selected = Run::ProofZero;
			else if (mode == "proof-mask" && count == 1)
				selected = Run::ProofMask;
			else if (mode == "proof-color" && count == 1)
				selected = Run::ProofColor;
			else
				return { { "error", "Unknown water mode" } };
			const auto maximum = args.value("limit", 2);
			if (maximum < 2 || maximum > static_cast<int>(capacity) || count < 1 || count > 6000 ||
				((selected == Run::Args || selected == Run::Plain || selected == Run::Single) && count > 8))
				return { { "error", "Invalid packet limit or probe duration" } };
			const auto minimum = args.value("minimum", 64);
			const auto index = args.value("index", 0);
			if (minimum < 2 || minimum > static_cast<int>(capacity) || index < 0 || index > 255)
				return { { "error", "Invalid grid proof range" } };
			gridMinimum = static_cast<uint32_t>(minimum);
			gridIndex = static_cast<uint32_t>(index);
			limit = static_cast<uint32_t>(maximum);
			report = Json::object();
			cancelling.store(false, std::memory_order_relaxed);
			remaining.store(count, std::memory_order_relaxed);
			request.store(selected, std::memory_order_release);
			return { { "state", "armed" }, { "mode", mode }, { "frames", count } };
		}
		if (action == "cancel") {
			cancelling.store(true, std::memory_order_release);
			return { { "state", "cancelled" } };
		}
		if (action != "status")
			return { { "error", "Unknown action" } };
		auto result = report.is_object() ? report : Json::object();
		result["state"] = Busy() ? "running" : "idle";
		result["framesRemaining"] = Busy() ? remaining.load(std::memory_order_acquire) : 0;
		return result;
	}
}
