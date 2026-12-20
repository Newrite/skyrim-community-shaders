#pragma once

#include <array>
#include <atomic>
#include <d3d11.h>
#include <fstream>
#include <mutex>
#include <nlohmann/json.hpp>
#include <winrt/base.h>

// One diagnostic frame. Capture each main grass draw separately so hardware
// occlusion results can be paired with actual VS and PS invocation counts.
// Only the render thread uses queries. DevBench copies the published result.
namespace GrassSamples
{
	using Context = ID3D11DeviceContext;
	using Json = nlohmann::json;

	inline bool Enabled()
	{
		static const bool enabled = bool(std::ifstream(R"(Data\SKSE\Plugins\CommunityShaders\GrassSamples.enable)"));
		return enabled;
	}

	enum class Phase
	{
		Idle,
		Queued,
		Capturing,
		Polling,
		Ready,
		Failed
	};

	struct Sample
	{
		winrt::com_ptr<ID3D11Query> counts;
		winrt::com_ptr<ID3D11Query> passed;
		D3D11_QUERY_DATA_PIPELINE_STATISTICS stats{};
		UINT64 samples{};
		UINT bucket{}, tier{}, descriptor{}, func{}, write{};
		bool replaced{};
		std::string texture;
	};

	inline std::atomic<Phase> phase{ Phase::Idle };
	inline std::array<Sample, 128> draws;
	inline uint32_t frame{}, used{}, attempts{};
	inline std::mutex control;
	inline uint64_t id{};
	inline Json published;

	inline Json Control(bool queue, bool loaded)
	{
		std::scoped_lock lock(control);
		if (!loaded || !Enabled())
			return { { "available", false } };
		const auto p = phase.load();
		if (p == Phase::Queued || p == Phase::Capturing || p == Phase::Polling)
			return { { "available", true }, { "id", id }, { "busy", true } };
		if (queue) {
			++id;
			phase = Phase::Queued;
			return { { "available", true }, { "id", id }, { "busy", true }, { "queued", true } };
		}
		if (p == Phase::Ready)
			return published;
		return { { "available", true }, { "id", id }, { "busy", false }, { "failed", p == Phase::Failed } };
	}

	inline void Publish()
	{
		Json rows = Json::array();
		for (uint32_t i = 0; i < used; ++i) {
			const auto& s = draws[i];
			const auto& c = s.stats;
			rows.push_back({
				{ "bucket", s.bucket }, { "tier", s.tier }, { "texture", s.texture },
				{ "descriptor", s.descriptor }, { "func", s.func }, { "write", s.write }, { "ordered", s.replaced },
				{ "ia", c.IAPrimitives }, { "vertices", c.IAVertices }, { "vs", c.VSInvocations },
				{ "ps", c.PSInvocations }, { "clipIn", c.CInvocations }, { "clipOut", c.CPrimitives }, { "passed", s.samples }
			});
		}
		std::scoped_lock lock(control);
		published = { { "id", id }, { "available", true }, { "busy", false }, { "frame", frame }, { "attempts", attempts }, { "rows", std::move(rows) } };
		phase = Phase::Ready;
	}

	inline void Next(Context* ctx, uint32_t stamp)
	{
		const auto p = phase.load();
		if (p == Phase::Queued) {
			used = attempts = 0;
			frame = stamp;
			phase = Phase::Capturing;
			return;
		}
		if (p == Phase::Capturing && stamp != frame)
			phase = Phase::Polling;
		else if (p != Phase::Polling)
			return;

		if (!used || ++attempts > 120) {
			phase = Phase::Failed;
			return;
		}
		constexpr UINT flags = D3D11_ASYNC_GETDATA_DONOTFLUSH;
		for (uint32_t i = 0; i < used; ++i) {
			auto& s = draws[i];
			auto hr = ctx->GetData(s.counts.get(), &s.stats, sizeof(s.stats), flags);
			if (hr == S_OK)
				hr = ctx->GetData(s.passed.get(), &s.samples, sizeof(s.samples), flags);
			if (hr != S_OK) {
				if (FAILED(hr))
					phase = Phase::Failed;
				return;
			}
		}
		Publish();
	}

	inline Sample* Begin(Context* ctx, ID3D11Device* device, uint32_t stamp, uint32_t bucket, uint32_t tier, uint32_t descriptor, const char* texture)
	{
		if (phase.load(std::memory_order_relaxed) != Phase::Capturing || frame != stamp)
			return nullptr;
		if (used >= draws.size()) {
			phase = Phase::Failed;
			return nullptr;
		}
		auto& s = draws[used];
		const D3D11_QUERY_DESC counts{ D3D11_QUERY_PIPELINE_STATISTICS, 0 };
		const D3D11_QUERY_DESC passed{ D3D11_QUERY_OCCLUSION, 0 };
		if ((!s.counts && FAILED(device->CreateQuery(&counts, s.counts.put()))) ||
			(!s.passed && FAILED(device->CreateQuery(&passed, s.passed.put())))) {
			phase = Phase::Failed;
			return nullptr;
		}
		winrt::com_ptr<ID3D11DepthStencilState> state;
		ctx->OMGetDepthStencilState(state.put(), nullptr);
		D3D11_DEPTH_STENCIL_DESC depth{};
		if (state) {
			state->GetDesc(&depth);
		} else {
			depth.DepthEnable = TRUE;
			depth.DepthFunc = D3D11_COMPARISON_LESS;
			depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		}
		s.func = depth.DepthEnable ? static_cast<UINT>(depth.DepthFunc) : 0u;
		s.write = static_cast<UINT>(depth.DepthWriteMask);
		s.descriptor = descriptor;
		s.tier = tier;
		s.bucket = bucket;
		s.texture = texture ? texture : "";
		ctx->Begin(s.counts.get());
		ctx->Begin(s.passed.get());
		++used;
		return &s;
	}

	inline void End(Context* ctx, Sample* s, bool ordered)
	{
		if (!s)
			return;
		ctx->End(s->passed.get());
		ctx->End(s->counts.get());
		s->replaced = ordered;
	}
}
