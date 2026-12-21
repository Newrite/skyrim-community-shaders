#pragma once

#include "Command.h"
#include "UtilityTrial/UtilityOracle.h"

namespace FramePipeline::Parity
{
	using utility_oracle::Lease;
	using utility_oracle::Phase;
	using utility_oracle::Reason;
	using utility_oracle::Report;
	using utility_oracle::Ticket;

	class Probe
	{
	public:
		[[nodiscard]] bool Arm(ID3D11DeviceContext* context, const Ticket& ticket) noexcept { return probe.Arm(context, ticket); }

		// Hold the native DrawGuard throughout. Keep the candidate's ticket live through the event seal.
		// The callback acquires and verifies its own graphics binding guard whenever it issues GpuPage::Draw.
		[[nodiscard]] bool TryCompare(ID3D11DeviceContext1* context, UINT count, const Lease& lease,
			const Candidate& candidate) noexcept { return probe.TryComparePage(context, count, lease, &candidate); }
		[[nodiscard]] bool TryComparePacket(ID3D11DeviceContext1* context, UINT finalCount, const Lease& lease,
			const PacketComparison& packet) noexcept { return probe.TryComparePage(context, finalCount, lease, nullptr, &packet); }

		void Poll(ID3D11DeviceContext* context, std::uint64_t successfulPresent, bool frameHeadroom = true) noexcept
		{
			probe.Poll(context, successfulPresent, frameHeadroom);
		}
		[[nodiscard]] bool CancelFencedFullPressure(ID3D11DeviceContext* context, std::uint64_t serial) noexcept
		{
			return probe.CancelFencedFullPressure(context, serial);
		}
		void ReleaseReusableFullTarget() noexcept { probe.ReleaseReusableFullTarget(); }
		void Cancel() noexcept { probe.Cancel(); }
		[[nodiscard]] const Report& Status() const noexcept { return probe.Status(); }

	private:
		utility_oracle::Probe probe;
	};
}
