#pragma once

// Included by Hooks.cpp only. This opt-in experiment reorders whole triangles
// once, during a verified BSTriShape load. No work on the draw path itself.
#include "LabTriangleOrder.h"
#include <bcrypt.h>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <memory>
#include <span>
#include <unordered_map>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

namespace LabTriangleOrder
{
	namespace upload
	{
		using Digest = std::array<uint8_t, 32>;
		struct Entry
		{
			uint32_t slot;
			uint16_t triangles;
			uint16_t vertices;
			uint32_t stride;
			Digest vertex;
			Digest index;
		};
		static_assert(sizeof(Entry) == 76);
		struct Rule
		{
			Entry info;
			std::vector<uint16_t> order;
		};
		struct Plan
		{
			std::vector<Rule> rules;
			std::unordered_multimap<UINT, size_t> byVertexBytes;
			std::unordered_multimap<UINT, size_t> byIndexBytes;
			bool apply{};
		};
		struct Scope
		{
			const Rule* vertex{};
			uint32_t vertexCalls{}, indexCalls{};
		};

		std::unique_ptr<const Plan> plan;
		thread_local Scope* scope{};
		std::atomic<uint64_t> loads{}, vertexCalls{}, indexCalls{}, outside{}, vertexData{}, indexData{}, vertexHits{},
			indexHits{}, pairs{}, changes{}, triangles{}, errors{}, markerFailures{};

		bool Hash(const void* data, ULONG bytes, Digest& result) noexcept
		{
			// Use the SDK baseline targeted by this project, including pre-Win10
			// headers without the pseudo-handles and the one-shot API.
			BCRYPT_ALG_HANDLE provider{};
			if (BCryptOpenAlgorithmProvider(&provider, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
				return false;
			BCRYPT_HASH_HANDLE hash{};
			bool ok = false;
			if (BCryptCreateHash(provider, &hash, nullptr, 0, nullptr, 0, 0) >= 0) {
				ok = BCryptHashData(hash, const_cast<PUCHAR>(static_cast<const UCHAR*>(data)), bytes, 0) >= 0 &&
				     BCryptFinishHash(hash, result.data(), static_cast<ULONG>(result.size()), 0) >= 0;
				BCryptDestroyHash(hash);
			}
			BCryptCloseAlgorithmProvider(provider, 0);
			return ok;
		}

		struct LoadShape
		{
			static void thunk(RE::BSTriShape* shape, RE::NiStream& stream)
			{
				Scope local{};
				auto* previous = std::exchange(scope, &local);
				const SKSE::stl::scope_exit restore([previous]() noexcept { scope = previous; });
				++loads;
				func(shape, stream);
			}
			static inline REL::Relocation<decltype(thunk)> func;
		};

		std::unique_ptr<Plan> ReadPlan(std::ifstream& file)
		{
			struct Header
			{
				char magic[8];
				uint32_t rules;
				uint32_t bytes;
				Digest checksum;
			};
			static_assert(sizeof(Header) == 48);
			Header h{};
			if (!file.read(reinterpret_cast<char*>(&h), sizeof(h)) || std::memcmp(h.magic, "CSORDER1", 8) ||
			    !h.rules || h.rules > 4096 || h.bytes > 16u * 1024u * 1024u || h.bytes < h.rules * sizeof(Entry))
				return {};
			std::vector<char> raw(h.bytes);
			Digest sum{};
			if (!file.read(raw.data(), h.bytes) || file.peek() != std::char_traits<char>::eof() ||
			    !Hash(raw.data(), h.bytes, sum) || sum != h.checksum)
				return {};
			auto result = std::make_unique<Plan>();
			result->rules.reserve(h.rules);
			size_t pos = 0;
			for (uint32_t slot = 1; slot <= h.rules; ++slot) {
				if (raw.size() - pos < sizeof(Entry))
					return {};
				auto& rule = result->rules.emplace_back();
				auto& e = rule.info;
				std::memcpy(&e, raw.data() + pos, sizeof(e));
				pos += sizeof(e);
				const size_t size = sizeof(uint16_t) * e.triangles;
				if (e.slot != slot || e.triangles < 256 || e.vertices < 3 || (e.stride != 28 && e.stride != 32) ||
				    raw.size() - pos < size)
					return {};
				rule.order.resize(e.triangles);
				std::memcpy(rule.order.data(), raw.data() + pos, size);
				pos += size;
				std::vector<uint8_t> seen(e.triangles);
				for (const auto i : rule.order)
					if (i >= e.triangles || seen[i]++)
						return {};
				result->byVertexBytes.emplace(e.stride * e.vertices, slot - 1);
				result->byIndexBytes.emplace(6u * e.triangles, slot - 1);
			}
			if (pos != raw.size())
				return {};
			std::ifstream enable(R"(Data\SKSE\Plugins\CommunityShaders\TriangleOrder.enable)", std::ios::binary);
			char word[5]{};
			result->apply = enable.read(word, 5) && !std::memcmp(word, "apply", 5) &&
			                enable.peek() == std::char_traits<char>::eof();
			return result;
		}

		// Different vertices can share an index stream. Require an authenticated
		// pair in this shape's own load, never an address from a previous call.
		const Rule* Locate(UINT width, const void* bytes, bool vertex) noexcept
		{
			const auto& lookup = vertex ? plan->byVertexBytes : plan->byIndexBytes;
			const Rule* match{};
			for (uint32_t extra = 0; extra < 16 && extra < width; extra += vertex ? 4u : 2u) {
				const auto [begin, end] = lookup.equal_range(width - extra);
				if (begin == end)
					continue;
				Digest value{};
				if (!Hash(bytes, width - extra, value))
					return nullptr;
				for (auto i = begin; i != end; ++i) {
					const auto& rule = plan->rules[i->second];
					if (value != (vertex ? rule.info.vertex : rule.info.index))
						continue;
					if (match)
						return nullptr;
					match = &rule;
				}
			}
			return match;
		}
	}

	struct Creation
	{
		std::vector<uint8_t> bytes;
		D3D11_SUBRESOURCE_DATA copy{};
		Marker marker{};

		const D3D11_SUBRESOURCE_DATA* Prepare(const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* src) noexcept try
		{
			using namespace upload;
			if (!plan || !d)
				return src;
			const bool vb = d->BindFlags == D3D11_BIND_VERTEX_BUFFER;
			if (!vb && d->BindFlags != D3D11_BIND_INDEX_BUFFER)
				return src;
			if (!scope) {
				++outside;
				return src;
			}
			auto& local = *scope;
			if (vb) {
				++vertexCalls;
				++local.vertexCalls;
				local.vertex = nullptr;
			} else {
				++indexCalls;
				++local.indexCalls;
			}
			if (!src || !src->pSysMem || d->CPUAccessFlags || d->MiscFlags ||
			    (d->Usage != D3D11_USAGE_IMMUTABLE && d->Usage != D3D11_USAGE_DEFAULT))
				return src;
			if (vb) {
				++vertexData;
				if (local.vertexCalls == 1 && !local.indexCalls) {
					local.vertex = Locate(d->ByteWidth, src->pSysMem, true);
					if (local.vertex)
						++vertexHits;
				}
				return src;
			}
			++indexData;
			const auto* rule = Locate(d->ByteWidth, src->pSysMem, false);
			if (!rule)
				return src;
			++indexHits;
			if (local.indexCalls != 1 || local.vertexCalls != 1 || local.vertex != rule)
				return src;
			++pairs;
			marker = { rule->info.slot, rule->info.triangles, 0 };
			if (!plan->apply)
				return src;
			const auto* input = static_cast<const uint8_t*>(src->pSysMem);
			bytes.assign(input, input + d->ByteWidth);
			for (size_t t = 0; t < rule->order.size(); ++t)
				std::memcpy(bytes.data() + t * 6, input + rule->order[t] * 6, 6);
			copy = *src;
			copy.pSysMem = bytes.data();
			marker.applied = 1;
			return &copy;
		} catch (...) {
			++upload::errors;
			marker = {};
			return src;
		}

		void Created(ID3D11Buffer* buffer) const noexcept
		{
			if (!marker.slot || !buffer)
				return;
			if (marker.applied) {
				++upload::changes;
				upload::triangles += marker.triangles;
			}
			if (FAILED(buffer->SetPrivateData(key, sizeof(marker), &marker)))
				++upload::markerFailures;
		}
	};

	bool Install()
	{
		using namespace upload;
		if (plan)
			return true;
		if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
			return false;
		try {
			std::ifstream input(R"(Data\SKSE\Plugins\CommunityShaders\TriangleOrder.bin)", std::ios::binary);
			if (!input)
				return false;
			plan = ReadPlan(input);
		} catch (...) {
			++errors;
		}
		if (!plan) {
			logger::warn("[TriangleOrder] invalid plan, unchanged geometry");
			return false;
		}
		stl::write_vfunc<0x18, LoadShape>(RE::VTABLE_BSTriShape[0]);
		logger::info("[TriangleOrder] installed for {} immutable triangle permutations, apply={}", plan->rules.size(), plan->apply);
		return true;
	}

	nlohmann::json Report()
	{
		using namespace upload;
		if (!plan)
			return nullptr;
		return {
			{ "rules", plan->rules.size() }, { "apply", plan->apply }, { "loads", loads.load() },
			{ "outside", outside.load() }, { "vertexCalls", vertexCalls.load() }, { "indexCalls", indexCalls.load() },
			{ "vertexData", vertexData.load() }, { "indexData", indexData.load() },
			{ "vertexHits", vertexHits.load() }, { "indexHits", indexHits.load() }, { "pairs", pairs.load() },
			{ "changes", changes.load() }, { "triangles", triangles.load() },
			{ "errors", errors.load() }, { "markerFailures", markerFailures.load() }
		};
	}
}
