#pragma once

#include "FramePipeline/PageUpload.h"
#include "UtilityVisibility.h"
#include "SuffixRows.h"

#include <span>

namespace FramePipeline::Visibility
{
	enum class ArgumentMode : Word { Compact, NativePosition, ResidentPosition };
	inline constexpr Word CompactArgumentBytes = 2 * kMaxInstances * ScenePlan::kArgumentBytes;
	inline constexpr Word ResidentArgumentBytes = kMaxInstances * ScenePlan::kArgumentBytes;

	struct ArgumentTotals
	{
		Word plannedOwners{}, residentOwners{}, retainedOwners{};
		Word plannedIndices{}, residentIndices{}, retainedIndices{};
		Word focusOwner{ kMissing }, focusPlanned{}, focusResident{}, focusRetained{};
		Word checkedPackets{}, residentPackets{}, retainedPackets{}, culledPackets{};
		Word failingCommand{ kMissing };
		SuffixTotals suffix;
	};

	class ArgumentPolicy
	{
	public:
		[[nodiscard]] bool Capture(const ScenePlan&, const PageUpload&, ArgumentMode, Word focusOwner, Word effectiveFlags,
			SuffixKey suffix = {}) noexcept;
		[[nodiscard]] bool TracksSuffix(SuffixKey key) const noexcept { return suffix_.Capturing(key); }
		void NoteSuffix(SuffixKey key, Word ordinal, Word index, Word indices) noexcept
		{
			if (index < owners_ && rows_[index].liveCount == indices)
				suffix_.Issued(key, ordinal, index, indices);
		}
		void CloseSuffix(SuffixKey key, bool valid, Word ordinal, Word start, Word total, Word examined) noexcept
		{
			suffix_.Close(key, valid, ordinal, start, total, examined);
		}
		[[nodiscard]] bool Inspect(std::span<const std::byte>, ArgumentTotals&) const noexcept;
		[[nodiscard]] Word ArgumentBytes() const noexcept;

	private:
		struct Owner
		{
			Word plannedCount, liveCount, liveFirst;
		};
		std::array<Owner, kMaxInstances> rows_;
		std::array<Packet, kMaxInstances> packets_;
		Word owners_{}, packetCount_{}, focus_{}, flags_{};
		ArgumentMode mode_{};
		SuffixRows<kMaxInstances> suffix_;
	};
}
