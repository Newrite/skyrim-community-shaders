#pragma once

#include "RigidPlan.h"

#include <chrono>

namespace FramePipeline::Lighting::Child
{
	inline constexpr Word kCapacity = 512;
	inline constexpr Word kTableSize = 2 * kCapacity;
	inline constexpr Word kMaxProbe = 16;
	inline constexpr Word kDuplicate = kCapacity + 1;
	static_assert((kTableSize & (kTableSize - 1)) == 0);

	// Frame numbers are from the existing Lighting physical frame stamp. Lane 0
	// (child 8) precedes lane 1 (child 1) in the verified native function.
	[[nodiscard]] constexpr Serial Ticket(Serial frame, Word lane) noexcept { return frame * 2 + lane; }

	[[nodiscard]] inline Serial Now() noexcept
	{
		return static_cast<Serial>(std::chrono::duration_cast<std::chrono::nanoseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count());
	}

	struct Key
	{
		Serial vb{}, ib{}, vertexDesc{};
		Word technique{}, rawTechnique{}, renderFlags{};
		friend bool operator==(const Key&, const Key&) = default;
	};

	[[nodiscard]] inline Key Of(const RigidRow& row) noexcept
	{
		return { row.mesh.vb, row.mesh.ib, row.mesh.vertexDesc, row.material.technique,
			row.material.rawTechnique, row.material.renderFlags };
	}

	[[nodiscard]] inline Word Home(const Key& key) noexcept
	{
		const auto mixed = key.vb * 0x9E3779B185EBCA87ull ^ std::rotl(key.ib, 17) ^ std::rotl(key.vertexDesc, 29) ^
			(static_cast<Serial>(key.technique) << 32 | key.rawTechnique) ^ key.renderFlags;
		return static_cast<Word>(mixed ^ mixed >> 32) & (kTableSize - 1);
	}

	struct Snapshot
	{
		SceneGeneration stamp;
		Serial sealedAt{};
		Word lane{}, count{};
		std::array<RigidRow, kCapacity> rows;

		void Begin(SceneGeneration value, Word child) noexcept { stamp = value; lane = child; count = 0; sealedAt = 0; }

		[[nodiscard]] bool Append(const RigidRow& row) noexcept
		{
			if (count == rows.size() || !row.Valid() || (count && rows[count - 1].ordinal >= row.ordinal))
				return false;
			rows[count++] = row;
			return true;
		}
	};
	static_assert(std::is_trivially_copyable_v<Snapshot>);

	struct Entry
	{
		Key key;
		Word index{};  // 0 empty, kDuplicate ambiguous, otherwise row index plus one
	};

	struct Plan
	{
		SceneGeneration stamp;
		Serial sealedAt{}, preparedAt{}, finishedAt{};
		Word lane{}, count{}, ambiguous{}, dropped{}, invalidPose{};
		std::array<Entry, kTableSize> entries;
		std::array<PreparedRow, kCapacity> rows;

		[[nodiscard]] bool Current(SceneGeneration live, Word child) const noexcept
		{
			return ValidStamp(stamp) && ValidStamp(live) && child == lane && live.frame - 1 == stamp.frame &&
				live.scene == stamp.scene && live.device == stamp.device && live.arena == stamp.arena;
		}

		[[nodiscard]] const PreparedRow* Find(Key key) const noexcept
		{
			if (!key.vb || !key.ib)
				return nullptr;
			const auto home = Home(key);
			for (Word i = 0; i < kMaxProbe; ++i) {
				const auto& entry = entries[(home + i) & (kTableSize - 1)];
				if (!entry.index)
					break;
				if (entry.key == key)
					return entry.index == kDuplicate ? nullptr : &rows[entry.index - 1];
			}
			return nullptr;
		}
	};

	struct Prepare
	{
		[[nodiscard]] bool operator()(const Snapshot& input, Plan& output, const std::atomic_bool& stop) const noexcept
		{
			if (!ValidStamp(input.stamp) || input.lane > 1 || !input.count || input.count > input.rows.size())
				return false;
			output.stamp = input.stamp;
			output.sealedAt = input.sealedAt;
			output.preparedAt = Now();
			output.lane = input.lane;
			output.count = output.ambiguous = output.dropped = output.invalidPose = 0;
			output.entries.fill({});
			for (Word i = 0; i < input.count; ++i) {
				const auto& row = input.rows[i];
				if (stop.load(std::memory_order_relaxed) || !row.Valid() ||
					(i && input.rows[i - 1].ordinal >= row.ordinal))
					return false;
				const auto key = Of(row);
				const auto home = Home(key);
				Entry* empty{};
				for (Word probe = 0; probe < kMaxProbe; ++probe) {
					auto& entry = output.entries[(home + probe) & (kTableSize - 1)];
					if (!entry.index || entry.key == key) {
						empty = &entry;
						break;
					}
				}
				if (!empty) {
					++output.dropped;
					continue;
				}
				if (empty->index) {
					if (empty->index != kDuplicate) {
						empty->index = kDuplicate;
						++output.ambiguous;
					}
					continue;
				}
				auto& prepared = output.rows[output.count];
				if (!row.pose.Pack(prepared.world)) {
					// Reserve this identity as unusable even if a later row with the
					// same key happens to have a packable pose.
					*empty = { key, kDuplicate };
					++output.invalidPose;
					continue;
				}
				prepared.candidate = row;
				*empty = { key, ++output.count };
			}
			output.finishedAt = Now();
			return output.count != 0;
		}
	};

	[[nodiscard]] inline bool Exact(const PreparedRow& earlier, const RigidRow& actual) noexcept
	{
		return actual.Valid() && earlier.candidate.pose == actual.pose && earlier.candidate.mesh == actual.mesh &&
			earlier.candidate.material == actual.material;
	}
}
