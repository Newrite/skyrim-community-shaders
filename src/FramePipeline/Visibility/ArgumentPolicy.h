#pragma once

#include "FramePipeline/PageUpload.h"
#include "UtilityVisibility.h"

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
	};

	class ArgumentPolicy
	{
	public:
		[[nodiscard]] bool Capture(const ScenePlan&, const PageUpload&, ArgumentMode, Word focusOwner, Word effectiveFlags) noexcept;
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
	};
}
