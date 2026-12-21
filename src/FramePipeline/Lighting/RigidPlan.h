#pragma once

#include "FramePipeline/RenderProxy.h"
#include "WorldPack/Pack.h"

#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace FramePipeline::Lighting
{
	inline constexpr Word kMaxRows = 256;
	using Transform = std::array<Word, 13>;
	using PackedRows = std::array<Word, 24>;

	[[nodiscard]] inline bool ValidStamp(const SceneGeneration& stamp) noexcept
	{
		return stamp.frame && stamp.scene && stamp.device;
	}

	struct Pose
	{
		Transform current{}, previous{};
		Translation origin{}, previousOrigin{};
		Word mxcsr{};
		bool useCurrentForPrevious{};

		[[nodiscard]] bool Pack(PackedRows& output) const noexcept
		{
			// The copied normal-or-zero inputs are independent of engine lifetime.
			const auto ordinary = [](const auto& words) {
				for (const auto word : words) {
					const auto absolute = word & 0x7fffffffu;
					if (absolute && (absolute < 0x00800000u || absolute >= 0x7f800000u))
						return false;
				}
				return true;
			};
			if ((mxcsr & 0x1f80u) != 0x1f80u || mxcsr & ~0xffffu ||
				!ordinary(current) || !ordinary(previous) || !ordinary(origin) || !ordinary(previousOrigin))
				return false;

			struct RestoreControl
			{
				unsigned previous;
				~RestoreControl() { _mm_setcsr(previous); }
			} restore{ _mm_getcsr() };
			_mm_setcsr(mxcsr);
			std::array<float, 24> rows;
			const auto currentOrigin = std::bit_cast<std::array<float, 3>>(origin);
			const auto oldOrigin = std::bit_cast<std::array<float, 3>>(previousOrigin);
			if (!SetupGeometryPack::TryPack(rows.data(), current.data(), currentOrigin.data()) ||
				!SetupGeometryPack::TryPack(rows.data() + 12, (useCurrentForPrevious ? current : previous).data(), oldOrigin.data()))
				return false;
			const auto packed = std::bit_cast<PackedRows>(rows);
			if (!ordinary(packed))
				return false;
			output = packed;
			return true;
		}

		friend bool operator==(const Pose&, const Pose&) = default;
	};

	/** @brief Optional proof of the same resident source, supplied by its current owner. */
	struct ResidentKey
	{
		Residency::SourceKey source;
		Serial arena{}, version{};
		Word positionBase{}, vertexCount{};
		friend bool operator==(const ResidentKey&, const ResidentKey&) = default;
	};

	/** @brief Numeric COM identity tokens identify objects, with no assertion about buffer contents. */
	struct Geometry
	{
		Serial vb{}, ib{}, layout{}, vertexDesc{};
		Word stride{}, indexCount{}, firstIndex{};
		ResidentKey resident;

		[[nodiscard]] bool Valid() const noexcept
		{
			return vb && ib && layout && vertexDesc && stride && indexCount >= 3 && indexCount % 3 == 0;
		}
		friend bool operator==(const Geometry&, const Geometry&) = default;
	};

	/** @brief Default native material values and four effective PS binding slots. */
	struct Material
	{
		Serial vs{}, ps{};
		std::array<Serial, 4> textures{}, samplers{};
		std::array<Word, 18> scalarBits{};
		Word technique{}, rawTechnique{}, renderFlags{};
		Word lightCounts{};
		bool alphaTestRequest{};

		[[nodiscard]] bool Valid() const noexcept { return vs && ps; }
		[[nodiscard]] bool SameSource(const Material& other) const noexcept
		{
			return scalarBits == other.scalarBits && technique == other.technique && rawTechnique == other.rawTechnique &&
				renderFlags == other.renderFlags && lightCounts == other.lightCounts && alphaTestRequest == other.alphaTestRequest;
		}
		friend bool operator==(const Material&, const Material&) = default;
	};

	struct RigidRow
	{
		Pose pose;
		Geometry mesh;
		Material material;
		Word ordinal{};

		[[nodiscard]] bool Valid() const noexcept { return ordinal && mesh.Valid() && material.Valid(); }
		friend bool operator==(const RigidRow&, const RigidRow&) = default;
	};
	static_assert(std::is_trivially_copyable_v<RigidRow>);

	struct RigidSnapshot
	{
		SceneGeneration stamp;
		Word count{};
		std::array<RigidRow, kMaxRows> rows;

		void Begin(SceneGeneration value) noexcept { stamp = value; count = 0; }
		[[nodiscard]] bool Append(const RigidRow& row) noexcept
		{
			if (!row.Valid() || count >= rows.size() || (count && rows[count - 1].ordinal >= row.ordinal))
				return false;
			rows[count++] = row;
			return true;
		}
	};

	struct PreparedRow
	{
		RigidRow candidate;
		PackedRows world;
		Word materialRun{};
	};

	struct RigidPlan
	{
		SceneGeneration stamp;
		Word count{}, runs{}, rejected{};
		std::array<PreparedRow, kMaxRows> rows;

		/** @brief Look up a prior ordinal for a preliminary setup-side check. */
		[[nodiscard]] const PreparedRow* Find(SceneGeneration live, Word ordinal) const noexcept
		{
			if (!ValidStamp(stamp) || !ValidStamp(live) || live.frame - 1 != stamp.frame ||
				live.scene != stamp.scene || live.device != stamp.device || live.arena != stamp.arena || !ordinal)
				return nullptr;
			const auto end = rows.begin() + count;
			const auto it = std::lower_bound(rows.begin(), end, ordinal,
				[](const PreparedRow& item, Word key) { return item.candidate.ordinal < key; });
			return it != end && it->candidate.ordinal == ordinal ? &*it : nullptr;
		}

		/** @brief Match all captured facts at the final draw. */
		[[nodiscard]] const PreparedRow* Match(SceneGeneration live, const RigidRow& current) const noexcept
		{
			const auto* row = Find(live, current.ordinal);
			return row && current.Valid() && row->candidate == current ? row : nullptr;
		}
	};

	struct PrepareRigid
	{
		[[nodiscard]] bool operator()(const RigidSnapshot& input, RigidPlan& output,
			const std::atomic_bool& stop) const noexcept
		{
			output.stamp = input.stamp;
			output.count = output.runs = output.rejected = 0;
			if (!ValidStamp(input.stamp) || !input.count || input.count > input.rows.size())
				return false;

			for (Word i = 0; i < input.count; ++i) {
				if (stop.load(std::memory_order_relaxed))
					return false;
				const auto& row = input.rows[i];
				auto& result = output.rows[output.count];
				if ((i && row.ordinal <= input.rows[i - 1].ordinal) || !row.Valid())
					return false;
				if (!row.pose.Pack(result.world)) {
					++output.rejected;
					continue;
				}
				if (!output.count || row.ordinal - 1 != output.rows[output.count - 1].candidate.ordinal ||
					row.material != output.rows[output.count - 1].candidate.material)
					++output.runs;
				result.candidate = row;
				result.materialRun = output.runs;
				++output.count;
			}
			return output.count != 0;
		}
	};
}
