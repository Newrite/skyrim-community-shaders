#pragma once

#include "Geometry.h"

#include <cassert>
#include <map>
#include <optional>
#include <stdexcept>

namespace FramePipeline::Residency
{
	enum class QueueResult : std::uint8_t
	{
		Disabled, Source, Range, Resident, Pending, Queued, Busy, ScanBudget
	};

	struct Limits
	{
		Word positions{ 3u << 20 };
		Word indices{ 7u << 20 };
		Word entries{ 4096 };
		Word sourceScansPerFrame{ 16 };
		Word maxMeshIndices{ 12288 };
		Word evictionAttempts{ 8 };
		std::size_t sourceBytesPerFrame{ 2u << 20 };
		std::size_t uploadBytesPerFrame{ 2u << 20 };
		IndexStorage indexStorage{ IndexStorage::Structured32 };
		bool backgroundPreparation{};

		[[nodiscard]] constexpr std::size_t IndexUploadBytes(Word count) const noexcept
		{
			const auto r32 = indexStorage == IndexStorage::Typed16 ? 0u : std::size_t{ count } * sizeof(Word);
			const auto r16 = indexStorage == IndexStorage::Structured32 ? 0u :
				std::size_t{ IndexStorageCount(count, indexStorage) } * sizeof(std::uint16_t);
			return r32 + r16;
		}

		[[nodiscard]] constexpr bool Valid() const noexcept
		{
			const auto bytes = std::uint64_t{ positions } * sizeof(Position) + IndexUploadBytes(indices);
			return positions >= 1 && indices >= 3 && bytes <= (128u << 20) &&
			       (indexStorage == IndexStorage::Structured32 ||
			        ((indexStorage == IndexStorage::Replica16 || indexStorage == IndexStorage::Typed16) && indices % 2u == 0)) &&
			       entries && entries <= 4096 && sourceScansPerFrame && sourceScansPerFrame <= 128 &&
			       maxMeshIndices >= 3 && maxMeshIndices <= 3u * 65535 && evictionAttempts <= 32 &&
			       sourceBytesPerFrame && sourceBytesPerFrame <= (16u << 20) &&
			       uploadBytesPerFrame && uploadBytesPerFrame <= (16u << 20);
		}
	};

	struct Budget
	{
		std::uint64_t frame{};
		Word scans{};
		std::size_t inputBytes{}, uploadBytes{};

		[[nodiscard]] bool Begin(std::uint64_t id) noexcept
		{
			if (!id || id < frame)
				return false;
			if (id != frame)
				*this = { id, 0, 0, 0 };
			return true;
		}

		[[nodiscard]] bool Scan(const Limits& caps, std::size_t bytes) noexcept
		{
			if (!frame || !bytes || scans >= caps.sourceScansPerFrame || bytes > caps.sourceBytesPerFrame - inputBytes)
				return false;
			++scans;
			inputBytes += bytes;
			return true;
		}

		[[nodiscard]] bool CanUpload(const Limits& caps, std::size_t bytes) const noexcept
		{
			return frame && bytes && bytes <= caps.uploadBytesPerFrame - uploadBytes;
		}
	};

	struct Range
	{
		Word first{}, count{};
		[[nodiscard]] Word End() const noexcept { return first + count; }
	};

	/// First-fit arena. Free intervals remain sorted and coalesced.
	class Ranges
	{
	public:
		Ranges(Word capacity, Word maxEntries)
		{
			free.reserve(static_cast<std::size_t>(maxEntries) + 1);
			free.push_back({ 0, capacity });
		}

		[[nodiscard]] std::optional<Range> Take(Word count) noexcept
		{
			for (auto it = free.begin(); it != free.end(); ++it) {
				if (it->count < count)
					continue;
				Range taken{ it->first, count };
				it->first += count;
				it->count -= count;
				if (it->count == 0)
					free.erase(it);
				return taken;
			}
			return std::nullopt;
		}

		void Give(Range r) noexcept
		{
			auto next = std::lower_bound(free.begin(), free.end(), r.first,
				[](Range item, Word first) { return item.first < first; });
			assert(r.count && (next == free.end() || r.End() <= next->first));
			if (next != free.begin()) {
				auto prev = next - 1;
				assert(prev->End() <= r.first);
				if (prev->End() == r.first) {
					prev->count += r.count;
					if (next != free.end() && prev->End() == next->first) {
						prev->count += next->count;
						free.erase(next);
					}
					return;
				}
			}
			if (next != free.end() && r.End() == next->first) {
				next->first = r.first;
				next->count += r.count;
			} else {
				assert(free.size() < free.capacity());
				free.insert(next, r);
			}
		}

	private:
		std::vector<Range> free;
	};

	struct Inventory
	{
		std::size_t active{}, retired{};
		std::uint64_t completed{}, lastRecorded{}, evictions{}, reclaims{};
	};

	class Book
	{
	public:
		Book(std::uint64_t deviceEpoch, std::uint64_t arenaId, const Limits& caps) :
			epoch(deviceEpoch), arena(arenaId), limits(caps), pos(caps.positions, caps.entries),
			idx(caps.indices, caps.entries), records(caps.entries)
		{
			assert(epoch && arena && limits.Valid());
			freeSlots.reserve(limits.entries);
			retired.reserve(limits.entries);
			for (Word i = limits.entries; i > 0; --i)
				freeSlots.push_back(i - 1);
		}

		Book(const Book&) = delete;
		Book& operator=(const Book&) = delete;

		/// Lookup shares no native identity and performs no GPU work.
		[[nodiscard]] std::optional<Slice> Lookup(SourceKey key) const noexcept
		{
			if (const auto it = active.find(key); it != active.end())
				return records[it->second].slice;
			return std::nullopt;
		}

		[[nodiscard]] const Mesh* SourceMesh(SourceKey key) const noexcept
		{
			const auto it = active.find(key);
			return it == active.end() ? nullptr : &records[it->second].mesh;
		}

		[[nodiscard]] bool Validate(const Slice& slice) const noexcept
		{
			const auto it = active.find(slice.source);
			return slice && it != active.end() && records[it->second].slice == slice;
		}

		[[nodiscard]] bool SerialAllowed(std::uint64_t serial) const noexcept
		{
			return serial > completed && serial >= lastRecorded;
		}

		/// Mark an upload or consumer before recording commands into the ordered stream.
		[[nodiscard]] bool Touch(const Slice& slice, std::uint64_t serial) noexcept
		{
			const auto it = active.find(slice.source);
			if (!SerialAllowed(serial) || it == active.end() || records[it->second].slice != slice)
				return false;
			records[it->second].lastUse = serial;
			lastRecorded = serial;
			return true;
		}

		/// Reserve both arenas and the current submission lease before any upload.
		[[nodiscard]] std::optional<Slice> Add(SourceKey key, const Mesh& mesh, const Canonical& data,
			std::uint64_t serial)
		{
			if (!key || key.deviceEpoch != epoch || !SerialAllowed(serial) || !mesh.Valid() ||
				active.contains(key) || !nextVersion || data.positions.empty() ||
				data.positions.size() > std::min(mesh.vertexCount, limits.positions) ||
				data.bound.count != mesh.indexCount || data.indices.size() != mesh.indexCount ||
				mesh.indexCount > std::min(limits.indices, limits.maxMeshIndices))
				return std::nullopt;
			const auto count = static_cast<Word>(data.positions.size());
			const auto indexCount = IndexStorageCount(mesh.indexCount, limits.indexStorage);
			for (Word evictions = 0;; ++evictions) {
				if (!freeSlots.empty()) {
					if (const auto position = pos.Take(count)) {
						if (const auto index = idx.Take(indexCount)) {
							return Publish(key, mesh, *position, *index, data.bound, serial);
						}
						pos.Give(*position);
					}
				}
				if (evictions == limits.evictionAttempts || !EvictOne())
					return std::nullopt;
			}
		}

		/// Remove lookup authority immediately and quarantine the range through its last use.
		void Invalidate(SourceKey key) noexcept
		{
			if (const auto it = active.find(key); it != active.end())
				Retire(it);
		}

		void InvalidateAll() noexcept
		{
			while (!active.empty())
				Retire(active.begin());
		}

		/// Advance only to a completion proven by the same immediate-context event stream.
		[[nodiscard]] bool Reclaim(std::uint64_t serial) noexcept
		{
			if (!serial || serial < completed)
				return false;
			completed = serial;
			std::erase_if(retired, [&](Word slot) {
				if (records[slot].lastUse > completed)
					return false;
				Recycle(slot);
				return true;
			});
			return true;
		}

		[[nodiscard]] Inventory Status() const noexcept
		{
			return { active.size(), retired.size(), completed, lastRecorded, evictionCount, reclaimCount };
		}

	private:
		struct Record
		{
			Slice slice;
			Mesh mesh;
			std::uint64_t lastUse{};
		};
		struct KeyLess
		{
			[[nodiscard]] bool operator()(const SourceKey& a, const SourceKey& b) const noexcept
			{
				return a.deviceEpoch != b.deviceEpoch ? a.deviceEpoch < b.deviceEpoch : a.serial < b.serial;
			}
		};
		using Active = std::map<SourceKey, Word, KeyLess>;

		[[nodiscard]] Slice Publish(SourceKey key, const Mesh& mesh, Range position, Range index, Bound bound,
			std::uint64_t serial)
		{
			const Word slot = freeSlots.back();
			try {
				const auto inserted = active.emplace(key, slot).second;
				if (!inserted)
					throw std::logic_error("duplicate atlas source key");
			} catch (...) {
				pos.Give(position);
				idx.Give(index);
				throw;
			}
			bound.first = index.first;
			const Slice slice{ key, arena, nextVersion++, position.first, position.count, bound };
			freeSlots.pop_back();
			records[slot] = { slice, mesh, serial };
			lastRecorded = serial;
			return slice;
		}

		void Recycle(Word slot) noexcept
		{
			const auto& slice = records[slot].slice;
			pos.Give({ slice.positionBase, slice.vertexCount });
			idx.Give({ slice.bound.first, IndexStorageCount(slice.bound.count, limits.indexStorage) });
			records[slot] = {};
			freeSlots.push_back(slot);
			++reclaimCount;
		}

		void Retire(Active::iterator it) noexcept
		{
			const auto slot = it->second;
			active.erase(it);
			if (records[slot].lastUse <= completed)
				Recycle(slot);
			else
				retired.push_back(slot);
		}

		[[nodiscard]] bool EvictOne() noexcept
		{
			auto victim = active.end();
			for (auto it = active.begin(); it != active.end(); ++it) {
				const auto& candidate = records[it->second];
				if (candidate.lastUse > completed)
					continue;
				if (victim == active.end()) {
					victim = it;
					continue;
				}
				const auto& current = records[victim->second];
				if (candidate.lastUse < current.lastUse ||
					(candidate.lastUse == current.lastUse && candidate.slice.version < current.slice.version))
					victim = it;
			}
			if (victim == active.end())
				return false;
			Retire(victim);
			++evictionCount;
			return true;
		}

		const std::uint64_t epoch, arena;
		const Limits limits;
		Ranges pos, idx;
		std::vector<Record> records;
		std::vector<Word> freeSlots, retired;
		Active active;
		std::uint64_t completed{}, lastRecorded{}, nextVersion{ 1 }, evictionCount{}, reclaimCount{};
	};
}
