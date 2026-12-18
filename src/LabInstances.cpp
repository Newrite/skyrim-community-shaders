#include "LabInstances.h"

#include "Globals.h"
#include "State.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <d3d11_1.h>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string_view>
#include <utility>
#include <vector>

namespace LabInstances
{
	namespace
	{
		using Json = nlohmann::json;
		enum class Phase : uint8_t { Idle, Requested, Recording, Complete };
		enum class Selection : uint8_t { Pilot, Opaque, All };
		enum class LeafKind : uint8_t { None, Opaque, TreeTrunk, TreeCutout };
		enum class Miss : uint8_t { Phase, Reference, Flags, Conditional, Family, Geometry, Material, Light, Transform, Binding, Budget, Count };
		constexpr std::array missNames{ "phase", "reference", "referenceFlags", "conditional", "family", "geometry", "material",
			"light", "transform", "binding", "budget" };
		constexpr uint32_t maxTotalRows = 8192;
		constexpr uint32_t maxLightingTags = 65536;
		constexpr auto metadata = static_cast<uint32_t>(RE::TESForm::RecordFlags::kInitialized) |
		                          static_cast<uint32_t>(RE::TESForm::RecordFlags::kMaster);
		constexpr bool AllowedFlags(uint32_t flags) { return (flags & ~metadata) == 0; }
		static_assert(AllowedFlags(0) && AllowedFlags(9) && !AllowedFlags(0x409) && !AllowedFlags(0x29));
		constexpr size_t maxLights = 16;
		constexpr size_t maxStoredPackets = 128;
		constexpr size_t maxKeyWords = 768;

		struct Options
		{
			uint32_t frames = 1, maxDraws = 768, maxInstances = 32, firstCandidate = 0;
			Selection selection = Selection::Pilot;
		};

		struct Key
		{
			std::array<uint64_t, maxKeyWords> words{};
			uint32_t used{};

			void Add(uint64_t value) noexcept { words[used++] = value; }
			void Add(float value) noexcept { Add(uint64_t{ std::bit_cast<uint32_t>(value) }); }
			void Add(uint32_t value) noexcept { Add(uint64_t{ value }); }
			void Add(uint16_t value) noexcept { Add(uint64_t{ value }); }
			void Add(uint8_t value) noexcept { Add(uint64_t{ value }); }
			template <class T>
			void Pointer(const T* p) noexcept { Add(static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p))); }

			bool operator==(const Key& other) const noexcept
			{
				return used == other.used && std::equal(words.begin(), words.begin() + used, other.words.begin());
			}
			bool operator<(const Key& other) const noexcept
			{
				return std::lexicographical_compare(words.begin(), words.begin() + used,
					other.words.begin(), other.words.begin() + other.used);
			}
		};

		struct Instance
		{
			std::array<float, 12> world{}, previousWorld{};
			float fade{}, rootFade{};
			RE::FormID ref{}, base{};
			LeafKind kind{};
			std::array<char, 112> leaf{};
		};

		struct Pending
		{
			Key key;
			Instance data;
			ID3D11Buffer* vb{};
			ID3D11Buffer* ib{};
			uint32_t triangles{};
			RE::BSShader* shader{};
			bool valid{};
		};

		struct Row
		{
			Key key;
			Instance data;
			uint32_t frame{}, window{}, draw{}, triangles{};
		};

		struct Capture
		{
			explicit Capture(Options o) : options(o) { rows.reserve(o.frames * o.maxDraws); }

			Options options;
			std::array<uint32_t, static_cast<size_t>(Miss::Count)> missed{};
			std::vector<Row> rows;
			uint32_t frames{}, tags{}, indexed{}, noTag{}, barriers{}, window{}, frameReads{}, frameTags{};
			uint32_t mainTags{}, skipped{}, candidates{}, frameCandidates{}, bindingReads{}, withMetadata{}, inertAlpha{};
			uint64_t bindingReadNs{};
			bool cancelled{}, contextRanges{};
			Json report, packets;
		};

		std::mutex controlMutex;
		std::unique_ptr<Capture> capture;
		uint64_t captureId{};
		std::atomic<Phase> phase{};
		std::atomic<bool> stop{};
		std::atomic<DWORD> renderThread{};
		std::atomic<uint32_t> framesDone{};
		ID3D11DeviceContext* immediate{};
		ID3D11DeviceContext1* context1{};
		// Pending is render-thread only. It is consumed by the first indexed
		// command and can never carry into the next frame.
		Pending pending;

		bool OnRenderThread() noexcept
		{
			return phase.load(std::memory_order_acquire) == Phase::Recording &&
			       renderThread.load(std::memory_order_relaxed) == GetCurrentThreadId();
		}

		void Reject(Miss miss) noexcept { ++capture->missed[static_cast<size_t>(miss)]; }

		bool Prefix(std::string_view value, std::string_view lower) noexcept
		{
			if (value.size() < lower.size())
				return false;
			for (size_t i = 0; i < lower.size(); ++i) {
				auto c = value[i];
				if (c == '/')
					c = '\\';
				if (c >= 'A' && c <= 'Z')
					c = static_cast<char>(c - 'A' + 'a');
				if (c != lower[i])
					return false;
			}
			return true;
		}

		bool PathIs(std::string_view a, std::string_view b) noexcept { return a.size() == b.size() && Prefix(a, b); }

		struct Tree
		{
			std::string_view model, leaf;
			uint8_t threshold;
		};

		LeafKind Classify(RE::FormType type, std::string_view model, std::string_view leaf, const RE::NiAlphaProperty* alpha) noexcept
		{
			if (type == RE::FormType::Tree && capture->options.selection != Selection::Opaque) {
				constexpr std::array trees{
					Tree{ R"(landscape\trees\yellow_shrub02_summer.nif)", "_4as2_var8_lod4", 40 },
					Tree{ R"(landscape\plants\clover01.nif)", "L2_ForestGrassStatic01:0 - L1_ForestGrassStatic01:0", 55 },
					Tree{ R"(landscape\trees\nettle01_summer.nif)", "leaves", 68 },
					Tree{ R"(landscape\trees\pine_young_big01_summer.nif)", "leaves", 80 },
				};
				if (!alpha && leaf == "trunk" && PathIs(model, trees.back().model))
					return LeafKind::TreeTrunk;
				for (const auto& t : trees) {
					if (PathIs(model, t.model) && leaf == t.leaf && alpha &&
						alpha->alphaFlags == 0x12EC && alpha->alphaThreshold == t.threshold)
						return LeafKind::TreeCutout;
				}
				return LeafKind::None;
			}
			if (type != RE::FormType::Static || alpha)
				return LeafKind::None;
			if (Prefix(model, R"(architecture\whiterun\wrfarmfence\wrfencebase)") ||
				Prefix(model, R"(landscape\rocks\rockcliff)") ||
				Prefix(model, R"(landscape\rocks\wetrocks\rock)") ||
				Prefix(model, R"(landscape\rocks\rockl)"))
				return LeafKind::Opaque;
			if (capture->options.selection != Selection::Pilot &&
				(Prefix(model, R"(landscape\rocks\)") || Prefix(model, R"(landscape\mountains\)") ||
					Prefix(model, R"(landscape\dirtcliffs\)") ||
					Prefix(model, R"(architecture\roastlawyer\whiterun\wrcitywalls\wrrestoreddefences_wrwall)") ||
					Prefix(model, R"(architecture\whiterun\wrcitywalls\)") ||
					Prefix(model, R"(clutter\firewood\)")))
				return LeafKind::Opaque;
			return LeafKind::None;
		}

		bool Matrix(const RE::NiTransform& t, std::array<float, 12>& out) noexcept
		{
			if (!std::isfinite(t.scale) || t.scale <= 0.0f || t.scale > 100.0f)
				return false;
			const std::array translation{ t.translate.x, t.translate.y, t.translate.z };
			for (size_t i = 0; i < 3; ++i) {
				for (size_t j = 0; j < 3; ++j)
					out[i * 4 + j] = t.rotate.entry[i][j] * t.scale;
				out[i * 4 + 3] = translation[i];
			}
			return std::ranges::all_of(out, [](float x) { return std::isfinite(x); });
		}

		bool MainLighting(const RE::BSShader* shader) noexcept
		{
			const auto* s = globals::state;
			if (!shader || !s || !s->inWorld || s->currentShader != shader || !globals::game::shadowState)
				return false;
			return globals::game::shadowState->GetRuntimeData().depthStencil == RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN;
		}

		template <class T>
		void AddRelease(Key& key, T* p) noexcept
		{
			key.Pointer(p);
			if (p)
				p->Release();
		}

		template <class T, size_t N>
		void AddRelease(Key& key, const std::array<T*, N>& objects) noexcept
		{
			for (auto* p : objects)
				AddRelease(key, p);
		}

		template <bool Vertex>
		void Stage(ID3D11DeviceContext* ctx, Key& key) noexcept
		{
			std::array<ID3D11ShaderResourceView*, D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT> views{};
			std::array<ID3D11SamplerState*, D3D11_COMMONSHADER_SAMPLER_SLOT_COUNT> samplers{};
			std::array<ID3D11Buffer*, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> buffers{};
			std::array<UINT, D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT> first{}, count{};
			const auto n = static_cast<UINT>(buffers.size());
			if constexpr (Vertex) {
				ctx->VSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
				ctx->VSGetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
				if (context1)
					context1->VSGetConstantBuffers1(0, n, buffers.data(), first.data(), count.data());
				else
					ctx->VSGetConstantBuffers(0, n, buffers.data());
			} else {
				ctx->PSGetShaderResources(0, static_cast<UINT>(views.size()), views.data());
				ctx->PSGetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
				if (context1)
					context1->PSGetConstantBuffers1(0, n, buffers.data(), first.data(), count.data());
				else
					ctx->PSGetConstantBuffers(0, n, buffers.data());
			}
			AddRelease(key, views);
			AddRelease(key, samplers);
			for (size_t i = 0; i < buffers.size(); ++i) {
				AddRelease(key, buffers[i]);
				key.Add(first[i]);
				key.Add(count[i]);
			}
		}

		bool Signature(ID3D11DeviceContext* ctx, Pending& tag) noexcept
		{
			auto& key = tag.key;
			ID3D11Predicate* predicate{};
			BOOL predicateValue{};
			ctx->GetPredication(&predicate, &predicateValue);
			std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> outputs{};
			ctx->SOGetTargets(static_cast<UINT>(outputs.size()), outputs.data());
			const bool sideEffects = predicate ||
				std::ranges::any_of(outputs, [](const auto* p) { return p != nullptr; });
			AddRelease(key, predicate);
			AddRelease(key, outputs);
			if (sideEffects)
				return false;

			std::array<ID3D11Buffer*, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex{};
			std::array<UINT, D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> stride{}, offsets{};
			ctx->IAGetVertexBuffers(0, static_cast<UINT>(vertex.size()), vertex.data(), stride.data(), offsets.data());
			ID3D11Buffer* index{};
			DXGI_FORMAT format{};
			UINT offset{};
			ctx->IAGetIndexBuffer(&index, &format, &offset);
			D3D11_PRIMITIVE_TOPOLOGY topology{};
			ctx->IAGetPrimitiveTopology(&topology);
			const bool geometry = vertex[0] == tag.vb && index == tag.ib && !offset && !offsets[0] &&
			                      topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST &&
			                      (format == DXGI_FORMAT_R16_UINT || format == DXGI_FORMAT_R32_UINT);
			AddRelease(key, vertex);
			AddRelease(key, index);
			if (!geometry)
				return false;
			for (size_t i = 0; i < vertex.size(); ++i) {
				key.Add(stride[i]);
				key.Add(offsets[i]);
			}
			key.Add(static_cast<uint32_t>(format));
			ID3D11InputLayout* layout{};
			ctx->IAGetInputLayout(&layout);
			AddRelease(key, layout);

			std::array<ID3D11RenderTargetView*, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> targets{};
			ID3D11DepthStencilView* depth{};
			ctx->OMGetRenderTargets(static_cast<UINT>(targets.size()), targets.data(), &depth);
			ID3D11BlendState* blend{};
			std::array<float, 4> factor{};
			UINT mask{};
			ctx->OMGetBlendState(&blend, factor.data(), &mask);
			D3D11_BLEND_DESC blendDesc{};
			if (blend)
				blend->GetDesc(&blendDesc);
			bool opaque = targets[0] && depth;
			for (size_t i = 0; i < targets.size(); ++i)
				opaque = opaque && (!targets[i] || !blendDesc.RenderTarget[blendDesc.IndependentBlendEnable ? i : 0].BlendEnable);
			AddRelease(key, targets);
			AddRelease(key, depth);
			AddRelease(key, blend);
			if (!opaque)
				return false;
			for (const auto x : factor)
				key.Add(x);
			key.Add(mask);
			ID3D11DepthStencilState* ds{};
			UINT stencil{};
			ctx->OMGetDepthStencilState(&ds, &stencil);
			D3D11_DEPTH_STENCIL_DESC depthDesc{};
			depthDesc.DepthEnable = TRUE;  // Null state uses the D3D11 defaults.
			if (ds)
				ds->GetDesc(&depthDesc);
			AddRelease(key, ds);
			key.Add(stencil);
			if (!depthDesc.DepthEnable)
				return false;
			ID3D11RasterizerState* raster{};
			ctx->RSGetState(&raster);
			AddRelease(key, raster);
			std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
			std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
			UINT nv = static_cast<UINT>(viewports.size()), ns = static_cast<UINT>(scissors.size());
			ctx->RSGetViewports(&nv, viewports.data());
			ctx->RSGetScissorRects(&ns, scissors.data());
			// This probe targets a single viewport and one optional scissor.
			if (nv != 1 || ns > 1)
				return false;
			const auto& v = viewports[0];
			for (float x : { v.TopLeftX, v.TopLeftY, v.Width, v.Height, v.MinDepth, v.MaxDepth })
				key.Add(x);
			key.Add(ns);
			if (ns) {
				const auto& s = scissors[0];
				for (LONG x : { s.left, s.top, s.right, s.bottom })
					key.Add(static_cast<uint32_t>(x));
			}

			ID3D11VertexShader* vs{};
			ID3D11PixelShader* ps{};
			ID3D11GeometryShader* gs{};
			ID3D11HullShader* hs{};
			ID3D11DomainShader* dsShader{};
			std::array<ID3D11ClassInstance*, D3D11_SHADER_MAX_INTERFACES> classes{};
			UINT count = static_cast<UINT>(classes.size());
			ctx->VSGetShader(&vs, classes.data(), &count);
			bool simple = vs && !count;
			for (auto* x : classes)
				if (x)
					x->Release();
			classes.fill(nullptr);
			count = static_cast<UINT>(classes.size());
			ctx->PSGetShader(&ps, classes.data(), &count);
			simple = simple && ps && !count;
			for (auto* x : classes)
				if (x)
					x->Release();
			ctx->GSGetShader(&gs, nullptr, nullptr);
			ctx->HSGetShader(&hs, nullptr, nullptr);
			ctx->DSGetShader(&dsShader, nullptr, nullptr);
			simple = simple && !gs && !hs && !dsShader;
			AddRelease(key, vs);
			AddRelease(key, ps);
			AddRelease(key, gs);
			AddRelease(key, hs);
			AddRelease(key, dsShader);
			if (!simple)
				return false;
			Stage<true>(ctx, key);
			Stage<false>(ctx, key);
			return true;
		}

		std::string_view Kind(LeafKind kind) noexcept
		{
			switch (kind) {
			case LeafKind::Opaque: return "opaque";
			case LeafKind::TreeTrunk: return "trunk";
			case LeafKind::TreeCutout: return "tree-cutout";
			default: return "unknown";
			}
		}

		struct Groups
		{
			uint64_t packets{}, draws{}, triangles{};
			std::array<uint64_t, 4> savedByKind{};

			Json AsJson() const
			{
				return {
					{ "packets", packets }, { "draws", draws }, { "savedDraws", draws - packets },
					{ "triangles", triangles }, { "matrixBytes", draws * 96 },
					{ "savedByKind", { { "opaque", savedByKind[1] }, { "trunk", savedByKind[2] }, { "tree-cutout", savedByKind[3] } } }
				};
			}
		};

		Groups Group(Capture& c, bool windows, Json* exported)
		{
			std::vector<const Row*> order;
			order.reserve(c.rows.size());
			for (const Row& row : c.rows)
				order.push_back(&row);
			std::ranges::sort(order, [windows](const Row* a, const Row* b) {
				if (a->frame != b->frame)
					return a->frame < b->frame;
				if (windows && a->window != b->window)
					return a->window < b->window;
				if (a->key == b->key)
					return a->draw < b->draw;
				return a->key < b->key;
			});
			Groups result;
			size_t start = 0;
			while (start < order.size()) {
				const auto& first = *order[start];
				std::array<const Row*, 64> members{};
				uint32_t n = 0;
				auto end = start;
				for (; end < order.size() && n < c.options.maxInstances; ++end) {
					const auto* row = order[end];
					if (row->frame != first.frame || (windows && row->window != first.window) || !(row->key == first.key))
						break;
					if (std::any_of(members.begin(), members.begin() + n, [row](const Row* other) {
							return other->data.ref == row->data.ref && other->data.leaf == row->data.leaf;
						}))
						continue;
					members[n++] = row;
				}
				start = end;
				if (n < 2)
					continue;
				++result.packets;
				result.draws += n;
				result.triangles += static_cast<uint64_t>(n) * first.triangles;
				result.savedByKind[static_cast<size_t>(first.data.kind)] += n - 1;
				if (exported && exported->size() < maxStoredPackets) {
					Json instances = Json::array();
					for (uint32_t i = 0; i < n; ++i) {
						const auto& row = *members[i];
						const auto& x = row.data;
						instances.push_back({
							{ "ref", x.ref }, { "base", x.base }, { "leaf", x.leaf.data() }, { "draw", row.draw },
							{ "world", x.world }, { "previousWorld", x.previousWorld },
							{ "geometryFade", x.fade }, { "rootFade", x.rootFade }
						});
					}
					exported->push_back({ { "frame", first.frame }, { "window", first.window }, { "kind", Kind(first.data.kind) },
						{ "count", n }, { "trianglesPerInstance", first.triangles }, { "instances", std::move(instances) } });
				}
			}
			return result;
		}

		void Summarize(Capture& c)
		{
			if (!c.report.is_null())
				return;
			c.packets = Json::array();
			const auto windows = Group(c, true, &c.packets);
			const auto sameBindings = Group(c, false, nullptr);
			Json misses = Json::object();
			for (size_t i = 0; i < missNames.size(); ++i)
				misses[missNames[i]] = c.missed[i];
			c.report = {
				{ "frames", c.frames }, { "cancelled", c.cancelled }, { "tags", c.tags }, { "indexed", c.indexed },
				{ "mainTags", c.mainTags }, { "mainTagLimitPerFrame", maxLightingTags },
				{ "firstCandidate", c.options.firstCandidate }, { "skipped", c.skipped }, { "candidates", c.candidates },
				{ "bindingReads", c.bindingReads }, { "bindingLimitPerFrame", c.options.maxDraws },
				{ "withMetadata", c.withMetadata }, { "inertAlpha", c.inertAlpha },
				{ "noTag", c.noTag }, { "barriers", c.barriers }, { "accepted", c.rows.size() }, { "rejected", std::move(misses) },
				{ "windows", windows.AsJson() }, { "acrossWindowsCeiling", sameBindings.AsJson() },
				{ "exportedPackets", c.packets.size() }, { "constantBufferRangesObserved", c.contextRanges },
				{ "bindingReadNs", c.bindingReadNs }, { "viewCameraIdentityVerified", false },
				{ "constantBufferContentsVerified", false }, { "shaderInstanceAbiAvailable", false },
				{ "submittedInstanceDraws", 0 }, { "suppressedOriginalDraws", 0 }
			};
		}

		std::string_view Status(Phase state) noexcept
		{
			switch (state) {
			case Phase::Requested: return "armed";
			case Phase::Recording: return "recording";
			case Phase::Complete: return "complete";
			default: return "idle";
			}
		}

		bool Range(const Json& args, const char* field, uint32_t& value, uint32_t lo, uint32_t hi)
		{
			if (!args.contains(field))
				return true;
			const auto& item = args.at(field);
			if (!item.is_number_integer() || item < lo || item > hi)
				return false;
			value = item.get<uint32_t>();
			return true;
		}
	}

	bool Busy() noexcept
	{
		const auto state = phase.load(std::memory_order_relaxed);
		return state == Phase::Requested || state == Phase::Recording;
	}

	void BeginFrame(ID3D11DeviceContext* ctx) noexcept
	{
		auto state = phase.load(std::memory_order_acquire);
		if (!ctx || (state != Phase::Requested && state != Phase::Recording))
			return;
		if (stop.load(std::memory_order_relaxed)) {
			capture->cancelled = true;
			phase.store(Phase::Complete, std::memory_order_release);
			return;
		}
		if (state == Phase::Requested)
			renderThread.store(GetCurrentThreadId(), std::memory_order_relaxed);
		if (renderThread.load(std::memory_order_relaxed) != GetCurrentThreadId())
			return;
		immediate = ctx;
		pending.valid = false;
		capture->frameReads = 0;
		capture->frameTags = 0;
		capture->frameCandidates = 0;
		capture->window = 0;
		if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&context1))))
			capture->contextRanges = true;
		phase.store(Phase::Recording, std::memory_order_release);
	}

	void EndFrame() noexcept
	{
		if (!OnRenderThread() || !immediate)
			return;
		pending.valid = false;
		immediate = nullptr;
		if (auto* ptr = std::exchange(context1, nullptr))
			ptr->Release();
		framesDone.store(++capture->frames, std::memory_order_relaxed);
		capture->cancelled = stop.load(std::memory_order_relaxed);
		if (capture->cancelled || capture->frames >= capture->options.frames)
			phase.store(Phase::Complete, std::memory_order_release);
	}

	void Tag(const RE::BSRenderPass* pass, uint32_t renderFlags) noexcept
	{
		if (!OnRenderThread() || !immediate)
			return;
		pending.valid = false;
		++capture->tags;
		if (!pass || !MainLighting(pass->shader)) {
			Reject(Miss::Phase);
			return;
		}
		// Irrelevant passes and rejected families do not consume D3D state reads.
		++capture->mainTags;
		if (capture->frameTags++ >= maxLightingTags) {
			Reject(Miss::Budget);
			return;
		}
		auto* geometry = pass->geometry;
		auto* shape = geometry ? geometry->AsTriShape() : nullptr;
		if (!shape || !shape->parent || shape->controllers) {
			Reject(Miss::Geometry);
			return;
		}
		auto* ref = shape->GetUserData();
		auto* base = ref ? ref->GetBaseObject() : nullptr;
		auto* model = base ? base->As<RE::TESModel>() : nullptr;
		auto* root = ref ? ref->Get3D() : nullptr;
		if (!ref || !root || !model || ref->IsDisabled() || ref->IsDeleted() ||
			!ref->GetFormID() || !base->GetFormID()) {
			Reject(Miss::Reference);
			return;
		}
		const auto flags = ref->GetFormFlags();
		if (!AllowedFlags(flags)) {
			Reject(Miss::Flags);
			return;
		}
		capture->withMetadata += flags != 0;
		const auto* path = model->GetModel();
		const std::string_view leaf = shape->name;
		auto& g = shape->GetGeometryRuntimeData();
		const auto* alpha = g.alphaProperty.get();
		if (alpha && !alpha->GetAlphaBlending() && !alpha->GetAlphaTesting()) {
			alpha = nullptr;
			++capture->inertAlpha;
		}
		const auto kind = path ? Classify(base->GetFormType(), path, leaf, alpha) : LeafKind::None;
		if (kind == LeafKind::None || leaf.empty() || leaf.size() >= pending.data.leaf.size()) {
			Reject(Miss::Family);
			return;
		}
		if (auto* tree = base->As<RE::TESObjectTREE>(); tree && tree->produceItem) {
			Reject(Miss::Reference);
			return;
		}
		using Extra = RE::ExtraDataType;
		auto& extra = ref->extraList;
		if (extra.HasType(Extra::kEnableStateParent) || extra.HasType(Extra::kLinkedRef) ||
			extra.HasType(Extra::kActivateRef) || extra.HasType(Extra::kActivateRefChildren)) {
			Reject(Miss::Conditional);
			return;
		}
		const auto& tri = shape->GetTrishapeRuntimeData();
		if (g.skinInstance || !g.rendererData || !g.rendererData->vertexBuffer || !g.rendererData->indexBuffer ||
			!tri.vertexCount || !tri.triangleCount) {
			Reject(Miss::Geometry);
			return;
		}

		auto* property = g.shaderProperty ? netimmerse_cast<RE::BSLightingShaderProperty*>(g.shaderProperty.get()) : nullptr;
		auto* material = property ? property->material : nullptr;
		using enum RE::BSShaderProperty::EShaderPropertyFlag;
		if (!material || property != pass->shaderProperty || material->GetType() != RE::BSShaderMaterial::Type::kLighting ||
			property->flags.any(kRefraction, kProjectedUV, kDecal, kDynamicDecal, kSnow, kLODLandscape, kLODObjects) ||
			property->flags.any(kTreeAnim) != (kind == LeafKind::TreeCutout) ||
			!std::isfinite(property->alpha) || property->alpha != 1.0f ||
			!std::isfinite(property->emissiveMult) || !std::isfinite(property->specularLODFade) ||
			!std::isfinite(property->envmapLODFade)) {
			Reject(Miss::Material);
			return;
		}
		if (pass->numLights > maxLights || pass->numShadowLights > pass->numLights ||
			(pass->numLights && !pass->sceneLights)) {
			Reject(Miss::Light);
			return;
		}

		Instance record{};
		record.ref = ref->GetFormID();
		record.base = base->GetFormID();
		record.kind = kind;
		record.fade = shape->GetFadeAmount();
		record.rootFade = root->AsFadeNode() ? root->AsFadeNode()->GetRuntimeData().currentFade : 1.0f;
		if (!Matrix(shape->world, record.world) || !Matrix(shape->previousWorld, record.previousWorld) ||
			!std::isfinite(record.fade) || !std::isfinite(record.rootFade)) {
			Reject(Miss::Transform);
			return;
		}
		std::ranges::copy(leaf, record.leaf.begin());
		auto& key = pending.key;
		key.used = 0;
		key.Pointer(g.rendererData->vertexBuffer);
		key.Pointer(g.rendererData->indexBuffer);
		key.Add(tri.vertexCount);
		key.Add(tri.triangleCount);
		key.Add(std::bit_cast<uint64_t>(g.vertexDesc));
		key.Add(static_cast<uint8_t>(kind));
		key.Pointer(material);
		key.Add(material->hashKey);
		key.Add(property->flags.underlying());
		key.Add(property->alpha);
		key.Add(property->emissiveMult);
		key.Add(property->specularLODFade);
		key.Add(property->envmapLODFade);
		const auto* rgb = property->emissiveColor;
		key.Add(rgb ? rgb->red : 0.0f);
		key.Add(rgb ? rgb->green : 0.0f);
		key.Add(rgb ? rgb->blue : 0.0f);
		key.Add(record.fade);
		key.Add(record.rootFade);
		key.Add(g.alphaProperty ? g.alphaProperty->alphaFlags : uint16_t{});
		key.Add(g.alphaProperty ? g.alphaProperty->alphaThreshold : uint8_t{});
		key.Add(pass->passEnum);
		key.Add(renderFlags);
		key.Add(pass->accumulationHint);
		key.Add(pass->extraParam);
		key.Add(static_cast<uint8_t>(pass->LODMode.index));
		key.Add(static_cast<uint8_t>(pass->LODMode.singleLevel));
		key.Add(pass->numLights);
		key.Add(pass->numShadowLights);
		for (uint32_t i = 0; i < pass->numLights; ++i) {
			auto* light = pass->sceneLights[i];
			if (!light) {
				Reject(Miss::Light);
				return;
			}
			key.Pointer(light);
		}
		pending.data = record;
		pending.vb = REX::W32::AsReal(g.rendererData->vertexBuffer);
		pending.ib = REX::W32::AsReal(g.rendererData->indexBuffer);
		pending.shader = pass->shader;
		pending.triangles = tri.triangleCount;
		pending.valid = true;
	}

	void Barrier(ID3D11DeviceContext* ctx) noexcept
	{
		if (!OnRenderThread() || ctx != immediate)
			return;
		pending.valid = false;
		++capture->window;
		++capture->barriers;
	}

	void ObserveIndexed(ID3D11DeviceContext* ctx, uint32_t indexCount, uint32_t firstIndex, int32_t baseVertex) noexcept
	{
		if (!OnRenderThread() || ctx != immediate)
			return;
		++capture->indexed;
		if (!std::exchange(pending.valid, false)) {
			++capture->noTag;
			Barrier(ctx);
			return;
		}
		if (firstIndex || baseVertex || !indexCount || indexCount != 3 * pending.triangles ||
			!MainLighting(pending.shader)) {
			Reject(Miss::Geometry);
			Barrier(ctx);
			return;
		}
		++capture->candidates;
		if (capture->frameCandidates++ < capture->options.firstCandidate) {
			++capture->skipped;
			Barrier(ctx);
			return;
		}
		if (capture->frameReads >= capture->options.maxDraws) {
			Reject(Miss::Budget);
			Barrier(ctx);
			return;
		}
		++capture->bindingReads;
		pending.key.Add(globals::state->currentVertexDescriptor);
		pending.key.Add(globals::state->currentPixelDescriptor);
		++capture->frameReads;
		const auto start = std::chrono::steady_clock::now();
		const bool captured = Signature(ctx, pending);
		capture->bindingReadNs += static_cast<uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
		if (!captured) {
			Reject(Miss::Binding);
			Barrier(ctx);
			return;
		}
		capture->rows.push_back({ pending.key, pending.data, capture->frames, capture->window, capture->indexed, pending.triangles });
	}

	Json Control(const Json& args)
	{
		if (!args.is_object() || (args.contains("action") && !args.at("action").is_string()))
			return { { "error", "expected an object with a string action" } };
		const auto action = args.value("action", "status");
		const std::scoped_lock lock(controlMutex);
		if (action != "arm" && args.contains("id") && args["id"] != captureId)
			return { { "error", "instance capture id changed" } };
		const auto state = phase.load(std::memory_order_acquire);
		if (action == "arm") {
			if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97 || !globals::d3d::context)
				return { { "error", "requires Skyrim SE 1.5.97 and an initialized immediate context" } };
			if (state == Phase::Requested || state == Phase::Recording)
				return { { "error", "capture already active" } };
			Options settings;
			if (!Range(args, "frames", settings.frames, 1, 8) ||
				!Range(args, "maxDraws", settings.maxDraws, 64, 2048) ||
				!Range(args, "firstCandidate", settings.firstCandidate, 0, maxLightingTags - 1) ||
				!Range(args, "maxInstances", settings.maxInstances, 2, 64) ||
				settings.frames * settings.maxDraws > maxTotalRows ||
				(args.contains("selection") && !args.at("selection").is_string()))
				return { { "error", "invalid capture limits (frames * maxDraws <= 8192)" } };
			const auto choice = args.value("selection", "pilot");
			if (choice == "opaque")
				settings.selection = Selection::Opaque;
			else if (choice == "all")
				settings.selection = Selection::All;
			else if (choice != "pilot")
				return { { "error", "expected pilot, opaque or all selection" } };
			capture = std::make_unique<Capture>(settings);
			++captureId;
			stop.store(false, std::memory_order_relaxed);
			framesDone.store(0, std::memory_order_relaxed);
			phase.store(Phase::Requested, std::memory_order_release);
			return { { "state", "armed" }, { "id", captureId }, { "observeOnly", true }, { "frames", settings.frames },
				{ "maxDraws", settings.maxDraws }, { "maxInstances", settings.maxInstances }, { "selection", choice } };
		}
		if (action == "cancel") {
			stop.store(true, std::memory_order_relaxed);
			return { { "state", Status(state) }, { "cancelRequested", state == Phase::Requested || state == Phase::Recording } };
		}
		if (action == "status") {
			if (state != Phase::Complete)
				return { { "state", Status(state) }, { "id", captureId }, { "framesDone", framesDone.load(std::memory_order_relaxed) },
					{ "observeOnly", true } };
			Summarize(*capture);
			Json report = capture->report;
			report["state"] = Status(state);
			report["observeOnly"] = true;
			report["id"] = captureId;
			return report;
		}
		if (action == "packets") {
			if (state != Phase::Complete)
				return { { "error", "no completed capture" } };
			uint32_t offset = 0, limit = 8;
			if (!Range(args, "offset", offset, 0, maxStoredPackets) ||
				!Range(args, "limit", limit, 1, 16) ||
				(args.contains("instances") && !args.at("instances").is_boolean()))
				return { { "error", "invalid packet range" } };
			Summarize(*capture);
			auto output = Json::array();
			for (size_t i = offset; i < std::min<size_t>(offset + limit, capture->packets.size()); ++i) {
				Json packet = capture->packets[i];
				if (!args.value("instances", false))
					packet.erase("instances");
				output.push_back(std::move(packet));
			}
			return { { "id", captureId }, { "offset", offset }, { "availablePackets", capture->packets.size() }, { "packets", std::move(output) } };
		}
		return { { "error", "expected arm, status, cancel or packets" } };
	}
}
