#include "GrassDepthOrder.h"
#include "GrassDepthEvidence.h"
#include "GrassProbeCursor.h"
#include "DrawSurvey.h"

#include "Features/ExtendedHorizon/WaterTargetProof.h"
#include "Features/GrassOptimizations.h"
#include "Features/GrassTrial.h"
#include "ShaderCache.h"
#include "State.h"

#include <fstream>

namespace GrassDepthOrder
{
	namespace
	{
		using Microsoft::WRL::ComPtr;
		using Context = ID3D11DeviceContext;

		bool Automatic()
		{
			static const bool enabled = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\GrassDepthAuto.enable)"));
			return enabled;
		}

		bool Enabled()
		{
			static const bool enabled = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\GrassDepthOrder.enable)"));
			return enabled || Automatic();
		}

		bool Wide()
		{
			static const bool wide = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\GrassDepthOrderWide.enable)"));
			return wide || Automatic();
		}

		GrassTrial trial;
		std::mutex control;
		std::atomic<bool> proof{}, failed{};
		std::atomic<uint64_t> builds{}, frames{}, issued{}, skipped{}, busy{}, stale{}, invalid{}, checks{}, changed{}, written{}, positive{}, tiers{};
		std::atomic<uint32_t> lastState{}, stencil{}, targetCount{};
		winrt::com_ptr<ID3D11ComputeShader> shader, histogram;
		std::unique_ptr<Buffer> scratch;
		uint32_t allocated{};
		std::atomic<uint32_t> blockCount{}, requested{};
		std::atomic<uint64_t> wideDispatches{};
		GrassCullBuffers ordered;
		GrassTrial::Ticket active{};
		uint32_t frame{}, nextDraw{}, ordinal{};
		uint64_t lastTicket{};
		bool selected{}, prepared{};

		struct Verified
		{
			ComPtr<ID3D11PixelShader> ps;
			ComPtr<ID3D11VertexShader> vs;
			ComPtr<ID3D11DepthStencilState> state;
			uint32_t tierMask{};
		};
		std::array<Verified, 8> verified;
		DepthEvidence evidence;
		ProbeCursor cursor;
		std::atomic<uint64_t> rewinds{};
		Verified candidate;
		uint32_t candidateTier{}, cooldown{}, empty{};
		std::atomic<uint64_t> queued{}, automaticDraws{}, complete{};
		std::atomic<bool> pending{};

		auto Find(const Verified& bound)
		{
			return std::find_if(verified.begin(), verified.end(), [&](const Verified& v) {
				return v.vs.Get() == bound.vs.Get() && v.ps.Get() == bound.ps.Get() && v.state.Get() == bound.state.Get();
			});
		}

		void Approve(Verified& bound, uint32_t tier)
		{
			++positive;
			tiers.fetch_or(1ull << tier);
			auto slot = Find(bound);
			if (slot == verified.end()) {
				slot = std::find_if(verified.begin(), verified.end(), [](const Verified& v) { return !v.ps; });
				if (slot != verified.end())
					*slot = std::move(bound);
			}
			if (slot != verified.end())
				slot->tierMask |= 1u << tier;
		}

		void Advance(Context* ctx)
		{
			if (cooldown)
				--cooldown;
			if (!evidence.Pending())
				return;
			const auto result = evidence.Poll(ctx);
			if (result == Evidence::Pending)
				return;
			if (result == Evidence::Positive || result == Evidence::Unchanged) {
				++checks;
				written += evidence.Written();
				if (result == Evidence::Positive) {
					Approve(candidate, candidateTier);
					empty = 0;
					logger::info("[Grass order] Automatic tier {} confirmed with {} identical writes", candidateTier, evidence.Written());
				} else if (++empty >= 6) {
					cooldown = 600;
				}
			} else {
				failed = true;
				if (result == Evidence::Mismatch)
					++changed;
				logger::warn("[Grass order] Automatic comparison failed for tier {}, disabling order", candidateTier);
			}
			candidate = {};
			evidence = {};
			++complete;
			pending = false;
		}

		bool OrderIndependent(const D3D11_DEPTH_STENCILOP_DESC& side)
		{
			return side.StencilFunc == D3D11_COMPARISON_ALWAYS &&
			       side.StencilFailOp == D3D11_STENCIL_OP_KEEP && side.StencilDepthFailOp == D3D11_STENCIL_OP_KEEP &&
			       (side.StencilPassOp == D3D11_STENCIL_OP_KEEP || side.StencilPassOp == D3D11_STENCIL_OP_REPLACE);
		}

		bool CheckTargets(Context* ctx, ComPtr<ID3D11DepthStencilView>& depth, Verified& bound)
		{
			std::array<ID3D11RenderTargetView*, 8> rt{};
			std::array<ID3D11UnorderedAccessView*, 8> uav{};
			ctx->OMGetRenderTargets(8, rt.data(), depth.GetAddressOf());
			ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 8, uav.data());
			uint32_t count = 0;
			for (auto* p : rt)
				if (p) {
					++count;
					p->Release();
				}
			for (auto* p : uav)
				if (p) {
					++count;
					p->Release();
				}
			std::array<ID3D11Buffer*, D3D11_SO_BUFFER_SLOT_COUNT> streams{};
			ctx->SOGetTargets(D3D11_SO_BUFFER_SLOT_COUNT, streams.data());
			for (auto* p : streams)
				if (p) {
					++count;
					p->Release();
				}
			targetCount = count;
			if (count || !depth)
				return false;
			ctx->PSGetShader(bound.ps.GetAddressOf(), nullptr, nullptr);
			ctx->VSGetShader(bound.vs.GetAddressOf(), nullptr, nullptr);
			ctx->OMGetDepthStencilState(bound.state.GetAddressOf(), nullptr);
			if (!bound.ps || !bound.vs)
				return false;
			if (!bound.state)
				return true;  // Default less, writes enabled, stencil disabled.
			D3D11_DEPTH_STENCIL_DESC ds{};
			bound.state->GetDesc(&ds);
			lastState = ds.DepthFunc;
			stencil = ds.StencilEnable ? ds.StencilWriteMask : 0u;
			return ds.DepthEnable && ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL &&
			       (ds.DepthFunc == D3D11_COMPARISON_LESS || ds.DepthFunc == D3D11_COMPARISON_LESS_EQUAL ||
					   ds.DepthFunc == D3D11_COMPARISON_GREATER || ds.DepthFunc == D3D11_COMPARISON_GREATER_EQUAL) &&
			       (!ds.StencilEnable || !ds.StencilWriteMask ||
					   (OrderIndependent(ds.FrontFace) && OrderIndependent(ds.BackFace) && ds.FrontFace.StencilPassOp == ds.BackFace.StencilPassOp));
		}
	}

	nlohmann::json Control(const nlohmann::json& args, std::string_view command, bool loaded)
	{
		std::scoped_lock lock(control);
		const bool available = loaded && Enabled() && !failed.load();
		bool compare = true;
		if (command == "set") {
			if (args.contains("proof") && !args["proof"].is_boolean())
				return { { "error", "Expected a Boolean proof flag" } };
			compare = args.value("proof", true);
			if (!args.contains("enabled") || !args["enabled"].is_boolean())
				return { { "error", "Expected a Boolean enabled flag" } };
			if (!compare && args.value("enabled", false) && (!positive.load() || !checks.load() || changed.load()))
				return { { "error", "A positive native depth comparison is required" } };
		}
		auto result = trial.Control(args, command, available);
		if (command == "set" && !result.contains("error")) {
			proof = compare;
			frames = issued = skipped = busy = stale = invalid = wideDispatches = 0;
			blockCount = requested = 0;
		}
		result.update(nlohmann::json{
			{ "automatic", Automatic() }, { "pending", pending.load() }, { "queued", queued.load() },
			{ "complete", complete.load() }, { "automaticDraws", automaticDraws.load() }, { "rewinds", rewinds.load() },
			{ "wide", Wide() }, { "wideDispatches", wideDispatches.load() },
			{ "blocks", blockCount.load() }, { "histogramBytes", requested.load() },
			{ "proof", proof.load() }, { "failed", failed.load() }, { "builds", builds.load() },
			{ "frames", frames.load() }, { "issued", issued.load() }, { "skipped", skipped.load() },
			{ "busy", busy.load() }, { "stale", stale.load() }, { "invalid", invalid.load() },
			{ "checks", checks.load() }, { "changed", changed.load() }, { "written", written.load() },
			{ "positive", positive.load() }, { "tiers", tiers.load() }, { "depthFunc", lastState.load() },
			{ "stencil", stencil.load() }, { "extraTargets", targetCount.load() } });
		return result;
	}

	void Clear()
	{
		std::scoped_lock lock(control);
		trial.Control(nlohmann::json::object(), "cancel", false);
		active = {};
		prepared = false;
		shader = nullptr;
		histogram = nullptr;
		scratch.reset();
		allocated = 0;
		ordered = {};
		verified = {};
		evidence = {};
		candidate = {};
		pending = false;
		cursor = {};
		rewinds = queued = complete = automaticDraws = 0;
		nextDraw = ordinal = cooldown = empty = 0;
		checks = changed = written = positive = tiers = 0;
	}

	bool checking{};

	void Dispatch(Context* ctx, const GrassCullBuffers& current, uint32_t buckets, uint32_t maxGroups)
	{
		prepared = false;
		active = {};
		if (!Enabled() || failed)
			return;
		{
			std::scoped_lock lock(control);
			active = trial.Resolve(Automatic());
			checking = active.id && proof.load();
		}
		if (!active.id) {
			if (!active.enabled)
				return;
			Advance(ctx);
			if (failed)
				return;
		}
		if (lastTicket != active.id) {
			lastTicket = active.id;
			nextDraw = 0;
		}
		if (!active.id && cursor.Begin())
			++rewinds;
		if (checking && ordinal && nextDraw >= ordinal)
			nextDraw = 0;
		selected = false;
		ordinal = 0;
		frame = globals::state->frameCount;
		++frames;
		if (!active.enabled)
			return;

		// Refuse unrelated compute output bindings and excessive allocations.
		if (!buckets || buckets > 65535 || !maxGroups || maxGroups > 65535u * 64 || !current.capacity || current.capacity > (4u << 20)) {
			++invalid;
			return;
		}
		// 64 instances per culling group, 4096 records per ordering block.
		const uint32_t blocks = (maxGroups + 63) / 64;
		const bool wide = Wide();
		const uint64_t bytes = wide ? 64ull * sizeof(uint32_t) * buckets * kTierCount * blocks : 0;
		if (wide && (blocks > 128 || bytes > (16u << 20))) {
			++invalid;
			return;
		}
		requested = static_cast<uint32_t>(bytes);
		blockCount = blocks;
		std::array<ID3D11UnorderedAccessView*, 2> views{};
		const UINT slots = wide ? 2 : 1;
		ctx->CSGetUnorderedAccessViews(2, slots, views.data());
		if (views[0] || views[1]) {
			for (auto* view : views)
				if (view)
					view->Release();
			++busy;
			return;
		}
		if (!shader) {
			constexpr auto path = LR"(Data\Shaders\GrassOptimizations\GrassCullingCS.hlsl)";
			std::vector<std::pair<const char*, const char*>> defines{ { "GRASS_DEPTH_ORDER", "1" } };
			if (GrassBucketStore::InlineCullInputsRequested())
				defines.emplace_back("GRASS_INLINE_CULL_INPUTS", "1");
			if (wide)
				defines.emplace_back("GRASS_WIDE_ORDER", "1");
			shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path, defines, "cs_5_0", "DepthOrder")));
			if (wide) {
				defines.emplace_back("GRASS_WIDE_COUNTS", "1");
				histogram.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(path, defines, "cs_5_0", "DepthOrder")));
			}
			if (!shader || (wide && !histogram)) {
				failed = true;
				return;
			}
			++builds;
		}
		if (ordered.capacity != current.capacity) {
			ordered = {};
			if (!GrassBucketStore::CreateCullOutput(ordered, current.capacity)) {
				failed = true;
				return;
			}
		}
		if (bytes > allocated) {
			try {
				const auto capacity = std::bit_ceil(static_cast<uint32_t>(bytes));
				scratch = GrassBucketStore::CreateRawBuffer(capacity, D3D11_BIND_UNORDERED_ACCESS, 0, "GrassOptimizations::DepthHistogram");
				allocated = capacity;
			} catch (...) {
				failed = true;
				return;
			}
		}
		views[0] = ordered.records->uav.get();
		if (wide)
			views[1] = scratch->uav.get();
		ctx->CSSetUnorderedAccessViews(2, slots, views.data(), nullptr);
		if (wide && blocks > 1) {
			ctx->CSSetShader(histogram.get(), nullptr, 0);
			ctx->Dispatch(buckets, kTierCount, blocks);
			++wideDispatches;
		}
		ctx->CSSetShader(shader.get(), nullptr, 0);
		ctx->Dispatch(buckets, kTierCount, blocks);
		views.fill(nullptr);
		ctx->CSSetUnorderedAccessViews(2, slots, views.data(), nullptr);
		prepared = true;
	}

	bool Draw(Context* ctx, const GrassCullBuffers& current, uint32_t tier, ID3D11Buffer* args, uint32_t offset)
	{
		if ((!active.id && !active.enabled) || failed)
			return false;
		const auto* st = globals::state;
		const auto* geometry = st->currentShader;
		if (!geometry || geometry->shaderType.get() != RE::BSShader::Type::Grass ||
			globals::game::shadowState->GetRuntimeData().depthStencil != RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN)
			return false;
		using T = SIE::ShaderCache::GrassShaderTechniques;
		const auto technique = static_cast<T>(st->currentPixelDescriptor & 15u);
		if (technique != T::RenderDepth && technique != T::RenderDepthStencil)
			return false;
		if (st->frameCount != frame) {
			++stale;
			return false;
		}
		if (!active.enabled) {
			trial.Publish(active, false);
			return false;
		}
		if (!prepared || current.capacity != ordered.capacity)
			return false;
		const auto drawNumber = ordinal++;
		if (checking && (selected || drawNumber != nextDraw))
			return false;
		if (checking) {
			++nextDraw;
			selected = true;
		}

		Verified bound;
		ComPtr<ID3D11DepthStencilView> depth;
		if (!CheckTargets(ctx, depth, bound)) {
			++invalid;
			return false;
		}
		const auto qualified = Find(bound);
		const bool known = qualified != verified.end() && (qualified->tierMask & (1u << tier));
		// In automatic mode one unverified draw may write only to scratch.
		// Keep the original in place until the asynchronous comparison passes.
		const bool probe = !active.id && !known && !evidence.Pending() && !cooldown && cursor.Take(drawNumber);
		if (!checking && !probe && !known) {
			++skipped;
			return false;
		}

		WaterProof::Targets target;
		WaterProof::Counts counts{};
		if (checking || probe) {
			uint64_t bytes{};
			auto* device = globals::d3d::device;
			D3D11_DEPTH_STENCIL_VIEW_DESC desc{};
			depth->GetDesc(&desc);
			if (desc.ViewDimension != D3D11_DSV_DIMENSION_TEXTURE2D || desc.Texture2D.MipSlice ||
				(desc.Flags & D3D11_DSV_READ_ONLY_DEPTH) ||
				(probe && desc.Format != DXGI_FORMAT_D24_UNORM_S8_UINT && desc.Format != DXGI_FORMAT_D32_FLOAT) ||
				!target.layers[8].Copy(device, ctx, depth.Get(), true, counts.format[8], bytes) ||
				FAILED(device->CreateDepthStencilView(target.layers[8].scratch.Get(), &desc, target.dsv.GetAddressOf()))) {
				++invalid;
				return false;
			}
			counts.layers = 1;
			target.Bind(ctx);
		}
		ID3D11ShaderResourceView* srv = ordered.compactedSRVs[tier].get();
		ctx->VSSetShaderResources(2, 1, &srv);
		if (DrawSurvey::detailed.load(std::memory_order_relaxed))
			DrawSurvey::GrassRoute(true, checking || probe);
		ctx->DrawIndexedInstancedIndirect(args, offset);
		srv = current.compactedSRVs[tier].get();
		ctx->VSSetShaderResources(2, 1, &srv);
		++issued;
		if (checking || probe) {
			target.Restore(ctx, {}, depth.Get());
			if (DrawSurvey::detailed.load(std::memory_order_relaxed))
				DrawSurvey::GrassRoute(false, false);
			ctx->DrawIndexedInstancedIndirect(args, offset);
			if (probe) {
				if (!evidence.Queue(ctx, target.layers[8])) {
					failed = true;
					return true;
				}
				candidate = std::move(bound);
				candidateTier = tier;
				++queued;
				pending = true;
				return true;
			}
			if (!target.Compare(ctx, counts) || counts.different[8] || counts.written[8] != counts.tested[8]) {
				changed += counts.different[8];
				failed = true;
				logger::warn("[Grass order] Depth comparison failed at {} tier {} with {} pixels different", drawNumber, tier, counts.different[8]);
				return true;
			}
			++checks;
			written += counts.written[8];
			if (counts.written[8])
				Approve(bound, tier);
		} else if (!active.id) {
			if (++automaticDraws == 1)
				logger::info("[Grass order] First automatic depth draw after confirmed native depth");
		}
		trial.Publish(active, true);
		return true;
	}
}
