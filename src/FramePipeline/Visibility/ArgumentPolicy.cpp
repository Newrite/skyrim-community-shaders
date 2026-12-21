#include "ArgumentPolicy.h"

#include <cstring>

namespace FramePipeline::Visibility
{
	namespace
	{
		struct Command
		{
			Word indices, instances, start, base, firstInstance;
		};
		static_assert(sizeof(Command) == ScenePlan::kArgumentBytes);

		Command Read(std::span<const std::byte> bytes, Word i) noexcept
		{
			Command result;
			std::memcpy(&result, bytes.data() + i * sizeof(result), sizeof(result));
			return result;
		}
	}

	bool ArgumentPolicy::Capture(const ScenePlan& plan, const PageUpload& upload, ArgumentMode mode,
		Word focusOwner, Word effectiveFlags, SuffixKey suffix) noexcept
	{
		owners_ = packetCount_ = 0;
		suffix_.Reset();
		const auto& size = plan.size;
		if (mode != ArgumentMode::Compact && mode != ArgumentMode::NativePosition && mode != ArgumentMode::ResidentPosition)
			return false;
		if (!upload.AvailableFor(plan) || !size.instances || size.instances > kMaxInstances || focusOwner >= size.instances ||
			!upload.BoundsFor(plan)[focusOwner].count || (effectiveFlags & ~(Side | HierarchicalDepth)) ||
			!size.indices || size.indices > kMaxIndices)
			return false;

		const auto& liveBounds = upload.BoundsFor(plan);
		Word resident{}, plannedIndices{};
		for (Word i = 0; i < size.instances; ++i) {
			const auto& expected = plan.bounds[i];
			const auto& live = liveBounds[i];
			if (!expected.count || expected.count % 3 || expected.count > kMaxMeshIndices ||
				expected.count > size.indices - plannedIndices ||
				(live.count && (live.count != expected.count || live.first != expected.first)) || (!live.count && live.first))
				return false;
			rows_[i] = { expected.count, live.count, live.first };
			resident += live.count != 0;
			plannedIndices += expected.count;
		}
		if (resident != upload.available || size.indices != plannedIndices)
			return false;

		if (mode == ArgumentMode::Compact) {
			if (!size.packets || size.packets > size.instances)
				return false;
			Word nextOwner{}, nextIndex{};
			for (Word i = 0; i < size.packets; ++i) {
				const auto& packet = plan.packets[i];
				if (packet.first != nextOwner || !packet.count || packet.count > kPacketWidth ||
					packet.count > size.instances - nextOwner || packet.start != nextIndex)
					return false;
				Word capacity{};
				for (Word owner = nextOwner; owner < nextOwner + packet.count; ++owner)
					capacity += rows_[owner].plannedCount;
				if (packet.capacity != capacity)
					return false;
				packets_[i] = packet;
				nextOwner += packet.count;
				nextIndex += capacity;
			}
			if (nextOwner != size.instances || nextIndex != size.indices)
				return false;
			packetCount_ = size.packets;
		}
		owners_ = size.instances;
		focus_ = focusOwner;
		flags_ = effectiveFlags;
		mode_ = mode;
		if (suffix.token) {
			if (mode != ArgumentMode::Compact || !IsSuffixSelection(suffix.flags, effectiveFlags) ||
			    !suffix_.Begin(suffix, owners_))
				return false;
			for (Word i = 0; i < owners_; ++i) {
				const auto representative = plan.Find(plan.rows[i]);
				if (representative != i) {
					suffix_.Ambiguous(i);
					suffix_.Ambiguous(representative);
				}
			}
		}
		return true;
	}

	Word ArgumentPolicy::ArgumentBytes() const noexcept
	{
		return (owners_ + packetCount_) * ScenePlan::kArgumentBytes;
	}

	bool ArgumentPolicy::Inspect(std::span<const std::byte> bytes, ArgumentTotals& result) const noexcept
	{
		result = {};
		if (!owners_ || bytes.size() < ArgumentBytes())
			return false;
		ArgumentTotals observed;
		observed.suffix = suffix_.StartResult();
		observed.plannedOwners = owners_;
		observed.focusOwner = focus_;
		observed.focusPlanned = rows_[focus_].plannedCount;
		observed.focusResident = rows_[focus_].liveCount;
		const auto tally = [&](Word i, Word retained) {
			const auto& row = rows_[i];
			observed.plannedIndices += row.plannedCount;
			observed.residentOwners += row.liveCount != 0;
			observed.residentIndices += row.liveCount;
			observed.retainedOwners += retained != 0;
			observed.retainedIndices += retained;
			if (observed.suffix.sealed)
				suffix_.RowResult(observed.suffix, i, row.liveCount, retained);
			if (focus_ == i)
				observed.focusRetained = retained;
		};

		if (mode_ == ArgumentMode::Compact) {
			for (Word packet = 0; packet < packetCount_; ++packet) {
				const auto& range = packets_[packet];
				Word resident{}, retained{};
				for (Word i = range.first; i < range.first + range.count; ++i) {
					const auto command = Read(bytes, i);
					const auto live = rows_[i].liveCount;
					if ((command.indices != live && (command.indices || !flags_)) || command.instances != 1 ||
						command.start != range.start + retained || command.base || command.firstInstance) {
						result.failingCommand = i;
						return false;
					}
					retained += command.indices;
					resident += live;
					tally(i, command.indices);
				}
				const auto command = Read(bytes, owners_ + packet);
				if (command.indices != retained || command.instances != 1 || command.start != range.start ||
					command.base || command.firstInstance) {
					result.failingCommand = owners_ + packet;
					return false;
				}
				++observed.checkedPackets;
				observed.residentPackets += resident != 0;
				observed.retainedPackets += retained != 0;
				observed.culledPackets += resident && !retained;
			}
		} else {
			for (Word i = 0; i < owners_; ++i) {
				const auto command = Read(bytes, i);
				const auto& row = rows_[i];
				const Word start = mode_ == ArgumentMode::NativePosition ? 0u : row.liveFirst;
				if (command.indices != row.liveCount || command.instances > Word(row.liveCount != 0) ||
					(!flags_ && command.instances != Word(row.liveCount != 0)) || command.start != start ||
					command.base || command.firstInstance != i) {
					result.failingCommand = i;
					return false;
				}
				tally(i, command.indices * command.instances);
			}
		}
		result = observed;
		return true;
	}
}
