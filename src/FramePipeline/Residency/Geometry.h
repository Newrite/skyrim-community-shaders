#pragma once

#include "FramePipeline/Sources/SourceData.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <utility>
#include <vector>

namespace FramePipeline::Residency
{
	using Word = std::uint32_t;
	using Position = std::array<float, 3>;
	using SourceKey = Sources::SourceId;
	using Mesh = Sources::Mesh;
	inline constexpr Word kChunkIndices = 128;
	inline constexpr Word kLocalIndexBits = 16;
	inline constexpr std::uint64_t kPositionFlag = std::uint64_t{ 1 } << 44;
	static_assert(std::endian::native == std::endian::little && sizeof(Position) == 12);

	struct SourcePayload
	{
		SourceKey key;
		Mesh mesh;
		std::span<const std::byte> vertices;
		std::span<const std::byte> indices;
		bool compactPositions{};
		[[nodiscard]] Word PayloadStride() const noexcept { return compactPositions ? Sources::XYZBytes : mesh.Stride(); }

		[[nodiscard]] bool Valid() const noexcept
		{
			return key && mesh.Valid() && vertices.size() == std::size_t{ mesh.vertexCount } * PayloadStride() && indices.size() == mesh.IndexBytes();
		}

		/// The caller retains the immutable source snapshot until Admit returns.
		[[nodiscard]] static SourcePayload From(const Sources::StaticSource& source) noexcept
		{
			return { source.id, source.mesh, source.vertices, source.indices, source.compactPositions };
		}
	};

	// Identical to the atlas selector's StructuredBuffer<Bound> at t0.
	struct Bound
	{
		Position low{};
		Word count{};
		Position high{};
		Word first{};
		friend bool operator==(const Bound&, const Bound&) = default;
	};
	static_assert(sizeof(Bound) == 32 && offsetof(Bound, count) == 12 && offsetof(Bound, first) == 28);

	struct Slice
	{
		SourceKey source;
		std::uint64_t arena{}, version{};
		Word positionBase{}, vertexCount{};
		Bound bound;
		[[nodiscard]] explicit operator bool() const noexcept { return arena && version; }
		friend bool operator==(const Slice&, const Slice&) = default;
	};

	struct Canonical
	{
		std::vector<Position> positions;
		std::vector<Word> indices;
		Bound bound;

		[[nodiscard]] std::size_t Bytes() const noexcept
		{
			return positions.size() * sizeof(Position) + indices.size() * sizeof(Word);
		}
	};

	enum class IndexStorage : std::uint8_t
	{
		Structured32, Replica16, Typed16
	};

	// Each resident R16 slice starts and ends on a DWORD boundary. The last
	// halfword of an odd-count span is padding and is outside every draw.
	[[nodiscard]] constexpr Word IndexStorageCount(Word count, IndexStorage storage) noexcept
	{
		return count + (storage == IndexStorage::Structured32 ? 0u : count % 2u);
	}

	[[nodiscard]] inline bool BuildResidentIndex16(const Canonical& data, std::vector<std::uint16_t>& result)
	{
		if (!data.bound.count || data.indices.size() != data.bound.count ||
			data.positions.empty() || data.positions.size() > 65535)
			return false;
		result.resize(IndexStorageCount(data.bound.count, IndexStorage::Typed16));
		for (std::size_t i = 0; i < data.indices.size(); ++i) {
			const auto index = data.indices[i];
			if (index >= data.positions.size())
				return false;
			result[i] = static_cast<std::uint16_t>(index);
		}
		if (result.size() != data.indices.size())
			result.back() = 0;
		return true;
	}

	enum class Decode
	{
		Ready, Shape, IndexRange, Position
	};

	[[nodiscard]] inline bool OrdinaryFloat(float v) noexcept
	{
		const auto bits = std::bit_cast<Word>(v) & 0x7fffffffu;
		return bits == 0 || (bits >= 0x00800000u && bits < 0x7f800000u);
	}

	/// Copy each referenced POSITION.xyz as exact bytes and preserve native R16 index order.
	/// The caller proves the SE physical layout: POSITION0 float4, slot 0, byte offset 0.
	[[nodiscard]] inline Decode BuildCanonical(const SourcePayload& input, Canonical& result)
	{
		result = {};
		if (!input.Valid())
			return Decode::Shape;
		const auto& mesh = input.mesh;
		constexpr Word absent = ~Word{};
		std::vector<Word> remap(mesh.vertexCount, absent);
		Canonical next;
		next.positions.reserve(std::min(mesh.vertexCount, mesh.indexCount));
		next.indices.reserve(mesh.indexCount);
		next.bound.count = mesh.indexCount;
		for (Word i = 0; i < mesh.indexCount; ++i) {
			std::uint16_t index{};
			std::memcpy(&index, input.indices.data() + std::size_t{ i } * sizeof(index), sizeof(index));
			if (index >= mesh.vertexCount)
				return Decode::IndexRange;
			auto& mapped = remap[index];
			if (mapped == absent) {
				Position p;
				std::memcpy(&p, input.vertices.data() + std::size_t{ index } * input.PayloadStride(), sizeof(p));
				if (!std::ranges::all_of(p, OrdinaryFloat))
					return Decode::Position;
				mapped = static_cast<Word>(next.positions.size());
				if (mapped == 0)
					next.bound.low = next.bound.high = p;
				else {
					for (std::size_t axis = 0; axis < p.size(); ++axis) {
						next.bound.low[axis] = std::min(next.bound.low[axis], p[axis]);
						next.bound.high[axis] = std::max(next.bound.high[axis], p[axis]);
					}
				}
				next.positions.push_back(p);
			}
			next.indices.push_back(mapped);
		}
		result = std::move(next);
		return Decode::Ready;
	}
}
