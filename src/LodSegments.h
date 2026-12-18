#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace LodSegments
{
	inline constexpr uint32_t maxSegments = 16;

	struct Range
	{
		uint32_t firstIndex{}, triangles{};
	};

	struct Layout
	{
		std::array<Range, maxSegments> ranges{};
		uint32_t count{}, triangles{};

		[[nodiscard]] constexpr bool Valid() const noexcept
		{
			if (!count || count > ranges.size() || !triangles || triangles > 65535)
				return false;
			uint32_t offset = 0;
			for (uint32_t i = 0; i < count; ++i) {
				const auto& range = ranges[i];
				if (range.triangles && (range.firstIndex != offset * 3 || range.triangles > triangles - offset))
					return false;
				offset += range.triangles;
			}
			return offset == triangles;
		}
	};

	struct Record
	{
		uint32_t firstIndex{}, sourceTriangles{}, drawTriangles{};
		uint8_t requested{}, draw{};
	};

	enum class Result : uint8_t
	{
		Full,
		Partial,
		Dirty,
		Unavailable,
		LayoutMismatch,
		InvalidDraw,
		Count
	};

	struct Snapshot
	{
		Result result{ Result::Unavailable };
		uint16_t required{}, requested{}, emitted{};
		uint32_t triangles{};
		bool nonSegmented{};

		bool operator==(const Snapshot&) const = default;
	};

	[[nodiscard]] constexpr Snapshot Read(const Layout& layout, std::span<const Record> records,
		bool dirty, bool nonSegmented) noexcept
	{
		Snapshot snapshot;
		if (!layout.Valid() || records.size() != layout.count)
			return snapshot;

		snapshot.nonSegmented = nonSegmented;
		uint32_t end = 0;
		for (uint32_t i = 0; i < layout.count; ++i) {
			const auto& record = records[i];
			const auto& range = layout.ranges[i];
			const auto bit = static_cast<uint16_t>(1u << i);
			// The engine relocates empty records to the next active start while compacting.
			if (range.triangles)
				snapshot.required |= bit;
			if (record.requested)
				snapshot.requested |= bit;
			if (record.sourceTriangles != range.triangles ||
				(range.triangles && record.firstIndex != range.firstIndex) || record.requested > 1 || record.draw > 1) {
				snapshot.result = Result::LayoutMismatch;
				return snapshot;
			}
			if (!record.draw || (nonSegmented && i != 0))
				continue;
			snapshot.emitted |= bit;
			if (nonSegmented) {
				// The native non-segmented branch uses only the first output
				// flag, then draws the original shape's entire index buffer.
				snapshot.triangles = layout.triangles;
				continue;
			}
			if (!record.drawTriangles || record.firstIndex % 3 || record.firstIndex / 3 < end ||
				record.firstIndex / 3 > layout.triangles ||
				record.drawTriangles > layout.triangles - record.firstIndex / 3) {
				snapshot.result = Result::InvalidDraw;
				return snapshot;
			}
			end = record.firstIndex / 3 + record.drawTriangles;
			snapshot.triangles += record.drawTriangles;
		}
		// Treat any pending rebuild as unknown. Only one compact native draw counts
		// as full. Its observed length and valid bounds prove its start is zero.
		snapshot.result = dirty ? Result::Dirty :
			(snapshot.triangles == layout.triangles && (snapshot.emitted & (snapshot.emitted - 1u)) == 0 ?
				Result::Full : Result::Partial);
		return snapshot;
	}
}
