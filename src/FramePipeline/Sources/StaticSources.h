#pragma once

#include "SourceData.h"
#include "DropHistory.h"

#include <array>
#include <memory>

struct ID3D11Resource;
struct ID3D11InputLayout;

namespace UtilityQueryObserver
{
	class DrawGuard;
}

namespace FramePipeline::Sources
{
	using Snapshot = std::shared_ptr<const StaticSource>;

	inline constexpr std::array EnrollmentNames{
		"otherCaller", "beforeEpoch", "positionFlag", "stride", "meshCounts", "meshBytes",
		"factoryCode", "creationDevice", "nativeNull", "headerRead", "headerState", "mirrorRange",
		"vbIdentity", "vbDevice", "vbDescription", "ibIdentity", "ibDevice", "ibDescription",
		"reservation", "mirrorRead", "authorityAfterCopy", "indexPayload", "retiredBeforePublish", "allocation", "accepted"
	};

	struct Report
	{
		const char* status{};
		std::uint64_t epoch{}, eligibleCreates{}, rejectedCreates{}, published{}, retired{}, written{}, capped{}, aliases{};
		std::size_t entries{}, leasedBytes{}, leasedSources{};
		std::uint64_t byteCapped{}, countCapped{}, serialCapped{}, positionScratchMiss{};
		bool compactPositions{};
		std::array<std::uint64_t, EnrollmentNames.size()> enrollment{};
		bool wideStride{};
		std::size_t payloadLimit{};
	};

	struct LayoutReport
	{
		const char* status{};
		std::uint32_t inspected{}, positionFloat4{}, unsupported{}, conflicts{}, foreignTags{}, writeErrors{}, remaining{};
	};

	bool Requested() noexcept;
	bool Install() noexcept;
	Report Read() noexcept;
	[[nodiscard]] DropMatch RecentDrop(std::uintptr_t key, Mesh mesh) noexcept;
	Snapshot Acquire(const void* renderer, bool* negative = nullptr) noexcept;
	// CPU discovery only. A returned historical identity grants no live draw or upload authority.
	[[nodiscard]] SourceId IdentifyCpuDraw(const DrawWitness&) noexcept;
	[[nodiscard]] std::uint64_t CpuSourceEpoch() noexcept;
	bool ValidateDraw(const Snapshot&, const DrawWitness&, const UtilityQueryObserver::DrawGuard&) noexcept;
	constexpr std::size_t LayoutReserve() noexcept { return 64; }
	std::size_t TrampolineReserve() noexcept;
	bool LayoutMatches(ID3D11InputLayout*, const UtilityQueryObserver::DrawGuard&) noexcept;
	LayoutReport ReadLayout() noexcept;

	// Call before the existing Map write and Unmap forwarders. Invalidate
	// conservatively even if the operation eventually fails.
	void ObserveMapWrite(ID3D11Resource*) noexcept;
	void RevokeDevice() noexcept;
}
