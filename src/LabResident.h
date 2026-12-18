#pragma once

#include "LabCulling.h"
#include "LabIndirect.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <nlohmann/json.hpp>
#include <unordered_map>
#include <wrl/client.h>

namespace LabIndirect
{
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
		std::vector<ResidentPacket> packets;
		std::vector<Buffer> keepAlive;
		struct Identity
		{
			Buffer vertex;
			RE::NiTransform transform;
			uint32_t packet, count;
		};
		std::unordered_map<const RE::BSGeometry*, Identity> native;
		std::array<uint32_t, 4096> bySlot{};
		std::vector<uint64_t> masks;
		std::vector<uint32_t> counts;
		std::vector<uint32_t> compactStarts;
		std::unique_ptr<PersistentIndices> indices;
		LabCulling::Culling culling;
		ViewToken ready{};
		D3D11_VIEWPORT expected{};
		IndexMode backend{};
		uint64_t nextPass{};
		bool initialized{}, failed{}, inspect{};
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
					draws.push_back({ member.count, total, 0, id, 1 });
					sizes.push_back(member.count);
					total += member.count;
				}
				groups.push_back({ combined });
				sources.push_back({ packet.indices, std::span<const uint32_t>(sizes).subspan(first) });
				counts.push_back(total);
				compactStarts.push_back(atlas);
				atlas += (total + 1u) & ~1u;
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
			native.clear();
			keepAlive.clear();
			indices.reset();
			bySlot.fill(missing);
			members = 0;
			sample = {};
			failed = false;
		}

		void Publish(std::vector<ResidentPacket>&& ordered, bool nativeBuffers)
		{
			Clear();
			keepAlive.reserve(ordered.size());
			for (const auto& packet : ordered) {
				if (packet.slot >= bySlot.size() || bySlot[packet.slot] != missing ||
					!packet.geometry || !packet.indices || packet.members.size() < 2 || packet.members.size() > 63) {
					Clear();
					status = "invalid resident mapping";
					return;
				}
				bySlot[packet.slot] = static_cast<uint32_t>(keepAlive.size());
				if (nativeBuffers) {
					const auto* render = packet.geometry->GetGeometryRuntimeData().rendererData;
					const auto& last = packet.members.back();
					if (!render || !render->vertexBuffer || !render->indexBuffer || REX::W32::AsReal(render->indexBuffer) != packet.indices ||
					    !native.emplace(packet.geometry, Identity{ Buffer(REX::W32::AsReal(render->vertexBuffer)),
					                                       packet.geometry->world, bySlot[packet.slot], last.first + last.count }).second) {
						Clear();
						status = "invalid native geometry";
						return;
					}
				}
				members += static_cast<uint32_t>(packet.members.size());
				keepAlive.emplace_back(packet.indices);
			}
			packets = std::move(ordered);
			masks.resize(packets.size());
		}

		bool Native() const noexcept { return !native.empty(); }

		// Native BTOs never enter the replacement list. The immediate draw
		// must still bind the exact IB, VB, transform and full original range.
		bool LookupNative(const RE::BSGeometry* geometry, uint32_t& slot, uint32_t& count) const noexcept
		{
			auto it = native.find(geometry);
			if (it == native.end())
				return false;
			const auto& id = it->second;
			const auto& packet = packets[id.packet];
			const auto* render = geometry->GetGeometryRuntimeData().rendererData;
			if (!render || !render->vertexBuffer || !render->indexBuffer ||
				REX::W32::AsReal(render->vertexBuffer) != id.vertex.Get() || REX::W32::AsReal(render->indexBuffer) != packet.indices ||
				std::memcmp(&geometry->world, &id.transform, sizeof(id.transform)))
				return false;
			slot = packet.slot;
			count = id.count;
			return true;
		}

		void Start(bool proof)
		{
			failed = false;
			status = "waiting";
			attempts = prepared = bindings = noDepth = mismatchedViewport = builds = unpaired = empty = 0;
			lastError = 0;
			sample = {};
			inspect = proof;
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
			if (!indices || backend != mode) {
				if (!Build(context, mode)) {
					failed = true;
					return;
				}
			}
			PollSample(context);
			if (failed)
				return;
			uint32_t active = 0;
			for (size_t i = 0; i < packets.size(); ++i) {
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
			lastError = culling.Execute(context, frame, depth, epoch, view.pass);
			if (lastError != S_OK || !culling.UsedDepth()) {
				++noDepth;
				status = "depth unavailable at dispatch";
				return;
			}
			if (!indices->PrepareVisible(context, view, masks, culling)) {
				status = "view authorization failed";
				return;
			}
			++prepared;
			ready = view;
			status = "ready";
			expected = { frame.viewport.x + frame.viewport.subpixelX, frame.viewport.y + frame.viewport.subpixelY,
				frame.viewport.width, frame.viewport.height, frame.viewport.minDepth, frame.viewport.maxDepth };
			if (inspect && !sample.epoch)
				IssueSample(context);
		} catch (...) {
			ready = {};
			failed = true;
			status = "allocation or shader failure";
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
				{ "status", status }, { "error", lastError }, { "packets", packets.size() }, { "members", members }, { "native", native.size() },
				{ "attempts", attempts }, { "prepared", prepared }, { "bindings", bindings }, { "noDepth", noDepth },
				{ "viewportMismatch", mismatchedViewport }, { "builds", builds }, { "unpaired", unpaired }, { "empty", empty },
				{ "sample", { { "epoch", sample.epoch }, { "complete", sample.complete }, { "invalid", sample.invalid },
					{ "draws", sample.calls }, { "beforeTriangles", sample.before }, { "afterTriangles", sample.after },
					{ "reduced", sample.reduced }, { "zero", sample.zero } } }
			};
		}
	};
}
