#pragma once

#include "MeshReuse.h"

#include <atomic>

namespace FramePipeline::DetachedUtility
{
	struct Row
	{
		SourcePin source;
		Residency::Bound actual;
		DetachedScene::Transform absoluteWorld;
		std::array<std::uint32_t, 19> capturedWords;
		std::uint32_t ordinal;
	};

	struct Capture
	{
		DetachedScene::Cut cut;
		bool reuseMeshes{};
		std::array<Row, MaxRows> rows{};
		std::size_t count{}, capped{}, denied{};

		template <class Proxy>
		void Add(const SourcePin& source, const Proxy& proxy) noexcept
		{
			if (count == rows.size()) {
				++capped;
				return;
			}
			if (!cut || !source || source->id != proxy.slice.source ||
			    source->id.deviceEpoch != cut.world.session || !proxy.ordinal) {
				++denied;
				return;
			}
			auto& row = rows[count++];
			row.source = source;
			row.actual = proxy.slice.bound;
			row.actual.first = 0;
			row.ordinal = proxy.ordinal;
			std::copy_n(proxy.world.begin(), row.absoluteWorld.size(), row.absoluteWorld.begin());
			std::copy(proxy.world.begin(), proxy.world.end(), row.capturedWords.begin());
			std::copy(proxy.origin.begin(), proxy.origin.end(), row.capturedWords.begin() + proxy.world.size());
			for (std::size_t axis = 0; axis < proxy.absolute.size(); ++axis)
				row.absoluteWorld[axis * 4 + 3] = proxy.absolute[axis];
		}
	};

	struct Result
	{
		DetachedScene::Scene::Pin scene;
		MeshCatalog::Pin meshes;
		std::size_t reusedAssets{}, reusedBytes{}, reusedVertices{}, reusedIndices{};
		std::size_t sampled{}, capped{}, denied{}, assets{}, bytes{}, copiedBytes{}, vertices{}, indices{}, matches{}, mismatches{},
			budgetRejected{}, invalidSources{};
		bool failed{};
	};

	// Pure worker consumer. The source pin has CPU bytes only. The output owns a separate byte copy.
	inline Result Build(const Capture& capture, const std::atomic_bool& stop, MeshReuse* reuse = nullptr) noexcept
	{
		struct Asset
		{
			Sources::SourceId id;
			DetachedScene::Payload::Pin bytes;
			Residency::Bound bound{};
			FrozenMesh::Pin frozen;
			SourcePin source;
			bool catalogued{};
		};
		Result result;
		result.sampled = capture.count;
		result.capped = capture.capped;
		result.denied = capture.denied;
		try {
			MeshReuse::Sample next;
			std::shared_ptr<MeshCatalog> catalog;
			if (reuse)
				catalog = std::make_shared<MeshCatalog>();
			std::size_t chargedBytes{};
			DetachedScene::Builder builder(capture.cut, MaxBytes);
			std::array<Asset, MaxRows> assets{};
			std::size_t distinct{};
			for (std::size_t i = 0; i < capture.count; ++i) {
				if (stop.load(std::memory_order_relaxed))
					return {};
				const auto& row = capture.rows[i];
				const auto& source = *row.source;
				auto end = assets.begin() + distinct;
				auto asset = std::find_if(assets.begin(), end, [&](const Asset& a) { return a.id == source.id; });
				const DetachedScene::Asset key{ source.id.serial, source.id.deviceEpoch };
				if (asset == end) {
					++distinct;
					asset->id = source.id;
					if (reuse)
						asset->source = row.source;
					const auto native = Residency::SourcePayload::From(source);
					if (!native.Valid()) {
						++result.invalidSources;
						continue;
					}
					const auto size = native.vertices.size() + native.indices.size();
					if (size > MaxBytes - chargedBytes) {
						++result.budgetRejected;
						continue;
					}
					if (reuse)
						asset->frozen = reuse->Find(capture.cut, row.source, key);
					if (asset->frozen) {
						const auto& frozen = *asset->frozen;
						asset->bytes = frozen.payload;
						asset->bound = frozen.canonical.bound;
						++result.reusedAssets;
						result.reusedBytes += size;
						result.reusedVertices += frozen.canonical.positions.size();
						result.reusedIndices += frozen.canonical.indices.size();
						result.vertices += frozen.canonical.positions.size();
						result.indices += frozen.canonical.indices.size();
						chargedBytes += size;
					} else {
						auto owned = DetachedScene::Payload::Copy(key, native.vertices, native.indices);
						if (!owned) {
							++result.invalidSources;
							continue;
						}
						result.copiedBytes += size;
						chargedBytes += size;
						const auto bytes = owned->Bytes();
						const Residency::SourcePayload input{ source.id, source.mesh, bytes.first(native.vertices.size()),
							bytes.subspan(native.vertices.size()), native.compactPositions };
						Residency::Canonical canonical;
						if (Residency::BuildCanonical(input, canonical) != Residency::Decode::Ready) {
							++result.invalidSources;
							continue;
						}
						asset->bytes = std::move(owned);
						asset->bound = canonical.bound;
						result.vertices += canonical.positions.size();
						result.indices += canonical.indices.size();
						if (reuse)
							asset->frozen = std::make_shared<const FrozenMesh>(FrozenMesh{
								asset->bytes, source.mesh, source.compactPositions, std::move(canonical)
							});
					}
					++result.assets;
					result.bytes += size;
				} else if (reuse && (asset->source.get() != row.source.get() ||
				           asset->source.owner_before(row.source) || row.source.owner_before(asset->source))) {
					++result.denied;
					continue;
				}
				if (!asset->bytes)
					continue;
				if (asset->bound != row.actual) {
					++result.mismatches;
					continue;
				}
				const DetachedScene::Witness witness{
					capture.cut, DetachedScene::Owner::Local(capture.cut, row.ordinal), key, row.ordinal
				};
				if (!builder.Add(witness, witness, asset->bytes, row.absoluteWorld, row.capturedWords))
					continue;
				++result.matches;
				if (catalog && !asset->catalogued) {
					asset->catalogued = true;
					catalog->Add(asset->frozen);
					next.Keep(row.source, asset->frozen);
				}
			}
			if (result.matches)
				result.scene = builder.Seal(capture.cut, true, false);
			if (reuse && !stop.load(std::memory_order_relaxed)) {
				if (result.scene && result.scene->NamedRows())
					result.meshes = std::move(catalog);
				else
					next = {};
				reuse->Publish(capture.cut, std::move(next));
			}
		} catch (...) {
			result.failed = true;
		}
		return result;
	}

	struct Report
	{
		bool enabled{}, meshReuseEnabled{};
		std::uint64_t reusedAssets{}, reusedBytes{}, reusedVertices{}, reusedIndices{};
		std::uint64_t allocationFailures{}, acquiredJobs{}, acquiredScenes{}, lastFrame{}, rows{};
		std::uint64_t sampled{}, capped{}, denied{}, assets{}, bytes{}, copiedBytes{}, vertices{}, indices{}, matches{}, mismatches{},
			budgetRejected{}, invalidSources{}, failed{};

		void Acquire(const Result& result, DetachedScene::Cut expected) noexcept
		{
			++acquiredJobs;
			sampled += result.sampled;
			capped += result.capped;
			denied += result.denied;
			assets += result.assets;
			bytes += result.bytes;
			copiedBytes += result.copiedBytes;
			reusedAssets += result.reusedAssets;
			reusedBytes += result.reusedBytes;
			reusedVertices += result.reusedVertices;
			reusedIndices += result.reusedIndices;
			vertices += result.vertices;
			indices += result.indices;
			matches += result.matches;
			mismatches += result.mismatches;
			budgetRejected += result.budgetRejected;
			invalidSources += result.invalidSources;
			failed += result.failed;
			if (result.scene && result.scene->Key() == expected && !result.scene->Complete()) {
				++acquiredScenes;
				lastFrame = expected.contentFrame;
				rows += result.scene->NamedRows();
			}
		}
	};
}
