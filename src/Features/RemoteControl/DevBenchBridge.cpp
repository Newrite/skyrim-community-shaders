#include "Features/RemoteControl/DevBenchBridge.h"

// Registers our tools into the devbench test bench over its C-ABI. Gated by
// DEVBENCH_BRIDGE_ENABLED (set by CMake when the devbench-api port is available);
// otherwise this file compiles to an empty Install(). Inert at runtime when no
// devbench plugin is present (GetDevBenchInterface001() returns null).
//
// The communityshaders.* tools below expose Community Shaders' graphics-feature, inspect,
// capture, nvperf, shadercache, settings and dev-flag operations through the single devbench
// host over both MCP and REST. Each is namespaced to avoid collisions in devbench's
// shared registry; the action / kind / inputSchema shapes are stable so clients can
// rely on them.

#ifdef DEVBENCH_BRIDGE_ENABLED

#	include "Feature.h"
#	include "Features/DeveloperTools.h"
#	include "Features/RemoteControl/DevFlags.h"
#	include "Features/RemoteControl/FrameRecorder.h"
#	include "Features/RemoteControl/NvPerf.h"
#	include "Features/RenderDoc.h"
#	include "ReceiverTrial.h"
#	include "Features/ScreenshotFeature.h"
#	include "Features/Upscaling.h"
#	include "Globals.h"
#	include "OfflineBatches.h"
#	include "LodBatches.h"
#	include "EngineFixes/WaterReflectionCubemapFix.h"
#	include "LabShadow.h"
#	include "LabIndirect.h"
#	include "LabInstances.h"
#	include "LiveStream.h"
#	include "LabPresentHealth.h"
#	include "WaterBatch.h"
#	include "ShadowLab.h"
#	include "LabTransforms.h"
#	include "WorldPack/WorldPack.h"
#	include "TechniqueLab.h"
#	include "LightWalk.h"
#	include "UtilityTrial/UtilityTrial.h"
#	include "FramePipeline/Pipeline.h"
#	include "FramePipeline/Motion/Motion.h"
#	include "FramePipeline/PixelRuns/PixelRuns.h"
#	include "FramePipeline/Owners/NativeCommit.h"

nlohmann::json LightingInverseControl(const nlohmann::json& args);
#	include "Features/GrassCollision.h"
#	include "Features/GrassOptimizations.h"
#	include "LabDepth.h"
#	include "LabGpuReplay.h"
#	include "LightAttachSurvey.h"
#	include "DrawSurvey.h"
#	include "WaterTiles.h"
#	include "Profiler.h"
#	include "CSEditor/SceneManager/SceneSettingsManager.h"
#	include "ShaderCache.h"
#	include "State.h"
#	include "Utils/FileSystem.h"

#	include <DevBenchAPI.h>
#	include <nlohmann/json.hpp>

#	include <algorithm>
#	include <chrono>
#	include <cmath>
#	include <cstring>
#	include <functional>
#	include <future>
#	include <memory>
#	include <mutex>
#	include <optional>
#	include <stdexcept>
#	include <unordered_set>

namespace
{
	using json = nlohmann::json;

	// Main thread only: the only features toggle may switch back on. One off for any other
	// reason was never loaded, or turned itself off during boot, and must stay off.
	std::unordered_set<Feature*> g_toggledOffFeatures;

	// Current render frame, used as a coarse "enqueued at" stamp so callers can poll
	// inspect(kind=state) until frame_count advances past it (i.e. a queued main-thread
	/**
	 * @brief Retrieves the current render frame count.
	 *
	 * Safe to call from any thread.
	 *
	 * @return uint The current frame count, or 0 if global state is unavailable.
	 */
	uint EnqueuedFrame()
	{
		return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
	}

	// Shared C-ABI handler body. The whole request — parse, dispatch, dump — is wrapped
	// so NO exception ever crosses the DLL boundary, and a_write is called exactly once.
	// `a_build` is a plain function pointer (no captures) so this composes with the
	/**
	 * @brief Wraps a DevBench tool handler to safely marshal exceptions into JSON error responses.
	 *
	 * Parses JSON arguments from the input string, invokes the builder function, and writes
	 * the resulting JSON response to the sink via the provided callback. All exceptions are
	 * caught and converted to standardized JSON error objects to prevent C++ exceptions from
	 * crossing the DLL boundary.
	 *
	 * @param a_tool Registered tool name, recorded as the last request for the Developer Tools panel.
	 * @param a_build Function that builds a JSON response from parsed request arguments.
	 * @param a_argsJson JSON-formatted request arguments as a string; null or empty string
	 *                   defaults to an empty JSON object.
	 * @param a_sink Opaque destination handle passed to the write callback.
	 * @param a_write Callback function invoked exactly once to write the serialized JSON response.
	 */
	std::mutex g_lastRequestMutex;
	std::optional<DevBenchBridge::Request> g_lastRequest;

	// Exception text can hold ANSI-code-page bytes; a strict dump would throw past the C ABI.
	std::string DumpForDevBench(const json& a_json)
	{
		return a_json.dump(-1, ' ', false, json::error_handler_t::replace);
	}

	void RunHandler(const char* a_tool, json (*a_build)(const json&), const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		{
			std::scoped_lock lock(g_lastRequestMutex);
			g_lastRequest = DevBenchBridge::Request{ a_tool, std::filesystem::file_time_type::clock::now() };
		}
		json out;
		try {
			json args = json::object();
			if (a_argsJson && *a_argsJson)
				args = json::parse(a_argsJson);  // throws on malformed input
			if (!args.is_object())
				throw std::runtime_error("arguments must be a JSON object");
			out = a_build(args);
		} catch (const std::exception& e) {
			out = json{ { "error", "invalid request" }, { "detail", e.what() } };
		} catch (...) {
			out = json{ { "error", "unknown handler error" } };
		}
		const std::string dumped = DumpForDevBench(out);
		a_write(a_sink, dumped.c_str());
	}

	// Run a task on the main thread and return its result. Bridge handlers run on devbench's
	// listener thread; work that touches state the render/UI thread mutates (A/B fields, JSON
	// snapshots, feature settings, capture triggers) must marshal or it races. Blocks the
	// handler briefly, bounded so a stalled main thread (e.g. mid-load) can't hang it.
	//
	// The body may have SIDE EFFECTS (set/reset apply settings; capture triggers a frame), so a
	// `cancelled` flag is checked at task entry: if we already gave up waiting, the task skips
	// the body rather than mutating state after we reported a timeout. shared_ptr state so a
	// task that runs after we return doesn't dangle. (Best-effort: a task that starts exactly at
	/**
	 * @brief Executes a callable on the main thread and waits for its result.
	 *
	 * Schedules the callable to run on the main thread via SKSE's task interface with a 5-second
	 * timeout. If the timeout elapses, sets an internal flag to prevent delayed side effects.
	 *
	 * @param a_run Callable that returns a JSON result.
	 * @return The JSON result from `a_run()`, or an error JSON object if the task interface is
	 * unavailable, execution times out, or an exception is thrown.
	 */
	json RunOnMainThread(std::function<json()> a_run)
	{
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		auto prom = std::make_shared<std::promise<json>>();
		auto cancelled = std::make_shared<std::atomic<bool>>(false);
		auto fut = prom->get_future();
		task->AddTask([prom, cancelled, run = std::move(a_run)]() {
			if (cancelled->load(std::memory_order_acquire))
				return;  // handler already timed out and returned — don't run a side-effecting body late
			try {
				prom->set_value(run());
			} catch (const std::exception& e) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", e.what() } });
			} catch (...) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", "non-std exception" } });
			}
		});
		if (fut.wait_for(std::chrono::milliseconds(5000)) != std::future_status::ready) {
			cancelled->store(true, std::memory_order_release);
			return json{ { "error", "main thread did not run within 5000ms (mid-load?)" } };
		}
		return fut.get();
	}

	// ---- feature: list / get / set / reset / toggle -----------------------------------

	// Build one feature entry, including restart-gated metadata so `list` answers
	/**
	 * @brief Constructs a JSON object describing a feature's state and any pending restart-required changes.
	 *
	 * Includes feature metadata (name, version, category, load state, etc.) and, if the feature
	 * has restart-required fields, an array of those fields with their pending status determined
	 * by comparing boot values against current live settings.
	 *
	 * @return json Feature entry with metadata and optional restart fields array.
	 */
	json FeatureEntry(Feature* f)
	{
		json entry{
			{ "name", f->GetName() },
			{ "shortName", f->GetShortName() },
			{ "loaded", f->loaded },
			{ "version", f->version },
			{ "category", std::string(f->GetCategory()) },
			{ "isCore", f->IsCore() },
			{ "inMenu", f->IsInMenu() },
		};

		const auto fields = f->GetRestartRequiredFields();
		if (!fields.empty()) {
			json restartFields = json::array();
			const auto* liveBase = reinterpret_cast<const unsigned char*>(f->GetSettingsBlob());
			const size_t liveSize = f->GetSettingsBlobSize();
			for (const auto& field : fields) {
				bool pending = false;
				// Compare against remaining bytes (not offset+size, which can overflow and turn
				// a bad metadata entry into an out-of-bounds memcmp).
				if (liveBase && field.jsonKey && field.size != 0 &&
					field.offset <= liveSize && field.size <= liveSize - field.offset) {
					const void* boot = f->GetBootValue(field.jsonKey);
					if (boot && std::memcmp(boot, liveBase + field.offset, field.size) != 0)
						pending = true;
				}
				restartFields.push_back(json{
					{ "key", field.jsonKey ? field.jsonKey : "" },
					{ "label", field.label ? field.label : "" },
					{ "pending", pending },
				});
			}
			entry["restartFields"] = restartFields;
		}
		return entry;
	}

	/**
	 * @brief Dispatches feature management operations (list, get, set, reset, toggle).
	 *
	 * Validates parameters and executes the requested feature operation, returning
	 * success or error details in JSON format.
	 *
	 * @param a_args JSON object specifying the action and operation parameters.
	 * @return JSON object containing the operation result or error information.
	 */
	json BuildFeatureResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("list"));

		if (action == "list") {
			// Marshal: FeatureEntry reads Feature::loaded and restart-gated settings bytes that
			// main-thread toggles / settings-loads mutate.
			return RunOnMainThread([]() {
				// One guard for the whole listing: FeatureEntry diffs live settings bytes against
				// boot values, which a scene override would otherwise report as a pending restart.
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json out = json::array();
				for (auto* f : Feature::GetFeatureList())
					out.push_back(FeatureEntry(f));
				return out;
			});
		}

		const std::string shortName = a_args.value("shortName", std::string{});

		if (action == "toggle") {
			// Match over the full feature list (NOT FindFeatureByShortName, which only
			// matches *loaded* features — that makes toggle one-way: you could disable a
			// feature but never re-enable it).
			Feature* target = nullptr;
			if (!shortName.empty()) {
				for (auto* f : Feature::GetFeatureList()) {
					if (f->GetShortName() == shortName) {
						target = f;
						break;
					}
				}
			}
			if (!target)
				return json{ { "error", "unknown or missing shortName" }, { "shortName", shortName } };
			if (target->IsAlwaysEnabled())
				return json{ { "error", "feature is always enabled" }, { "shortName", shortName } };
			auto* task = SKSE::GetTaskInterface();
			if (!task)
				return json{ { "error", "SKSE task interface unavailable" }, { "shortName", shortName } };
			const uint frame = EnqueuedFrame();
			// If `enabled` is omitted we flip the CURRENT value — but that read must happen on
			// the main thread INSIDE the task: computing !target->loaded here on the listener
			// thread lets concurrent toggles all observe the same stale value and enqueue
			// identical results. With an explicit `enabled`, apply it verbatim.
			// Threading contract: Feature::loaded is a public flag the render pipeline reads
			// per-frame via ForEachLoadedFeature without synchronization, hot-toggled by direct
			// assignment — touch it ONLY on the main thread. The applied value is reported via
			// the communityshaders.feature.changed event (authoritative; the response can't know an
			// implicit flip's result synchronously).
			const bool hasExplicit = a_args.contains("enabled");
			const bool explicitVal = a_args.value("enabled", false);
			task->AddTask([target, hasExplicit, explicitVal, shortName]() {
				const bool applied = hasExplicit ? explicitVal : !target->loaded;
				if (applied && !target->loaded && !g_toggledOffFeatures.contains(target))
					return;
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				if (target->loaded && !applied)
					g_toggledOffFeatures.insert(target);
				target->loaded = applied;
				globals::shaderCache->ResetActiveShaderTracking();
				if (auto* dvb = DevBenchAPI::GetDevBenchInterface001()) {
					const std::string payload = DumpForDevBench(json{ { "shortName", shortName }, { "enabled", applied } });
					dvb->EmitEvent("communityshaders.feature.changed", payload.c_str());
				}
			});
			json r{ { "action", "toggle" }, { "shortName", shortName }, { "queued", true }, { "enqueued_at_frame", frame } };
			if (hasExplicit)
				r["requested"] = explicitVal;  // implicit flip's result arrives via the event
			return r;
		}

		if (shortName.empty())
			return json{ { "error", "missing required parameter 'shortName'" }, { "action", action } };

		// get / set / reset operate on a loaded feature. FindFeatureByShortName filters on
		// Feature::loaded, which queued toggle tasks mutate on the main thread — so resolve the
		// target INSIDE the main-thread path for each action, never on the listener thread.

		if (action == "get") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json blob;
				feature->SaveSettings(blob);
				return blob;
			});
		}

		// set / reset resolve + apply on the main thread and report the real outcome: an invalid
		// shortName must NOT come back as a fake success. Synchronous (LoadSettings is fast), so
		// the lookup race is avoided AND the caller learns whether the mutation actually applied.
		if (action == "set") {
			if (!a_args.contains("settings") || !a_args["settings"].is_object())
				return json{ { "error", "missing required object parameter 'settings'" } };
			json blob = a_args["settings"];
			return RunOnMainThread([blob, shortName]() mutable -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				try {
					feature->LoadSettings(blob);
					logger::info("DevBenchBridge: feature(set, {}) applied", shortName);
					return json{ { "action", "set" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "LoadSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		if (action == "reset") {
			return RunOnMainThread([shortName]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				try {
					feature->RestoreDefaultSettings();
					logger::info("DevBenchBridge: feature(reset, {}) applied", shortName);
					return json{ { "action", "reset" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "RestoreDefaultSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		return json{ { "error", "unknown action (list|get|set|reset|toggle)" }, { "action", action } };
	}

	/**
	 * @brief Handles feature-related DevBench tool requests.
	 *
	 * Routes feature operations (list, get, set, reset, toggle) through the standard
	 * handler wrapper to ensure exceptions do not cross the DLL boundary and exactly
	 * one response is written to the output sink.
	 */
	void FeatureToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.feature", &BuildFeatureResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds inspection data for the specified kind query (state, profiler, or shader cache).
	 *
	 * @param a_args JSON object containing the inspection query; must include a required `kind` field.
	 *               Optional `filter` parameter narrows profiler results to entries whose name contains the filter string.
	 * @return JSON object with the requested inspection data, or an error object if `kind` is missing or unsupported.
	 *         For `kind="state"`, includes plugin name and frame count.
	 *         For `kind="profiler"`, includes GPU/CPU timing statistics and per-pass history samples.
	 *         For `kind="shadercache"`, includes compilation status and task/failure counts.
	 */

	json BuildInspectResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };

		if (kind == "state") {
			return json{
				{ "plugin", "CommunityShaders" },
				{ "frame_count", EnqueuedFrame() },
				{ "presented", LabPresentHealth::succeeded.load() },
				{ "presentFailure", LabPresentHealth::firstFailure.load() },
				{ "removalReason", LabPresentHealth::removalReason.load() },
			};
		}
		if (kind == "profiler") {
			const std::string filter = a_args.value("filter", std::string{});
			return RunOnMainThread([filter]() -> json {
				auto* profiler = globals::profiler;
				if (!profiler)
					return json{ { "error", "profiler unavailable" } };
				profiler->KeepActive(3600);
				json passes = json::array();
				for (const auto& r : profiler->GetStatistics()) {
					if (!r.valid)
						continue;
					if (!filter.empty() && r.name.find(filter) == std::string::npos)
						continue;
					json entry{
						{ "name", r.name },
						{ "gpuMs", r.gpuTimeMs },
						{ "gpuAvgMs", r.avgMs },
						{ "gpuSampleCount", r.totalGpuSamples }, { "sampledInLatestFrame", r.sampledInLatestFrame },
						{ "gpuP95Ms", r.p95Ms },
						{ "gpuP99Ms", r.p99Ms },
						{ "cpuMs", r.cpuTimeMs },
						{ "cpuAvgMs", r.cpuAvgMs },
					};
					json hist = json::array();
					for (uint32_t i = 0; i < r.historyCount; ++i)
						hist.push_back(r.GetHistorySample(i));
					entry["gpuHistory"] = hist;
					passes.push_back(entry);
				}
				const auto frame = profiler->GetFrameStats();
				return json{
					{ "frame", {
								   { "ms", frame.lastMs },
								   { "avgMs", frame.avgMs },
								   { "p95Ms", frame.p95Ms },
								   { "p99Ms", frame.p99Ms },
								   { "samples", frame.count },
								   { "frameGeneration", globals::features::upscaling.IsFrameGenerationActive() },
							   } },
					{ "totalGpuMs", profiler->GetTotalTimeMs() },
					{ "totalCpuMs", profiler->GetCpuTotalTimeMs() },
					{ "frame_count", EnqueuedFrame() },
				{ "presented", LabPresentHealth::succeeded.load() },
				{ "presentFailure", LabPresentHealth::firstFailure.load() },
				{ "removalReason", LabPresentHealth::removalReason.load() },
					{ "passes", passes },
				};
			});
		}
		if (kind == "shadercache") {
			// Built from thread-safe ShaderCache accessors. Poll completedTasks against a
			// pre-deploy snapshot to know a hot-reloaded shader finished; a rising
			// failedTasks / currentFailedCount surfaces an otherwise-invisible failed compile.
			auto* cache = globals::shaderCache;
			if (!cache)
				return json{ { "error", "shader cache unavailable" } };
			// A changed total means matrix work began while standalonePending was read, so idle can't be claimed.
			const uint64_t totalBefore = cache->GetTotalTasks();
			const bool compiling = cache->IsCompiling();
			const uint32_t standalonePending = cache->GetStandalonePending();
			const uint64_t totalTasks = cache->GetTotalTasks();
			return json{
				{ "compiling", compiling || totalTasks != totalBefore },
				{ "standalonePending", standalonePending },
				{ "completedTasks", cache->GetCompletedTasks() },
				{ "totalTasks", totalTasks },
				{ "failedTasks", cache->GetFailedTasks() },
				{ "currentFailedCount", cache->GetCurrentFailedCount() },
				{ "frame_count", EnqueuedFrame() },
				{ "presented", LabPresentHealth::succeeded.load() },
				{ "presentFailure", LabPresentHealth::firstFailure.load() },
				{ "removalReason", LabPresentHealth::removalReason.load() },
			};
		}
		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "state", "shadercache", "profiler" }) } };
	}

	/**
	 * @brief Handles DevBench inspection requests for plugin state, profiler metrics, and shader cache status.
	 */
	void InspectToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.inspect", &BuildInspectResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Dispatches shader cache operations (clear or deleteDisk) to the main thread.
	 *
	 * Validates that the shader cache and task interface are available, then enqueues
	 * the requested operation on the main thread. Returns immediately with a queued status
	 * or an error if preconditions are not met.
	 *
	 * @param a_args JSON object containing an optional "action" field ("clear" or "deleteDisk").
	 * @return JSON object with `{ action, queued, enqueued_at_frame, note }` on success,
	 *         or `{ error, ... }` if the shader cache is unavailable, task interface is unavailable,
	 *         or action is unrecognized.
	 */

	json BuildShadercacheResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		auto* cache = globals::shaderCache;
		if (!cache)
			return json{ { "error", "shader cache unavailable" } };
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		const uint frame = EnqueuedFrame();

		// Mutating cache ops touch the live ShaderCache (and, for deleteDisk, the filesystem)
		// — marshal to the main thread. Recompiles are observable via inspect(kind=shadercache)
		// + the communityshaders.shaderRecompiled event. NOTE clear vs deleteDisk: clear only drops
		// the in-memory maps, so with the disk cache enabled shaders reload from Data/ShaderCache
		// rather than recompiling — only deleteDisk guarantees a cold recompile.
		if (action == "clear") {
			task->AddTask([cache]() { cache->Clear(); });
			return json{ { "action", "clear" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "in-memory cache dropped; shaders reload from the disk cache if present, else recompile (use deleteDisk to force a cold recompile)" } };
		}
		if (action == "deleteDisk") {
			// Delete on disk AND drop the in-memory cache — otherwise existing variants keep
			// serving from memory and the promised full recompile never happens (mirrors
			// PerformClearShaderCache and the ShaderCache invalidation path).
			task->AddTask([cache]() {
				cache->DeleteDiskCache();
				cache->Clear();
			});
			return json{ { "action", "deleteDisk" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "on-disk + in-memory shader cache cleared; a full recompile follows (cold-compile benchmark)" } };
		}
		return json{ { "error", "unknown action (clear|deleteDisk)" }, { "action", action } };
	}

	/**
	 * @brief Processes DevBench requests for shader cache operations.
	 */
	void ShadercacheToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.shadercache", &BuildShadercacheResult, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds a JSON response for a capture request.
	 *
	 * Processes RenderDoc or screenshot capture operations based on the `kind` parameter.
	 * Validates feature availability and queues the capture on the main thread.
	 *
	 * @param a_args JSON object containing `kind` (required) and optional `frames` for RenderDoc.
	 * @return JSON response indicating queued state or error details.
	 */

	json BuildCaptureResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };
		const uint frame = EnqueuedFrame();

		if (kind == "renderdoc") {
			uint32_t frameCount = 1;
			if (a_args.contains("frames") && a_args["frames"].is_number())
				frameCount = static_cast<uint32_t>(std::clamp(a_args["frames"].get<int>(), 1, 120));
			// All on the main thread: Feature::loaded is mutated by queued toggle tasks there,
			// and TriggerCapture invalidates RenderDoc's non-atomic capture-list cache the
			// UI/render thread reads.
			return RunOnMainThread([frameCount, frame]() -> json {
				auto* renderDoc = &globals::features::renderDoc;
				if (!globals::features::developerTools.loaded)
					return json{ { "error", "Developer Tools feature is not loaded" }, { "hint", "communityshaders.feature(action='list') shows DeveloperTools.loaded" } };
				if (!renderDoc->IsAvailable())
					return json{ { "error", "RenderDoc API not available — attach RenderDoc or load the in-app DLL" } };
				if (frameCount == 1)
					renderDoc->TriggerCapture();
				else
					renderDoc->TriggerMultiFrameCapture(frameCount);
				return json{ { "queued", true }, { "kind", "renderdoc" }, { "frames", frameCount }, { "enqueued_at_frame", frame } };
			});
		}

		if (kind == "screenshot") {
			// loaded read on the main thread (toggle tasks mutate it); the request flag is atomic.
			return RunOnMainThread([frame]() -> json {
				auto* shot = &globals::features::screenshotFeature;
				if (!shot->loaded)
					return json{ { "error", "Screenshot feature is not loaded" } };
				shot->captureRequested.store(true, std::memory_order_release);
				return json{ { "queued", true }, { "kind", "screenshot" }, { "enqueued_at_frame", frame } };
			});
		}

		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "renderdoc", "screenshot" }) } };
	}

	/**
	 * @brief Processes capture requests for RenderDoc and screenshot operations.
	 *
	 * DevBench tool handler that triggers RenderDoc frame captures or screenshot
	 * captures based on the provided `kind` parameter.
	 */
	void CaptureToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.capture", &BuildCaptureResult, a_argsJson, a_sink, a_write);
	}

	// ---- nvperf: status / metrics / capture / cancel / result ---------------------------

	const char* CaptureStateName(NvPerf::CaptureState a_state)
	{
		switch (a_state) {
		case NvPerf::CaptureState::Waiting:
			return "waiting";
		case NvPerf::CaptureState::Capturing:
			return "capturing";
		case NvPerf::CaptureState::Decoding:
			return "decoding";
		case NvPerf::CaptureState::Done:
			return "done";
		case NvPerf::CaptureState::Failed:
			return "failed";
		default:
			return "idle";
		}
	}

	json StatusJson(const NvPerf::Status& a_status)
	{
		return json{ { "state", CaptureStateName(a_status.state) }, { "captureId", a_status.captureId }, { "sample", a_status.sample },
			{ "samples", a_status.samples }, { "pass", a_status.pass }, { "passes", a_status.passes }, { "error", a_status.error } };
	}

	json MetricJson(const NvPerf::MetricRequest& a_metric)
	{
		return json{ { "metric", NvPerf::FormatMetric(a_metric) }, { "label", NvPerf::MetricLabel(a_metric) } };
	}

	/**
	 * @brief Serializes a capture result: the per-filter summary always, every range of every sample on request.
	 *
	 * Summary values are per frame and keyed by metric label, perSample holds them per sample; a value no replay pass completed is null.
	 */
	json CaptureResultJson(const NvPerf::CaptureResult& a_result, bool a_detail)
	{
		json metrics = json::array();
		std::vector<std::string> labels;
		for (const auto& metric : a_result.metrics) {
			metrics.push_back(MetricJson(metric));
			labels.push_back(NvPerf::MetricLabel(metric));
		}
		json unsupported = json::array();
		for (const auto& metric : a_result.unsupportedMetrics)
			unsupported.push_back(MetricJson(metric));
		const auto number = [](double a_value) { return std::isnan(a_value) ? json(nullptr) : json(a_value); };
		const auto values = [&](const std::vector<double>& a_values) {
			json out = json::object();
			for (std::size_t m = 0; m < labels.size() && m < a_values.size(); ++m)
				out[labels[m]] = number(a_values[m]);
			return out;
		};
		const auto perSample = [&](const std::vector<std::vector<double>>& a_series) {
			json out = json::object();
			for (std::size_t m = 0; m < labels.size() && m < a_series.size(); ++m) {
				json column = json::array();
				for (const double value : a_series[m])
					column.push_back(number(value));
				out[labels[m]] = std::move(column);
			}
			return out;
		};
		json summary = json::array();
		for (const auto& entry : a_result.summary)
			summary.push_back(json{ { "range", entry.name }, { "perFrame", entry.occurrencesPerFrame }, { "incomplete", entry.incomplete },
				{ "values", values(entry.values) }, { "perSample", perSample(entry.perSample) } });
		json out{ { "captureId", a_result.id }, { "success", a_result.success }, { "error", a_result.error }, { "chip", a_result.chipName },
			{ "startFrame", a_result.startFrame }, { "endFrame", a_result.endFrame }, { "samples", a_result.samples },
			{ "passesPerSample", a_result.passesPerSample }, { "droppedRanges", a_result.droppedRanges },
			{ "droppedTraceBytes", a_result.droppedTraceBytes }, { "ranges", a_result.ranges }, { "metrics", std::move(metrics) },
			{ "unsupportedMetrics", std::move(unsupported) }, { "summary", std::move(summary) }, { "csvPath", Util::PathHelpers::ToUtf8(a_result.csvPath) } };
		if (a_detail) {
			json ranges = json::array();
			for (const auto& range : a_result.rangeResults)
				ranges.push_back(json{ { "sample", range.sample }, { "range", range.name }, { "path", range.path }, { "occurrence", range.occurrence },
					{ "values", values(range.values) } });
			out["rangeResults"] = std::move(ranges);
		}
		return out;
	}

	/**
	 * @brief Builds the response of the communityshaders.nvperf tool.
	 *
	 * Captures run over the next frames on the render thread, so `capture` only queues one and returns its id; poll
	 * `result` (or wait for the communityshaders.nvperf.completed event) for its counters. No call here touches the
	 * immediate context, so none marshals to the main thread.
	 */
	json BuildNvPerfResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action.empty())
			return json{ { "error", "missing required parameter 'action'" } };

		if (action == "status") {
			NvPerf::Probe();
			const auto device = NvPerf::GetDeviceInfo();
			return json{ { "built", device.built }, { "available", device.available }, { "gpuSupported", device.gpuSupported },
				{ "device", device.deviceName }, { "chip", device.chipName }, { "deviceError", device.error },
				{ "library", Util::PathHelpers::ToUtf8(device.libraryPath) }, { "capture", StatusJson(NvPerf::GetStatus()) } };
		}

		if (action == "metrics") {
			json metrics = json::array();
			for (const auto& metric : NvPerf::DefaultMetrics())
				metrics.push_back(MetricJson(metric));
			return json{ { "defaults", std::move(metrics) },
				{ "kinds", json::array({ "counter", "ratio", "throughput", "active", "elapsed", "percycle" }) } };
		}

		if (action == "capture") {
			NvPerf::CaptureConfiguration configuration;
			if (a_args.contains("metrics")) {
				if (!a_args["metrics"].is_array())
					return json{ { "error", "metrics must be an array of \"name[:kind]\" strings" } };
				for (const auto& entry : a_args["metrics"]) {
					if (!entry.is_string())
						return json{ { "error", "metrics must be an array of \"name[:kind]\" strings" } };
					NvPerf::MetricRequest metric;
					std::string error;
					if (!NvPerf::ParseMetric(entry.get<std::string>(), metric, error))
						return json{ { "error", error } };
					configuration.metrics.push_back(std::move(metric));
				}
			}
			if (a_args.contains("ranges")) {
				if (!a_args["ranges"].is_array())
					return json{ { "error", "ranges must be an array of strings" } };
				for (const auto& entry : a_args["ranges"]) {
					if (!entry.is_string() || entry.get<std::string>().empty())
						return json{ { "error", "ranges must be an array of non-empty strings" } };
					configuration.ranges.push_back(entry.get<std::string>());
				}
			}
			configuration.samples = a_args.value("samples", 1u);
			configuration.delayFrames = a_args.value("delayFrames", 0u);
			configuration.nestingLevels = static_cast<std::uint16_t>(std::clamp(a_args.value("nestingLevels", 1u), 0u, 0xFFFFu));
			std::uint64_t captureId = 0;
			std::string error;
			if (!NvPerf::RequestCapture(configuration, captureId, error))
				return json{ { "error", error } };
			return json{ { "queued", true }, { "captureId", captureId }, { "enqueued_at_frame", EnqueuedFrame() } };
		}

		if (action == "cancel") {
			NvPerf::CancelCapture();
			return json{ { "cancelRequested", true }, { "capture", StatusJson(NvPerf::GetStatus()) } };
		}

		if (action == "result") {
			const auto status = NvPerf::GetStatus();
			const auto result = NvPerf::LatestResult();
			const std::uint64_t wanted = a_args.value("captureId", result ? result->id : status.captureId);
			if (result && result->id == wanted)
				return CaptureResultJson(*result, a_args.value("detail", false));
			if (status.captureId == wanted && wanted)
				return json{ { "pending", true }, { "capture", StatusJson(status) } };
			return json{ { "error", "no such capture" }, { "captureId", wanted } };
		}

		return json{ { "error", "unknown action (status|metrics|capture|cancel|result)" }, { "action", action } };
	}

	void ReceiverTrialToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.receivertrial", &ReceiverTrial::Control, a_argsJson, a_sink, a_write);
	}

	void NvPerfToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.nvperf", &BuildNvPerfResult, a_argsJson, a_sink, a_write);
	}

	// ---- frames: start / stop / status / read --------------------------------------------

	constexpr double kMsRounding = 1e4;  // 4 decimals keeps a 10 s window around 60 KB

	/** @brief Serializes the recorder state without the frames. */
	json FrameStatusJson(const FrameRecorder::Status& a_status)
	{
		return json{ { "id", a_status.id }, { "recording", a_status.recording }, { "frames", a_status.frames }, { "full", a_status.full } };
	}

	/** @brief Rounds a duration to kMsRounding precision. */
	json RoundedMs(double a_ms)
	{
		return json(std::round(a_ms * kMsRounding) / kMsRounding);
	}

	/** @brief Serializes a recording as one array per column, one entry per frame. */
	json RecordingJson(const FrameRecorder::Recording& a_recording)
	{
		json frameMs = json::array(), threadCpu = json::array(), processCpu = json::array(), frameGeneration = json::array();
		for (const auto& frame : a_recording.frames) {
			frameMs.push_back(RoundedMs(frame.frameMs));
			threadCpu.push_back(RoundedMs(frame.presentThreadCpuMs));
			processCpu.push_back(RoundedMs(frame.processCpuMs));
			frameGeneration.push_back(frame.frameGeneration);
		}
		auto out = FrameStatusJson({ .id = a_recording.id, .recording = a_recording.recording, .full = a_recording.full, .frames = a_recording.frames.size() });
		out["tscHz"] = a_recording.tscHz;
		out["presentThreadId"] = a_recording.presentThreadId;
		out["columns"] = json{ { "frameMs", std::move(frameMs) }, { "presentThreadCpuMs", std::move(threadCpu) },
			{ "processCpuMs", std::move(processCpu) }, { "frameGeneration", std::move(frameGeneration) } };
		return out;
	}

	/**
	 * @brief Builds the response of the communityshaders.frames tool.
	 *
	 * Start and stop take effect at the next Present on the render thread; nothing here touches game state, so none
	 * marshals to the main thread.
	 */
	json BuildFramesResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action == "start") {
			std::uint64_t id = 0;
			std::string error;
			if (!FrameRecorder::Start(id, error))
				return json{ { "error", error } };
			return json{ { "id", id } };
		}
		if (action == "stop") {
			FrameRecorder::Stop();
			return FrameStatusJson(FrameRecorder::GetStatus());
		}
		if (action == "status")
			return FrameStatusJson(FrameRecorder::GetStatus());
		if (action == "read")
			return RecordingJson(*FrameRecorder::Read());
		return json{ { "error", "unknown action (start|stop|status|read)" }, { "action", action } };
	}

	/** @brief DevBench entry point of the communityshaders.frames tool. */
	void FramesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.frames", &BuildFramesResult, a_argsJson, a_sink, a_write);
	}

	void BatchToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.batches", &OfflineBatches::Control, a_argsJson, a_sink, a_write);
	}

	void LodToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.lodbatches", [](const json& args) -> json {
			return RunOnMainThread([args] { return LodBatches::Control(args); });
		}, a_argsJson, a_sink, a_write);
	}

	std::mutex drawArm;

	bool DrawTrialBusy()
	{
		return DrawSurvey::Busy() || LabDepth::OcclusionBusy() || LabIndirect::Busy() ||
		       LabInstances::Busy() || WaterBatch::Busy() || LiveStream::Busy() || ShadowLab::Busy() || LabGpuReplay::Busy();
	}

	void GpuReplayToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.gpureplay", [](const json& args) -> json {
			const auto action = args.value("action", "status");
			if (action == "state")
				return { { "busy", LabGpuReplay::Busy() } };
			if (action == "cancel")
				return { { "stopping", LabGpuReplay::Cancel(args.value("id", 0u)) } };
			if (action == "capture") {
				std::scoped_lock lock(drawArm);
				if (DrawTrialBusy())
					return { { "queued", false }, { "busy", true } };
				if (REL::Module::get().version() != SKSE::RUNTIME_SSE_1_5_97)
					return { { "available", false } };
				constexpr auto manifest = R"(Data\SKSE\Plugins\CommunityShaders\LodBatches.json)";
				constexpr auto shader = R"(Data\SKSE\Plugins\CommunityShaders\LabCulling.hlsl)";
				const bool saveDepth = args.value("saveDepth", false);
				uint32_t id{};
				const bool paired = args.value("paired", false);
				if (paired && !DrawSurvey::Installed())
					return { { "error", "Paired replay requires DrawSurvey.enable at startup" } };
				const auto queued = LabGpuReplay::Arm(manifest, shader, args.value("frames", saveDepth ? 1u : 4u),
					args.value("minimumPixels", 0.f), saveDepth, args.value("layout", 0u),
					args.value("frustumOnly", false), args.value("timing", false), args.value("prepass", false), &id,
					args.value("boxPadding", -1.f), paired);
				return { { "queued", queued }, { "id", id } };
			}
			if (action != "status")
				return { { "error", "unknown GPU replay action" } };
			if (LabGpuReplay::Busy())
				return { { "busy", true } };
			auto report = LabGpuReplay::Read();
			if (!report)
				return { { "busy", false }, { "ready", false } };
			if (args.contains("id") && args["id"] != report->id)
				return { { "error", "GPU replay capture id mismatch" } };
			auto rows = json::array();
			for (auto& f : report->samples)
				rows.push_back({ { "frame", f.frame }, { "cpuVisible", f.cpuVisible }, { "gpuVisible", f.gpuVisible },
					{ "cpuTriangles", f.cpuTriangles }, { "gpuTriangles", f.gpuTriangles },
					{ "submitted", { { "paired", f.submitted.paired }, { "packets", f.submitted.Count() },
						{ "full", f.submitted.full }, { "mixed", f.submitted.mixed }, { "empty", f.submitted.empty },
						{ "original", f.submitted.original }, { "nativeSpan", f.submitted.nativeSpan }, { "compact", f.submitted.compact } } },
					{ "extraVisible", f.extraVisible }, { "cpuMs", f.cpuMs ? json(*f.cpuMs) : json(nullptr) },
					{ "gpuMs", f.gpuMs ? json(*f.gpuMs) : json(nullptr) },
					{ "invalidOutput", f.invalidOutput }, { "usedDepth", f.usedDepth }, { "depthStatus", f.depthStatus }, { "falseRejects", f.falseRejects } });
			return { { "busy", false }, { "ready", true }, { "requested", report->framesRequested }, { "error", report->error },
				{ "id", report->id }, { "sceneKey", report->sceneKey },
				{ "boxPadding", report->boxPadding }, { "boxMembers", report->boxMembers }, { "paired", report->paired },
				{ "groups", report->groups }, { "instances", report->instances }, { "missed", report->missedSamples },
				{ "layout", report->layout }, { "roots", report->roots }, { "spatialRecords", report->spatialRecords },
				{ "frustumOnly", report->frustumOnly }, { "timing", report->timing }, { "prepass", report->prepass },
				{ "depthFile", report->depthFile }, { "frames", std::move(rows) } };
		}, a_argsJson, a_sink, a_write);
	}

	void ReflectionsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.reflectiontrial", &WaterReflectionCubemapFix::LabControl, a_argsJson, a_sink, a_write);
	}

	void LightsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.lightattach", &LightAttachSurvey::Control, a_argsJson, a_sink, a_write);
	}

	// Serialize only the short arming transitions, never a renderer callback
	// or queued main-thread task. A single draw can have just one owner.
	json ArmDrawTrial(const json& args, json (*control)(const json&))
	{
		std::scoped_lock lock(drawArm);
		if (control == &WaterBatch::Control) {
			if (!DrawSurvey::WaterInstalled())
				return { { "error", "SE 1.5.97 with WaterBatch.enable at startup is required" } };
		} else if (!DrawSurvey::Installed()) {
			return { { "error", "SE 1.5.97 with DrawSurvey.enable at startup is required" } };
		}
		if (DrawTrialBusy())
			return { { "error", "Wait for the active D3D11 draw trial" } };
		return control(args);
	}

	void IndirectToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.indirect", [](const json& args) -> json {
			const auto action = args.value("action", "status");
			if (action == "audit" || action == "on" || action == "span" || action == "compact" ||
			    action == "verify" || action == "early")
				return ArmDrawTrial(args, &LabIndirect::Control);
			return LabIndirect::Control(args);
		}, a_argsJson, a_sink, a_write);
	}

	void WaterBatchHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.waterbatch", [](const json& args) -> json {
			if (args.value("action", "status") == "arm")
				return ArmDrawTrial(args, &WaterBatch::Control);
			return WaterBatch::Control(args);
		}, a_argsJson, a_sink, a_write);
	}

	void LiveStreamToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.livestream", [](const json& args) -> json {
			if (args.value("action", "status") == "arm")
				return ArmDrawTrial(args, &LiveStream::Control);
			return LiveStream::Control(args);
		}, a_argsJson, a_sink, a_write);
	}

	void InstancesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.instances", [](const json& args) -> json {
			const auto action = args.value("action", "status");
			if (action == "arm")
				return ArmDrawTrial(args, &LabInstances::Control);
			return LabInstances::Control(args);
		}, a_argsJson, a_sink, a_write);
	}

	void ShadowLabToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.shadowlab", [](const json& args) -> json {
			const auto action = args.value("action", "status");
			if (action == "capture" || action == "apply-proxy")
				return ArmDrawTrial(args, &ShadowLab::Control);
			return ShadowLab::Control(args);
		}, a_argsJson, a_sink, a_write);
	}

	void TransformsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.transforms", &LabTransforms::Control, a_argsJson, a_sink, a_write);
	}

	void WorldPackToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.worldpack", &WorldPack::Control, a_argsJson, a_sink, a_write);
	}

	void UtilityTrialToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.utilityworld", &UtilityTrial::Control, a_argsJson, a_sink, a_write);
	}

	void MotionHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.motion", &FramePipeline::Motion::Control, a_argsJson, a_sink, a_write);
	}

	void FramePipelineHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.framepipeline", &FramePipeline::Control, a_argsJson, a_sink, a_write);
	}

	void NativeCommitHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.nativecommit", &FramePipeline::NativeCommit::Control, a_argsJson, a_sink, a_write);
	}

	void InverseProbeHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.inverseprobe", &LightingInverseControl, a_argsJson, a_sink, a_write);
	}

	void PixelRunsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.pixelruns", &PixelRuns::Control, a_argsJson, a_sink, a_write);
	}

	void LightWalkToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.lightwalk", &LightWalk::Control, a_argsJson, a_sink, a_write);
	}

	void TechniquesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.techniques", &TechniqueLab::Control, a_argsJson, a_sink, a_write);
	}

	void GrassToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.grass", [](const json& args) -> json {
			return RunOnMainThread([args] {
				const auto action = args.value("action", "status");
				if (action == "collision-set" || action == "collision-status" || action == "collision-cancel")
					return globals::features::grassCollision.ControlCollisionTrial(args, std::string_view(action).substr(10));
				return globals::features::grassOptimizations.Control(args);
			});
		}, a_argsJson, a_sink, a_write);
	}

	void DepthToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.depthsurvey", [](const json& args) -> json {
			const auto action = args.value("action", "status");
			if (action == "occlusion-capture") {
				std::scoped_lock lock(drawArm);
				if (!DrawSurvey::Installed())
					return { { "error", "SE 1.5.97 with DrawSurvey.enable at startup is required" } };
				if (DrawTrialBusy())
					return { { "error", "Wait for the active D3D11 draw trial" } };
				const auto frames = args.value("frames", 180);
				const auto stride = args.value("stride", 512);
				const auto budget = args.value("budget", 16);
				const auto probe = args.value("probeMode", 0);
				if (frames < 1 || frames > 360 || stride < 1 || stride > 32768 || budget < 1 || budget > 16 || probe < 0 || probe > 3)
					return { { "error", "Expected frames 1..360, stride 1..32768, budget 1..16 and probeMode 0..3" } };
				return { { "queued", LabDepth::ArmOcclusion(frames, stride, budget, static_cast<DepthOcclusion::Mode>(probe)) } };
			}
			if (action == "occlusion-status") {
				if (LabDepth::OcclusionBusy())
					return { { "busy", true } };
				const auto result = LabDepth::ReadOcclusion();
				if (!result)
					return { { "busy", false }, { "ready", false } };
				const auto id = args.value("id", result->captureId);
				if (id != result->captureId)
					return { { "error", "Capture id is no longer available" }, { "id", result->captureId } };
				const auto& report = result->report;
				const auto offset = args.value("offset", 0);
				const auto limit = args.value("limit", 128);
				if (offset < 0 || static_cast<size_t>(offset) > report.samples.size() || limit < 1 || limit > 512)
					return { { "error", "Expected a valid offset and a limit in 1..512" } };
				const auto end = std::min(report.samples.size(), static_cast<size_t>(offset + limit));
				auto samples = json::array();
				for (size_t i = offset; i < end; ++i) {
					const auto& sample = report.samples[i];
					samples.push_back({
						{ "frame", sample.frame }, { "ordinal", sample.ordinal }, { "material", static_cast<int>(sample.material) },
						{ "indexCount", sample.indexCount }, { "depthFunc", static_cast<int>(sample.depthFunc) },
						{ "dispatchOrdinal", sample.dispatchOrdinal }, { "technique", sample.technique },
						{ "cpuMs", sample.cpuMs ? json(*sample.cpuMs) : json(nullptr) },
						{ "gpuMs", sample.gpuMs ? json(*sample.gpuMs) : json(nullptr) },
						{ "status", static_cast<int>(sample.status) }, { "survivingSamples", sample.survivingSamples }
					});
				}
				return {
					{ "busy", false }, { "ready", true }, { "id", result->captureId }, { "measuredFrames", result->measuredFrames },
					{ "frames", report.frames }, { "stride", report.stride }, { "budget", report.budget },
					{ "probeMode", static_cast<int>(report.mode) },
					{ "queryFailure", report.queryFailure }, { "budgetDropped", report.budgetDropped }, { "calls", report.calls },
					{ "totalSamples", report.samples.size() }, { "offset", offset },
					{ "nextOffset", end < report.samples.size() ? json(end) : json(nullptr) }, { "samples", std::move(samples) }
				};
			}
			if (action == "capture") {
				int mode = args.value("mode", 0);
				if (mode < 0 || mode > 2)
					return { { "error", "Expected mode 0..2" } };
				return { { "queued", LabDepth::Arm(args.value("frames", 90u), static_cast<LabDepth::Mode>(mode)) } };
			}
			if (action != "status")
				return { { "error", "Unknown depth survey action" } };
			auto report = LabDepth::Read();
			if (!report)
				return { { "busy", true } };
			auto frames = json::array();
			for (auto& f : report->frames) {
				auto s = json::array();
				for (uint32_t i=0; i<f.sampleCount; ++i) {
					const auto& p = f.samples[i];
					json row = { { "stage", static_cast<int>(p.stage) }, { "cpuMs", p.cpuMs } };
					if (p.gpuMs)
						row["gpuMs"] = *p.gpuMs;
					s.push_back(std::move(row));
				}
				frames.push_back({ { "frame", f.number }, { "skipped", f.omittedScopes }, { "status", static_cast<int>(f.gpuStatus) }, { "calls", f.depthCalls }, { "passes", f.passes }, { "terrainExtra", f.terrainExtraCalls }, { "scopes", std::move(s) } });
			}
			return { { "busy", false }, { "mode", static_cast<int>(report->mode) }, { "id", report->captureId }, { "failed", report->queryFailure }, { "frames", std::move(frames) } };
		}, a_argsJson, a_sink, a_write);
	}

	void CascadesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.cascades", [](const json& args) -> json {
			if (args.value("action", "status") == "capture")
				return { { "queued", LabShadow::Arm(args.value("frames", 90u), args.value("activity", false)) } };
			if (LabShadow::Busy())
				return { { "busy", true } };
			auto report = LabShadow::Read();
			if (!report)
				return { { "busy", false }, { "ready", false } };
			auto frames = json::array();
			for (auto& f : report->frames) {
				auto s = json::array();
				for (auto& p : f.scopes) {
					json row = { { "cascade", p.cascade }, { "cpuMs", p.cpuMs } };
					if (p.gpuMs)
						row["gpuMs"] = *p.gpuMs;
					if (p.activity)
						row["activity"] = { { "iaVertices", p.activity->iaVertices }, { "iaPrimitives", p.activity->iaPrimitives },
							{ "vs", p.activity->vs }, { "ps", p.activity->ps }, { "cs", p.activity->cs } };
					if (p.map) {
						row["matrix"] = p.map->lightTransform;
						row["viewport"] = p.map->viewport;
						row["texel"] = p.map->unitsPerTexel;
						row["clear"] = p.map->clear;
					}
					s.push_back(std::move(row));
				}
				frames.push_back({ { "frame", f.number }, { "presentSerial", f.presentSerial }, { "scene", f.scene },
					{ "presentQpc", f.presentQpc }, { "eligible", f.eligible }, { "skipped", f.omittedScopes }, { "unavailable", f.noQuerySlot || f.invalidGpu }, { "scopes", std::move(s) } });
			}
			return { { "busy", false }, { "ready", true }, { "id", report->captureId }, { "failed", report->queryFailure }, { "activity", report->activityRequested }, { "frames", std::move(frames) } };
		}, a_argsJson, a_sink, a_write);
	}

	void SurveyToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.survey", [](const json& args) -> json {
			if (args.value("action", "status") == "capture")
				return ArmDrawTrial(args, &DrawSurvey::Control);
			return DrawSurvey::Control(args);
		}, a_argsJson, a_sink, a_write);
	}

	void WaterTilesToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.watertiles", [](const json& args) -> json {
			return RunOnMainThread([args] { return OfflineBatches::WaterControl(args); });
		}, a_argsJson, a_sink, a_write);
	}

	/**
	 * @brief Builds a JSON response for global settings operations.
	 *
	 * Enqueues a main-thread task to perform the specified action on the global Community Shaders
	 * configuration. Returns immediately with queuing status and frame information.
	 *
	 * @param a_args JSON object containing an "action" field: `save`, `load`, or `reset`.
	 * @return JSON object with `action`, `queued`, and `enqueued_at_frame` on success;
	 *         `error` and optionally `action` on validation failure.
	 */

	json BuildSettingsResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{});
		if (action.empty())
			return json{ { "error", "missing required parameter 'action'" } };
		auto* state = globals::state;
		if (!state)
			return json{ { "error", "State singleton unavailable" } };
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		const uint frame = EnqueuedFrame();

		// State::Save/Load read and write the on-disk USER config and touch every feature's
		// settings; both must run on the main thread for the same reason feature(set) does.
		// Contain failures inside the task: RunHandler's guard no longer applies once this runs
		// on SKSE's queue, so a malformed config / Save|Load throw would unwind on the game
		// thread after we already replied "queued". Degrade to a logged error instead.
		if (action == "save") {
			task->AddTask([state]() {
				try {
					state->Save();
					logger::info("DevBenchBridge: settings(save) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(save) failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(save) failed (unknown)");
				}
			});
			return json{ { "action", "save" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "load") {
			task->AddTask([state]() {
				try {
					state->Load(/*allowReload=*/true);
					logger::info("DevBenchBridge: settings(load) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(load) failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(load) failed (unknown)");
				}
			});
			return json{ { "action", "load" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "reset") {
			// Restore every feature to its defaults, then persist. Mirrors what the UI's
			// global reset does: per-feature RestoreDefaultSettings followed by a Save.
			task->AddTask([state]() {
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				for (auto* f : Feature::GetFeatureList()) {
					try {
						f->RestoreDefaultSettings();
					} catch (const std::exception& e) {
						logger::error("DevBenchBridge: settings(reset) {} threw: {}", f->GetShortName(), e.what());
					} catch (...) {
						logger::error("DevBenchBridge: settings(reset) {} threw (unknown)", f->GetShortName());
					}
				}
				try {
					state->Save();
					logger::info("DevBenchBridge: settings(reset) applied");
				} catch (const std::exception& e) {
					logger::error("DevBenchBridge: settings(reset) save failed: {}", e.what());
				} catch (...) {
					logger::error("DevBenchBridge: settings(reset) save failed (unknown)");
				}
			});
			return json{ { "action", "reset" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		return json{ { "error", "unknown action (save|load|reset)" }, { "action", action } };
	}

	/**
	 * @brief Processes DevBench settings tool requests (save, load, reset).
	 */
	void SettingsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.settings", &BuildSettingsResult, a_argsJson, a_sink, a_write);
	}

	/** @brief Every known dev flag and its value, as {"flags": {name: value}}. */
	json DevFlagsJson()
	{
		json flags = json::object();
		for (const auto& [name, value] : DevFlags::List())
			flags[name] = value;
		return json{ { "flags", std::move(flags) } };
	}

	/**
	 * @brief Builds the response of the communityshaders.devflags tool.
	 *
	 * Flags are atomics read on any thread, so nothing marshals to the main thread.
	 */
	json BuildDevFlagsResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string{ "list" });
		if (action == "set") {
			const auto flags = a_args.find("flags");
			if (flags == a_args.end() || !flags->is_object())
				return json{ { "error", "set needs flags: {name: bool}" } };
			for (const auto& item : flags->items()) {
				if (!item.value().is_boolean())
					return json{ { "error", "flag values must be booleans" }, { "flag", item.key() } };
			}
			for (const auto& item : flags->items())
				DevFlags::Set(item.key(), item.value().get<bool>());
			return DevFlagsJson();
		}
		if (action == "reset")
			DevFlags::Reset();
		else if (action != "list")
			return json{ { "error", "unknown action (set|list|reset)" }, { "action", action } };
		return DevFlagsJson();
	}

	/** @brief DevBench entry point of the communityshaders.devflags tool. */
	void DevFlagsToolHandler(void*, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		RunHandler("communityshaders.devflags", &BuildDevFlagsResult, a_argsJson, a_sink, a_write);
	}
}

namespace DevBenchBridge
{
	/**
	 * @brief Registers Community Shaders tools with the DevBench API if available.
	 *
	 * Registers tools for feature management, engine state inspection, shader cache control,
	 * frame capture, per-frame timing, settings persistence and dev flags, provided the DevBench interface is available.
	 */
	void Install()
	{
		auto* dvb = DevBenchAPI::GetDevBenchInterface001();
		if (!dvb) {
			logger::info("DevBenchBridge: devbench not present; CS tools not registered");
			return;
		}
		logger::info("DevBenchBridge: devbench build {} present — registering CS tools", dvb->GetBuildNumber());

		// Namespaced tool names — devbench's registry is shared across plugins, so bare
		// names ("feature", "inspect"…) could collide with devbench's own or another mod's.
		// Descriptors preserve the actions/kinds/inputSchema of CS's former embedded server
		// so existing MCP clients keep working under the new prefix.

		static constexpr const char* featureDesc =
			R"({"description":"All Community Shaders graphics-feature operations — enumerate, inspect settings, mutate settings, restore defaults, toggle on/off. Action-dispatched. list: returns an array of {name,shortName,loaded,version,category,isCore,inMenu}; features with restart-gated settings also include restartFields:[{key,label,pending}]. get: params shortName, returns the SaveSettings blob (null if the feature has no override; set/reset then no-op). set: params shortName, settings (object). reset: params shortName, calls RestoreDefaultSettings. toggle: params shortName, enabled (boolean, OPTIONAL — omit to flip the current loaded state); flips Feature::loaded.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["list","get","set","reset","toggle"]},"shortName":{"type":"string"},"settings":{"type":"object"},"enabled":{"type":"boolean"}}}})";
		dvb->RegisterTool("communityshaders.feature", featureDesc, &FeatureToolHandler, nullptr);

		static constexpr const char* inspectDesc =
			R"({"description":"Read non-feature Community Shaders engine state. Kind-dispatched; response is a JSON object. kind=state -> {plugin,frame_count}. kind=shadercache -> {compiling,standalonePending (on-demand compiles that compiling does not count),completedTasks,totalTasks,failedTasks,currentFailedCount,frame_count}. kind=profiler -> {frame:{ms,avgMs,p95Ms,p99Ms,samples,frameGeneration} (engine-frame wall clock; presents run ~2x when frameGeneration),totalGpuMs,totalCpuMs,frame_count,passes:[{name,gpuMs,gpuAvgMs,gpuP95Ms,gpuP99Ms,cpuMs,cpuAvgMs,gpuHistory:[...]}]}; optional filter param to match pass names.","readOnly":true,"inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["state","shadercache","profiler"]},"filter":{"type":"string"}},"required":["kind"]}})";
		dvb->RegisterTool("communityshaders.inspect", inspectDesc, &InspectToolHandler, nullptr);

		static constexpr const char* shadercacheDesc =
			R"({"description":"Manage Community Shaders' compiled shader cache. Action-dispatched, fire-and-forget on the main thread. clear: drop the IN-MEMORY cache only; with the disk cache enabled shaders reload from Data/ShaderCache rather than recompiling, so this does NOT guarantee a recompile. deleteDisk: delete the on-disk cache AND drop the in-memory cache, forcing a full cold recompile (use this for compile benchmarks). Watch progress via communityshaders.inspect kind=shadercache and the communityshaders.shaderRecompiled event. Read-only status is communityshaders.inspect kind=shadercache.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["clear","deleteDisk"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.shadercache", shadercacheDesc, &ShadercacheToolHandler, nullptr);

		static constexpr const char* captureDesc =
			R"({"description":"Trigger a frame capture on the next render. Kind-dispatched. kind=renderdoc: RenderDoc multi-frame capture via the in-app API, honors frames (1-120, default 1); RenderDoc must be attached/loaded (check communityshaders.feature list for DeveloperTools.loaded). kind=screenshot: lossless screenshot via the Screenshot feature; frames is ignored. Fire-and-forget — no artifact path is returned synchronously.","inputSchema":{"type":"object","properties":{"kind":{"type":"string","enum":["renderdoc","screenshot"]},"frames":{"type":"number"}},"required":["kind"]}})";
		dvb->RegisterTool("communityshaders.capture", captureDesc, &CaptureToolHandler, nullptr);

		static constexpr const char* nvperfDesc =
			R"({"description":"NVIDIA Nsight Perf GPU hardware counters per render pass (D3D11; builds with NVPERF_SUPPORT, NVIDIA GPUs only). Ranges are the perf events Community Shaders emits (engine passes need Frame Annotations enabled at startup). Action-dispatched. status -> {built,available,gpuSupported,device,chip,deviceError,library,capture:{state,captureId,sample,samples,pass,passes,error}}. metrics -> {defaults:[{metric,label}],kinds}. capture: optional metrics (array of name[:counter|ratio|throughput|active|elapsed|percycle] strings, default the defaults), ranges (array of names, trailing * = prefix; default every outermost range), samples (1-64, default 1), delayFrames (default 0), nestingLevels (1-8, default 1; each level multiplies the passes) -> {queued,captureId}; runs over the next frames, one profiler pass per frame. cancel: stop the running capture. result: optional captureId (default latest), detail (boolean: include every range of every sample) -> {pending,capture} while running, else {captureId,success,error,chip,startFrame,endFrame,samples,passesPerSample,metrics:[{metric,label}],unsupportedMetrics,summary:[{range,perFrame,incomplete,values:{label:value},perSample:{label:[one value per sample]}}],csvPath}. Summary values are per frame: counters summed (gpu__time_duration in ns), rates weighted by range time. perSample: the same per sample (counters 0 in a sample without the range, rates null). Event communityshaders.nvperf.completed {captureId,success,error} fires when a capture ends.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","metrics","capture","cancel","result"]},"metrics":{"type":"array","items":{"type":"string"}},"ranges":{"type":"array","items":{"type":"string"}},"samples":{"type":"number"},"delayFrames":{"type":"number"},"nestingLevels":{"type":"number"},"captureId":{"type":"number"},"detail":{"type":"boolean"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.nvperf", nvperfDesc, &NvPerfToolHandler, nullptr);

		static constexpr const char* receiverTrialDesc =
			R"({"description":"Bounded SE directional receiver DrawIndexed reach and optional GPU timing. Requires ReceiverTrial.enable and certified FramePipeline native indexed. GPU timing requires a validated DXBC fingerprint.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"frames":{"type":"integer","minimum":1,"maximum":240},"seconds":{"type":"integer","minimum":1,"maximum":90},"gpu":{"type":"boolean"},"fingerprint":{"type":"string","pattern":"^[0-9a-fA-F]{16}$"},"id":{"type":"integer","minimum":1}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.receivertrial", receiverTrialDesc, &ReceiverTrialToolHandler, nullptr);
		NvPerf::SetCompletionCallback([](const NvPerf::CaptureResult& a_result) {
			if (auto* host = DevBenchAPI::GetDevBenchInterface001()) {
				const std::string payload = DumpForDevBench(json{ { "captureId", a_result.id }, { "success", a_result.success }, { "error", a_result.error } });
				host->EmitEvent("communityshaders.nvperf.completed", payload.c_str());
			}
		});

		static constexpr const char* framesDesc =
			R"({"description":"Per-frame timings for benchmarks: Present-to-Present frame time, CPU time of the Present thread and of the whole process, frame-generation flag. Idle until started. Action-dispatched. start -> {id} or {error} while a recording is pending or running; recording begins at the next Present and ends at stop or after 16384 frames (full). stop -> {id,recording,frames,full}; takes effect at the next Present, so poll status until recording is false. status -> {id,recording,frames,full}. read -> {id,recording,frames,full,tscHz,presentThreadId,columns:{frameMs,presentThreadCpuMs,processCpuMs,frameGeneration}}: equal-length arrays, one entry per frame, ms rounded to 4 decimals.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status","read"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.frames", framesDesc, &FramesToolHandler, nullptr);

		static constexpr const char* batchesDesc =
			R"({"description":"Query offline batches or request a temporary toggle. Poll status until settled. Diagnostic counters are cumulative across Presents and count lighting geometry setups, including unbatched WRFenceBase shapes.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","enable","disable"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.batches", batchesDesc, &BatchToolHandler, nullptr);

		static constexpr const char* surveyDesc =
			R"({"description":"Opt-in D3D11 frame survey. Capture 1 to 600 frames, or a single detail frame. Poll status until busy is false. Export a completed detail id into the SKSE log directory. Optional lodProbe for up to 240 non-detail frames. 1 counts BTO draws. 2-5 visibly omit far BTO grass, unnamed-parent BTO, all matched BTO or all BTO grass respectively.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["capture","status","export"]},"frames":{"type":"integer"},"detail":{"type":"boolean"},"id":{"type":"integer"},"lodProbe":{"type":"integer","minimum":0,"maximum":5}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.survey", surveyDesc, &SurveyToolHandler, nullptr);
		static constexpr const char* indirectDesc =
			R"({"description":"Finite primary-view visibility tests. Span or compact submit indirect draws. In mode 8 verify checks hidden objects against actual draws with optional raster sample queries. Early omits their setup only with a same-frame GPU result. Sample reads one frame of indirect arguments. Profile adds LabLOD timers.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","audit","on","span","compact","verify","early","off"]},"frames":{"type":"integer","minimum":1,"maximum":2400},"sample":{"type":"boolean"},"profile":{"type":"boolean"},"raster":{"type":"boolean"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.indirect", indirectDesc, &IndirectToolHandler, nullptr);
		static constexpr const char* waterBatchDesc =
			R"({"description":"SE water test. Audit native constants before one-tile probes. Compare scratch outputs with proof-mask, proof-color or proof-zero for one frame. Early and combined also test redundant specular setup. Automatic startup supports timed pause and resume.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["arm","status","cancel","auto-pause","auto-resume"]},"seconds":{"type":"integer","minimum":1,"maximum":120},"mode":{"type":"string","enum":["audit","grid-audit","grid-direct","grid-mask","grid-color","grid-flow","zero","early","plain","arguments","single","proof-mask","proof-color","proof-zero","proof-direct-mask","proof-direct-color","direct","mask","both","combined"]},"limit":{"type":"integer","minimum":2,"maximum":512},"minimum":{"type":"integer","minimum":2,"maximum":512},"index":{"type":"integer","minimum":0,"maximum":255},"frames":{"type":"integer","minimum":1,"maximum":6000}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.waterbatch", waterBatchDesc, &WaterBatchHandler, nullptr);
		static constexpr const char* liveStreamDesc =
			R"({"description":"Count eligible consecutive shadow casters without submitting GPU packets. Requires DrawSurvey.enable and LiveStream.enable on SE.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["arm","status","cancel"]},"mode":{"type":"string","enum":["audit"]},"frames":{"type":"integer","minimum":1,"maximum":6000}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.livestream", liveStreamDesc, &LiveStreamToolHandler, nullptr);
		static constexpr const char* instancesDesc =
			R"({"description":"Inspect actual opaque instance compatibility. Request at most 8192 draws in total.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["arm","status","cancel","packets"]},"frames":{"type":"integer","minimum":1,"maximum":8},"firstCandidate":{"type":"integer","minimum":0,"maximum":65535},"maxDraws":{"type":"integer","minimum":64,"maximum":2048},"selection":{"type":"string","enum":["pilot","opaque","all"]},"maxInstances":{"type":"integer","minimum":2,"maximum":64},"id":{"type":"integer","minimum":1},"offset":{"type":"integer","minimum":0},"limit":{"type":"integer","minimum":1,"maximum":16},"instances":{"type":"boolean"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.instances", instancesDesc, &InstancesToolHandler, nullptr);
		static constexpr const char* shadowlabDesc =
			R"({"description":"Capture cascade bindings. Apply an explicit verified shadow index proxy only after projection review.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["capture","status","load-proxy","apply-proxy","stop-proxy"]},"frames":{"type":"integer","minimum":1,"maximum":120},"matrixSamples":{"type":"integer","minimum":0,"maximum":8},"cascade":{"type":"integer","minimum":0,"maximum":3},"reference":{"type":"integer","minimum":0,"maximum":4294967295},"id":{"type":"integer","minimum":1},"file":{"type":"string"},"requireNif":{"type":"boolean"},"verifiedProjection":{"type":"boolean"},"offset":{"type":"integer","minimum":0},"limit":{"type":"integer","minimum":1,"maximum":128}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.shadowlab", shadowlabDesc, &ShadowLabToolHandler, nullptr);
		static constexpr const char* transformsDesc =
			R"({"description":"Finite per-frame transform reuse audit on SE 1.5.97. Requires Transforms.enable.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status"]},"frames":{"type":"integer","minimum":1,"maximum":300},"mode":{"type":"string","enum":["stock","observe","cache"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.transforms", transformsDesc, &TransformsToolHandler, nullptr);
		static constexpr const char* worldPackDesc =
			R"({"description":"Bounded SE Lighting 3x4 packing trial. Requires WorldPack.enable. Check runs the native reference on a mirror. Stop requires the current id.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"mode":{"type":"string","enum":["stock","check","fast"]},"id":{"type":"integer","minimum":1},"frames":{"type":"integer","minimum":1,"maximum":1800}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.worldpack", worldPackDesc, &WorldPackToolHandler, nullptr);
		static constexpr const char* utilityTrialDesc =
			R"({"description":"Bounded Utility depth trial. Verify a nonempty depth pair before a single-mesh pilot.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"id":{"type":"integer","minimum":1},"mode":{"type":"string","enum":["stock","survey","qualify","verify","pilot"]},"proof":{"type":"integer","minimum":1},"frames":{"type":"integer","minimum":1,"maximum":900},"scans":{"type":"integer","minimum":1,"maximum":128},"seek":{"type":"integer","minimum":0,"maximum":100000},"cursor":{"type":"integer","minimum":0,"maximum":8}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.utilityworld", utilityTrialDesc, &UtilityTrialToolHandler, nullptr);
		static constexpr const char* motionDesc =
			R"({"description":"Bounded primary Present recording of the player and attached camera with per-frame trial counters. Use stop with the current id before paged read.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status","read"]},"id":{"type":"integer","minimum":1},"duration_seconds":{"type":"integer","minimum":1,"maximum":60},"max_samples":{"type":"integer","minimum":1,"maximum":32768},"offset":{"type":"integer","minimum":0},"limit":{"type":"integer","minimum":1,"maximum":256}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.motion", motionDesc, &MotionHandler, nullptr);
		static constexpr const char* framePipelineDesc =
			R"({"description":"Bounded SE Utility frame pipeline. Requires FramePipelineUtilitySources.enable and a certified immediate context. Pilot requires current verified single-owner depth evidence. Packet verification is tagged and unculled and never grants pilot proof.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status"]},"id":{"type":"integer","minimum":1},"mode":{"type":"string","enum":["stock","warm","prepare","verify","pilot"]},"frames":{"type":"integer","minimum":1,"maximum":1800},"proof":{"type":"integer","minimum":1},"visibility":{"type":"string","enum":["none","side","hiz"]},"indexLimit":{"type":"integer","minimum":3,"maximum":12288},"scans":{"type":"integer","minimum":1,"maximum":4096},"cursor":{"type":"integer","minimum":0,"maximum":8},"path":{"type":"string","enum":["tagged","native","resident"]},"packing":{"type":"string","enum":["structured","replica","typed"]},"async":{"type":"boolean"},"readback":{"type":"boolean"},"hoist":{"type":"boolean"},"hizMinOrdinal":{"type":"integer","minimum":0,"maximum":8192,"description":"Earliest indexed ordinal for a Prepare-only Hi-Z snapshot."},"prefilter":{"type":"boolean","description":"Skip Pilot candidates with no matching retained source before inspecting D3D bindings."},"preview":{"type":"boolean","description":"Run additional whole-bucket preview on single-owner requests."},"packet":{"type":"boolean","description":"Private multi-owner comparison for verify, tagged, visibility none. Keeps all original draws."},"seal":{"type":"string","enum":["depth","present"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.framepipeline", framePipelineDesc, &FramePipelineHandler, nullptr);
		static constexpr const char* nativeCommitDesc =
			R"({"description":"Bounded SE 1.5.97 native dirty-state trials on ordinary indexed draws. Requires NativeCommit.enable. Verify with observe before fast.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status"]},"id":{"type":"integer","minimum":1},"frames":{"type":"integer","minimum":1,"maximum":3600},"mode":{"type":"string","enum":["stock","observe","fast"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.nativecommit", nativeCommitDesc, &NativeCommitHandler, nullptr);
		static constexpr const char* inverseProbeDesc =
			R"({"description":"Bounded SE 1.5.97 world-space Lighting inverse trials. Requires InverseProbe.enable. Verify with observe before fast.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status"]},"id":{"type":"integer","minimum":1},"frames":{"type":"integer","minimum":1,"maximum":1800},"mode":{"type":"string","enum":["stock","observe","fast"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.inverseprobe", inverseProbeDesc, &InverseProbeHandler, nullptr);
		static constexpr const char* pixelRunsDesc =
			R"({"description":"Bounded SE PS resource commit trial. Requires PixelRuns.enable. Use census, check, pilot and measure in order.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"id":{"type":"integer","minimum":1},"mode":{"type":"string","enum":["stock","census","check","pilot","measure"]},"frames":{"type":"integer","minimum":1,"maximum":1800}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.pixelruns", pixelRunsDesc, &PixelRunsToolHandler, nullptr);
		static constexpr const char* lightWalkDesc =
			R"({"description":"SE 1.5.97 live light membership. LightWalk.enable allows 90 second trials. LightWalkAuto.enable allows status only.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"mode":{"type":"string","enum":["stock","check","fast"]},"id":{"type":"integer","minimum":1}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.lightwalk", lightWalkDesc, &LightWalkToolHandler, nullptr);
		static constexpr const char* techniquesDesc =
			R"({"description":"SE 1.5.97 technique table lookup. Techniques.enable allows 90 second trials. TechniqueAuto.enable allows status only.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","status","stop"]},"mode":{"type":"string","enum":["stock","check","fast"]},"id":{"type":"integer","minimum":1}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.techniques", techniquesDesc, &TechniquesToolHandler, nullptr);
		static constexpr const char* grassDesc =
			R"({"description":"Temporary screen-space grass LOD trial. Also supports collision-set/status/cancel with the GrassCollisionEarlyOut startup marker and a finite lease. inline-set/status/cancel require GrassInlineCullInputs.enable and toggle the producer and vertex fetch together for the next cull.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["set","status","collision-set","collision-status","collision-cancel","shared-prepare","shared-set","shared-status","shared-cancel","order-set","order-status","order-cancel","inline-set","inline-status","inline-cancel"]},"mode":{"type":"string","enum":["off","balanced","performance"]},"seconds":{"type":"integer","minimum":1,"maximum":120},"enabled":{"type":"boolean"},"proof":{"type":"boolean"},"id":{"type":"integer","minimum":1}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.grass", grassDesc, &GrassToolHandler, nullptr);
		static constexpr const char* lodDesc =
			R"({"description":"Temporary LOD groups. 0 restore, 1 measure, 2 conservative early, 3 all early, 4 complete visible groups, 5 include reflection views, 6 observe complete segments, 7 batch complete segments, 8 index ranges of native BTO (v4 only). Restore before changing worlds.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","set"]},"mode":{"type":"integer","minimum":0,"maximum":8}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.lodbatches", lodDesc, &LodToolHandler, nullptr);
		static constexpr const char* cascadesDesc =
			R"({"description":"Measure regular cascades over primary Presents. Optional activity adds a separate pipeline-statistics arm.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["capture","status"]},"frames":{"type":"integer","minimum":1,"maximum":600},"activity":{"type":"boolean"}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.cascades", cascadesDesc, &CascadesToolHandler, nullptr);
		static constexpr const char* depthDesc =
			R"({"description":"Measure depth prepass. Timing modes 0 all stages, 1 full only, 2 census. Occlusion capture requires DrawSurvey.enable and 1-360 frames. Probe modes 0 visibility, 1 CPU, 2 GPU, 3 marker control. Retrieve rows with occlusion-status and nextOffset.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["capture","status","occlusion-capture","occlusion-status"]},"frames":{"type":"integer","minimum":1,"maximum":600},"mode":{"type":"integer","minimum":0,"maximum":2},"probeMode":{"type":"integer","minimum":0,"maximum":3},"stride":{"type":"integer","minimum":1,"maximum":32768},"budget":{"type":"integer","minimum":1,"maximum":16},"offset":{"type":"integer","minimum":0},"limit":{"type":"integer","minimum":1,"maximum":512},"id":{"type":"integer","minimum":1}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.depthsurvey", depthDesc, &DepthToolHandler, nullptr);
		static constexpr const char* lightsDesc =
			R"({"description":"Finite light attach A/B. Observe keeps original calls. Gate skips redundant walks with periodic audits. Optional playerLinks controls the separately enabled SE player light walk.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status"]},"mode":{"type":"string","enum":["observe","gate"]},"playerLinks":{"type":"string","enum":["status","off","audit","apply","auto"]},"rebuildPolicy":{"type":"string","enum":["legacy","defer-unused"]},"milliseconds":{"type":"integer","minimum":50,"maximum":5000}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.lightattach", lightsDesc, &LightsToolHandler, nullptr);
		static constexpr const char* reflectionDesc =
			R"({"description":"Bounded reflection test. 0 observe, 1 allow deferral under four frames, 2 under six, 3 adaptive deferral, 4 predict adaptive deferral with all faces kept.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status"]},"mode":{"type":"integer","minimum":0,"maximum":4},"milliseconds":{"type":"integer","minimum":100,"maximum":15000}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.reflectiontrial", reflectionDesc, &ReflectionsToolHandler, nullptr);
		static constexpr const char* gpuDesc =
			R"({"description":"Diagnostic GPU visibility replay. Layouts 0 material packets, 1 flat, 2 spatial BVH. Optional single frame exports depth with projection and viewport.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["capture","status","state","cancel"]},"id":{"type":"integer","minimum":1},"frames":{"type":"integer","minimum":1,"maximum":32},"paired":{"type":"boolean"},"boxPadding":{"type":"number","minimum":-1,"maximum":256},"saveDepth":{"type":"boolean"},"layout":{"type":"integer","minimum":0,"maximum":2},"prepass":{"type":"boolean"},"frustumOnly":{"type":"boolean"},"timing":{"type":"boolean"},"minimumPixels":{"type":"number","minimum":0}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.gpureplay", gpuDesc, &GpuReplayToolHandler, nullptr);

		static constexpr const char* waterDesc =
			R"({"description":"Toggle or inspect the loaded offline Unified Water tile groups. Changes are temporary.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["status","enable","disable"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.watertiles", waterDesc, &WaterTilesToolHandler, nullptr);

		static constexpr const char* settingsDesc =
			R"({"description":"Save, load, or reset the GLOBAL Community Shaders user configuration (Data/SKSE/Plugins/CommunityShaders/*.json). Action-dispatched, all fire-and-forget on the main thread. save: persist current settings (State::Save). load: re-read settings from disk and apply (State::Load). reset: restore every feature to its defaults then persist. Use after communityshaders.feature set/reset to make changes durable, or to roll an A/B session back to the saved baseline.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset"]}},"required":["action"]}})";
		dvb->RegisterTool("communityshaders.settings", settingsDesc, &SettingsToolHandler, nullptr);

		static constexpr const char* devflagsDesc =
			R"({"description":"Named runtime booleans guarding temporary candidate code paths (DEV_FLAG(\"tmp::name\") in C++), for screening a change on and off in one launch. Flags read false until set and reset at every launch. Action-dispatched. set: params flags (object of name -> boolean; all validated before any is applied). list (default): every flag a call site has read or set. reset: every flag false. All return {flags:{name:bool}}.","inputSchema":{"type":"object","properties":{"action":{"type":"string","enum":["set","list","reset"]},"flags":{"type":"object","additionalProperties":{"type":"boolean"}}}}})";
		dvb->RegisterTool("communityshaders.devflags", devflagsDesc, &DevFlagsToolHandler, nullptr);
	}

	std::optional<Request> GetLastRequest()
	{
		std::scoped_lock lock(g_lastRequestMutex);
		return g_lastRequest;
	}
}

#else

namespace DevBenchBridge
{
	/**
 * @brief Registers Community Shaders tools with the DevBench bridge if available.
 *
 * When the DevBench interface is present, registers tool handlers for feature management,
 * inspection, shader caching, capture operations, and settings persistence.
 * If DevBench is unavailable, no action is taken.
 */
	void Install() {}  // inert until built with DEVBENCH_BRIDGE_ENABLED

	std::optional<Request> GetLastRequest() { return std::nullopt; }
}

#endif
