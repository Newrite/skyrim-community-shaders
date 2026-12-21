#pragma once

#include "RenderProxy.h"
#include "Visibility/Hierarchy/Mode.h"
#include "Visibility/UtilityVisibility.h"

namespace FramePipeline
{
	enum class Mode : Word { Stock, Warm, Prepare, Verify, Pilot };
	enum class Cull : Word { None, Side, HiZ };
	enum class Path : Word { Tagged, Native, Resident };
	enum class Seal : Word { Depth, Present };
	enum class Packing : Word { Structured, Replica, Typed };
	inline constexpr std::array kModes{ "stock", "warm", "prepare", "verify", "pilot" };
	inline constexpr std::array kCull{ "none", "side", "hiz" };
	inline constexpr std::array kPaths{ "tagged", "native", "resident" };
	inline constexpr std::array kSeal{ "depth", "present" };
	inline constexpr std::array kPacking{ "structured", "replica", "typed" };

	struct Options
	{
		Mode mode{};
		Cull visibility{};
		Path path{};
		Seal seal{};
		Packing packing{};
		Visibility::Hierarchy::Mode hierarchy{};
		Word frames{ 120 }, scans{ 4096 }, indexLimit{ 6144 }, cursor{}, hizMinOrdinal{};
		Serial id{}, proof{}, expires{};
		bool background{ true }, readback{}, hoist{}, packet{}, preview{}, prefilter{ true }, hizSuffix{};

		/** A single-owner submission already has a current DrawIndexed receipt.
		 *  Whole-bucket discovery is only needed for group planning or an explicit census. */
		[[nodiscard]] bool UsesPreview() const noexcept
		{
			return mode == Mode::Stock || preview || packet || hierarchy != Visibility::Hierarchy::Mode::Off;
		}

		[[nodiscard]] Word RequiredSuffixFlags() const noexcept
		{
			if (!hizSuffix)
				return 0;
			if (visibility == Cull::Side)
				return Visibility::Side;
			return visibility == Cull::HiZ ? Visibility::Side | Visibility::HierarchicalDepth : 0;
		}

		[[nodiscard]] bool UsesGpu() const noexcept { return mode != Mode::Stock; }
		[[nodiscard]] bool CanDispatch() const noexcept { return mode >= Mode::Prepare; }
		[[nodiscard]] bool Valid() const noexcept
		{
			if (!id || !expires || !frames || frames > 1800 || !scans || scans > kMaxInstances ||
			    indexLimit < 3 || indexLimit > kMaxMeshIndices || cursor >= 9)
				return false;
			if (static_cast<Word>(mode) >= kModes.size() || static_cast<Word>(visibility) >= kCull.size() ||
			    static_cast<Word>(path) >= kPaths.size() || static_cast<Word>(seal) >= kSeal.size() ||
			    static_cast<Word>(packing) >= kPacking.size())
				return false;
			if ((mode == Mode::Pilot) != (proof != 0) || (path == Path::Resident && packing == Packing::Structured))
				return false;
			if (static_cast<Word>(hierarchy) >= Visibility::Hierarchy::names.size() ||
			    (hierarchy != Visibility::Hierarchy::Mode::Off &&
			     (mode != Mode::Prepare || path != Path::Tagged || visibility == Cull::None)))
				return false;
			// A cleared private crop has no matching preceding depth samples.
			return (!packet || (mode == Mode::Verify && path == Path::Tagged && visibility == Cull::None)) &&
			       (visibility != Cull::HiZ || mode == Mode::Prepare) &&
			       (!hizMinOrdinal || (hizMinOrdinal <= 8192 && mode == Mode::Prepare &&
			                          (visibility == Cull::HiZ || (visibility == Cull::Side && hizSuffix)))) &&
			       (!hizSuffix || (mode == Mode::Prepare && RequiredSuffixFlags() && path == Path::Tagged && readback &&
			                       hierarchy == Visibility::Hierarchy::Mode::Off)) &&
			       (!readback || mode == Mode::Prepare) && (!hoist || (CanDispatch() && visibility == Cull::None));
		}

		[[nodiscard]] bool SameResources(const Options& other) const noexcept
		{
			return packing == other.packing && indexLimit == other.indexLimit && background == other.background;
		}
		[[nodiscard]] bool SameVariant(const Options& other) const noexcept
		{
			return SameResources(other) && path == other.path && visibility == other.visibility &&
			       hoist == other.hoist && packet == other.packet && UsesPreview() == other.UsesPreview();
		}
	};

	/** @brief Rotate a bounded scan window over actual accepted world uploads. */
	struct Scan
	{
		Word start{}, total{}, examined{};
		Serial repeatedFrom{};
		[[nodiscard]] bool Admit(Word budget) noexcept
		{
			const Word ordinal = total++;
			if (ordinal < start || examined >= budget)
				return false;
			++examined;
			return true;
		}
		void Advance(Serial frame, bool complete) noexcept
		{
			if (complete && ((!examined && start) || (repeatedFrom && frame - 1 == repeatedFrom))) {
				start = examined && start + examined < total ? start + examined : 0;
				repeatedFrom = 0;
			} else {
				// Revisit a window on the next completed frame. A missing depth scope
				// cannot establish the immediately preceding plan.
				repeatedFrom = complete ? frame : 0;
			}
			total = examined = 0;
		}
	};

	struct Counts
	{
		Serial frames{}, depth{}, sealed{}, busy{}, drawEntries{}, records{}, rejected{}, scanned{};
		Serial guarded{}, authority{}, missingSource{}, filteredSource{}, unprovedSource{}, badSource{}, badLayout{}, unavailable{}, appended{};
		Serial workerHit{}, workerMiss{}, planned{}, grouped{}, collisions{}, stale{}, full{}, saturated{};
		Serial absent{}, changedWorld{}, matched{}, pageCalls{}, dispatched{}, uploadedBytes{}, rebased{};
		Serial noCull{}, side{}, hiz{}, pyramidBuilds{}, pyramidSkips{}, admissionDrops{}, proofMiss{};
		Serial projectedCrops{}, fallbackCrops{};
		Serial hizDeferredOwners{}, hizNoAttemptScopes{}, pyramidCopies{}, pyramidDispatches{};
		Serial visibilityResource{}, visibilityViewport{}, visibilitySamples{}, depthClipOff{};
		Serial depthBias{}, slopeBias{}, biasClamp{}, unsupportedDepthBias{};
		Serial privatePairs{}, passed{}, noCoverage{}, changedPixels{}, differentPixels{}, draws{}, original{};
		Serial restoreFailures{}, terminalSkipped{}, pageFailed{}, late{}, earlySlots{}, confirmed{}, earlyWorld{};
		Serial cpuCaptureTicks{}, cpuDispatchTicks{}, cpuSubmitTicks{}, cpuPublishTicks{};
		Serial waitingForMesh{}, warmAdmissions{}, workerQueueDrops{}, asyncRequests{}, seekWraps{};
		Serial hoistDispatch{}, hoistPrepared{}, hoistDraws{}, argumentCopies{}, argumentSkips{}, argumentResults{};
		Serial plannedOwners{}, residentOwners{}, retainedOwners{}, plannedIndices{}, residentIndices{}, retainedIndices{};
		Serial packetsChecked{}, focusesCulled{}, referenceDraws{}, confirmedPackets{}, packetIndices{};
		Serial suffixReceipts{}, suffixEvents{}, suffixIssued{}, suffixIssuedIndices{}, suffixAmbiguous{}, suffixRepeated{};
		Serial suffixOwners{}, suffixIndices{}, suffixZeroedOwners{}, suffixZeroedIndices{};
	};
}
