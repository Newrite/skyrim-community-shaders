#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace FramePipeline::Shadows
{
	struct CasterLaneStats
	{
		uint64_t gathers{};
		uint64_t prunableCalls{};
		uint64_t captured{};
		uint64_t captureDrops{};
		uint64_t submitted{};
		uint64_t ready{};
		uint64_t certificates{};
		uint64_t candidates{};
		uint64_t exactRejects{};
		uint64_t appliedRejects{};
	};

	struct CasterPlanStats
	{
		const char* status{};
		uint64_t frames{};
		uint64_t invalidations{};
		uint64_t ownershipLosses{};
		std::array<CasterLaneStats, 4> lanes{};
	};

	std::size_t ReserveCasterPlan() noexcept;
	bool CasterPlanRequested() noexcept;
	void InstallCasterPlan();
	void ShutdownCasterPlan() noexcept;
	void PublishCasterFrame(uint64_t frameSerial, uint64_t worldEpoch, bool eligible) noexcept;
	CasterPlanStats SnapshotCasterPlan() noexcept;
}
