#pragma once

#include "DetachedScene.h"
#include "FramePipeline/Residency/Geometry.h"

namespace FramePipeline::DetachedUtility
{
	inline constexpr std::size_t MaxRows = 24;
	inline constexpr std::size_t MaxBytes = 1u << 20;
	using SourcePin = std::shared_ptr<const Sources::StaticSource>;

	// No render object, graph identity, GPU slice, native pointer or current-pose state.
	struct FrozenMesh
	{
		using Pin = std::shared_ptr<const FrozenMesh>;
		DetachedScene::Payload::Pin payload;
		Sources::Mesh layout;
		bool compactPositions{};
		Residency::Canonical canonical;
	};

	class MeshCatalog
	{
	public:
		using Pin = std::shared_ptr<const MeshCatalog>;

		[[nodiscard]] FrozenMesh::Pin Find(DetachedScene::Asset key) const noexcept
		{
			const auto i = std::lower_bound(rows_.begin(), rows_.end(), key,
				[](const auto& mesh, DetachedScene::Asset value) { return mesh->payload->Key() < value; });
			return i != rows_.end() && (*i)->payload->Key() == key ? *i : FrozenMesh::Pin{};
		}

		void Reserve(std::size_t rows) { rows_.reserve(rows); }
		void Add(FrozenMesh::Pin mesh) { rows_.push_back(std::move(mesh)); }
		void Seal() noexcept
		{
			std::sort(rows_.begin(), rows_.end(), [](const auto& a, const auto& b) {
				return a->payload->Key() < b->payload->Key();
			});
		}

	private:
		std::vector<FrozenMesh::Pin> rows_;
	};

	// Only the existing single CPU publication worker owns this table.
	class MeshReuse
	{
		struct Entry
		{
			std::weak_ptr<const Sources::StaticSource> owner;
			FrozenMesh::Pin mesh;
		};

	public:
		class Sample
		{
			friend class MeshReuse;
			std::vector<Entry> rows_;

		public:
			void Reserve(std::size_t rows) { rows_.reserve(rows); }
			void Keep(const SourcePin& source, FrozenMesh::Pin mesh)
			{
				rows_.push_back({ source, std::move(mesh) });
			}
		};

		[[nodiscard]] FrozenMesh::Pin Find(DetachedScene::Cut cut, const SourcePin& source,
			DetachedScene::Asset key) const noexcept
		{
			if (!cut || !previous_ || cut.world != previous_.world || cut.producerSerial != previous_.producerSerial ||
			    cut.contentFrame <= previous_.contentFrame || cut.contentFrame - previous_.contentFrame != 1)
				return {};
			const auto row = std::lower_bound(sample_.rows_.begin(), sample_.rows_.end(), key,
				[](const Entry& entry, DetachedScene::Asset value) { return entry.mesh->payload->Key() < value; });
			if (row == sample_.rows_.end() || row->mesh->payload->Key() != key || row->owner.owner_before(source) ||
			    source.owner_before(row->owner) || row->owner.lock().get() != source.get() ||
			    row->mesh->layout != source->mesh || row->mesh->compactPositions != source->compactPositions)
				return {};
			return row->mesh;
		}

		void Publish(DetachedScene::Cut cut, Sample&& sample) noexcept
		{
			std::sort(sample.rows_.begin(), sample.rows_.end(), [](const Entry& a, const Entry& b) {
				return a.mesh->payload->Key() < b.mesh->payload->Key();
			});
			previous_ = cut;
			sample_ = std::move(sample);
		}

	private:
		DetachedScene::Cut previous_;
		Sample sample_;
	};
}
