#include "DrawSurvey.h"
#include "LabDepth.h"
#include "LabShadow.h"
#include "LabIndirect.h"
#include "LabPreSubmit.h"
#include "LabTriangleOrder.h"
#include "UtilityTrial/UtilityTrial.h"
#include "UtilityWorldCapture.h"
#include "FramePipeline/Lighting/RigidLighting.h"
#include "LabGpuReplay.h"
#include "LabInstances.h"
#include "LiveStream.h"
#include "WaterBatch.h"
#include "Features/ExtendedHorizon/WaterNative.h"
#include <wrl/client.h>
#include "ShadowLab.h"
#include "ReceiverTrial.h"
#include "UtilityQueryObserver.h"

#include "EngineFixes/WaterReflectionCubemapFix.h"
#include "Features/Upscaling.h"
#include "Globals.h"
#include "State.h"

#include <chrono>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <vector>

namespace DrawSurvey
{
	namespace StackObserver = FramePipeline::Transport::StackObserver;
	namespace
	{
		using Context = ID3D11DeviceContext;
		using Json = nlohmann::json;
		template <class T>
		using Com = winrt::com_ptr<T>;
		enum class Phase
		{
			Off,
			Idle,
			Queued,
			Drawing,
			Waiting,
			Ready,
			Error
		};

		struct TagInfo
		{
			const RE::BSGeometry* geometry{};
			const void* vb{};
			const void* ib{};
			uint32_t owner{}, base{}, type{}, vertices{}, triangles{}, pass{}, lights{};
			uint64_t flags{};
			bool skin{}, alpha{};
			std::string name, model, layer;
			RE::NiPoint3 origin{};
			float scale{};
			RE::NiPoint3 position{};
			float radius{};
			std::array<float, 13> world{};
		};

		struct UtilityTag
		{
			const RE::BSRenderPass* pass;
			uint32_t cascade;
			TagInfo tag;
		};

		struct GrassRun
		{
			Com<ID3D11Buffer> staging;
			std::vector<size_t> rows;
			uint32_t bytes{};
		};

		struct Capture
		{
			uint32_t target{}, elapsed{}, age{};
			std::array<uint64_t, 9> counts{};
			bool details{}, clipped{};
			// Optional, finite diagnostic only. 1 runs the same checks without omitting draws.
			int probe{};
			uint64_t matched{}, omitted{}, omittedTriangles{}, cards{}, cards16{}, matchedTriangles{};
			std::chrono::steady_clock::time_point start{};
			double elapsedMs{};
			TagInfo tag;
			Json rows = Json::array();
			std::unordered_map<const void*, uint32_t> ids;
			std::vector<GrassRun> grass;
			Com<ID3D11Buffer> arguments;
			std::string grassName;
			uint32_t offset{}, tier{};
			bool grassDraw{}, grassOrdered{}, grassScratch{};
			int grassInputMode = -1;
			uint64_t grassInputLease = 0;
			Com<ID3D11Query> pipeline, fence;
			D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
			std::string error;

			uint32_t Id(const void* key)
			{
				if (!key)
					return 0;
				return ids.try_emplace(key, static_cast<uint32_t>(ids.size()) + 1).first->second;
			}
		};

		std::mutex requests;
		std::atomic<Phase> phase{ Phase::Off };
		Context* immediate{};
		const void* indexedVtable{};
		std::atomic_bool waterInstalled{};
		Capture cap;
		uint32_t sequence{};
		thread_local bool utilityCapture{};
		thread_local std::vector<UtilityTag> utilityTags;
		// Latched on the immediate thread after Present. Leave deferred contexts
		// alone, including callers sharing the installed D3D vtable.
		enum class Trial : uint8_t { None, Indirect, Instances, Shadows, Stream, Water };
		thread_local Trial trial = Trial::None;

		bool ShadowDraw(Context* ctx, uint32_t kind, uint32_t n, uint32_t instances, uint32_t first,
			int32_t base, ShadowLab::IndexedCall original)
		{
			if (!ShadowLab::Observing())
				return false;
			const auto* shader = globals::state->currentShader;
			ShadowLab::DrawInput draw{};
			draw.kind = kind;
			draw.count = n;
			draw.first = first;
			draw.baseVertex = base;
			draw.instances = instances;
			draw.shader = shader ? static_cast<uint32_t>(shader->shaderType.get()) : 0u;
			draw.descriptor = globals::state->currentPixelDescriptor;
			ShadowLab::Caster caster{};
			if (kind == 0 && draw.shader == static_cast<uint32_t>(RE::BSShader::Type::Utility) && !utilityTags.empty()) {
				const auto& current = utilityTags.back();
				const auto cascade = LabShadow::CurrentCascade();
				if (cascade && current.cascade == *cascade && current.tag.vb && current.tag.ib) {
					const auto& t = current.tag;
					caster.ref = t.owner;
					caster.base = t.base;
					caster.formType = t.type;
					caster.model = t.model;
					caster.leaf = t.name;
					caster.geometry = t.geometry;
					caster.vertexBuffer = t.vb;
					caster.indexBuffer = t.ib;
					caster.alpha = t.alpha;
					caster.skinned = t.skin;
					caster.world = t.world;
					caster.hasWorld = true;
					draw.caster = &caster;
				}
			}
			return ShadowLab::ObserveDraw(ctx, draw, original);
		}

		void NonIndexed(Context* ctx, uint32_t kind, uint32_t n = 0, uint32_t instances = 1, uint32_t first = 0, int32_t base = 0)
		{
			if (trial == Trial::None || ctx != immediate)
				return;
			switch (trial) {
			case Trial::Indirect: LabIndirect::CancelTag(); break;
			case Trial::Instances: LabInstances::Barrier(ctx); break;
			case Trial::Stream: LiveStream::Flush(ctx); break;
			case Trial::Water: WaterBatch::Flush(ctx); break;
			case Trial::Shadows: ShadowDraw(ctx, kind, n, instances, first, base, nullptr); break;
			default: break;
			}
		}

		void Detail(Context* ctx, uint32_t kind, uint32_t n, uint32_t instances, uint32_t start, int base)
		{
			if (cap.rows.size() >= 120000) {
				cap.clipped = true;
				return;
			}
			Com<ID3D11Buffer> vb, ib;
			UINT stride{}, vo{}, io{};
			DXGI_FORMAT format{};
			ctx->IAGetVertexBuffers(0, 1, vb.put(), &stride, &vo);
			ctx->IAGetIndexBuffer(ib.put(), &format, &io);
			Com<ID3D11InputLayout> layout;
			ctx->IAGetInputLayout(layout.put());
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			ctx->IAGetPrimitiveTopology(&topology);

			Com<ID3D11VertexShader> vs;
			Com<ID3D11PixelShader> ps;
			ctx->VSGetShader(vs.put(), nullptr, nullptr);
			ctx->PSGetShader(ps.put(), nullptr, nullptr);
			Com<ID3D11RenderTargetView> rt;
			Com<ID3D11DepthStencilView> depth;
			ctx->OMGetRenderTargets(1, rt.put(), depth.put());
			Com<ID3D11BlendState> blend;
			UINT mask{}, stencil{};
			float factor[4]{};
			ctx->OMGetBlendState(blend.put(), factor, &mask);
			Com<ID3D11DepthStencilState> ds;
			ctx->OMGetDepthStencilState(ds.put(), &stencil);
			Com<ID3D11RasterizerState> raster;
			ctx->RSGetState(raster.put());
			Com<ID3D11SamplerState> sampler;
			ctx->PSGetSamplers(0, 1, sampler.put());

			auto& state = globals::game::shadowState->GetRuntimeData();
			const auto* shader = globals::state->currentShader;
			const uint32_t shaderType = shader ? static_cast<uint32_t>(shader->shaderType.get()) : 0;
			const bool lodMaterial = kind == 0 && (shaderType == 6 || shaderType == 8) &&
				state.depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN &&
				(globals::state->currentPixelDescriptor & (1u << 27));
			ID3D11ShaderResourceView* srvs[8]{};
			ctx->PSGetShaderResources(0, 8, srvs);
			std::array<uint32_t, 8> textures{};
			Json material;
			for (size_t i = 0; i < textures.size(); ++i) {
				Com<ID3D11ShaderResourceView> view;
				view.attach(srvs[i]);
				textures[i] = cap.Id(view.get());
				if (lodMaterial && i < 2 && view) {
					D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
					view->GetDesc(&desc);
					if (desc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D)
						continue;
					Com<ID3D11Resource> resource;
					view->GetResource(resource.put());
					auto image = resource.try_as<ID3D11Texture2D>();
					if (!image)
						continue;
					D3D11_TEXTURE2D_DESC t{};
					image->GetDesc(&t);
					Com<ID3D11SamplerState> sample;
					ctx->PSGetSamplers(static_cast<UINT>(i), 1, sample.put());
					Json info = { { "slot", i }, { "width", t.Width }, { "height", t.Height }, { "levels", t.MipLevels },
						{ "firstMip", desc.Texture2D.MostDetailedMip }, { "viewLevels", desc.Texture2D.MipLevels },
						{ "format", static_cast<uint32_t>(desc.Format) }, { "resource", cap.Id(image.get()) } };
					if (t.MiscFlags & D3D11_RESOURCE_MISC_RESOURCE_CLAMP)
						info["resourceMin"] = ctx->GetResourceMinLOD(resource.get());
					if (sample) {
						D3D11_SAMPLER_DESC s{};
						sample->GetDesc(&s);
						info["sampler"] = { { "min", s.MinLOD }, { "max", s.MaxLOD }, { "bias", s.MipLODBias },
							{ "filter", static_cast<uint32_t>(s.Filter) }, { "aniso", s.MaxAnisotropy },
							{ "u", static_cast<uint32_t>(s.AddressU) }, { "v", static_cast<uint32_t>(s.AddressV) } };
					}
					material.push_back(std::move(info));
				}
			}
			Json row = {
				{ "kind", kind }, { "n", n }, { "instances", instances }, { "first", start }, { "baseVertex", base },
				{ "vb", cap.Id(vb.get()) }, { "ib", cap.Id(ib.get()) }, { "stride", stride }, { "vo", vo }, { "io", io },
				{ "format", static_cast<uint32_t>(format) }, { "topology", static_cast<uint32_t>(topology) },
				{ "layout", cap.Id(layout.get()) }, { "vs", cap.Id(vs.get()) }, { "ps", cap.Id(ps.get()) },
				{ "rt", cap.Id(rt.get()) }, { "depth", cap.Id(depth.get()) }, { "ds", cap.Id(ds.get()) },
				{ "depthTargetSlot", static_cast<uint32_t>(state.depthStencil) },
				{ "stencil", stencil }, { "raster", cap.Id(raster.get()) }, { "blend", cap.Id(blend.get()) },
				{ "sampler", cap.Id(sampler.get()) }, { "textures", textures }, { "shader", shaderType },
				{ "desc", globals::state->currentPixelDescriptor }, { "world", globals::state->inWorld },
				{ "shadow", state.depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS },
				{ "main", state.depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN }
			};
			LabTriangleOrder::Tag(ib.get(), row);
			if (lodMaterial) {
				row["lodMaterial"] = std::move(material);
				row["alphaTestEnabled"] = static_cast<bool>(state.alphaTestEnabled);
				row["alphaTestRef"] = state.alphaTestRef;
			}
			const bool reflectionPath = (globals::state->permutationData.ExtraShaderDescriptor &
				static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)) != 0;
			if (reflectionPath || state.depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS) {
				row["reflectionPath"] = reflectionPath;
				row["forcedExterior"] = WaterReflectionCubemapFix::IsForcedExteriorPass();
				if (auto* const renderer = globals::game::renderer; renderer && rt) {
					const auto& cube = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
					for (uint32_t face = 0; face < std::size(cube.cubeSideRTV); ++face) {
						if (REX::W32::AsReal(cube.cubeSideRTV[face]) == rt.get()) {
							row["reflectionFace"] = face;
							break;
						}
					}
				}
			}
			const auto cascade = LabShadow::CurrentCascade();
			if (cascade)
				row["sunCascade"] = *cascade;
			const bool sunUtility = cascade && shaderType == static_cast<uint32_t>(RE::BSShader::Type::Utility);
			// Utility tags last through RestoreGeometry, unlike the one-draw LOD tag.
			const TagInfo* tag = &cap.tag;
			if (sunUtility) {
				tag = nullptr;
				if (!utilityTags.empty() && utilityTags.back().cascade == *cascade)
					tag = &utilityTags.back().tag;
			}
			if (kind == 0 && tag && tag->vb && tag->ib && tag->vb == vb.get() && tag->ib == ib.get()) {
				const auto& t = *tag;
				row["tag"] = { { "name", t.name }, { "model", t.model }, { "ref", t.owner }, { "base", t.base },
					{ "type", t.type }, { "flags", t.flags }, { "skin", t.skin }, { "alpha", t.alpha },
					{ "pass", t.pass }, { "lights", t.lights }, { "vertices", t.vertices }, { "triangles", t.triangles },
					{ "layer", t.layer }, { "scale", t.scale }, { "origin", { t.origin.x, t.origin.y, t.origin.z } },
					{ "pos", { t.position.x, t.position.y, t.position.z } }, { "radius", t.radius } };
				if (sunUtility)
					row["tag"]["geometryId"] = cap.Id(t.geometry);
			}
			cap.tag.vb = nullptr;
			if (kind == 4 && cap.grassDraw && !cap.grass.empty()) {
				row["grass"] = cap.grassName;
				row["tier"] = cap.tier;
				row["offset"] = cap.offset;
				row["run"] = cap.grass.size() - 1;
				row["grassInputMode"] = cap.grassInputMode;
				row["grassInputLease"] = cap.grassInputLease;
				row["grassOrdered"] = cap.grassOrdered;
				row["grassScratch"] = cap.grassScratch;
				row["vsDesc"] = globals::state->currentVertexDescriptor;
				row["frame"] = globals::state->frameCount;
				row["instances"] = nullptr;  // Positive reach requires a completed argument readback.
				cap.grass.back().rows.push_back(cap.rows.size());
			}
			cap.rows.push_back(std::move(row));
		}

		void Record(Context* ctx, uint32_t kind, uint32_t n = 0, uint32_t instances = 1, uint32_t start = 0, int base = 0)
		{
			if (phase.load(std::memory_order_relaxed) != Phase::Drawing || ctx != immediate)
				return;
			++cap.counts[kind];
			if (cap.details && !cap.clipped)
				Detail(ctx, kind, n, instances, start, base);
		}

		bool ProbeBlock(Context* ctx, UINT n, UINT first, INT base)
		{
			const auto& t = cap.tag;
			const auto* vb = std::exchange(cap.tag.vb, nullptr);
			if (!vb || !t.ib || base != 0 || !n || n % 3 || first % 3 || uint64_t(first) + n > 3ull * t.triangles ||
				(t.scale != 4.f && t.scale != 8.f && t.scale != 16.f))
				return false;
			Com<ID3D11Buffer> actualVB, actualIB;
			UINT stride{}, vo{}, io{};
			DXGI_FORMAT format{};
			ctx->IAGetVertexBuffers(0, 1, actualVB.put(), &stride, &vo);
			ctx->IAGetIndexBuffer(actualIB.put(), &format, &io);
			if (actualVB.get() != vb || actualIB.get() != t.ib || vo || io ||
				(stride != 28 && stride != 32) || format != DXGI_FORMAT_R16_UINT)
				return false;
			const bool grass = t.layer.starts_with("AL:grass:") || t.layer.starts_with("PL:grass:");
			// A runtime alpha property also exists on shapes without one in the BTO.
			const bool unlayered = t.layer.empty();
			++cap.matched;
			cap.matchedTriangles += n / 3;
			cap.cards += grass;
			cap.cards16 += grass && t.scale == 16.f;
			const bool omit = (cap.probe == 2 && grass && t.scale == 16.f) || (cap.probe == 3 && unlayered) ||
			                  cap.probe == 4 || (cap.probe == 5 && grass);
			if (omit) {
				++cap.omitted;
				cap.omittedTriangles += n / 3;
			}
			return omit;
		}

		bool UtilityExclusive(Context* context) noexcept
		{
			if ((trial != Trial::None && trial != Trial::Water) || phase.load(std::memory_order_relaxed) != Phase::Off)
				return false;
			const bool water = WaterInstalled();
			if (water && (!UtilityQueryObserver::WaterBridgeInstalled(context) || !WaterBatch::UtilityDisjoint(context)))
				return false;
			return (water || trial == Trial::None) &&
			       !LabGpuReplay::PrepassRequested() && !LabDepth::InOcclusionDepth(context);
		}

		struct Indexed
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT first, INT base)
			{
				std::uint32_t suffix{};
				if (UtilityWorldCapture::thread.depthEpoch && UtilityWorldCapture::Enabled() &&
					UtilityTrial::Indexed(ctx, _ReturnAddress(), n, first, base,
					    reinterpret_cast<UtilityTrial::Native>(func.address()), UtilityExclusive(ctx), suffix))
					return;
				if (trial == Trial::Water && ctx == immediate && (WaterNative::scopeDepth || WaterBatch::auditDraws) &&
					WaterBatch::Indexed(ctx, n, first, base, [](Context* c, uint32_t count, uint32_t begin, int32_t offset) {
						Indexed::func(c, count, begin, offset);
					}))
					return;
				if (trial == Trial::Stream && ctx == immediate) {
					const auto cascade = LabShadow::CurrentCascade();
					const auto* shader = globals::state->currentShader;
					const auto* pass = cascade && !utilityTags.empty() && utilityTags.back().cascade == *cascade &&
						shader && shader->shaderType.get() == RE::BSShader::Type::Utility ?
						utilityTags.back().pass : nullptr;
					if (LiveStream::TryIndexed(ctx, pass, n, first, base, [](Context* c, uint32_t count, uint32_t begin, int32_t offset) {
							Indexed::func(c, count, begin, offset);
						}))
						return;
				}
				Record(ctx, 0, n, 1, first, base);
				if (phase.load(std::memory_order_relaxed) == Phase::Drawing && ctx == immediate &&
					cap.probe && ProbeBlock(ctx, n, first, base)) {
					if (trial == Trial::Indirect)
						LabIndirect::CancelTag();
					return;
				}
				if (LabDepth::InOcclusionDepth(ctx)) {
					if (trial == Trial::Indirect)
						LabIndirect::CancelTag();
					const auto measure = LabDepth::OcclusionDraw(ctx, n);
					func(ctx, n, first, base);
					return;
				}
				if (trial != Trial::None && ctx == immediate) {
					switch (trial) {
					case Trial::Indirect:
						if (LabIndirect::TryDraw(ctx, n, first, base))
							return;
						if (auto* query = LabIndirect::closingQuery) {
							LabIndirect::closingQuery = nullptr;
							func(ctx, n, first, base);
							ctx->End(query);
							return;
						}
						break;
					case Trial::Instances:
						LabInstances::ObserveIndexed(ctx, n, first, base);
						break;
					case Trial::Shadows:
						if (ShadowDraw(ctx, 0, n, 1, first, base, [](Context* c, uint32_t count, uint32_t begin, int32_t offset) {
								Indexed::func(c, count, begin, offset);
							}))
							return;
						break;
					default: break;
					}
				}
				if (FramePipeline::Lighting::Requested())
					FramePipeline::Lighting::ObserveIndexed(ctx, _ReturnAddress(), n, first, base);
				const ReceiverTrial::DrawScope receiver(suffix ? nullptr : ctx, n, first, base);
				if (!suffix || !FramePipeline::ForwardSuffix(suffix, ctx,
				    reinterpret_cast<FramePipeline::OriginalDraw>(func.address()), n, first, base))
					func(ctx, n, first, base);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Draw
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT first)
			{
				Record(ctx, 1, n, 1, first);
				NonIndexed(ctx, 1, n, 1, first);
				func(ctx, n, first);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct IndexedInstances
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT count, UINT first, INT base, UINT start)
			{
				Record(ctx, 2, n, count, first, base);
				NonIndexed(ctx, 2, n, count, first, base);
				func(ctx, n, count, first, base, start);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Instances
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT count, UINT first, UINT start)
			{
				Record(ctx, 3, n, count, first);
				NonIndexed(ctx, 3, n, count, first);
				func(ctx, n, count, first, start);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		template <uint32_t Kind>
		struct Indirect
		{
			static void WINAPI thunk(Context* ctx, ID3D11Buffer* args, UINT offset)
			{
				Record(ctx, Kind, 0, 0, offset);
				NonIndexed(ctx, Kind, 0, 0, offset);
				func(ctx, args, offset);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Auto
		{
			static void WINAPI thunk(Context* ctx)
			{
				Record(ctx, 6);
				NonIndexed(ctx, 6);
				func(ctx);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		void WaterQueryBeforeForward(Context* ctx, ID3D11Asynchronous* query, bool begin) noexcept
		{
			if (ctx != immediate || !query)
				return;
			Microsoft::WRL::ComPtr<ID3D11Query> typed;
			if (SUCCEEDED(query->QueryInterface(IID_PPV_ARGS(typed.GetAddressOf())))) {
				D3D11_QUERY_DESC desc{};
				typed->GetDesc(&desc);
				if (desc.Query == D3D11_QUERY_OCCLUSION || desc.Query == D3D11_QUERY_OCCLUSION_PREDICATE ||
				    desc.Query == D3D11_QUERY_PIPELINE_STATISTICS)
					WaterBatch::Query(ctx, begin);
			}
		}

		template <bool Begin>
		struct HardwareQuery
		{
			static void WINAPI thunk(Context* ctx, ID3D11Asynchronous* query)
			{
				WaterQueryBeforeForward(ctx, query, Begin);
				func(ctx, query);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct DepthClear
		{
			static void WINAPI thunk(Context* ctx, ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil)
			{
				if (trial == Trial::Water && ctx == immediate)
					WaterBatch::Flush(ctx);
				if (trial == Trial::Stream && ctx == immediate)
					LiveStream::Flush(ctx);
				func(ctx, view, flags, depth, stencil);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Dispatch
		{
			static void WINAPI thunk(Context* ctx, UINT x, UINT y, UINT z)
			{
				Record(ctx, 7, x, y, z);
				NonIndexed(ctx, 7, x, y, z);
				func(ctx, x, y, z);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		bool ReadBack()
		{
			for (auto& run : cap.grass) {
				if (!run.staging)
					return false;
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (immediate->Map(run.staging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
					return false;
				for (auto idx : run.rows) {
					auto& row = cap.rows[idx];
					const auto offset = row.at("offset").get<uint32_t>();
					if (uint64_t(offset) + 20 <= run.bytes) {
						const auto* args = reinterpret_cast<const uint32_t*>(static_cast<const std::byte*>(mapped.pData) + offset);
						row["n"] = args[0];
						row["instances"] = args[1];
						row["first"] = args[2];
					} else {
						cap.clipped = true;
					}
				}
				immediate->Unmap(run.staging.get(), 0);
				run.staging = nullptr;
			}
			return true;
		}

		Json Summary()
		{
			const auto& s = cap.stats;
			return {
				{ "id", sequence }, { "frames", cap.elapsed }, { "detail", cap.details }, { "clipped", cap.clipped },
				{ "calls", cap.counts }, { "grassRuns", cap.grass.size() }, { "triangleOrder", LabTriangleOrder::Report() },
				{ "probe", cap.probe }, { "ms", cap.elapsedMs }, { "matched", cap.matched },
				{ "matchedTriangles", cap.matchedTriangles }, { "omitted", cap.omitted },
				{ "omittedTriangles", cap.omittedTriangles }, { "cards", cap.cards }, { "cards16", cap.cards16 },
				{ "iaVertices", s.IAVertices }, { "iaPrimitives", s.IAPrimitives }, { "vs", s.VSInvocations },
				{ "ps", s.PSInvocations }, { "cs", s.CSInvocations }, { "preClip", s.CInvocations }, { "postClip", s.CPrimitives }
			};
		}

		void Fail(std::string why)
		{
			detailed.store(false);
			cap.error = std::move(why);
			phase.store(Phase::Error);
		}

		template <class Hook>
		StackObserver::Wrapper StackWrapper(unsigned slot) noexcept
		{
			return { slot, reinterpret_cast<const void*>(&Hook::thunk),
				reinterpret_cast<const void*>(Hook::func.address()) };
		}

		template <unsigned Slot, class Hook>
		void InstallStackHook(Context* ctx)
		{
			const bool observe = StackObserver::Needs(StackObserver::Stage::Renderer);
			if (observe)
				StackObserver::BeforeWaterHook(ctx, Slot);
			stl::detour_vfunc<Slot, Hook>(ctx);
			if (observe)
				StackObserver::AfterWaterHook(ctx, StackWrapper<Hook>(Slot));
		}
	}

	bool InstallIndexed(Context* ctx, bool utilityOnly, bool bridgeWater)
	{
		if (!ctx || REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return false;
		const auto* vtable = *reinterpret_cast<void* const*>(ctx);
		if (indexedVtable)
			return indexedVtable == vtable;
		const auto save = [](UtilityQueryObserver::IndexedCall original) noexcept {
			Indexed::func = reinterpret_cast<std::uintptr_t>(original);
		};
		if (!UtilityQueryObserver::InstallIndexed(ctx, &Indexed::thunk, save,
			    bridgeWater ? &WaterQueryBeforeForward : nullptr)) {
			// A rejected native trial alone must not install a generic code detour.
			if (utilityOnly && !std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\UtilityWorldSurvey.enable)"))
				return false;
			InstallStackHook<12, Indexed>(ctx);
			if (!Indexed::func.address())
				return false;
		}
		// A vtable fallback may install a new per-instance table.
		indexedVtable = *reinterpret_cast<void* const*>(ctx);
		return true;
	}

	bool ReceiverIndexedCurrent(Context* ctx) noexcept
	{
		if (!ctx || !indexedVtable || !Indexed::func.address())
			return false;
		const auto* table = *reinterpret_cast<void* const* const*>(ctx);
		return table == indexedVtable && table[12] == reinterpret_cast<const void*>(&Indexed::thunk);
	}

	bool Busy() noexcept
	{
		const auto state = phase.load();
		return state == Phase::Queued || state == Phase::Drawing || state == Phase::Waiting;
	}

	bool Installed() noexcept
	{
		return phase.load(std::memory_order_acquire) != Phase::Off;
	}

	bool WaterInstalled() noexcept
	{
		return waterInstalled.load(std::memory_order_acquire);
	}

	StackObserver::Profile StackProfile() noexcept
	{
		const auto& upscale = globals::features::upscaling;
		return { upscale.IsBackendInitialized(), upscale.settings.frameGenerationMode != 0,
			upscale.IsFrameGenerationActive(), upscale.IsFrameGenerationDx12PathActive() };
	}

	void ObserveStack(StackObserver::Stage stage, Context* ctx, std::int32_t providerResult) noexcept
	{
		if (!StackObserver::Needs(stage))
			return;
		const auto profile = StackProfile();
		if (!WaterInstalled()) {
			StackObserver::Observe(stage, globals::d3d::device, ctx, profile, {}, providerResult);
			return;
		}
		const std::array wrappers{
			StackWrapper<Indexed>(12), StackWrapper<HardwareQuery<true>>(27), StackWrapper<HardwareQuery<false>>(28)
		};
		StackObserver::Observe(stage, globals::d3d::device, ctx, profile, wrappers, providerResult);
	}

	bool EnabledAtStartup()
	{
		static const bool enabled = REL::Module::get().version() == SKSE::RUNTIME_SSE_1_5_97 &&
			bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\DrawSurvey.enable)"));
		return enabled;
	}

	void Install(Context* ctx)
	{
		if (!ctx || phase.load() != Phase::Off || WaterInstalled())
			return;
		const bool water = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\WaterBatch.enable)"));
		const bool bridgeWater = water && UtilityQueryObserver::WaterBridgeRequested();
		if ((!EnabledAtStartup() && !water) || !InstallIndexed(ctx, false, bridgeWater))
			return;
		immediate = ctx;
		if (water) {
			if (UtilityQueryObserver::WaterBridgeInstalled(ctx)) {
				logger::info("[Water Packets] DrawIndexed and Water query callbacks installed in the native Utility context shadow");
			} else {
				if (bridgeWater)
					UtilityQueryObserver::LegacyWaterFallback(ctx);
				InstallStackHook<27, HardwareQuery<true>>(ctx);
				InstallStackHook<28, HardwareQuery<false>>(ctx);
				if (bridgeWater)
					logger::info("[Water Packets] Native Utility Water bridge unavailable, installed legacy Water query hooks");
			}
			// Query installation can also clone the same instance table.
			indexedVtable = *reinterpret_cast<void* const*>(ctx);
			waterInstalled.store(true, std::memory_order_release);
		}
		if (!EnabledAtStartup()) {
			logger::info("[Water Packets] DrawIndexed and query hooks installed without survey");
			return;
		}
		LiveStream::InstallLayoutWitness(ctx);
		stl::detour_vfunc<13, Draw>(ctx);
		stl::detour_vfunc<20, IndexedInstances>(ctx);
		stl::detour_vfunc<21, Instances>(ctx);
		stl::detour_vfunc<38, Auto>(ctx);
		stl::detour_vfunc<39, Indirect<4>>(ctx);
		stl::detour_vfunc<40, Indirect<5>>(ctx);
		stl::detour_vfunc<41, Dispatch>(ctx);
		stl::detour_vfunc<42, Indirect<8>>(ctx);
		stl::detour_vfunc<53, DepthClear>(ctx);
		ShadowLab::HooksInstalled(ctx, true);
		phase.store(Phase::Idle);
		logger::info("[DrawSurvey] immediate context capture enabled");
	}

	static TagInfo MakeTag(const RE::BSRenderPass* pass, bool probe, bool utility)
	{
		if (!pass || !pass->geometry)
			return {};
		auto* geom = pass->geometry;
		const std::string_view name = geom->name.c_str();
		const bool block = name == "obj" || name == "objSnow" || name == "objSnowHD";
		if (probe && !block)
			return {};
		auto& g = geom->GetGeometryRuntimeData();
		auto* data = g.rendererData;
		if (!data || !data->vertexBuffer || !data->indexBuffer)
			return {};
		TagInfo t;
		t.geometry = geom;
		t.vb = data->vertexBuffer;
		t.ib = data->indexBuffer;
		t.name = name;
		if (block || utility) {
			t.scale = geom->world.scale;
			t.origin = geom->world.translate;
			if (geom->parent)
				t.layer = geom->parent->name.c_str();
		}
		t.position = geom->worldBound.center;
		if (utility && trial == Trial::Shadows) {
			const auto& w = geom->world;
			t.world[0] = w.translate.x;
			t.world[1] = w.translate.y;
			t.world[2] = w.translate.z;
			for (uint32_t i = 0; i < 9; ++i)
				t.world[i + 3] = w.rotate.entry[i / 3][i % 3];
			t.world[12] = w.scale;
		}
		t.radius = geom->worldBound.radius;
		t.skin = bool(g.skinInstance);
		t.alpha = bool(g.alphaProperty);
		t.pass = pass->passEnum;
		t.lights = pass->numLights;
		t.flags = g.shaderProperty ? g.shaderProperty->flags.underlying() : 0;
		if (auto* shape = geom->AsTriShape()) {
			t.vertices = shape->GetTrishapeRuntimeData().vertexCount;
			t.triangles = shape->GetTrishapeRuntimeData().triangleCount;
		}
		if (probe) {
			if (t.skin || geom->GetUserData())
				return {};
			return t;
		}
		if (auto* ref = geom->GetUserData()) {
			t.owner = ref->GetFormID();
			if (auto* base = ref->GetBaseObject()) {
				t.base = base->GetFormID();
				t.type = static_cast<uint32_t>(base->GetFormType());
				if (auto* model = base->As<RE::TESModel>()) {
					if (auto* path = model->GetModel())
						t.model = path;
				}
			}
		}
		return t;
	}

	void Tag(RE::BSRenderPass* pass)
	{
		cap.tag = MakeTag(pass, cap.probe != 0, false);
	}

	void AfterLighting(const RE::BSRenderPass* pass, uint32_t renderFlags) noexcept
	{
		if (trial == Trial::Indirect)
			LabIndirect::TagLighting(pass);
		else if (trial == Trial::Instances)
			LabInstances::Tag(pass, renderFlags);
	}

	void BeginUtilityTag(const RE::BSRenderPass* pass)
	{
		if (!utilityCapture)
			return;
		if (const auto cascade = LabShadow::CurrentCascade())
			utilityTags.push_back({ pass, *cascade, trial == Trial::Stream ? TagInfo{} : MakeTag(pass, false, true) });
	}

	void EndUtilityTag(const RE::BSRenderPass* pass)
	{
		if (!utilityCapture || utilityTags.empty() || !LabShadow::CurrentCascade())
			return;
		if (utilityTags.back().pass == pass)
			utilityTags.pop_back();
		else
			utilityTags.clear();
	}

	void Grass(ID3D11Buffer* args, uint32_t offset, uint32_t tier, const char* texture, int inputMode, uint64_t lease)
	{
		if (!cap.details)
			return;
		if (cap.arguments.get() != args) {
			EndGrass();
			cap.arguments.copy_from(args);
			cap.grass.emplace_back();
		}
		cap.grassName = texture ? texture : "";
		cap.offset = offset;
		cap.tier = tier;
		cap.grassDraw = true;
		cap.grassInputMode = inputMode;
		cap.grassInputLease = lease;
		GrassRoute(false, false);
	}

	void GrassRoute(bool ordered, bool scratch)
	{
		if (cap.grassDraw) {
			cap.grassOrdered = ordered;
			cap.grassScratch = scratch;
		}
	}

	void EndGrassDraw()
	{
		cap.grassDraw = false;
	}

	void EndGrass()
	{
		if (!cap.arguments)
			return;
		auto& run = cap.grass.back();
		D3D11_BUFFER_DESC desc{};
		cap.arguments->GetDesc(&desc);
		run.bytes = desc.ByteWidth;
		desc.Usage = D3D11_USAGE_STAGING;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
		if (run.bytes <= 16 * 1024 * 1024 && cap.grass.size() <= 64 &&
			SUCCEEDED(globals::d3d::device->CreateBuffer(&desc, nullptr, run.staging.put())))
			immediate->CopyResource(run.staging.get(), cap.arguments.get());
		cap.arguments = nullptr;
		cap.grassDraw = false;
	}

	void EndFrame()
	{
		lightingTrial = false;
		trial = Trial::None;
		if (utilityCapture) {
			utilityTags.clear();
			utilityCapture = false;
		}
		const auto p = phase.load();
		if (p == Phase::Drawing) {
			cap.tag.vb = nullptr;
			if (++cap.elapsed < cap.target)
				return;
			cap.elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - cap.start).count();
			EndGrass();
			detailed.store(false);
			immediate->End(cap.pipeline.get());
			immediate->End(cap.fence.get());
			phase.store(Phase::Waiting);
		} else if (p == Phase::Waiting) {
			BOOL done = FALSE;
			auto hr = immediate->GetData(cap.fence.get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (FAILED(hr) || ++cap.age > 240) {
				Fail("GPU fence failed or timed out");
				return;
			}
			if (hr != S_OK || !done)
				return;
			hr = immediate->GetData(cap.pipeline.get(), &cap.stats, sizeof(cap.stats), D3D11_ASYNC_GETDATA_DONOTFLUSH);
			if (hr == S_FALSE)
				return;
			if (FAILED(hr) || !ReadBack()) {
				Fail("Pipeline stats or grass readback failed");
				return;
			}
			cap.pipeline = nullptr;
			cap.fence = nullptr;
			phase.store(Phase::Ready);
		}
	}

	void BeginFrame()
	{
		trial = Trial::None;
		if (WaterInstalled() && WaterBatch::Active()) {
			trial = Trial::Water;
		} else if (Installed()) {
			if (LiveStream::Enabled()) {
				trial = Trial::Stream;
				utilityCapture = true;
			} else if (ShadowLab::Active()) {
				trial = Trial::Shadows;
				utilityCapture = true;
			} else if (LabIndirect::ObserveDraws()) {
				trial = Trial::Indirect;
			} else if (LabInstances::Busy()) {
				trial = Trial::Instances;
			}
		}
		lightingTrial = trial == Trial::Indirect || trial == Trial::Instances;
		if (phase.load() != Phase::Queued)
			return;
		const D3D11_QUERY_DESC pipeline{ D3D11_QUERY_PIPELINE_STATISTICS, 0 };
		const D3D11_QUERY_DESC fence{ D3D11_QUERY_EVENT, 0 };
		if (FAILED(globals::d3d::device->CreateQuery(&pipeline, cap.pipeline.put())) ||
			FAILED(globals::d3d::device->CreateQuery(&fence, cap.fence.put()))) {
			Fail("D3D11 query creation failed");
			return;
		}
		immediate->Begin(cap.pipeline.get());
		cap.start = std::chrono::steady_clock::now();
		utilityCapture = cap.details || trial == Trial::Shadows || trial == Trial::Stream;
		detailed.store(cap.details || cap.probe != 0);
		phase.store(Phase::Drawing);
	}

	Json Control(const Json& args)
	{
		std::scoped_lock lock(requests);
		const auto p = phase.load();
		if (p == Phase::Off)
			return { { "available", false } };
		if (p == Phase::Queued || p == Phase::Drawing || p == Phase::Waiting)
			return { { "id", sequence }, { "busy", true } };
		const auto action = args.value("action", "status");
		if (action == "capture") {
			const auto n = args.value("frames", 1);
			const bool detail = args.value("detail", false);
			const auto probe = args.value("lodProbe", 0);
			if (probe < 0 || probe > 5 || (probe && (detail || n > 240)))
				return { { "error", "Expected LOD probe 1..5, up to 240 non-detail frames" } };
			if (n < 1 || n > 600 || (detail && n != 1))
				return { { "error", "Expected 1..600 frames or one detail frame" } };
			cap = Capture{};
			cap.target = n;
			cap.details = detail;
			cap.probe = probe;
			++sequence;
			phase.store(Phase::Queued);
			return { { "id", sequence }, { "queued", true } };
		}
		if (p == Phase::Error)
			return { { "error", cap.error } };
		if (p == Phase::Idle)
			return { { "available", true }, { "busy", false }, { "id", 0 } };
		auto result = Summary();
		result["busy"] = false;
		if (action == "export" && cap.details && args.value("id", 0u) == sequence) {
			auto dir = logger::log_directory();
			if (!dir)
				return { { "error", "SKSE log directory unavailable" } };
			const auto file = *dir / std::format("CSDrawSurvey-{}-{}.json", GetCurrentProcessId(), sequence);
			std::ofstream out(file, std::ios::binary);
			out << cap.rows.dump(-1, ' ', false, Json::error_handler_t::replace);
			out.close();
			if (!out)
				return { { "error", "Could not export capture" } };
			result["rows"] = cap.rows.size();
			result["file"] = file.filename().string();
		}
		return result;
	}
}
