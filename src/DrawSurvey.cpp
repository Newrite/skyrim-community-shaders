#include "DrawSurvey.h"

#include "Globals.h"
#include "State.h"

#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>

namespace DrawSurvey
{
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
			const void* vb{};
			const void* ib{};
			uint32_t owner{}, base{}, type{}, vertices{}, triangles{}, pass{}, lights{};
			uint64_t flags{};
			bool skin{}, alpha{};
			std::string name, model;
			RE::NiPoint3 position{};
			float radius{};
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
			TagInfo tag;
			Json rows = Json::array();
			std::unordered_map<const void*, uint32_t> ids;
			std::vector<GrassRun> grass;
			Com<ID3D11Buffer> arguments;
			std::string grassName;
			uint32_t offset{}, tier{};
			bool grassDraw{};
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
		Capture cap;
		uint32_t sequence{};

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

			ID3D11ShaderResourceView* srvs[8]{};
			ctx->PSGetShaderResources(0, 8, srvs);
			std::array<uint32_t, 8> textures{};
			for (size_t i = 0; i < textures.size(); ++i) {
				Com<ID3D11ShaderResourceView> view;
				view.attach(srvs[i]);
				textures[i] = cap.Id(view.get());
			}
			auto& state = globals::game::shadowState->GetRuntimeData();
			const auto* shader = globals::state->currentShader;
			const uint32_t shaderType = shader ? static_cast<uint32_t>(shader->shaderType.get()) : 0;
			Json row = {
				{ "kind", kind }, { "n", n }, { "instances", instances }, { "first", start }, { "baseVertex", base },
				{ "vb", cap.Id(vb.get()) }, { "ib", cap.Id(ib.get()) }, { "stride", stride }, { "vo", vo }, { "io", io },
				{ "format", static_cast<uint32_t>(format) }, { "topology", static_cast<uint32_t>(topology) },
				{ "layout", cap.Id(layout.get()) }, { "vs", cap.Id(vs.get()) }, { "ps", cap.Id(ps.get()) },
				{ "rt", cap.Id(rt.get()) }, { "depth", cap.Id(depth.get()) }, { "ds", cap.Id(ds.get()) },
				{ "stencil", stencil }, { "raster", cap.Id(raster.get()) }, { "blend", cap.Id(blend.get()) },
				{ "sampler", cap.Id(sampler.get()) }, { "textures", textures }, { "shader", shaderType },
				{ "desc", globals::state->currentPixelDescriptor }, { "world", globals::state->inWorld },
				{ "shadow", state.depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kSHADOWMAPS },
				{ "main", state.depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN }
			};
			const auto& t = cap.tag;
			if (kind == 0 && t.vb && t.ib && t.vb == vb.get() && t.ib == ib.get()) {
				row["tag"] = { { "name", t.name }, { "model", t.model }, { "ref", t.owner }, { "base", t.base },
					{ "type", t.type }, { "flags", t.flags }, { "skin", t.skin }, { "alpha", t.alpha },
					{ "pass", t.pass }, { "lights", t.lights }, { "vertices", t.vertices }, { "triangles", t.triangles },
					{ "pos", { t.position.x, t.position.y, t.position.z } }, { "radius", t.radius } };
			}
			cap.tag.vb = nullptr;
			if (kind == 4 && cap.grassDraw && !cap.grass.empty()) {
				row["grass"] = cap.grassName;
				row["tier"] = cap.tier;
				row["offset"] = cap.offset;
				row["run"] = cap.grass.size() - 1;
				cap.grass.back().rows.push_back(cap.rows.size());
			}
			cap.grassDraw = false;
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

		struct Indexed
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT first, INT base)
			{
				Record(ctx, 0, n, 1, first, base);
				func(ctx, n, first, base);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Draw
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT first)
			{
				Record(ctx, 1, n, 1, first);
				func(ctx, n, first);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct IndexedInstances
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT count, UINT first, INT base, UINT start)
			{
				Record(ctx, 2, n, count, first, base);
				func(ctx, n, count, first, base, start);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Instances
		{
			static void WINAPI thunk(Context* ctx, UINT n, UINT count, UINT first, UINT start)
			{
				Record(ctx, 3, n, count, first);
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
				func(ctx, args, offset);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Auto
		{
			static void WINAPI thunk(Context* ctx)
			{
				Record(ctx, 6);
				func(ctx);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};
		struct Dispatch
		{
			static void WINAPI thunk(Context* ctx, UINT x, UINT y, UINT z)
			{
				Record(ctx, 7, x, y, z);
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
				{ "calls", cap.counts }, { "grassRuns", cap.grass.size() },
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
	}

	void Install(Context* ctx)
	{
		if (!ctx || phase.load() != Phase::Off || REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 ||
			!std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\DrawSurvey.enable)"))
			return;
		immediate = ctx;
		stl::detour_vfunc<12, Indexed>(ctx);
		stl::detour_vfunc<13, Draw>(ctx);
		stl::detour_vfunc<20, IndexedInstances>(ctx);
		stl::detour_vfunc<21, Instances>(ctx);
		stl::detour_vfunc<38, Auto>(ctx);
		stl::detour_vfunc<39, Indirect<4>>(ctx);
		stl::detour_vfunc<40, Indirect<5>>(ctx);
		stl::detour_vfunc<41, Dispatch>(ctx);
		stl::detour_vfunc<42, Indirect<8>>(ctx);
		phase.store(Phase::Idle);
		logger::info("[DrawSurvey] immediate context capture enabled");
	}

	void Tag(RE::BSRenderPass* pass)
	{
		if (!pass || !pass->geometry)
			return;
		auto* geom = pass->geometry;
		auto& g = geom->GetGeometryRuntimeData();
		auto* data = g.rendererData;
		if (!data || !data->vertexBuffer || !data->indexBuffer)
			return;
		TagInfo t;
		t.vb = data->vertexBuffer;
		t.ib = data->indexBuffer;
		t.name = geom->name.c_str();
		t.position = geom->worldBound.center;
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
		cap.tag = std::move(t);
	}

	void Grass(ID3D11Buffer* args, uint32_t offset, uint32_t tier, const char* texture)
	{
		if (cap.arguments.get() != args) {
			EndGrass();
			cap.arguments.copy_from(args);
			cap.grass.emplace_back();
		}
		cap.grassName = texture ? texture : "";
		cap.offset = offset;
		cap.tier = tier;
		cap.grassDraw = true;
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
		const auto p = phase.load();
		if (p == Phase::Drawing) {
			if (++cap.elapsed < cap.target)
				return;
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
		detailed.store(cap.details);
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
			if (n < 1 || n > 600 || (detail && n != 1))
				return { { "error", "Expected 1..600 frames or one detail frame" } };
			cap = Capture{};
			cap.target = n;
			cap.details = detail;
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
