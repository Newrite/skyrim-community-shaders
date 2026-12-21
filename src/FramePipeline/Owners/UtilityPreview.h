#pragma once

#include "BeforePair.h"
#include "FramePipeline/RenderProxy.h"

namespace RE
{
	class BSShader;
	class BSRenderPass;
}

namespace UtilityWorldCapture
{
	struct Pending;
}

namespace FramePipeline::Residency
{
	class Atlas;
}

namespace FramePipeline::Owners
{
	struct PreviewCounts
	{
		BeforeObserve::Counts before{};
		Word buckets{}, empty{}, denied{}, nested{}, clipped{}, slots{}, shape{}, source{}, knownResident{};
		Word setup{}, changed{}, matching{}, confirmed{}, unmatched{}, exactWorld{}, earlySource{}, lateSource{};
		Word earlyResident{}, lateResident{}, repeatedWorld{}, verifiedEdges{}, unresolved{};
		Word quietEntries{}, sameMaterialEdges{}, confirmedQuietEdges{};
		Word exactEarlyProxy{}, earlyProxyEdges{};
		Word iaOnlyDirty{}, iaOnlyEdges{};
		Word sameWorldBufferEdges{}, consecutiveWorldWrites{}, sameWorldAdjacentTrackedWrites{};
		Word layoutAliasEdges{}, materialBufferPresent{}, materialBufferAbsent{};
		Word sourceMeshMismatch{}, sourcePositionMissing{}, sourceStrideUnsupported{}, sourceCountsUnsupported{}, sourceMeshOversize{};
		Word sourceQualifiedMissing{}, sourceMissingWithin6144{}, sourceMissingWithin12288{};
		Word sourceMissingDistinct{}, sourceMissingDistinctClipped{};
		Word dropUnseen{}, dropShared{}, dropSingle{}, dropMesh{}, dropBuffers{}, dropUnavailable{};
	};

	struct PreviewReport
	{
		const SceneSnapshot* predictions{};
		PreviewCounts counts{};
		const char* status{};
		// Valid on the capture thread until the next BeginFrame.
		const BeforeObserve::TargetCounts* before202B{};
	};

	/** @brief Startup-only experiment marker and one bucket call reservation. */
	[[nodiscard]] bool Requested() noexcept;
	[[nodiscard]] std::size_t Reserve() noexcept;
	[[nodiscard]] bool Install() noexcept;

	/** @brief Called for a finite armed capture, on the same thread as the draw observer. */
	void BeginFrame(SceneGeneration generation, const Residency::Atlas* atlas, bool observeBefore) noexcept;
	/** @brief Ends capture. The provisional address-free rows remain valid until next BeginFrame. */
	[[nodiscard]] PreviewReport EndFrame() noexcept;
	/** @brief Observe after common native prep, before the saved Utility vslot 6 predecessor. */
	void Setup(const RE::BSShader* shader, const RE::BSRenderPass* pass,
		std::uint32_t renderFlags, const void* returnPC) noexcept;
	/** @brief Observe after original Utility vslot 7 returns. */
	void Restored(const RE::BSRenderPass* pass, const void* returnPC) noexcept;
	/** @brief Join the one caller-qualified native draw and return its bucket fence, or zero. */
	[[nodiscard]] Serial Confirm(const RenderProxy& proxy, const UtilityWorldCapture::Pending& native,
		Word* ownerOrdinal = nullptr) noexcept;
}
