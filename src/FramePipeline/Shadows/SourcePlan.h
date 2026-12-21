#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace FramePipeline::Shadows
{
	struct SourcePlanStats
	{
		const char* status{};
		uint64_t jobs{};
		uint64_t incompatibleJobs{};
		uint64_t scopedCalls{};
		uint64_t graphMisses{};
		uint64_t extendedGraphFallbacks{};
		uint64_t radiusFallbacks{};
		uint64_t controlFallbacks{};
		uint64_t compared{};
		uint64_t mismatches{};
		uint64_t applied{};
		uint64_t ownershipLosses{};
		std::array<uint64_t, 7> activePlanePopulations{};
	};

	std::size_t ReserveSourcePlan() noexcept;
	bool SourcePlanRequested() noexcept;
	void InstallSourcePlan();
	void PublishSourceFrame(bool eligible) noexcept;
	SourcePlanStats SnapshotSourcePlan() noexcept;
}
