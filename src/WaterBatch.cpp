#include "WaterBatch.h"

#include "Features/ExtendedHorizon/WaterNative.h"
#include "Features/ExtendedHorizon/WaterZeroPass.h"
#include "Globals.h"
#include "State.h"

#include <array>
#include <atomic>
#include <cstring>
#include <d3dcompiler.h>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>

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
		enum class Run : uint32_t { Off, Audit, Mask, Both, Zero };
		std::atomic<Run> request{ Run::Off };
		std::atomic_uint remaining{};
		std::mutex reportMutex;
		Json report{};
		thread_local Run run{};
		thread_local bool internal{};
		thread_local Context* immediate{};
		thread_local uint64_t epoch{};
		thread_local uint32_t queries{};
		std::atomic_bool busy{};

		struct Stats
		{
			std::array<uint64_t, 10> zero{};
			uint64_t zeroSkipped{}, querySkips{};
			uint64_t frames{}, scopes{}, badRange{}, shader{}, signature{}, state{}, binding{}, occupied{}, compile{};
			uint64_t mask{}, color{}, flow{}, breaks{}, runs{}, grouped{}, longest{}, replayed{}, replayPackets{};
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
			bool attempted{};
		};
		struct DeviceState
		{
			ComPtr<ID3D11DeviceContext1> context;
			ComPtr<ID3D11Device1> device;
			ComPtr<ID3DDeviceContextState> scratch;
			ComPtr<ID3D11Buffer> vsReplay, psReplay;
			WaterPackets::Backend packet;
			std::array<Permutation, 3> programs;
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
				const auto level = D3D_FEATURE_LEVEL_11_0;
				if (FAILED(device->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device),
						nullptr, scratch.GetAddressOf())))
					return false;
				D3D11_BUFFER_DESC cb{};
				cb.ByteWidth = 512;
				cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				if (FAILED(device->CreateBuffer(&cb, nullptr, vsReplay.GetAddressOf())) ||
					FAILED(device->CreateBuffer(&cb, nullptr, psReplay.GetAddressOf())))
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
				const uint32_t index = s.phase == Phase::Mask ? 0u : (s.technique == 0x5C00038F ? 2u : 1u);
				auto& shader = programs[index];
				if (shader.originalVS.Get() != vs || shader.originalPS.Get() != ps || shader.vsID != v || shader.psID != p) {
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

		// The native code still selects each tile and runs every setup and
		// restore. Retain the bindings so a following incompatible draw can
		// never become the representative of an already accepted group.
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
			ComPtr<ID3D11VertexShader> packetVS;
			ComPtr<ID3D11PixelShader> packetPS;
			IndexedCall native{};

			void Clear()
			{
				vb.Reset(); ib.Reset(); layout.Reset(); vs.Reset(); ps.Reset();
				raster.Reset(); test.Reset(); blend.Reset(); depth.Reset();
				targets.Clear(); vertex.Clear(); pixel.Clear();
				packetVS.Reset(); packetPS.Reset();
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
				if (vertex.srv.ptr[117] || vertex.srv.ptr[118] || pixel.srv.ptr[117]) {
					++stats.occupied; return false;
				}
				auto* program = gpu.Find(scope, vs.Get(), ps.Get());
				if (!program) {
					++stats.compile; return false;
				}
				packetVS = program->vs;
				packetPS = program->ps;
				return true;
			}

			void Bind(ID3D11DeviceContext1* c) const
			{
				auto* buffer = vb.Get();
				c->IASetVertexBuffers(0, 1, &buffer, &stride, &offset);
				c->IASetIndexBuffer(ib.Get(), format, ibOffset);
				c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				c->IASetInputLayout(layout.Get());
				c->VSSetShader(vs.Get(), nullptr, 0);
				c->PSSetShader(ps.Get(), nullptr, 0);
				c->RSSetState(raster.Get());
				c->RSSetViewports(1, &viewport);
				c->RSSetScissorRects(scissors, &scissor);
				c->OMSetRenderTargets(targets.size, targets.ptr.data(), depth.Get());
				c->OMSetDepthStencilState(test.Get(), stencil);
				c->OMSetBlendState(blend.Get(), factors.data(), mask);
				c->VSSetConstantBuffers1(0, vertex.cb.size, vertex.cb.ptr.data(), vertex.offsets.data(), vertex.lengths.data());
				c->PSSetConstantBuffers1(0, pixel.cb.size, pixel.cb.ptr.data(), pixel.offsets.data(), pixel.lengths.data());
				c->VSSetShaderResources(0, vertex.srv.size, vertex.srv.ptr.data());
				c->PSSetShaderResources(0, pixel.srv.size, pixel.srv.ptr.data());
				c->VSSetSamplers(0, vertex.samplers.size, vertex.samplers.ptr.data());
				c->PSSetSamplers(0, pixel.samplers.size, pixel.samplers.ptr.data());
			}
		};
		constexpr size_t capacity = 512;
		struct Group
		{
			std::array<Tile, capacity> tiles;
			std::array<uint32_t, capacity> selection;
			std::array<Payload, capacity> native;
			uint32_t size{};
			Draw a, b;
			Draw* first = &a;
			Draw* spare = &b;
		};
		Group group{};
		bool Submits(Phase phase) noexcept
		{
			return run == Run::Both || (run == Run::Mask && phase == Phase::Mask);
		}
		void Send()
		{
			const auto size = group.size;
			if (!size || internal)
				return;
			group.size = 0;
			const auto& draw = *group.first;
			stats.longest = std::max<uint64_t>(stats.longest, size);
			if (size >= 2) {
				++stats.runs;
				stats.grouped += size;
			}
			if (Submits(draw.phase)) {
				internal = true;
				auto* c = gpu.context.Get();
				auto token = ++epoch;
				const bool prepared = size > 1 && gpu.packet.Prepare(token, { 6, 0, 0 },
					std::span(group.tiles).first(size), std::span(group.selection).first(size),
					WaterPackets::PhaseBit(draw.phase), true);
				ComPtr<ID3DDeviceContextState> native;
				c->SwapDeviceContextState(gpu.scratch.Get(), native.GetAddressOf());
				draw.Bind(c);
				// Restore both reflected per-geometry blocks even if the native
				// resources have been discarded by a later setup. The packet
				// shaders still consume the invariant PS plane and projection.
				const auto restore = [&](const Payload& p) {
					auto* buffer = gpu.vsReplay.Get();
					c->UpdateSubresource(buffer, 0, nullptr, p.vsRaw.data(), 0, 0);
					c->VSSetConstantBuffers(2, 1, &buffer);
					if (draw.phase == Phase::Color) {
						buffer = gpu.psReplay.Get();
						c->UpdateSubresource(buffer, 0, nullptr, p.psRaw.data(), 0, 0);
						c->PSSetConstantBuffers(2, 1, &buffer);
					}
				};
				restore(group.native.front());
				if (!prepared || !gpu.packet.Draw(token, draw.phase, draw.packetVS.Get(), draw.packetPS.Get())) {
					++stats.replayPackets;
					for (uint32_t i = 0; i < size; ++i) {
						if (i)
							restore(group.native[i]);
						draw.native(c, 6, 0, 0);
						++stats.replayed;
					}
				}
				c->ClearState();
				c->SwapDeviceContextState(native.Get(), nullptr);
				gpu.packet.Invalidate();
				internal = false;
			}
			group.first->Clear();
		}
		Json Result()
		{
			const auto& w = WaterNative::Stats();
			const auto& p = gpu.packet.Counters();
			Json reasons = Json::object();
			for (size_t i = 0; i < stats.zero.size(); ++i)
				reasons[WaterZeroPass::Name(static_cast<WaterZeroPass::Verdict>(i))] = stats.zero[i];
			return {
				{ "zero", reasons }, { "zeroSkipped", stats.zeroSkipped }, { "queries", stats.querySkips },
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
				{ "grouped", stats.grouped }, { "longest", stats.longest }, { "replayed", stats.replayed },
				{ "dispatches", p.dispatches }, { "draws", p.draws }, { "represented", p.represented },
				{ "resourceFailures", p.mappingFailure + p.resourcesUnavailable + p.invalidSelection + p.unsupported },
				{ "lastVS", stats.exampleVS }, { "lastPS", stats.examplePS }, { "stride", stats.exampleStride },
				{ "flags", stats.exampleFlags }
			};
		}
	}

	bool Busy() noexcept { return busy.load(std::memory_order_acquire) || request.load(std::memory_order_acquire) != Run::Off; }
	bool Active() noexcept { return run != Run::Off; }

	void BeginFrame(Context* c)
	{
		auto next = request.load(std::memory_order_acquire);
		if (next == Run::Off || !c)
			return;
		if (!busy.exchange(true, std::memory_order_acq_rel)) {
			stats = {};
			WaterNative::ClearCounters();
			gpu.packet.ClearCounters();
		}
		immediate = c;
		run = next;
		const auto m = next == Run::Audit ? WaterPackets::Mode::Observe : WaterPackets::Mode::Apply;
		WaterNative::Configure(m);
		gpu.packet.SetMode(m);
	}

	void EndFrame(Context* c)
	{
		if (!Active() || c != immediate)
			return;
		Send();
		WaterNative::Configure(WaterPackets::Mode::Off);
		++stats.frames;
		const bool done = request.load(std::memory_order_acquire) == Run::Off || remaining.fetch_sub(1) <= 1;
		run = Run::Off;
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

	bool Indexed(Context* c, uint32_t count, uint32_t first, int32_t base, IndexedCall original)
	{
		if (!Active() || c != immediate || internal)
			return false;
		if (WaterNative::Specular()) {
			Send();
			if (run != Run::Audit && run != Run::Zero)
				return false;
			const auto* st = globals::state;
			const bool mainWorld = st->inWorld && !st->IsFullScreenMenuOpen() && globals::game::shadowState &&
				globals::game::shadowState->GetRuntimeData().depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
			WaterZeroPass::Witness w{};
			const auto verdict = WaterZeroPass::Inspect(c, { 0x5C003073, st->currentPixelDescriptor, count, true,
				mainWorld, !queries && first == 0 && base == 0 }, &w);
			if (++stats.zero[static_cast<size_t>(verdict)] == 1) {
				const auto& b = w.blend.RenderTarget[0];
				logger::info("[Water Packets] Specular {} format {} mask {} blend {} {} {} alpha {} {} {} depth {} stencil {}",
					WaterZeroPass::Name(verdict), unsigned(w.format), b.RenderTargetWriteMask, unsigned(b.SrcBlend),
					unsigned(b.DestBlend), unsigned(b.BlendOp), unsigned(b.SrcBlendAlpha), unsigned(b.DestBlendAlpha),
					unsigned(b.BlendOpAlpha), unsigned(w.depthStencil.DepthWriteMask), w.depthStencil.StencilWriteMask);
			}
			if (run == Run::Zero && verdict == WaterZeroPass::Verdict::Identity) {
				++stats.zeroSkipped;
				return true;
			}
			return false;
		}
		if (run == Run::Zero)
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
		gpu.packet.SetMode(run == Run::Audit ? WaterPackets::Mode::Observe : WaterPackets::Mode::Apply);
		auto* draw = group.spare;
		if (!draw->Read(*scope, payload)) {
			draw->Clear();
			Send();
			return false;
		}
		draw->native = original;
		if (group.size && (group.size >= capacity || !group.first->Same(*draw, *scope))) {
			++stats.breaks;
			Send();
		}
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
		const auto i = group.size++;
		group.selection[i] = WaterPackets::PhaseBit(scope->phase);
		group.tiles[i] = payload.tile;
		group.native[i] = payload;
		if (!scope->next || group.size == capacity)
			Send();
		return Submits(scope->phase);
	}

	Json Control(const Json& args)
	{
		if (!args.is_object())
			return { { "error", "Expected an object" } };
		std::scoped_lock lock(reportMutex);
		auto action = args.value("action", "status");
		if (action == "arm") {
			if (Busy() || !std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\WaterBatch.enable)"))
				return { { "error", "Busy or WaterBatch.enable missing" } };
			const auto count = args.value("frames", 4);
			const auto mode = args.value("mode", "audit");
			if (mode != "audit")
				return { { "error", "Indirect submissions quarantined after a device reset" } };
			if (count < 1 || count > 6000 || (mode != "audit" && mode != "mask" && mode != "both" && mode != "zero"))
				return { { "error", "Use 1 to 6000 frames, audit, mask, both or zero" } };
			report = Json::object();
			remaining.store(count, std::memory_order_relaxed);
			request.store(mode == "audit" ? Run::Audit : mode == "mask" ? Run::Mask : mode == "zero" ? Run::Zero : Run::Both, std::memory_order_release);
			return { { "state", "armed" }, { "mode", mode }, { "frames", count } };
		}
		if (action == "cancel") {
			request.store(Run::Off, std::memory_order_release);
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
