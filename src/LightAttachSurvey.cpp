#include "LightAttachSurvey.h"
#include "LabPlayerLinks.h"

#include "Features/LightLimitFix/LightAttach.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <nlohmann/json.hpp>
#include <optional>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>

namespace LightAttachSurvey
{
	std::atomic<bool> active{ false };

	namespace
	{
		using Clock = std::chrono::steady_clock;
		using Json = nlohmann::json;
		using Decision = LightAttachGate::Decision;
		constexpr std::size_t kPathCount = static_cast<std::size_t>(Path::Count);
		constexpr std::size_t kDecisionCount = static_cast<std::size_t>(Decision::Count);
		constexpr std::uint64_t kAuditInterval = 31;

		enum class Mode
		{
			Observe,
			Gate
		};

		struct Bucket
		{
			std::uint64_t calls{};
			std::uint64_t engineElapsedNs{};
		};

		struct ListAudit
		{
			std::uint64_t changed{};
			std::uint64_t filled{};
			std::uint64_t emptied{};
			std::uint64_t sumBefore{};
			std::uint64_t sumAfter{};
		};

		struct AuditTotals
		{
			std::array<ListAudit, AttachmentAudit::ListCount> lists{};
			std::uint64_t calls{};
			std::uint64_t countChanges{};
			std::uint64_t geometryOnly{};
			std::uint64_t geometryRepopulatedAcrossAudits{};
			std::uint64_t geometryRepopulatedWithSameCount{};
			std::uint64_t clusteredRoutingChanges{};
			std::uint64_t clusteredMembershipChanges{};
			std::uint64_t clusteredMembershipIncomplete{};
			std::uint64_t clusteredLightInputChanges{};
		};

		struct GeometryAudit
		{
			LightAttachGate::Signature after{};
			std::uint32_t count{};
			std::uint32_t frame{};
		};

		struct Capture
		{
			Clock::time_point startedAt{};
			Clock::time_point deadline{};
			Clock::time_point endedAt{};
			std::string_view stopReason{};
			Mode mode{};
			std::optional<bool> productionGateEnabled;
			LightAttachGate::Tracker tracker;
			std::array<Bucket, kPathCount> buckets{};
			std::array<Bucket, kDecisionCount> decisions{};
			AuditTotals audits;
			std::unordered_map<const void*, GeometryAudit> geometryHistory;
			std::thread::id predictorThread;
			bool predictorBusy{};
			std::uint64_t startedCalls{};
			std::uint64_t recordedCalls{};
			std::uint64_t wouldSkipSignatureChanges{};
			std::uint64_t predictedSkips{};
			std::uint64_t skippedCalls{};
			std::uint32_t firstFrame{};
			std::uint32_t lastFrame{};
		};

		std::mutex captureLock;
		std::uint64_t generation = 0;
		Capture capture;

		void Finish(Clock::time_point endedAt, std::string_view reason)
		{
			capture.endedAt = endedAt;
			capture.stopReason = reason;
			active.store(false, std::memory_order_relaxed);
		}

		bool WithinWindow(Clock::time_point now)
		{
			if (!active.load(std::memory_order_relaxed))
				return false;
			if (now < capture.deadline)
				return true;
			Finish(capture.deadline, "deadline");
			return false;
		}

		void Record(Call call, std::uint32_t frame, std::uint64_t engineElapsedNs)
		{
			auto& bucket = capture.buckets[static_cast<std::size_t>(call.path)];
			++bucket.calls;
			bucket.engineElapsedNs += engineElapsedNs;
			if (call.Predicted()) {
				auto& decision = capture.decisions[static_cast<std::size_t>(call.decision)];
				++decision.calls;
				decision.engineElapsedNs += engineElapsedNs;
			}
			if (capture.recordedCalls == 0)
				capture.firstFrame = capture.lastFrame = frame;
			else {
				capture.firstFrame = (std::min)(frame, capture.firstFrame);
				capture.lastFrame = (std::max)(frame, capture.lastFrame);
			}
			++capture.recordedCalls;
		}

		std::string_view RecordAudit(const AttachmentAudit& audit, const GeometryAudit& sample, const void* light,
			const LightAttachGate::Signature& beforeSignature, bool productionGateEnabled)
		{
			const bool signatureChanged = beforeSignature != sample.after;
			++capture.audits.calls;
			const bool countChanges = audit.before != audit.after;
			capture.audits.countChanges += countChanges;
			for (std::size_t i = 0; i < audit.before.size(); ++i) {
				auto& list = capture.audits.lists[i];
				const auto before = audit.before[i];
				const auto after = audit.after[i];
				list.changed += before != after;
				list.filled += before == 0 && after != 0;
				list.emptied += before != 0 && after == 0;
				list.sumBefore += before;
				list.sumAfter += after;
			}
			capture.audits.clusteredRoutingChanges += audit.clusteredRoutingChanged;
			capture.audits.clusteredMembershipChanges += audit.clusteredMembershipChanged;
			capture.audits.clusteredMembershipIncomplete += audit.clusteredMembershipIncomplete;
			capture.audits.clusteredLightInputChanges += audit.clusteredLightInputsChanged;
			const bool clusteredChange = audit.clusteredRoutingChanged || audit.clusteredMembershipChanged || audit.clusteredLightInputsChanged;
			const bool geometryOnly = audit.before[AttachmentAudit::Geometry] != audit.after[AttachmentAudit::Geometry] &&
			                          audit.before[AttachmentAudit::Rooms] == audit.after[AttachmentAudit::Rooms] &&
			                          audit.before[AttachmentAudit::Portals] == audit.after[AttachmentAudit::Portals] &&
			                          audit.before[AttachmentAudit::SharedNodes] == audit.after[AttachmentAudit::SharedNodes] &&
			                          !clusteredChange && !signatureChanged && !audit.clusteredMembershipIncomplete;
			capture.audits.geometryOnly += geometryOnly;
			auto& history = capture.geometryHistory;
			if (auto previous = history.find(light); previous != history.end()) {
				const auto& last = previous->second;
				if (last.frame < sample.frame && last.after == beforeSignature && last.count > 0 &&
				    audit.before[AttachmentAudit::Geometry] == 0 && sample.count > 0) {
					++capture.audits.geometryRepopulatedAcrossAudits;
					capture.audits.geometryRepopulatedWithSameCount += last.count == sample.count;
				}
				previous->second = sample;
			} else if (history.size() < LightAttachGate::Tracker::kMaxTrackedLights) {
				history.emplace(light, sample);
			}
			if (audit.clusteredMembershipIncomplete)
				return "auditIncomplete";
			if (signatureChanged || clusteredChange || (!productionGateEnabled && countChanges))
				return "auditMismatch";
			return {};
		}
	}

	Call Begin(Path path, const void* light, std::uint32_t frame,
		const LightAttachGate::Signature& before, bool productionGateEnabled)
	{
		std::lock_guard lock(captureLock);
		const auto now = Clock::now();
		if (!WithinWindow(now))
			return {};

		const bool appliesGate = capture.mode == Mode::Gate;
		if (!capture.productionGateEnabled)
			capture.productionGateEnabled = productionGateEnabled;
		if (appliesGate && *capture.productionGateEnabled != productionGateEnabled) {
			Finish(now, "productionSettingChanged");
			return {};
		}
		if (appliesGate && (path == Path::Loading || path == Path::Inactive || path == Path::ChainedTarget)) {
			Finish(now, "unsupportedScene");
			return {};
		}

		const auto thread = std::this_thread::get_id();
		const bool unexpectedThread = capture.predictorThread != std::thread::id{} && capture.predictorThread != thread;
		if (capture.predictorBusy || (unexpectedThread && path == Path::WouldWalk)) {
			if (appliesGate) {
				Finish(now, "concurrent");
				return {};
			}
			++capture.startedCalls;
			return { generation, Path::Concurrent };
		}

		++capture.startedCalls;
		if (path == Path::WouldWalk) {
			capture.predictorThread = thread;
			const auto decision = capture.tracker.Evaluate(light, before, frame, LightAttach::RefreshFrames);
			if (decision == Decision::Reuse) {
				path = Path::WouldSkip;
				const bool audit = capture.predictedSkips++ % kAuditInterval == 0;
				const Call call{ generation, path, appliesGate && !audit, audit, decision };
				if (call.skip) {
					++capture.skippedCalls;
					Record(call, frame, 0);
					return call;
				}
				capture.predictorBusy = true;
				return call;
			}
			capture.predictorBusy = true;
			return { generation, path, false, false, decision };
		} else if (path == Path::Loading || path == Path::Inactive || path == Path::OtherScene) {
			capture.tracker.Clear();
			capture.geometryHistory.clear();
		} else if (path == Path::NonPlainLight && light) {
			capture.tracker.Forget(light);
			capture.geometryHistory.erase(light);
		}
		return { generation, path };
	}

	void Complete(Call call, const void* light, std::uint32_t frame, std::uint64_t engineElapsedNs,
		const LightAttachGate::Signature& before, const LightAttachGate::Signature& after, const AttachmentAudit& audit)
	{
		std::lock_guard lock(captureLock);
		const auto now = Clock::now();
		if (call.generation != generation || !WithinWindow(now))
			return;

		if (call.Predicted()) {
			if (call.path == Path::WouldWalk)
				capture.tracker.RecordWalk(light, after);
			else
				capture.wouldSkipSignatureChanges += before != after;
			capture.predictorBusy = false;
		}
		Record(call, frame, engineElapsedNs);
		if (call.audit) {
			const GeometryAudit geometry{ after, audit.after[AttachmentAudit::Geometry], frame };
			const auto reason = RecordAudit(audit, geometry, light, before, capture.productionGateEnabled.value_or(false));
			if (capture.mode == Mode::Gate && !reason.empty())
				Finish(now, reason);
		}
	}

	nlohmann::json Control(const nlohmann::json& args)
	{
		if (args.is_object() && args.contains("playerLinks"))
			return LabPlayerLinks::Control(args);
		if (!LightAttach::IsSupported())
			return { { "available", false } };
		if (!args.is_object() || (args.contains("action") && !args["action"].is_string()))
			return { { "error", "Expected an object with a string action" } };
		const auto action = args.value("action", "status");
		int milliseconds = 1000;
		Mode mode = Mode::Observe;
		if (action == "start" && args.contains("mode")) {
			if (args["mode"] == "gate")
				mode = Mode::Gate;
			else if (args["mode"] != "observe")
				return { { "error", "Expected mode observe or gate" } };
			if (mode == Mode::Gate && !LightAttach::IsDirectCall())
				return { { "error", "Gate mode requires the verified direct engine call" }, { "gateAvailable", false } };
		}
		if (action == "start" && args.contains("milliseconds")) {
			const auto& duration = args["milliseconds"];
			if (!duration.is_number_integer() || duration < 50 || duration > 5000)
				return { { "error", "milliseconds must be an integer from 50 to 5000" } };
			milliseconds = duration.get<int>();
		} else if (action != "start" && action != "stop" && action != "status") {
			return { { "error", "Expected start, stop or status" } };
		}

		std::array<Bucket, kPathCount> buckets;
		std::array<Bucket, kDecisionCount> decisions;
		AuditTotals audits;
		std::uint64_t id, startedCalls, recordedCalls, signatureChanges, skippedCalls;
		std::optional<bool> productionGateEnabled;
		std::string_view stopReason;
		std::chrono::nanoseconds elapsed{};
		std::uint32_t firstFrame, lastFrame;
		bool running;
		{
			std::lock_guard lock(captureLock);
			const auto now = Clock::now();
			running = WithinWindow(now);
			if (action == "start") {
				if (running)
					return { { "error", "A light-attach observation is active" }, { "id", generation } };
				capture = {};
				++generation;
				capture.mode = mode;
				capture.startedAt = now;
				capture.deadline = now + std::chrono::milliseconds(milliseconds);
				active.store(true, std::memory_order_relaxed);
				running = true;
			} else if (action == "stop" && running) {
				Finish(now, "stop");
				running = false;
			}
			id = generation;
			if (id != 0)
				elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>((running ? now : capture.endedAt) - capture.startedAt);
			buckets = capture.buckets;
			decisions = capture.decisions;
			audits = capture.audits;
			startedCalls = capture.startedCalls;
			recordedCalls = capture.recordedCalls;
			signatureChanges = capture.wouldSkipSignatureChanges;
			skippedCalls = capture.skippedCalls;
			productionGateEnabled = capture.productionGateEnabled;
			mode = capture.mode;
			stopReason = capture.stopReason;
			firstFrame = capture.firstFrame;
			lastFrame = capture.lastFrame;
		}

		constexpr std::array names{ "wouldWalk", "wouldSkip", "inactive", "loading", "otherScene", "nonPlainLight", "chainedTarget", "concurrent" };
		static_assert(names.size() == kPathCount);
		Json paths = Json::object();
		for (std::size_t i = 0; i < buckets.size(); ++i)
			paths[names[i]] = { { "calls", buckets[i].calls }, { "engineElapsedNs", buckets[i].engineElapsedNs } };
		constexpr std::array decisionNames{ "disabled", "firstVisit", "signatureChanged", "refresh", "reuse" };
		static_assert(decisionNames.size() == kDecisionCount);
		Json reasons = Json::object();
		for (std::size_t i = 0; i < decisions.size(); ++i)
			reasons[decisionNames[i]] = { { "calls", decisions[i].calls }, { "engineElapsedNs", decisions[i].engineElapsedNs } };
		constexpr std::array listNames{ "geometry", "rooms", "portals", "sharedNodes" };
		static_assert(listNames.size() == AttachmentAudit::ListCount);
		Json attachments = Json::object();
		for (std::size_t i = 0; i < audits.lists.size(); ++i) {
			const auto& list = audits.lists[i];
			attachments[listNames[i]] = { { "changed", list.changed }, { "filledFromEmpty", list.filled },
				{ "emptied", list.emptied }, { "sumBefore", list.sumBefore }, { "sumAfter", list.sumAfter } };
		}
		return { { "available", true }, { "gateAvailable", LightAttach::IsDirectCall() }, { "active", running },
			{ "mode", mode == Mode::Gate ? "gate" : "observe" }, { "stopReason", stopReason }, { "id", id }, { "elapsedNs", elapsed.count() },
			{ "firstFrame", firstFrame }, { "lastFrame", lastFrame }, { "startedCalls", startedCalls },
			{ "recordedCalls", recordedCalls }, { "unrecordedCalls", startedCalls - recordedCalls },
			{ "productionGateEnabled", productionGateEnabled ? Json(*productionGateEnabled) : Json(nullptr) },
			{ "skippedCalls", skippedCalls }, { "engineCalls", recordedCalls - skippedCalls }, { "auditCalls", audits.calls },
			{ "attachmentCountChanges", audits.countChanges }, { "wouldSkipSignatureChanges", signatureChanges },
			{ "geometryOnlyAuditChanges", audits.geometryOnly }, { "clusteredRoutingChanges", audits.clusteredRoutingChanges },
			{ "geometryRepopulatedAcrossAudits", audits.geometryRepopulatedAcrossAudits },
			{ "geometryRepopulatedWithSameCount", audits.geometryRepopulatedWithSameCount },
			{ "clusteredMembershipChanges", audits.clusteredMembershipChanges }, { "clusteredMembershipIncomplete", audits.clusteredMembershipIncomplete },
			{ "clusteredLightInputChanges", audits.clusteredLightInputChanges },
			{ "attachments", std::move(attachments) }, { "decisions", std::move(reasons) }, { "paths", std::move(paths) } };
	}
}
