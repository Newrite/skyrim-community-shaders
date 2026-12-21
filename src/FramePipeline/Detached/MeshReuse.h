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
			for (std::size_t i = 0; i < count_; ++i)
				if (rows_[i]->payload->Key() == key)
					return rows_[i];
			return {};
		}

		void Add(FrozenMesh::Pin mesh) noexcept
		{
			if (mesh && count_ < rows_.size())
				rows_[count_++] = std::move(mesh);
		}

	private:
		std::array<FrozenMesh::Pin, MaxRows> rows_{};
		std::size_t count_{};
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
			std::array<Entry, MaxRows> rows_{};
			std::size_t count_{};

		public:
			void Keep(const SourcePin& source, FrozenMesh::Pin mesh) noexcept
			{
				if (mesh && count_ < rows_.size())
					rows_[count_++] = { source, std::move(mesh) };
			}
		};

		[[nodiscard]] FrozenMesh::Pin Find(DetachedScene::Cut cut, const SourcePin& source,
			DetachedScene::Asset key) const noexcept
		{
			if (!cut || !previous_ || cut.world != previous_.world || cut.producerSerial != previous_.producerSerial ||
			    cut.contentFrame <= previous_.contentFrame || cut.contentFrame - previous_.contentFrame != 1)
				return {};
			for (std::size_t i = 0; i < sample_.count_; ++i) {
				const auto& row = sample_.rows_[i];
				const auto& mesh = *row.mesh;
				if (mesh.payload->Key() != key)
					continue;
				if (row.owner.owner_before(source) || source.owner_before(row.owner) || row.owner.lock().get() != source.get())
					return {};
				if (mesh.layout != source->mesh || mesh.compactPositions != source->compactPositions)
					return {};
				return row.mesh;
			}
			return {};
		}

		void Publish(DetachedScene::Cut cut, Sample&& sample) noexcept
		{
			previous_ = cut;
			sample_ = std::move(sample);
		}

	private:
		DetachedScene::Cut previous_;
		Sample sample_;
	};
}
