#pragma once

#include "LabCulling.h"
#include "LabIndirect.h"
#include "LabOcclusionReadback.h"
#include "Globals.h"
#include "Profiler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <nlohmann/json.hpp>
#include <memory>
#include <wrl/client.h>

namespace LabIndirect
{
	// Published once per tile set. A render scope holds an immutable reference.
	// No geometry or buffer ownership here. Never dereference a stored pointer.
	// Final submission requires the same publication under the scene lock.
	class NativeBindings
	{
		struct Identity
		{
			const RE::BSGeometry* geometry;
			ID3D11Buffer* vertex;
			ID3D11Buffer* index;
			RE::NiTransform transform;
			uint32_t slot, count;
		};

		static constexpr size_t capacity = 8192;
		std::array<uint16_t, capacity> slots{};  // 0 is vacant, other indices are 1-based.
		std::vector<Identity> records;

		static size_t Hash(const RE::BSGeometry* geometry) noexcept
		{
			const auto key = reinterpret_cast<uintptr_t>(geometry);
			return ((key >> 4) ^ (key >> 17)) & (capacity - 1);
		}

	public:
		explicit NativeBindings(size_t size) { records.reserve(size); }

		bool Insert(const ResidentPacket& packet, ID3D11Buffer* vertex)
		{
			if (records.size() >= capacity / 2)
				return false;
			auto i = Hash(packet.geometry);
			while (slots[i]) {
				if (records[slots[i] - 1].geometry == packet.geometry)
					return false;
				i = (i + 1) & (capacity - 1);
			}
			const auto& last = packet.members.back();
			records.push_back({ packet.geometry, vertex, packet.indices, packet.geometry->world, packet.slot, last.first + last.count });
			slots[i] = static_cast<uint16_t>(records.size());
			return true;
		}

		size_t Size() const noexcept { return records.size(); }

		bool Lookup(const RE::BSGeometry* geometry, uint32_t& slot, uint32_t& count) const noexcept
		{
			auto i = Hash(geometry);
			while (slots[i]) {
				const auto& id = records[slots[i] - 1];
				if (id.geometry == geometry) {
					const auto* render = geometry->GetGeometryRuntimeData().rendererData;
					if (!render || REX::W32::AsReal(render->vertexBuffer) != id.vertex ||
					    REX::W32::AsReal(render->indexBuffer) != id.index ||
					    std::memcmp(&geometry->world, &id.transform, sizeof(id.transform)))
						return false;
					slot = id.slot;
					count = id.count;
					return true;
				}
				i = (i + 1) & (capacity - 1);
			}
			return false;
		}
	};

	// Owned by the immediate context under the indirect experiment lock.
	// Only the render thread dispatches work or polls a staging resource.
	class ResidentScene
	{
		using Buffer = Microsoft::WRL::ComPtr<ID3D11Buffer>;
		using Json = nlohmann::json;
		static constexpr uint32_t missing = ~0u;

		struct Sample
		{
			uint64_t epoch{};
			Buffer staging;
			std::vector<uint32_t> submissions;
			uint64_t before{}, after{};
			uint32_t reduced{}, zero{}, calls{}, invalid{};
			bool complete{};
		};
		Sample sample;
		// In proof mode only. A complete event is necessary but not sufficient
		// for CPU readback. Never flush, wait for or reuse a previous result.
		struct Progress
		{
			Microsoft::WRL::ComPtr<ID3D11Query> ticket;
			uint32_t issued{}, tested{}, available{}, errors{};
			uint32_t draws{}, polls{}, after{}, atFirst{};
			bool complete{};

			void Mark(ID3D11DeviceContext* context)
			{
				draws = 0;
				complete = false;
				if (errors)
					return;
				if (!ticket) {
					Microsoft::WRL::ComPtr<ID3D11Device> device;
					context->GetDevice(&device);
					const D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
					if (FAILED(device->CreateQuery(&desc, &ticket))) {
						++errors;
						return;
					}
				}
				context->End(ticket.Get());
				++issued;
			}

			void BeforeDraw(ID3D11DeviceContext* context)
			{
				if (errors || !ticket)
					return;
				if (!draws)
					++tested;
				if (!complete && !(draws % 32)) {
					BOOL done = FALSE;
					++polls;
					const auto hr = context->GetData(ticket.Get(), &done, sizeof(done), D3D11_ASYNC_GETDATA_DONOTFLUSH);
					if (FAILED(hr))
						++errors;
					if (hr == S_OK && done) {
						complete = true;
						++available;
						if (!draws)
							++atFirst;
					}
				}
				++draws;
				if (complete)
					++after;
			}
		};
		Progress progress;
		OcclusionReadback readback;
		std::vector<ResidentPacket> packets;
		std::vector<Buffer> keepAlive;
		std::shared_ptr<const NativeBindings> native;
		std::array<uint32_t, 4096> bySlot{};
		std::vector<uint64_t> masks;
		std::vector<uint32_t> counts;
		std::vector<uint32_t> leafCounts;
		std::vector<uint32_t> compactStarts;
		std::unique_ptr<PersistentIndices> indices;
		LabCulling::Culling culling;
		ViewToken ready{};
		D3D11_VIEWPORT expected{};
		IndexMode backend{};
		uint64_t nextPass{};
		bool initialized{}, failed{}, inspect{}, profile{}, early{}, counting{};
		const char* status = "idle";
		uint32_t attempts{}, prepared{}, bindings{}, noDepth{}, mismatchedViewport{}, builds{};
		uint32_t members{}, unpaired{}, empty{};
		int64_t lastError{};

		bool Build(ID3D11DeviceContext* context, IndexMode mode)
		{
			++builds;
			if (!initialized) {
				Microsoft::WRL::ComPtr<ID3D11Device> device;
				context->GetDevice(&device);
				lastError = culling.Initialize(device.Get(), LR"(Data\SKSE\Plugins\CommunityShaders\LabCulling.hlsl)");
				if (lastError != S_OK) {
					status = "culling shader initialization";
					return false;
				}
				initialized = true;
			}
			std::vector<LabCulling::Group> groups;
			std::vector<LabCulling::Instance> leaves;
			std::vector<LabCulling::Draw> draws;
			std::vector<IndexSource> sources;
			counts.clear();
			leafCounts.clear();
			const bool onlyCounts = early && Native() && mode == IndexMode::NativeSpan;
			compactStarts.clear();
			std::vector<uint32_t> sizes;
			sizes.reserve(members);
			uint32_t atlas = 0;
			for (const auto& packet : packets) {
				auto first = sizes.size();
				LabCulling::Bounds combined{};
				uint32_t total = 0;
				for (const auto& member : packet.members) {
					if (member.first != total || !member.count || member.count % 3 || member.count > 65535u * 3u - total) {
						status = "invalid member range";
						return false;
					}
					LabCulling::Bounds box{};
					for (int k = 0; k < 3; ++k) {
						// Derived from the exact GPU vertices of the baked page.
						box.min[k] = std::nextafter(member.low[k] - 16.f, (std::numeric_limits<float>::lowest)());
						box.max[k] = std::nextafter(member.high[k] + 16.f, (std::numeric_limits<float>::max)());
						combined.min[k] = total ? (std::min)(combined.min[k], box.min[k]) : box.min[k];
						combined.max[k] = total ? (std::max)(combined.max[k], box.max[k]) : box.max[k];
					}
					uint32_t id = static_cast<uint32_t>(leaves.size());
					leaves.push_back({ box, static_cast<uint32_t>(groups.size()), id });
					if (!onlyCounts) {
						draws.push_back({ member.count, total, 0, id, 1 });
						sizes.push_back(member.count);
					}
					total += member.count;
				}
				groups.push_back({ combined });
				if (onlyCounts) {
					leafCounts.push_back(static_cast<uint32_t>(packet.members.size()));
					continue;
				}
				sources.push_back({ packet.indices, std::span<const uint32_t>(sizes).subspan(first) });
				counts.push_back(total);
				compactStarts.push_back(atlas);
				atlas += (total + 1u) & ~1u;
			}
			counting = false;
			indices.reset();
			if (onlyCounts) {
				lastError = culling.UploadOcclusion(leaves, leafCounts, LR"(Data\SKSE\Plugins\CommunityShaders\LabCountHidden.hlsl)");
				if (lastError != S_OK) {
					status = "occlusion upload";
					return false;
				}
				counting = true;
				backend = mode;
				return true;
			}
			auto candidate = std::make_unique<PersistentIndices>();
			if (!candidate->Load(context, sources, LR"(Data\SKSE\Plugins\CommunityShaders\LabIndirectCompact.hlsl)", mode)) {
				status = "index preparation failed";
				return false;
			}
			lastError = culling.Upload(groups, leaves, draws);
			if (lastError != S_OK) {
				status = "visibility upload";
				return false;
			}
			indices = std::move(candidate);
			backend = mode;
			return true;
		}

		void IssueSample(ID3D11DeviceContext* context)
		{
			auto* args = indices->DrawArguments(ready);
			if (!args || sample.epoch != 0)
				return;
			D3D11_BUFFER_DESC desc{};
			args->GetDesc(&desc);
			if (desc.ByteWidth != sizeof(D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS) * packets.size())
				return;
			desc = { desc.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0 };
			Microsoft::WRL::ComPtr<ID3D11Device> device;
			context->GetDevice(&device);
			if (FAILED(device->CreateBuffer(&desc, nullptr, &sample.staging)))
				return;
			sample.submissions.assign(packets.size(), 0);
			sample.epoch = ready.epoch;
			context->CopyResource(sample.staging.Get(), args);
		}

		void PollSample(ID3D11DeviceContext* context)
		{
			if (!sample.staging || !sample.epoch || sample.complete)
				return;
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (context->Map(sample.staging.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
				return;
			const auto* args = static_cast<const D3D11_DRAW_INDEXED_INSTANCED_INDIRECT_ARGS*>(mapped.pData);
			for (size_t i = 0; i < packets.size(); ++i) {
				const auto n = sample.submissions[i];
				if (!n)
					continue;
				const auto& a = args[i];
				const auto first = backend == IndexMode::NativeSpan ? 0u : compactStarts[i];
				if (a.IndexCountPerInstance % 3 || a.InstanceCount > 1 || a.StartInstanceLocation || a.BaseVertexLocation ||
					a.StartIndexLocation < first || a.IndexCountPerInstance > counts[i] ||
					(a.IndexCountPerInstance && a.StartIndexLocation - first > counts[i] - a.IndexCountPerInstance)) {
					++sample.invalid;
					continue;
				}
				const auto actual = a.IndexCountPerInstance * a.InstanceCount;
				sample.calls += n;
				sample.before += uint64_t(counts[i]) * n / 3;
				sample.after += uint64_t(actual) * n / 3;
				sample.reduced += actual < counts[i] ? n : 0;
				sample.zero += !actual ? n : 0;
			}
			context->Unmap(sample.staging.Get(), 0);
			sample.complete = true;
			sample.staging.Reset();
			if (sample.invalid) {
				failed = true;
				status = "invalid sampled arguments";
			}
		}

	public:
		void Clear()
		{
			ready = {};
			packets.clear();
			counting = false;
			native.reset();
			keepAlive.clear();
			indices.reset();
			bySlot.fill(missing);
			members = 0;
			sample = {};
			progress = {};
			readback.DiscardScene();
			failed = false;
		}

		void Publish(std::vector<ResidentPacket>&& ordered, bool nativeBuffers)
		{
			Clear();
			auto lookup = nativeBuffers ? std::make_shared<NativeBindings>(ordered.size()) : nullptr;
			keepAlive.reserve(ordered.size() * (nativeBuffers ? 2 : 1));
			uint32_t ordinal = 0;
			for (const auto& packet : ordered) {
				if (packet.slot >= bySlot.size() || bySlot[packet.slot] != missing ||
					!packet.geometry || !packet.indices || packet.members.size() < 2 || packet.members.size() > 63) {
					Clear();
					status = "invalid resident mapping";
					return;
				}
				bySlot[packet.slot] = ordinal++;
				if (nativeBuffers) {
					const auto* render = packet.geometry->GetGeometryRuntimeData().rendererData;
					if (!render || !render->vertexBuffer || !render->indexBuffer || REX::W32::AsReal(render->indexBuffer) != packet.indices ||
					    !lookup->Insert(packet, REX::W32::AsReal(render->vertexBuffer))) {
						Clear();
						status = "invalid native geometry";
						return;
					}
					keepAlive.emplace_back(REX::W32::AsReal(render->vertexBuffer));
				}
				members += static_cast<uint32_t>(packet.members.size());
				keepAlive.emplace_back(packet.indices);
			}
			packets = std::move(ordered);
			masks.resize(packets.size());
			if (!packets.empty())
				native = std::move(lookup);
		}

		bool Native() const noexcept { return static_cast<bool>(native); }
		const std::shared_ptr<const NativeBindings>& Bindings() const noexcept { return native; }

		void Start(bool proof, bool measure, bool requestEarly)
		{
			failed = false;
			status = "waiting";
			attempts = prepared = bindings = noDepth = mismatchedViewport = builds = unpaired = empty = 0;
			lastError = 0;
			sample = {};
			progress = {};
			readback = {};
			early = requestEarly;
			inspect = proof;
			profile = measure;
			ready = {};
		}

		template <class PacketTable>
		void Prepare(ID3D11DeviceContext* context, const LabCulling::Frame& frame,
			ID3D11ShaderResourceView* depth, const char* unavailable, uint64_t epoch,
			const PacketTable& confirmed, IndexMode mode) noexcept
		try {
			++attempts;
			if (ready.epoch == epoch && ready.pass)
				return;
			ready = {};
			if (failed)
				return;
			if (unavailable || !depth || !context || !epoch || frame.minimumPixels != 0) {
				status = unavailable ? unavailable : "missing witnessed depth";
				++noDepth;
				return;
			}
			if (packets.empty()) {
				status = "no resident packets";
				return;
			}
			const bool onlyCounts = early && Native() && mode == IndexMode::NativeSpan;
			if (onlyCounts != counting || (!onlyCounts && (!indices || backend != mode))) {
				if (!Build(context, mode)) {
					failed = true;
					return;
				}
			}
			PollSample(context);
			if (failed)
				return;
			uint32_t active = onlyCounts ? static_cast<uint32_t>(packets.size()) : 0;
			for (size_t i = 0; !onlyCounts && i < packets.size(); ++i) {
				const auto& p = packets[i];
				const auto& now = confirmed[p.slot];
				masks[i] = 0;
				if (!Native() && (now.epoch != epoch || now.ambiguous))
					continue;
				if (!Native() && (now.geometry != p.geometry || now.indexCount != counts[i])) {
					++unpaired;
					continue;
				}
				masks[i] = (uint64_t{ 1 } << p.members.size()) - 1;
				++active;
			}
			if (!active) {
				++empty;
				status = "no confirmed packets";
				return;
			}
			const ViewToken view{ epoch, ++nextPass };
			const bool timing = profile && globals::profiler && globals::profiler->IsActive();
			if (timing)
				globals::profiler->BeginPass("LabLOD::DepthAndCull");
			lastError = culling.Execute(context, frame, depth, epoch, view.pass);
			if (timing)
				globals::profiler->EndPass();
			if (lastError != S_OK || !culling.UsedDepth()) {
				++noDepth;
				status = "depth unavailable at dispatch";
				return;
			}
			if (onlyCounts) {
				auto* countsBuffer = culling.HiddenCounts(epoch, view.pass);
				if (!countsBuffer) {
					status = "missing packet counts";
					return;
				}
				readback.Issue(context, countsBuffer, epoch, packets.size());
			} else {
				if (timing)
					globals::profiler->BeginPass(mode == IndexMode::NativeSpan ? "LabLOD::Span" : "LabLOD::Compact");
				const bool accepted = indices->PrepareVisible(context, view, masks, culling);
				if (timing)
					globals::profiler->EndPass();
				if (!accepted) {
					status = "view authorization failed";
					return;
				}
			}
			++prepared;
			ready = view;
			if (inspect)
				progress.Mark(context);
			status = "ready";
			expected = { frame.viewport.x + frame.viewport.subpixelX, frame.viewport.y + frame.viewport.subpixelY,
				frame.viewport.width, frame.viewport.height, frame.viewport.minDepth, frame.viewport.maxDepth };
			if (inspect && !onlyCounts && !sample.epoch)
				IssueSample(context);
		} catch (...) {
			ready = {};
			failed = true;
			status = "allocation or shader failure";
		}

		bool TryReadHidden(ID3D11DeviceContext* context, uint64_t epoch, HiddenMask& hidden, D3D11_VIEWPORT& viewport) noexcept
		{
			if (!early || !counting || !Native() || !ready.pass || ready.epoch != epoch || backend != IndexMode::NativeSpan ||
			    !readback.TryRead(context, epoch, packets, leafCounts, hidden))
				return false;
			viewport = expected;
			return true;
		}

		bool Draw(ID3D11DeviceContext* context, uint64_t epoch, uint32_t slot, uint32_t count) noexcept
		{
			if (!indices || !ready.pass || ready.epoch != epoch || slot >= bySlot.size() || bySlot[slot] == missing)
				return false;
			D3D11_VIEWPORT viewport{};
			UINT n = 1;
			context->RSGetViewports(&n, &viewport);
			if (n != 1 || std::memcmp(&viewport, &expected, sizeof(expected))) {
				++mismatchedViewport;
				return false;
			}
			const auto i = bySlot[slot];
			if (inspect)
				progress.BeforeDraw(context);
			if (!indices->TryDrawPrepared(context, ready, i, count, 0, 0))
				return false;
			if (sample.epoch == epoch)
				++sample.submissions[i];
			++bindings;
			return true;
		}

		Json Report() const
		{
			return {
				{ "countOnly", counting }, { "countBytes", counting ? leafCounts.size() * sizeof(uint32_t) : 0 },
				{ "indirectPrepared", !!indices },
				{ "status", status }, { "error", lastError }, { "packets", packets.size() }, { "members", members }, { "native", Native() ? native->Size() : 0 },
				{ "attempts", attempts }, { "prepared", prepared }, { "bindings", bindings }, { "noDepth", noDepth },
				{ "viewportMismatch", mismatchedViewport }, { "builds", builds }, { "unpaired", unpaired }, { "empty", empty },
				{ "readback", readback.Report() },
				{ "progress", { { "issued", progress.issued }, { "tested", progress.tested }, { "available", progress.available },
					{ "readyAtFirst", progress.atFirst }, { "polls", progress.polls }, { "drawsAfterSignal", progress.after },
					{ "errors", progress.errors } } },
				{ "sample", { { "epoch", sample.epoch }, { "complete", sample.complete }, { "invalid", sample.invalid },
					{ "draws", sample.calls }, { "beforeTriangles", sample.before }, { "afterTriangles", sample.after },
					{ "reduced", sample.reduced }, { "zero", sample.zero } } }
			};
		}
	};
}
