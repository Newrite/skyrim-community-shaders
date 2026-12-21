#include "Runtime.h"
#include "Request.h"
#include "Lifecycle.h"
#include "Lighting/RigidLighting.h"
#include "Lighting/SceneIndex.h"
#include "Lighting/ChildSchedule.h"
#include "Lighting/MaterialProbe.h"
#include "Transport/StackObserver.h"
#include "Shadows/CasterPlan.h"
#include "Shadows/SourcePlan.h"

namespace FramePipeline::Detail
{
	namespace
	{
		template <class V, class K>
		Json Histogram(const V& values, K name)
		{
			Json out = Json::object();
			for (std::size_t n = 0; n < values.size(); ++n)
				if (values[n])
					out[name(n)] = values[n];
			return out;
		}

		Json FrameWriterStatus(unsigned slot)
		{
			using namespace UtilityFrame;
			const auto flags = RouteFlags(slot);
			const auto has = [flags](RouteFlag flag) { return (flags & flag) != 0; };
			return {
				{ "seenBefore", has(SeenBefore) }, { "diskRoot", has(DiskRoot) },
				{ "relativeRoot", has(RelativeRoot) }, { "diskTerminal", has(DiskTerminal) },
				{ "seenAfter", has(SeenAfter) }, { "sameSlot", has(SameSlot) },
				{ "rootChanged", has(RootChanged) }, { "terminalChanged", has(TerminalChanged) },
				{ "terminalRelative", has(TerminalRelative) }, { "distinctForward", has(DistinctForward) },
				{ "privateForward", has(PrivateForward) }, { "vtableHook", has(VtableHook) }
			};
		}

		Json AuthorityStatus()
		{
			namespace Q = UtilityQueryObserver;
			const auto query = Q::Read();
			const auto factory = Q::ReadFactoryWitness();
			const auto hizDevice = Q::ReadHiZDevice();
			const auto endpoint = [](const Q::FactoryWitness& check) -> Json {
				return { { "slot", check.slot }, { "stage", check.stage }, { "reason", check.reason },
					{ "module", check.module.data() }, { "rva", check.rva }, { "systemImage", check.systemImage } };
			};
			const auto vertex = UtilityIdentity::GetSnapshot();
			const auto sources = Sources::Read();
			const auto layout = Sources::ReadLayout();
			return {
				{ "lifecycle", static_cast<Word>(Lifecycle::Status()) },
				{ "frame", UtilityFrame::Status() },
				{ "factory", {
					{ "stage", factory.stage }, { "reason", factory.reason }, { "module", factory.module.data() },
					{ "slot", factory.slot }, { "regions", factory.regions }, { "offset", factory.offset },
					{ "state", factory.state }, { "kind", factory.kind }, { "protection", factory.protection },
					{ "rva", factory.rva }, { "systemImage", factory.systemImage },
					{ "embeddedCertified", factory.embeddedCertified }, { "steamRelease", factory.steamRelease }
				} },
				{ "hizDevice", {
					{ "startupCertified", hizDevice.startupCertified }, { "rendererCertified", hizDevice.rendererCertified },
					{ "ownershipLost", hizDevice.ownershipLost }, { "liveChecks", hizDevice.liveChecks },
					{ "createUav", endpoint(hizDevice.methods[0]) }, { "createCompute", endpoint(hizDevice.methods[1]) }
				} },
				{ "frameWriter", { { "map", FrameWriterStatus(0) }, { "unmap", FrameWriterStatus(1) } } },
				{ "phase", Q::PhaseName(query.phase) }, { "route", Q::RouteName(query.route) },
				{ "indexedAvailable", query.indexedAvailable }, { "nativeIndexed", query.nativeIndexed },
				{ "waterBridge", query.waterBridge }, { "activeQueries", query.activeQueries }, { "begins", query.begins }, { "ends", query.ends },
				{ "admissions", query.admissions }, { "eventEndsInScope", query.eventEndsInScope }, { "profilerEndsInScope", query.profilerEndsInScope },
				{ "denials", Histogram(query.denials, [](auto n) { return Q::ReasonName(static_cast<Q::Denial>(n)); }) },
				{ "sources", {
					{ "status", sources.status }, { "epoch", sources.epoch }, { "eligibleCreates", sources.eligibleCreates },
					{ "rejectedCreates", sources.rejectedCreates }, { "published", sources.published },
					{ "retired", sources.retired }, { "written", sources.written }, { "byteCapped", sources.byteCapped },
					{ "countCapped", sources.countCapped }, { "serialCapped", sources.serialCapped },
					{ "positionScratchMiss", sources.positionScratchMiss }, { "compactPositions", sources.compactPositions }, { "capped", sources.capped },
					{ "aliases", sources.aliases }, { "entries", sources.entries }, { "leasedBytes", sources.leasedBytes }, { "payloadLimit", sources.payloadLimit },
					{ "leasedSources", sources.leasedSources }, { "wideStride", sources.wideStride },
					{ "enrollment", Histogram(sources.enrollment, [](auto n) { return Sources::EnrollmentNames[n]; }) }
				} },
				{ "layout", {
					{ "status", layout.status }, { "inspected", layout.inspected },
					{ "positionFloat4", layout.positionFloat4 }, { "unsupported", layout.unsupported },
					{ "conflicts", layout.conflicts }, { "foreignTags", layout.foreignTags },
					{ "writeErrors", layout.writeErrors }, { "remaining", layout.remaining }
				} },
				{ "vertex", {
					{ "ready", vertex.ready }, { "generation", vertex.generation }, { "invalidations", vertex.invalidations },
					{ "exactCreations", vertex.exactCreations }, { "unknownCreations", vertex.unknownCreations },
					{ "unavailableCreations", vertex.unavailableCreations }, { "staleCompletions", vertex.staleCompletions },
					{ "publications", vertex.publications }, { "hits", vertex.hits },
					{ "noPublishedObject", vertex.noPublishedObject }, { "differentObject", vertex.differentObject },
					{ "nullObject", vertex.nullObject }
				} }
			};
		}

		Json ShadowStatus()
		{
			const auto shadow = Shadows::SnapshotCasterPlan();
			Json lanes = Json::array();
			for (const auto& lane : shadow.lanes)
				lanes.push_back({
					{ "gathers", lane.gathers }, { "prunableCalls", lane.prunableCalls }, { "captured", lane.captured },
					{ "captureDrops", lane.captureDrops }, { "submitted", lane.submitted }, { "ready", lane.ready },
					{ "certificates", lane.certificates }, { "candidates", lane.candidates },
					{ "exactRejects", lane.exactRejects }, { "appliedRejects", lane.appliedRejects }
				});
			return {
				{ "status", shadow.status }, { "frames", shadow.frames }, { "invalidations", shadow.invalidations },
				{ "ownershipLosses", shadow.ownershipLosses },
				{ "lanes", std::move(lanes) }
			};
		}

		Json LightingStatus()
		{
			const auto lighting = Lighting::GetStatus();
			const auto index = Lighting::SceneIndex::ReadStatus();
			const auto child = Lighting::Child::ReadStatus();
			const auto nativeCopies = Lighting::Child::leanNativeCopies.load();
			const auto sourceRecompares = Lighting::Child::leanSourceRecompares.load();
			const auto classScratchClears = Lighting::Child::leanClassScratchClears.load();
			Json children = Json::array();
			for (std::size_t i = 0; i < child.lanes.size(); ++i) {
				const auto& lane = child.lanes[i];
				children.push_back({ { "batch", i == 0 ? 8 : 1 }, { "entered", lane.entered },
					{ "sealed", lane.sealed }, { "ready", lane.ready }, { "late", lane.late }, { "noSlot", lane.noSlot },
					{ "invalidated", lane.invalidated }, { "captureDrops", lane.captureDrops }, { "captured", lane.captured },
					{ "prepared", lane.prepared }, { "ambiguous", lane.ambiguous }, { "tableDrops", lane.tableDrops },
					{ "invalidPose", lane.invalidPose }, { "matchedSetup", lane.matchedSetup }, { "confirmed", lane.confirmed },
					{ "movedOrdinal", lane.movedOrdinal }, { "proofMiss", lane.proofMiss }, { "reuseDenied", lane.reuseDenied },
					{ "observedRuns", lane.observedRuns }, { "lastFrame", lane.lastFrame }, { "lastDigest", lane.lastDigest },
					{ "lastReadyFrame", lane.lastReadyFrame }, { "lastQueueNs", lane.lastQueueNs },
					{ "lastWorkerNs", lane.lastWorkerNs }, { "lastLeadNs", lane.lastLeadNs } });
			}
			return {
				{ "state", lighting.state }, { "worlds", lighting.worlds }, { "published", lighting.published },
				{ "noSlot", lighting.noSlot }, { "planHits", lighting.planHits }, { "planMisses", lighting.planMisses },
				{ "setups", lighting.setups }, { "indexed", lighting.indexed }, { "observed", lighting.observed },
				{ "exact", lighting.exact }, { "early", lighting.early }, { "earlyConfirmed", lighting.earlyConfirmed },
				{ "packed", lighting.packed }, { "resident", lighting.resident }, { "unsupported", lighting.unsupported },
				{ "limited", lighting.limited }, { "childState", child.state }, { "children", std::move(children) },
				{ "sceneIndex", {
					{ "worlds", index.worlds }, { "observations", index.observations }, { "sealed", index.sealed },
					{ "ready", index.ready }, { "missingSource", index.missingSource }, { "noSlot", index.noSlot },
					{ "added", index.added }, { "materialChanges", index.materialChanges }, { "basisHits", index.basisHits },
					{ "retired", index.retired }, { "ambiguous", index.ambiguous }, { "rejected", index.rejected },
					{ "saturated", index.saturated }, { "resets", index.resets }, { "setupLimit", index.setupLimit },
					{ "scanned", index.scanned }, { "setupCapped", index.setupCapped },
					{ "rowCapped", index.rowCapped }, { "tailObservations", index.tailObservations }
				} },
				{ "lean", {
					{ "worlds", Lighting::Child::leanWorlds.load() },
					{ "nativePayloadCopies", nativeCopies },
					{ "nativePayloadBytes", nativeCopies * Lighting::Child::kPoseArrayBytes },
					{ "sourceRecompares", sourceRecompares },
					{ "sourceRecompareBytes", sourceRecompares * Lighting::Child::kSourceRecompareBytes },
					{ "tokenHintHits", Lighting::Child::leanTokenHintHits.load() },
					{ "classScratchClears", classScratchClears },
					{ "classScratchBytes", classScratchClears * D3D11_SHADER_MAX_INTERFACES * sizeof(void*) },
					{ "engineBytesOmitted", 0 }, { "engineCallsOmitted", 0 }
				} }
			};
		}

		Json MaterialStatus()
		{
			const auto m = Lighting::MaterialProbe::Read();
			return {
				{ "mode", m.mode }, { "writerMaps", m.writerMaps }, { "paired", m.paired },
				{ "sampled", m.sampled }, { "limited", m.limited }, { "stageMiss", m.stageMiss },
				{ "windowMiss", m.windowMiss }, { "writerMiss", m.writerMiss }, { "immutablePair", m.immutablePair },
				{ "copyIssued", m.copyIssued }, { "captured", m.captured }, { "uploaded", m.uploaded },
				{ "repeat", m.repeat }, { "denied", m.denied },
				{ "nativeMapAttempts", m.nativeMapAttempts }, { "directPaired", m.directPaired },
				{ "linearPaired", m.linearPaired }, { "exactCloseMiss", m.exactCloseMiss },
				{ "nativeStages", m.nativeStages }, { "replacementVS", m.replacementVS },
				{ "replacementPS", m.replacementPS }, { "effectivePaired", m.effectivePaired }
			};
		}

		Json TransportStatus()
		{
			namespace Stack = Transport::StackObserver;
			const auto seen = Stack::Read();
			constexpr std::array stages{ "factory", "provider", "renderer", "utility", "present", "evaluate" };
			constexpr std::array findings{ "missing", "native", "water", "factoryEndpoint", "object", "deviceEndpoint",
				"contextEndpoint", "waterChain", "providerResult", "profile" };
			static_assert(stages.size() == Stack::kStageCount);
			static_assert(findings.size() == static_cast<Word>(Stack::Finding::Profile) + 1);
			Json result{ { "enabled", Stack::Enabled() }, { "stockWaterReached", seen.StockWaterReached() } };
			for (std::size_t n = 0; n < stages.size(); ++n) {
				const auto& row = seen.stages[n];
				result[stages[n]] = {
					{ "finding", findings[static_cast<Word>(row.finding)] }, { "slot", row.slot },
					{ "providerResult", row.providerResult }, { "waterInlineMask", row.waterInlineMask }
				};
			}
			return result;
		}

		Json Statistics(const Counts& t)
		{
			return {
				{ "frames", t.frames }, { "depth", t.depth }, { "sealed", t.sealed }, { "busy", t.busy },
				{ "drawEntries", t.drawEntries }, { "records", t.records }, { "rejected", t.rejected },
				{ "scanned", t.scanned }, { "guarded", t.guarded }, { "authority", t.authority },
				{ "missingSource", t.missingSource }, { "filteredSource", t.filteredSource }, { "unprovedSource", t.unprovedSource }, { "badSource", t.badSource }, { "badLayout", t.badLayout },
				{ "unavailable", t.unavailable }, { "appended", t.appended }, { "workerHit", t.workerHit },
				{ "workerMiss", t.workerMiss }, { "planned", t.planned }, { "grouped", t.grouped },
				{ "collisions", t.collisions }, { "stale", t.stale }, { "full", t.full }, { "saturated", t.saturated },
				{ "absent", t.absent }, { "changedWorld", t.changedWorld }, { "matched", t.matched },
				{ "pageCalls", t.pageCalls }, { "dispatched", t.dispatched }, { "uploadedBytes", t.uploadedBytes },
				{ "rebased", t.rebased }, { "noCull", t.noCull }, { "side", t.side }, { "hiz", t.hiz },
				{ "pyramidBuilds", t.pyramidBuilds }, { "pyramidSkips", t.pyramidSkips },
				{ "pyramidCopies", t.pyramidCopies }, { "pyramidDispatches", t.pyramidDispatches },
				{ "hizDeferredOwners", t.hizDeferredOwners }, { "hizNoAttemptScopes", t.hizNoAttemptScopes },
				{ "projectedCrops", t.projectedCrops }, { "fallbackCrops", t.fallbackCrops },
				{ "visibilityResource", t.visibilityResource }, { "visibilityViewport", t.visibilityViewport },
				{ "visibilitySamples", t.visibilitySamples }, { "depthClipOff", t.depthClipOff },
				{ "depthBias", t.depthBias }, { "slopeBias", t.slopeBias }, { "biasClamp", t.biasClamp },
				{ "unsupportedDepthBias", t.unsupportedDepthBias },
				{ "admissionDrops", t.admissionDrops }, { "proofMiss", t.proofMiss }, { "privatePairs", t.privatePairs },
				{ "passed", t.passed }, { "noCoverage", t.noCoverage }, { "changedPixels", t.changedPixels },
				{ "differentPixels", t.differentPixels }, { "draws", t.draws }, { "original", t.original },
				{ "restoreFailures", t.restoreFailures }, { "terminalSkipped", t.terminalSkipped },
				{ "pageFailed", t.pageFailed }, { "late", t.late }, { "earlySlots", t.earlySlots },
				{ "confirmed", t.confirmed }, { "earlyWorld", t.earlyWorld }, { "cpuCaptureTicks", t.cpuCaptureTicks },
				{ "cpuDispatchTicks", t.cpuDispatchTicks }, { "cpuSubmitTicks", t.cpuSubmitTicks },
				{ "cpuPublishTicks", t.cpuPublishTicks }, { "waitingForMesh", t.waitingForMesh },
				{ "warmAdmissions", t.warmAdmissions }, { "workerQueueDrops", t.workerQueueDrops },
				{ "asyncRequests", t.asyncRequests }, { "seekWraps", t.seekWraps }, { "hoistDispatch", t.hoistDispatch },
				{ "hoistPrepared", t.hoistPrepared }, { "hoistDraws", t.hoistDraws },
				{ "argumentCopies", t.argumentCopies }, { "argumentSkips", t.argumentSkips },
				{ "argumentResults", t.argumentResults }, { "plannedOwners", t.plannedOwners },
				{ "residentOwners", t.residentOwners }, { "retainedOwners", t.retainedOwners },
				{ "plannedIndices", t.plannedIndices }, { "residentIndices", t.residentIndices },
				{ "retainedIndices", t.retainedIndices }, { "packetsChecked", t.packetsChecked },
				{ "suffixReceipts", t.suffixReceipts }, { "suffixEvents", t.suffixEvents },
				{ "suffixIssued", t.suffixIssued }, { "suffixIssuedIndices", t.suffixIssuedIndices },
				{ "suffixAmbiguous", t.suffixAmbiguous }, { "suffixRepeated", t.suffixRepeated },
				{ "suffixOwners", t.suffixOwners }, { "suffixIndices", t.suffixIndices },
				{ "suffixZeroedOwners", t.suffixZeroedOwners }, { "suffixZeroedIndices", t.suffixZeroedIndices },
				{ "focusesCulled", t.focusesCulled }, { "referenceDraws", t.referenceDraws },
				{ "confirmedPackets", t.confirmedPackets }, { "packetIndices", t.packetIndices }
			};
		}

		Json Summary(const Controller<Report>::Status& status)
		{
			const auto& s = status.report;
			const auto& o = s.options;
			const auto& inventory = s.atlas.inventory;
			const auto& parity = s.parity;
			static constexpr std::array commands{
				"unready", "scope", "allocation", "binding", "authority", "restoration", "dispatched", "issued", "lostAfterIssue"
			};
			static constexpr std::array admissions{
				"existing", "uploaded", "owner", "source", "range", "timeline", "scanBudget", "uploadBudget",
				"badIndex", "badPosition", "authority", "capacity", "allocation", "residentIndexBound", "pending"
			};
			static_assert(commands.size() == std::tuple_size_v<decltype(s.commands)>);
			static_assert(admissions.size() == std::tuple_size_v<decltype(s.atlas.outcomes)>);
			Json out{
				{ "requested", Requested() }, { "capture", UtilityWorldCapture::Enabled() },
				{ "queued", status.queued }, { "rendering", status.rendering }, { "active", status.active },
				{ "terminal", status.terminal }, { "pyramidReason", s.pyramidReason },
				{ "reason", s.reason }, { "proof", s.proof }, { "verified", s.verified }, { "next", s.next },
				{ "visibilityStatus", s.visibilityStatus }, { "tickHz", s.tickHz },
				{ "id", o.id }, { "mode", kModes[static_cast<Word>(o.mode)] },
				{ "path", kPaths[static_cast<Word>(o.path)] }, { "packing", kPacking[static_cast<Word>(o.packing)] },
				{ "visibility", kCull[static_cast<Word>(o.visibility)] }, { "seal", kSeal[static_cast<Word>(o.seal)] },
				{ "async", o.background }, { "maxFrames", o.frames }, { "frames", s.totals.frames },
				{ "scans", o.scans }, { "indexLimit", o.indexLimit }, { "cursor", o.cursor }, { "readback", o.readback },
				{ "hizMinOrdinal", o.hizMinOrdinal }, { "hizSuffix", o.hizSuffix }, { "hoist", o.hoist }, { "packet", o.packet }, { "preview", o.UsesPreview() }, { "prefilter", o.prefilter },
				{ "stamp", { { "frame", s.stamp.frame }, { "scene", s.stamp.scene }, { "device", s.stamp.device },
					{ "arena", s.stamp.arena } } },
				{ "totals", Statistics(s.totals) },
				{ "setupSieve", { { "enabled", s.setupSieve.enabled }, { "skippedSetups", s.setupSieve.skippedSetups },
					{ "matchedNative", s.setupSieve.matchedNative }, { "budgetCandidates", s.setupSieve.budgetCandidates },
					{ "budgetSlots", s.setupSieve.budgetSlots } } },
				{ "pageCpu", { { "enabled", s.pageCpu.enabled }, { "sliceChecks", s.pageCpu.sliceChecks },
					{ "reusedChecks", s.pageCpu.reusedChecks }, { "borrowedPages", s.pageCpu.borrowedPages },
					{ "borrowedRows", s.pageCpu.borrowedRows } } },
				{ "detachedUtility", {
					{ "enabled", s.detached.enabled }, { "allocationFailures", s.detached.allocationFailures },
					{ "meshReuseEnabled", s.detached.meshReuseEnabled },
					{ "rowLimit", s.detached.limits.rows }, { "byteLimit", s.detached.limits.bytes },
					{ "reusedAssets", s.detached.reusedAssets }, { "reusedBytes", s.detached.reusedBytes },
					{ "reusedVertices", s.detached.reusedVertices }, { "reusedIndices", s.detached.reusedIndices },
					{ "acquiredJobs", s.detached.acquiredJobs }, { "acquiredScenes", s.detached.acquiredScenes },
					{ "lastFrame", s.detached.lastFrame }, { "rows", s.detached.rows },
					{ "sampled", s.detached.sampled }, { "capped", s.detached.capped }, { "denied", s.detached.denied },
					{ "assets", s.detached.assets }, { "bytes", s.detached.bytes },
					{ "copiedBytes", s.detached.copiedBytes },
					{ "vertices", s.detached.vertices }, { "indices", s.detached.indices },
					{ "matches", s.detached.matches }, { "mismatches", s.detached.mismatches },
					{ "budgetRejected", s.detached.budgetRejected }, { "invalidSources", s.detached.invalidSources },
					{ "failed", s.detached.failed } } },
				{ "commands", Histogram(s.commands, [](auto i) { return commands[i]; }) },
				{ "binding", Histogram(s.binding, [](auto i) { return UtilityTrial::labels[i]; }) },
				{ "bindingReuse", { { "enabled", s.bindingReuse.enabled }, { "sourcePairs", s.bindingReuse.sourcePairs },
					{ "proofWidthHits", s.bindingReuse.proofWidthHits }, { "widthHits", s.bindingReuse.widthHits },
					{ "widthReads", s.bindingReuse.widthReads } } },
				{ "unsupported", Histogram(s.rejected, [](auto i) {
					return utility_oracle::Name(static_cast<Parity::Reason>(i));
				}) },
				{ "jobs", {
					{ "published", s.jobs.published }, { "acquired", s.jobs.acquired }, { "missed", s.jobs.missed },
					{ "noSlot", s.jobs.noSlot }, { "prepared", s.jobs.prepared }, { "failed", s.jobs.failed },
					{ "abandoned", s.jobs.abandoned }
				} },
				{ "gpu", {
					{ "issued", s.retirement.issued }, { "completed", s.retirement.completed },
					{ "saturated", s.retirement.saturated }, { "late", s.retirement.late }, { "empty", s.retirement.empty },
					{ "polls", s.retirement.polls }
				} },
				{ "atlas", {
					{ "active", inventory.active }, { "retired", inventory.retired }, { "completed", inventory.completed },
					{ "lastRecorded", inventory.lastRecorded }, { "evictions", inventory.evictions },
					{ "reclaims", inventory.reclaims },
					{ "outcomes", Histogram(s.atlas.outcomes, [](auto i) { return admissions[i]; }) }
				} }
			};
			if (const auto& g = s.overlap; g.arm) {
				const auto mean = [](Serial total, Serial samples) {
					return samples ? static_cast<double>(total) / static_cast<double>(samples) : 0.0;
				};
				out["gpu"]["overlap"] = {
					{ "arm", g.arm }, { "ageUnit", "ownerPrimaryPresentBoundaries" },
					{ "ageBuckets", { "0", "1", "2", "3+" } },
					{ "sealed", g.sealed }, { "retired", g.retired },
					{ "inheritedRetired", g.inheritedRetired }, { "inheritedAtStart", g.inheritedAtStart },
					{ "pending", g.pending }, { "depthSamples", g.depthSamples }, { "maxDepth", g.maxDepth },
					{ "meanDepthBeforePoll", mean(g.depthSum, g.depthSamples) },
					{ "ageSamples", g.ageSamples }, { "maxAgeBeforePoll", g.maxAge },
					{ "meanAgeBeforePoll", mean(g.ageSum, g.ageSamples) },
					{ "firstPollAge", g.firstPollAge }, { "retireAge", g.retireAge },
					{ "readyWithoutPendingAge", g.readyWithoutPendingAge },
					{ "readyAfterPendingAge", g.readyAfterPendingAge }, { "lastPendingAge", g.lastPendingAge },
					{ "sealedAfterPendingPoll", g.sealedAfterPendingPoll }, { "invalidSamples", g.invalidSamples }
				};
			}
			out["owners"] = {
				{ "status", s.owners },
				{ "buckets", s.preview.buckets }, { "empty", s.preview.empty }, { "denied", s.preview.denied },
				{ "nested", s.preview.nested }, { "clipped", s.preview.clipped }, { "slots", s.preview.slots },
				{ "shape", s.preview.shape }, { "source", s.preview.source }, { "knownResident", s.preview.knownResident },
				{ "sourceMeshMismatch", s.preview.sourceMeshMismatch }, { "sourcePositionMissing", s.preview.sourcePositionMissing },
				{ "sourceStrideUnsupported", s.preview.sourceStrideUnsupported }, { "sourceCountsUnsupported", s.preview.sourceCountsUnsupported },
				{ "sourceMeshOversize", s.preview.sourceMeshOversize }, { "sourceQualifiedMissing", s.preview.sourceQualifiedMissing },
				{ "sourceMissingWithin6144", s.preview.sourceMissingWithin6144 }, { "sourceMissingWithin12288", s.preview.sourceMissingWithin12288 },
				{ "dropUnseen", s.preview.dropUnseen }, { "dropShared", s.preview.dropShared }, { "dropSingle", s.preview.dropSingle },
				{ "dropMesh", s.preview.dropMesh }, { "dropBuffers", s.preview.dropBuffers }, { "dropUnavailable", s.preview.dropUnavailable },
				{ "sourceMissingDistinct", s.preview.sourceMissingDistinct }, { "sourceMissingDistinctClipped", s.preview.sourceMissingDistinctClipped },
				{ "setup", s.preview.setup }, { "changed", s.preview.changed }, { "matching", s.preview.matching },
				{ "confirmed", s.preview.confirmed }, { "unmatched", s.preview.unmatched },
				{ "exactWorld", s.preview.exactWorld }, { "earlySource", s.preview.earlySource },
				{ "lateSource", s.preview.lateSource }, { "earlyResident", s.preview.earlyResident },
				{ "lateResident", s.preview.lateResident }, { "repeatedWorld", s.preview.repeatedWorld },
				{ "verifiedEdges", s.preview.verifiedEdges }, { "unresolved", s.preview.unresolved },
				{ "quietEntries", s.preview.quietEntries }, { "sameMaterialEdges", s.preview.sameMaterialEdges },
				{ "confirmedQuietEdges", s.preview.confirmedQuietEdges }, { "exactEarlyProxy", s.preview.exactEarlyProxy },
				{ "earlyProxyEdges", s.preview.earlyProxyEdges }, { "iaOnlyDirty", s.preview.iaOnlyDirty },
				{ "iaOnlyEdges", s.preview.iaOnlyEdges }, { "sameWorldBufferEdges", s.preview.sameWorldBufferEdges },
				{ "consecutiveWorldWrites", s.preview.consecutiveWorldWrites },
				{ "sameWorldAdjacentTrackedWrites", s.preview.sameWorldAdjacentTrackedWrites },
				{ "layoutAliasEdges", s.preview.layoutAliasEdges },
				{ "materialBufferPresent", s.preview.materialBufferPresent },
				{ "materialBufferAbsent", s.preview.materialBufferAbsent }
			};
			s.before.Visit([&](const char* name, Serial value) { out["owners"]["before"][name] = value; });
			if (const auto& target = s.before202B; target.pairs.scopes) {
				auto& targetJson = out["owners"]["before202B"];
				targetJson["buckets"] = target.buckets;
				targetJson["clippedBuckets"] = target.clippedBuckets;
				targetJson["rejectedHead"] = target.rejectedHead;
				targetJson["rejectedTail"] = target.rejectedTail;
				target.pairs.Visit([&](const char* name, Serial value) { targetJson[name] = value; });
				for (std::size_t i = 0; i < target.quietRejects.size(); ++i)
					targetJson["quietRejects"][target.names[i]] = target.quietRejects[i];
			}
			out["packetParity"] = {
				{ "recorded", s.packet.recorded }, { "complete", s.packet.complete },
				{ "rejected", s.packet.rejected }, { "comparisonRejected", s.packet.comparisonRejected },
				{ "pendingOwners", s.packet.pendingOwners }, { "pendingIndices", s.packet.pendingIndices },
				{ "fullAttempts", s.packet.fullAttempts }, { "fullVerified", s.packet.fullVerified },
				{ "fullNoCoverage", s.packet.fullNoCoverage }, { "fullZeroCoverage", s.packet.fullZeroCoverage },
				{ "fullExtentDenied", s.packet.fullExtentDenied },
				{ "fullPressureDenied", s.packet.fullPressureDenied },
				{ "fullPressureCancelled", s.packet.fullPressureCancelled },
				{ "allowFencedCancel", s.packet.allowFencedCancel },
				{ "maxOwners", kPrivatePacket.owners }, { "maxIndices", kPrivatePacket.indices }
			};
			out["parity"] = {
				{ "phase", utility_oracle::Name(parity.phase) }, { "reason", utility_oracle::Name(parity.reason) },
				{ "rejectedDraws", parity.rejectedDraws }, { "privateDraws", parity.privateDraws },
				{ "privateNativeDraws", parity.privateNativeDraws },
				{ "privateCandidateDraws", parity.privateCandidateDraws }, { "privateCopies", parity.privateCopies },
				{ "nonblockingPolls", parity.nonblockingPolls }, { "submittedIndices", parity.submittedIndices },
				{ "nativeCovered", parity.pixels.nativeCovered }, { "candidateCovered", parity.pixels.candidateCovered },
				{ "coverageMismatches", parity.pixels.coverageMismatches }, { "depthMismatches", parity.pixels.depthMismatches },
				{ "maxDepthDelta", parity.pixels.maxDepthDelta }, { "stencilMismatches", parity.pixels.stencilMismatches },
				{ "stencilChanged", parity.pixels.stencilChanged },
				{ "nativeClearTag", static_cast<unsigned>(parity.clearTags.native) },
				{ "candidateClearTag", static_cast<unsigned>(parity.clearTags.candidate) },
				{ "nativeTagErrors", parity.pixels.nativeTagErrors }, { "candidateTagErrors", parity.pixels.candidateTagErrors },
				{ "lastRejected", utility_oracle::Name(parity.lastRejected) },
				{ "fullTarget", {
					{ "width", parity.fullTarget.extent.width }, { "height", parity.fullTarget.extent.height },
					{ "rows", parity.fullTarget.rows }, { "pixels", parity.fullTarget.pixels },
					{ "complete", parity.fullTarget.Complete() }
				} },
				{ "ticket", {
					{ "token", parity.ticket.token }, { "frame", parity.ticket.frame }, { "sceneEpoch", parity.ticket.sceneEpoch },
					{ "present", parity.ticket.lastSuccessfulPresent }, { "cursor", parity.ticket.cursor },
					{ "side", parity.ticket.side }, { "minCovered", parity.ticket.minCovered },
					{ "maxIndices", parity.ticket.maxIndices }, { "readbackPresents", parity.ticket.readbackPresents }
				} },
				{ "region", {
					{ "x", parity.region.x }, { "y", parity.region.y }, { "side", parity.region.side }, { "focused", parity.region.focused },
					{ "shiftedViewport", {
						{ "x", parity.region.shifted.x }, { "y", parity.region.shifted.y },
						{ "width", parity.region.shifted.width }, { "height", parity.region.shifted.height },
						{ "minDepth", parity.region.shifted.minDepth }, { "maxDepth", parity.region.shifted.maxDepth }
					} }
				} }
			};
			out["arguments"] = {
				{ "phase", static_cast<Word>(s.arguments.phase) }, { "reason", static_cast<Word>(s.arguments.reason) },
				{ "frame", s.arguments.frame }, { "present", s.arguments.present }, { "token", s.arguments.token },
				{ "effectiveFlags", s.arguments.effectiveFlags }, { "copyBytes", s.arguments.copyBytes },
				{ "planFrame", s.arguments.planFrame }, { "depthEpoch", s.arguments.depthEpoch },
				{ "prepareOrdinal", s.arguments.prepareOrdinal },
				{ "usefulBytes", s.arguments.usefulBytes }, { "polls", s.arguments.polls },
				{ "plannedOwners", s.arguments.totals.plannedOwners },
				{ "residentOwners", s.arguments.totals.residentOwners },
				{ "retainedOwners", s.arguments.totals.retainedOwners },
				{ "plannedIndices", s.arguments.totals.plannedIndices },
				{ "residentIndices", s.arguments.totals.residentIndices },
				{ "retainedIndices", s.arguments.totals.retainedIndices }, { "focusOwner", s.arguments.totals.focusOwner },
				{ "focusPlanned", s.arguments.totals.focusPlanned }, { "focusResident", s.arguments.totals.focusResident },
				{ "focusRetained", s.arguments.totals.focusRetained },
				{ "checkedPackets", s.arguments.totals.checkedPackets },
				{ "failingCommand", s.arguments.totals.failingCommand }
			};
			const auto& suffix = s.arguments.totals.suffix;
			out["arguments"]["suffix"] = {
				{ "sealed", suffix.sealed }, { "events", suffix.events },
				{ "scanStart", suffix.scanStart }, { "scanTotal", suffix.scanTotal }, { "scanExamined", suffix.scanExamined },
				{ "issued", suffix.issued }, { "issuedIndices", suffix.issuedIndices },
				{ "ambiguousCalls", suffix.ambiguousCalls }, { "repeatedCalls", suffix.repeatedCalls },
				{ "uniqueOwners", suffix.uniqueOwners }, { "uniqueIndices", suffix.uniqueIndices },
				{ "zeroedOwners", suffix.zeroedOwners }, { "zeroedIndices", suffix.zeroedIndices }
			};
			out["hierarchy"] = Visibility::Hierarchy::names[static_cast<Word>(o.hierarchy)];
			out["roots"] = {
				{ "tested", s.roots.tested }, { "prepared", s.roots.prepared },
				{ "actual", Visibility::Hierarchy::names[static_cast<Word>(s.roots.actual)] },
				{ "attempts", s.roots.attempts }, { "allocationFailures", s.roots.allocationFailures },
				{ "availableOwners", s.roots.availableOwners }, { "availableIndices", s.roots.availableIndices },
				{ "readbacks", s.roots.readbacks }, { "culledPackets", s.roots.culledPackets },
				{ "residentPackets", s.roots.residentPackets }, { "retainedPackets", s.roots.retainedPackets }
			};
			out["authority"] = AuthorityStatus();
			out["shadows"] = ShadowStatus();
			const auto source = Shadows::SnapshotSourcePlan();
			out["shadowSources"] = {
				{ "status", source.status }, { "jobs", source.jobs }, { "incompatibleJobs", source.incompatibleJobs },
				{ "scopedCalls", source.scopedCalls }, { "graphMisses", source.graphMisses },
				{ "radiusFallbacks", source.radiusFallbacks }, { "controlFallbacks", source.controlFallbacks },
				{ "compared", source.compared }, { "mismatches", source.mismatches }, { "applied", source.applied },
				{ "ownershipLosses", source.ownershipLosses }, { "activePlanePopulations", source.activePlanePopulations }
			};
			out["lighting"] = LightingStatus();
			out["materials"] = MaterialStatus();
			out["transport"] = TransportStatus();
			return out;
		}
	}
}

namespace FramePipeline
{
	nlohmann::json Control(const nlohmann::json& args)
	{
		using namespace Detail;
		if (!args.is_object() || (args.contains("action") && !args.at("action").is_string()))
			return { { "error", "Expected string action" } };
		const auto action = args.value("action", "status");
		Controller<Report>::Status snapshot;
		const auto now = GetTickCount64();
		if (action == "start") {
			if (!Requested() || !UtilityWorldCapture::Enabled())
				return { { "error", "Need the SE source marker and installed Utility capture" } };
			const auto options = Parse(args);
			if (!options)
				return { { "error", "Unknown or malformed frame pipeline options" } };
			if (options->preview && !Owners::Requested())
				return { { "error", "Owner preview needs FramePipelineUtilityOwners.enable" } };
			if (options->packet && !Owners::Requested())
				return { { "error", "Packet verification needs FramePipelineUtilityOwners.enable" } };
			if (const auto* error = Requests().Start(*options, now, generation.load(), snapshot))
				return { { "error", error } };
		} else if (action == "stop") {
			Serial id{};
			if (!Field(args, "id", id) || !Requests().Stop(id, snapshot))
				return { { "error", "Expected current trial id" } };
		} else if (action == "status") {
			snapshot = Requests().Get(now);
		} else {
			return { { "error", "Expected start, status or stop" } };
		}
		return Summary(snapshot);
	}
}
