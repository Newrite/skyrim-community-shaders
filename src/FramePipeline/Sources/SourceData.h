#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace FramePipeline::Sources
{
	inline constexpr std::size_t MaxMeshBytes = 512 * 1024;
	inline constexpr std::size_t MaxSourceBytes = 128 * 1024 * 1024;
	inline constexpr std::size_t MaxSources = 8192;
	inline constexpr std::uint32_t R16UInt = 57;
	inline constexpr std::uint32_t XYZBytes = 12;

	struct SourceId
	{
		std::uint64_t deviceEpoch{};
		std::uint64_t serial{};
		explicit operator bool() const noexcept { return deviceEpoch && serial; }
		friend bool operator==(const SourceId&, const SourceId&) = default;
	};

	struct Mesh
	{
		std::uint64_t descriptor{};
		std::uint32_t vertexCount{};
		std::uint32_t indexCount{};

		constexpr std::uint32_t Stride() const noexcept { return (descriptor & 15u) * 4u; }
		constexpr std::size_t VertexBytes() const noexcept { return std::size_t{ vertexCount } * Stride(); }
		constexpr std::size_t IndexBytes() const noexcept { return std::size_t{ indexCount } * 2u; }
		constexpr std::size_t Bytes() const noexcept { return VertexBytes() + IndexBytes(); }
		constexpr bool Valid() const noexcept
		{
			// The pinned native POSITION0 element is FLOAT4 at byte zero. The
			// descriptor nibble supplies multiples of four up to 60 bytes.
			return (descriptor & (std::uint64_t{ 1 } << 44)) && Stride() >= 16 &&
				vertexCount >= 3 && vertexCount <= 65535 &&
				indexCount >= 3 && indexCount <= 3u * 65535 && indexCount % 3 == 0 &&
				Bytes() <= MaxMeshBytes;
		}
		friend bool operator==(const Mesh&, const Mesh&) = default;
	};

	inline bool IndicesFit(std::span<const std::byte> bytes, Mesh mesh) noexcept
	{
		if (!mesh.Valid() || bytes.size() != mesh.IndexBytes())
			return false;
		for (std::size_t at = 0; at < bytes.size(); at += 2) {
			const auto index = std::to_integer<std::uint32_t>(bytes[at]) |
				(std::to_integer<std::uint32_t>(bytes[at + 1]) << 8);
			if (index >= mesh.vertexCount)
				return false;
		}
		return true;
	}

	struct StaticSource
	{
		SourceId id;
		Mesh mesh;
		std::vector<std::byte> vertices;
		std::vector<std::byte> indices;
		// Native stride stays in mesh for the original live draw witness.
		bool compactPositions{};
		std::uint32_t PayloadStride() const noexcept { return compactPositions ? XYZBytes : mesh.Stride(); }
		std::size_t PayloadVertexBytes() const noexcept { return std::size_t{ mesh.vertexCount } * PayloadStride(); }
	};

	// Identities only. The caller must take them from the live native owner
	// and exact IA bindings under the certified immediate-context draw guard.
	struct DrawWitness
	{
		const void* renderer{};
		const void* vb{};
		const void* ib{};
		std::uint64_t descriptor{};
		std::uint32_t stride{};
		std::uint32_t indexCount{};
		std::uint32_t firstIndex{};
		std::int32_t baseVertex{};
		std::uint32_t vbOffset{};
		std::uint32_t ibOffset{};
		std::uint32_t indexFormat{};
	};

	inline bool MatchesWholeShape(const DrawWitness& draw, Mesh mesh) noexcept
	{
		return draw.descriptor == mesh.descriptor && draw.stride == mesh.Stride() &&
			draw.indexCount == mesh.indexCount && draw.indexFormat == R16UInt &&
			!draw.firstIndex && !draw.baseVertex && !draw.vbOffset && !draw.ibOffset;
	}
}
