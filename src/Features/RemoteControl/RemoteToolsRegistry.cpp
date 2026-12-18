#include "Features/RemoteControl/RemoteToolsRegistry.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Deferred.h"
#include "Feature.h"
#include "Features/DeveloperTools.h"
#include "Features/HDRDisplay.h"
#include "Features/LightLimitFix.h"
#include "Features/PostProcessing.h"
#include "Features/RemoteControl/DevFlags.h"
#include "Features/RemoteControl/FrameRecorder.h"
#include "Features/RemoteControl/NvPerf.h"
#include "Features/RenderDoc.h"
#include "Features/ScreenSpaceReflections.h"
#include "Features/ScreenshotFeature.h"
#include "Features/Upscaling.h"
#include "GIBackend.h"
#include "Globals.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/Climate.h"
#include "Utils/D3D.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"
#include "Utils/SettingsCatalog.h"

#include <DirectXPackedVector.h>
#include <DirectXTex.h>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <unordered_set>

namespace
{
	using json = nlohmann::json;

	// Main thread only: the only features toggle may switch back on. One off for any other
	// reason was never loaded, or turned itself off during boot, and must stay off.
	std::unordered_set<Feature*> g_toggledOffFeatures;

	std::mutex g_lastRequestMutex;
	std::optional<RemoteToolsRegistry::RequestRecord> g_lastRequest;

	std::mutex g_eventEmitterMutex;
	RemoteToolsRegistry::EventEmitter g_eventEmitter;

	std::once_flag g_nvperfCallbackOnce;

	std::mutex g_bufferDumpStatusMutex;
	std::atomic<std::uint64_t> g_bufferDumpCounter{ 0 };
	json g_lastBufferDump = json{ { "status", "idle" } };

	constexpr float kDegToRad = std::numbers::pi_v<float> / 180.0f;
	constexpr float kRadToDeg = 180.0f / std::numbers::pi_v<float>;

	void EmitEvent(const char* a_eventName, const json& a_payload)
	{
		RemoteToolsRegistry::EventEmitter emitter;
		{
			std::scoped_lock lock(g_eventEmitterMutex);
			emitter = g_eventEmitter;
		}
		if (emitter) {
			try {
				emitter(a_eventName, a_payload);
			} catch (...) {
				// Never let an event sink throw back into a tool handler or game task.
			}
		}
	}

	uint EnqueuedFrame()
	{
		return globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u;
	}

	/**
	 * @brief Executes a callable on the main thread and waits for its result.
	 *
	 * Schedules the callable to run on the main thread via SKSE's task interface with a 5-second
	 * timeout. If the timeout elapses, sets an internal flag to prevent delayed side effects.
	 */
	json RunOnMainThread(std::function<json()> a_run, std::chrono::milliseconds a_timeout = std::chrono::milliseconds(5000))
	{
		auto* task = SKSE::GetTaskInterface();
		if (!task)
			return json{ { "error", "SKSE task interface unavailable" } };
		auto prom = std::make_shared<std::promise<json>>();
		auto cancelled = std::make_shared<std::atomic<bool>>(false);
		auto fut = prom->get_future();
		task->AddTask([prom, cancelled, run = std::move(a_run)]() {
			if (cancelled->load(std::memory_order_acquire))
				return;
			try {
				prom->set_value(run());
			} catch (const std::exception& e) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", e.what() } });
			} catch (...) {
				prom->set_value(json{ { "error", "task threw on main thread" }, { "detail", "non-std exception" } });
			}
		});
		if (fut.wait_for(a_timeout) != std::future_status::ready) {
			cancelled->store(true, std::memory_order_release);
			return json{ { "error", std::format("main thread did not run within {}ms (mid-load?)", a_timeout.count()) } };
		}
		return fut.get();
	}

	// ---- feature: list / get / set / reset / toggle -----------------------------------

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

	json BuildFeatureResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("list"));

		if (action == "list") {
			return RunOnMainThread([]() {
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				json out = json::array();
				for (auto* f : Feature::GetFeatureList())
					out.push_back(FeatureEntry(f));
				return out;
			});
		}

		const std::string shortName = a_args.value("shortName", std::string{});

		if (action == "toggle") {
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
				EmitEvent("communityshaders.feature.changed", json{ { "shortName", shortName }, { "enabled", applied } });
			});
			json r{ { "action", "toggle" }, { "shortName", shortName }, { "queued", true }, { "enqueued_at_frame", frame } };
			if (hasExplicit)
				r["requested"] = explicitVal;
			return r;
		}

		if (shortName.empty())
			return json{ { "error", "missing required parameter 'shortName'" }, { "action", action } };

		if (action == "get") {
			// Preserve the original read/edit/write contract. Inspection can opt in to the actual
			// values after weather and location layers, without unapplying those layers first.
			const bool effective = a_args.value("effective", false);
			return RunOnMainThread([shortName, effective]() -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				if (!effective)
					return SceneSettingsManager::ReadFeatureBaseline(*feature);
				json blob;
				feature->SaveSettings(blob);
				return blob;
			});
		}

		if (action == "set") {
			if (!a_args.contains("settings") || !a_args["settings"].is_object())
				return json{ { "error", "missing required object parameter 'settings'" } };
			return RunOnMainThread([blob = a_args["settings"], shortName, replace = a_args.value("replace", false)]() mutable -> json {
				auto* feature = Feature::FindFeatureByShortName(shortName);
				if (!feature)
					return json{ { "error", "feature not found or not loaded" }, { "shortName", shortName } };
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				const char* error = "SaveSettings threw";
				try {
					if (!replace) {
						json merged = json::object();
						feature->SaveSettings(merged);
						error = "Settings merge threw";
						Util::Settings::MergeSettings(merged, blob);
						// Let Dynamic LOD derive the mode from a legacy flag unless the caller supplied both.
						if (shortName == "StreamLOD" && blob.contains("EnableDepthPrepass") && !blob.contains("DepthPrepassMode"))
							merged.erase("DepthPrepassMode");
						blob.swap(merged);
					}
					error = "LoadSettings threw";
					feature->LoadSettings(blob);
					logger::info("RemoteToolsRegistry: feature(set, {}) applied", shortName);
					return json{ { "action", "set" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", error }, { "shortName", shortName }, { "detail", e.what() } };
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
					logger::info("RemoteToolsRegistry: feature(reset, {}) applied", shortName);
					return json{ { "action", "reset" }, { "shortName", shortName }, { "applied", true } };
				} catch (const std::exception& e) {
					return json{ { "error", "RestoreDefaultSettings threw" }, { "shortName", shortName }, { "detail", e.what() } };
				}
			});
		}

		return json{ { "error", "unknown action (list|get|set|reset|toggle)" }, { "action", action } };
	}

	// ---- inspect: state / shadercache / profiler --------------------------------------

	json BuildInspectResult(const json& a_args)
	{
		const std::string kind = a_args.value("kind", std::string{});
		if (kind.empty())
			return json{ { "error", "missing required parameter 'kind'" } };

		if (kind == "state") {
			return json{
				{ "plugin", "CommunityShaders" },
				{ "frame_count", EnqueuedFrame() },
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
					{ "passes", passes },
				};
			});
		}
		if (kind == "shadercache") {
			auto* cache = globals::shaderCache;
			if (!cache)
				return json{ { "error", "shader cache unavailable" } };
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
			};
		}
		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "state", "shadercache", "profiler" }) } };
	}

	// ---- shadercache: clear / deleteDisk ----------------------------------------------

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

		if (action == "clear") {
			task->AddTask([cache]() { cache->Clear(); });
			return json{ { "action", "clear" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "in-memory cache dropped; shaders reload from the disk cache if present, else recompile (use deleteDisk to force a cold recompile)" } };
		}
		if (action == "deleteDisk") {
			task->AddTask([cache]() {
				cache->DeleteDiskCache();
				cache->Clear();
			});
			return json{ { "action", "deleteDisk" }, { "queued", true }, { "enqueued_at_frame", frame }, { "note", "on-disk + in-memory shader cache cleared; a full recompile follows (cold-compile benchmark)" } };
		}
		return json{ { "error", "unknown action (clear|deleteDisk)" }, { "action", action } };
	}

	// ---- capture: renderdoc / screenshot ----------------------------------------------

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
			return RunOnMainThread([frame]() -> json {
				auto* shot = &globals::features::screenshotFeature;
				if (!shot->loaded)
					return json{ { "error", "Screenshot feature is not loaded" } };
				shot->captureRequested.store(true, std::memory_order_release);
				return json{ { "queued", true }, { "kind", "screenshot" }, { "enqueued_at_frame", frame }, { "screenshotDir", shot->screenshotPath } };
			});
		}

		return json{ { "error", "unknown kind" }, { "kind", kind }, { "supported", json::array({ "renderdoc", "screenshot" }) } };
	}

	// ---- nvperf: status / metrics / capture / cancel / result -------------------------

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

	// ---- frames: start / stop / status / read -----------------------------------------

	constexpr double kMsRounding = 1e4;

	json FrameStatusJson(const FrameRecorder::Status& a_status)
	{
		return json{ { "id", a_status.id }, { "recording", a_status.recording }, { "frames", a_status.frames }, { "full", a_status.full } };
	}

	json RoundedMs(double a_ms)
	{
		return json(std::round(a_ms * kMsRounding) / kMsRounding);
	}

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

	// ---- settings: save / load / reset ------------------------------------------------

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

		if (action == "save") {
			task->AddTask([state]() {
				try {
					state->Save();
					logger::info("RemoteToolsRegistry: settings(save) applied");
				} catch (const std::exception& e) {
					logger::error("RemoteToolsRegistry: settings(save) failed: {}", e.what());
				} catch (...) {
					logger::error("RemoteToolsRegistry: settings(save) failed (unknown)");
				}
			});
			return json{ { "action", "save" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "load") {
			task->AddTask([state]() {
				try {
					state->Load(/*allowReload=*/true);
					logger::info("RemoteToolsRegistry: settings(load) applied");
				} catch (const std::exception& e) {
					logger::error("RemoteToolsRegistry: settings(load) failed: {}", e.what());
				} catch (...) {
					logger::error("RemoteToolsRegistry: settings(load) failed (unknown)");
				}
			});
			return json{ { "action", "load" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		if (action == "reset") {
			task->AddTask([state]() {
				SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
				for (auto* f : Feature::GetFeatureList()) {
					try {
						f->RestoreDefaultSettings();
					} catch (const std::exception& e) {
						logger::error("RemoteToolsRegistry: settings(reset) {} threw: {}", f->GetShortName(), e.what());
					} catch (...) {
						logger::error("RemoteToolsRegistry: settings(reset) {} threw (unknown)", f->GetShortName());
					}
				}
				try {
					state->Save();
					logger::info("RemoteToolsRegistry: settings(reset) applied");
				} catch (const std::exception& e) {
					logger::error("RemoteToolsRegistry: settings(reset) save failed: {}", e.what());
				} catch (...) {
					logger::error("RemoteToolsRegistry: settings(reset) save failed (unknown)");
				}
			});
			return json{ { "action", "reset" }, { "queued", true }, { "enqueued_at_frame", frame } };
		}
		return json{ { "error", "unknown action (save|load|reset)" }, { "action", action } };
	}

	// ---- devflags: set / list / reset -------------------------------------------------

	json DevFlagsJson()
	{
		json flags = json::object();
		for (const auto& [name, value] : DevFlags::List())
			flags[name] = value;
		return json{ { "flags", std::move(flags) } };
	}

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

	// ---- rogue.scene: time / weather / player & camera coordinates --------------------

	json FormSummaryJson(const RE::TESForm* a_form)
	{
		if (!a_form)
			return nullptr;
		const char* edid = a_form->GetFormEditorID();
		const char* name = a_form->GetName();
		return json{
			{ "formId", std::format("0x{:08X}", a_form->GetFormID()) },
			{ "editorId", edid ? edid : "" },
			{ "name", name ? name : "" },
		};
	}

	json WeatherSummaryJson(const RE::TESWeather* a_weather)
	{
		if (!a_weather)
			return nullptr;
		json info = FormSummaryJson(a_weather);
		info["formatted"] = Util::FormatWeather(a_weather);
		return info;
	}

	std::optional<RE::NiPoint3> ParseVec3Arg(const json& a_args, const char* a_key)
	{
		auto it = a_args.find(a_key);
		if (it == a_args.end() || !it->is_array() || it->size() != 3)
			return std::nullopt;
		if (!(*it)[0].is_number() || !(*it)[1].is_number() || !(*it)[2].is_number())
			return std::nullopt;
		RE::NiPoint3 v{
			(*it)[0].get<float>(),
			(*it)[1].get<float>(),
			(*it)[2].get<float>(),
		};
		if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
			return std::nullopt;
		return v;
	}

	bool IsSafeEditorIdToken(std::string_view a_token)
	{
		if (a_token.empty() || a_token.size() > 128)
			return false;
		return std::ranges::all_of(a_token, [](unsigned char ch) {
			return std::isalnum(ch) != 0 || ch == '_';
		});
	}

	RE::TESWeather* ResolveWeatherSpecifier(const std::string& a_spec)
	{
		if (a_spec.empty())
			return nullptr;

		// Try hex FormID first (e.g. "0x00081A", "00081A", "81A") if every character is hex.
		std::string_view sv = a_spec;
		bool explicitHex = false;
		if (sv.starts_with("0x") || sv.starts_with("0X")) {
			sv.remove_prefix(2);
			explicitHex = true;
		}
		const bool allHex = !sv.empty() && sv.size() <= 8 && std::ranges::all_of(sv, [](unsigned char c) { return std::isxdigit(c) != 0; });
		if (allHex) {
			try {
				const auto formId = static_cast<RE::FormID>(std::stoul(std::string(sv), nullptr, 16));
				if (auto* weather = RE::TESForm::LookupByID<RE::TESWeather>(formId))
					return weather;
			} catch (...) {
			}
			if (explicitHex)
				return nullptr;
		}

		// Fallback to EditorID lookup.
		if (auto* weather = RE::TESForm::LookupByEditorID<RE::TESWeather>(a_spec))
			return weather;

		// Case-insensitive EditorID scan over loaded TESWeather forms when exact lookup misses.
		if (auto* dataHandler = RE::TESDataHandler::GetSingleton()) {
			std::string lowerSpec = a_spec;
			std::ranges::transform(lowerSpec, lowerSpec.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			for (auto* weather : dataHandler->GetFormArray<RE::TESWeather>()) {
				if (!weather)
					continue;
				const char* edid = weather->GetFormEditorID();
				if (!edid || !*edid)
					continue;
				std::string lowerEdid = edid;
				std::ranges::transform(lowerEdid, lowerEdid.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (lowerEdid == lowerSpec)
					return weather;
			}
		}
		return nullptr;
	}

	json BuildSceneSnapshotOnMainThread()
	{
		json out = json::object();
		out["frame_count"] = EnqueuedFrame();
		auto* ui = RE::UI::GetSingleton();
		out["loading"] = ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);

		// Observe completed CPU samples only. Asking for a snapshot must not
		// poll a staging buffer or cause an exposure update on a menu frame.
		if (auto& post = globals::features::postProcessing; post.loaded && globals::state) {
			using Index = PostProcessing::FeaturePipelineIndex;
			if (const auto* exposure = post.GetPipelineFeature<HistogramAutoExposure>(Index::AutoExposure)) {
				const auto* local = post.GetPipelineFeature<LocalExposure>(Index::LocalExposure);
				out["meter"] = {
					{ "fullScreenMenu", globals::state->IsFullScreenMenuOpen() },
					{ "renderToUI", static_cast<bool>(globals::state->permutationData.RenderToUI) },
					{ "reset", exposure->resetAdaptation },
					{ "luminance", exposure->preExposureLuminance },
					{ "sampleFrame", exposure->preExposureCompletedFrame },
					{ "flashHold", exposure->lightningHoldRemaining },
					{ "localFrame", local && local->outputFrame != UINT64_MAX ? json(local->outputFrame) : json(nullptr) }
				};
			}
		}

		if (auto* cal = Util::Climate::GetCalendar()) {
			json timeJson = json::object();
			timeJson["gameHour"] = cal->gameHour ? cal->gameHour->value : cal->GetHour();
			timeJson["timeScale"] = cal->timeScale ? cal->timeScale->value : cal->GetTimescale();
			timeJson["day"] = cal->GetDay();
			timeJson["month"] = cal->GetMonth();
			timeJson["year"] = cal->GetYear();
			timeJson["daysPassed"] = cal->GetDaysPassed();
			out["time"] = std::move(timeJson);
		} else {
			out["time"] = nullptr;
		}

		auto* sky = globals::game::sky ? globals::game::sky : RE::Sky::GetSingleton();
		if (sky) {
			out["weather"] = json{
				{ "current", WeatherSummaryJson(sky->currentWeather) },
				{ "last", WeatherSummaryJson(sky->lastWeather) },
				{ "override", WeatherSummaryJson(sky->overrideWeather) },
				{ "transitionPct", sky->currentWeatherPct },
				{ "currentGameHour", sky->currentGameHour },
				{ "mode", static_cast<int>(sky->mode.get()) },
			};
		} else {
			out["weather"] = nullptr;
		}

		auto* player = globals::game::player ? globals::game::player : RE::PlayerCharacter::GetSingleton();
		if (player) {
			const auto pos = player->GetPosition();
			const float rx = player->GetAngleX();
			const float ry = player->GetAngleY();
			const float rz = player->GetAngleZ();
			auto* cell = player->GetParentCell();
			auto* world = player->GetWorldspace();
			out["player"] = json{
				{ "position", json::array({ pos.x, pos.y, pos.z }) },
				{ "angle", json::array({ rx, ry, rz }) },
				{ "angleDeg", json::array({ rx * kRadToDeg, ry * kRadToDeg, rz * kRadToDeg }) },
			};
			out["location"] = json{
				{ "interior", cell ? cell->IsInteriorCell() : Util::IsInterior() },
				{ "cell", FormSummaryJson(cell) },
				{ "worldspace", FormSummaryJson(world) },
			};
			if (const auto& lights = globals::features::lightLimitFix; cell && lights.loaded) {
				const auto* manager = SceneSettingsManager::GetSingleton();
				out["localShadows"] = json{
					{ "roomProfile", manager ? manager->GetRoomProfileName(cell->GetFormID()) : std::string_view{} },
					{ "shadowMaps", lights.localShadowStatCached },
					{ "shadowLights", lights.localShadowStatTracked },
					{ "renderedShadows", lights.localShadowStatRendered },
					{ "placedMaps", std::ranges::count_if(lights.placedShadows, [](const auto& s) { return s.light.get() != nullptr; }) },
					{ "placedShadows", std::ranges::count_if(lights.placedShadows, [](const auto& s) { return s.inUse; }) },
				};
				for (const auto& slot : lights.placedShadows) {
					if (!slot.light)
						continue;
					const auto projection = std::ranges::find(lights.localShadowCasters, slot.light.get(), &LightLimitFix::LocalShadowCaster::light);
					if (projection == lights.localShadowCasters.end())
						continue;
					out["localShadows"]["placed"].push_back({ { "ref", slot.ref }, { "base", slot.base }, { "bound", slot.inUse }, { "slice", projection->slice },
						{ "eligible", projection->lastEligibleFrame }, { "updated", projection->lastRenderedFrame },
						{ "hidden", projection->hidden }, { "radius", projection->radius },
						{ "position", json::array({ projection->position.x, projection->position.y, projection->position.z }) } });
				}
			}
		} else {
			out["player"] = nullptr;
			out["location"] = nullptr;
		}

		if (auto* camera = RE::PlayerCamera::GetSingleton()) {
			RE::NiPoint3 camPos{};
			RE::NiPoint3 camForward{ 0.0f, 1.0f, 0.0f };
			const bool freeCam = camera->IsInFreeCameraMode();
			json camJson{
				{ "freeCamera", freeCam },
				{ "fov", camera->GetRuntimeData2().worldFOV },
				{ "stateId", camera->currentState ? static_cast<int>(camera->currentState->id) : -1 },
			};
			if (freeCam && camera->currentState) {
				auto* freeState = static_cast<RE::FreeCameraState*>(camera->currentState.get());
				camPos = freeState->translation;
				camJson["freeRotation"] = json::array({ freeState->rotation.x, freeState->rotation.y });
			} else if (camera->cameraRoot) {
				camPos = camera->cameraRoot->world.translate;
			}
			if (camera->cameraRoot) {
				const auto& r = camera->cameraRoot->world.rotate;
				camForward = { r.entry[0][1], r.entry[1][1], r.entry[2][1] };
			}
			camJson["position"] = json::array({ camPos.x, camPos.y, camPos.z });
			camJson["forward"] = json::array({ camForward.x, camForward.y, camForward.z });
			out["camera"] = std::move(camJson);
		} else {
			out["camera"] = nullptr;
		}

		return out;
	}

	json ApplyTimeOnMainThread(const json& a_args)
	{
		auto* cal = Util::Climate::GetCalendar();
		if (!cal)
			return json{ { "error", "RE::Calendar unavailable" } };

		bool changedHour = false;
		bool changedScale = false;

		if (a_args.contains("gameHour")) {
			if (!a_args["gameHour"].is_number())
				return json{ { "error", "gameHour must be a number in [0, 24)" } };
			const float rawHour = a_args["gameHour"].get<float>();
			if (!std::isfinite(rawHour))
				return json{ { "error", "gameHour must be finite" } };
			float wrapped = std::fmod(rawHour, 24.0f);
			if (wrapped < 0.0f)
				wrapped += 24.0f;
			if (!cal->gameHour)
				return json{ { "error", "Calendar::gameHour global unavailable" } };
			cal->gameHour->value = wrapped;
			if (auto* sky = globals::game::sky ? globals::game::sky : RE::Sky::GetSingleton())
				sky->lastWeatherUpdate = wrapped;
			Util::RequestTimeJumpTransition();
			changedHour = true;
		}

		if (a_args.contains("timeScale")) {
			if (!a_args["timeScale"].is_number())
				return json{ { "error", "timeScale must be a non-negative number" } };
			const float scale = a_args["timeScale"].get<float>();
			if (!std::isfinite(scale) || scale < 0.0f)
				return json{ { "error", "timeScale must be finite and >= 0" } };
			if (!cal->timeScale)
				return json{ { "error", "Calendar::timeScale global unavailable" } };
			cal->timeScale->value = scale;
			changedScale = true;
		}

		if (!changedHour && !changedScale)
			return json{ { "error", "specify at least one of 'gameHour' or 'timeScale'" } };

		return json{
			{ "applied", true },
			{ "gameHour", cal->gameHour ? cal->gameHour->value : cal->GetHour() },
			{ "timeScale", cal->timeScale ? cal->timeScale->value : cal->GetTimescale() },
		};
	}

	json ApplyWeatherOnMainThread(const json& a_args)
	{
		auto* sky = globals::game::sky ? globals::game::sky : RE::Sky::GetSingleton();
		if (!sky)
			return json{ { "error", "RE::Sky unavailable" } };

		if (a_args.value("release", false)) {
			sky->ReleaseWeatherOverride();
			return json{ { "applied", true }, { "released", true }, { "current", WeatherSummaryJson(sky->currentWeather) } };
		}

		const std::string weatherSpec = a_args.value("weather", std::string{});
		if (weatherSpec.empty())
			return json{ { "error", "missing required parameter 'weather' (EditorID or hex FormID) or 'release': true" } };

		auto* weather = ResolveWeatherSpecifier(weatherSpec);
		if (!weather)
			return json{ { "error", "weather form not found" }, { "weather", weatherSpec } };

		const bool overrideWeather = a_args.value("override", true);
		Util::ForceWeather(sky, weather, overrideWeather);
		return json{
			{ "applied", true },
			{ "override", overrideWeather },
			{ "weather", WeatherSummaryJson(weather) },
		};
	}

	json ApplyTeleportOnMainThread(const json& a_args)
	{
		auto* player = globals::game::player ? globals::game::player : RE::PlayerCharacter::GetSingleton();
		if (!player)
			return json{ { "error", "PlayerCharacter unavailable" } };

		bool mutated = false;
		json report = json::object();

		if (a_args.contains("cell") && a_args["cell"].is_string()) {
			const std::string cellId = a_args["cell"].get<std::string>();
			if (!IsSafeEditorIdToken(cellId))
				return json{ { "error", "invalid cell editorId (alphanumeric and '_' only)" }, { "cell", cellId } };
			// A console callback invoked outside the console can tear down the
			// previous cell while Skyrim is still rendering its shadow passes.
			if (!player->CenterOnCell(cellId.c_str()))
				return json{ { "error", "Could not center on cell" }, { "cell", cellId } };
			report["cellCommand"] = cellId;
			mutated = true;
		}

		std::optional<RE::NiPoint3> pos = ParseVec3Arg(a_args, "position");
		if (!pos && a_args.contains("x") && a_args.contains("y") && a_args.contains("z") &&
			a_args["x"].is_number() && a_args["y"].is_number() && a_args["z"].is_number()) {
			RE::NiPoint3 p{ a_args["x"].get<float>(), a_args["y"].get<float>(), a_args["z"].get<float>() };
			if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z))
				pos = p;
		}
		if (pos) {
			player->SetPosition(*pos, true);
			report["position"] = json::array({ pos->x, pos->y, pos->z });
			mutated = true;
		}

		std::optional<RE::NiPoint3> angleRad = ParseVec3Arg(a_args, "angle");
		if (!angleRad) {
			if (auto angleDeg = ParseVec3Arg(a_args, "angleDeg")) {
				angleRad = RE::NiPoint3{ angleDeg->x * kDegToRad, angleDeg->y * kDegToRad, angleDeg->z * kDegToRad };
			} else if (a_args.contains("yawDeg") || a_args.contains("pitchDeg")) {
				RE::NiPoint3 cur{ player->GetAngleX(), player->GetAngleY(), player->GetAngleZ() };
				if (a_args.contains("pitchDeg") && a_args["pitchDeg"].is_number()) {
					const float pitch = a_args["pitchDeg"].get<float>();
					if (std::isfinite(pitch))
						cur.x = pitch * kDegToRad;
				}
				if (a_args.contains("yawDeg") && a_args["yawDeg"].is_number()) {
					const float yaw = a_args["yawDeg"].get<float>();
					if (std::isfinite(yaw))
						cur.z = yaw * kDegToRad;
				}
				angleRad = cur;
			}
		}
		if (angleRad) {
			player->SetAngle(*angleRad);
			report["angle"] = json::array({ angleRad->x, angleRad->y, angleRad->z });
			mutated = true;
		}

		if (!mutated)
			return json{ { "error", "specify 'position' ([x,y,z]), 'angle'/'angleDeg', 'yawDeg'/'pitchDeg', or 'cell'" } };

		report["applied"] = true;
		return report;
	}

	json ApplyCameraOnMainThread(const json& a_args, bool a_moveCamera = true)
	{
		auto* camera = RE::PlayerCamera::GetSingleton();
		if (!camera)
			return json{ { "error", "PlayerCamera unavailable" } };

		bool mutated = false;
		json report = json::object();

		if (a_args.contains("freeCamera") && a_args["freeCamera"].is_boolean()) {
			const bool wantFree = a_args["freeCamera"].get<bool>();
			const bool isFree = camera->IsInFreeCameraMode();
			if (wantFree != isFree) {
				const bool freezeTime = a_args.value("freezeTime", false);
				RE::Console::ExecuteCommand(wantFree && freezeTime ? "tfc 1" : "tfc");
				report["toggledFreeCamera"] = wantFree;
			}
			// Setting the requested mode is idempotent.
			mutated = true;
		}

		if (a_args.contains("fov")) {
			if (!a_args["fov"].is_number())
				return json{ { "error", "fov must be a number in [20, 140]" } };
			const float fov = a_args["fov"].get<float>();
			if (!std::isfinite(fov))
				return json{ { "error", "fov must be finite" } };
			camera->GetRuntimeData2().worldFOV = std::clamp(fov, 20.0f, 140.0f);
			report["fov"] = camera->GetRuntimeData2().worldFOV;
			mutated = true;
		}

		const auto pos = ParseVec3Arg(a_args, "position");
		const bool hasRot = (a_args.contains("pitch") && a_args["pitch"].is_number()) ||
		                    (a_args.contains("yaw") && a_args["yaw"].is_number()) ||
		                    (a_args.contains("pitchDeg") && a_args["pitchDeg"].is_number()) ||
		                    (a_args.contains("yawDeg") && a_args["yawDeg"].is_number());
		if (a_moveCamera && (pos || hasRot)) {
			if (!camera->IsInFreeCameraMode() || !camera->currentState) {
				return json{ { "error", "camera position/rotation requires free camera mode (pass freeCamera: true first)" } };
			}
			auto* freeState = static_cast<RE::FreeCameraState*>(camera->currentState.get());
			if (pos) {
				freeState->translation = *pos;
				report["position"] = json::array({ pos->x, pos->y, pos->z });
				mutated = true;
			}
			// FreeCameraState stores pitch in x and yaw in y, in radians.
			if (a_args.contains("yaw") && a_args["yaw"].is_number() && std::isfinite(a_args["yaw"].get<float>())) {
				freeState->rotation.y = a_args["yaw"].get<float>();
				mutated = true;
			} else if (a_args.contains("yawDeg") && a_args["yawDeg"].is_number() && std::isfinite(a_args["yawDeg"].get<float>())) {
				freeState->rotation.y = a_args["yawDeg"].get<float>() * kDegToRad;
				mutated = true;
			}
			if (a_args.contains("pitch") && a_args["pitch"].is_number() && std::isfinite(a_args["pitch"].get<float>())) {
				freeState->rotation.x = a_args["pitch"].get<float>();
				mutated = true;
			} else if (a_args.contains("pitchDeg") && a_args["pitchDeg"].is_number() && std::isfinite(a_args["pitchDeg"].get<float>())) {
				freeState->rotation.x = a_args["pitchDeg"].get<float>() * kDegToRad;
				mutated = true;
			}
			if (hasRot)
				report["freeRotation"] = json::array({ freeState->rotation.x, freeState->rotation.y });
		}

		if (!mutated)
			return json{ { "error", "specify 'freeCamera', 'fov', 'position', or 'yaw'/'pitch' ('yawDeg'/'pitchDeg')" } };

		report["applied"] = true;
		report["freeCamera"] = camera->IsInFreeCameraMode();
		return report;
	}

	json BuildSceneResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("get"));

		if (action == "get") {
			return RunOnMainThread([]() -> json {
				return BuildSceneSnapshotOnMainThread();
			});
		}
		if (action == "set_time") {
			return RunOnMainThread([a_args]() -> json {
				json res = ApplyTimeOnMainThread(a_args);
				res["frame_count"] = EnqueuedFrame();
				return res;
			});
		}
		if (action == "set_weather") {
			return RunOnMainThread([a_args]() -> json {
				json res = ApplyWeatherOnMainThread(a_args);
				res["frame_count"] = EnqueuedFrame();
				return res;
			});
		}
		if (action == "teleport") {
			return RunOnMainThread([a_args]() -> json {
				json res = ApplyTeleportOnMainThread(a_args);
				res["frame_count"] = EnqueuedFrame();
				return res;
			});
		}
		if (action == "camera") {
			return RunOnMainThread([a_args]() -> json {
				json res = ApplyCameraOnMainThread(a_args);
				res["frame_count"] = EnqueuedFrame();
				return res;
			});
		}
		if (action == "set") {
			return RunOnMainThread([a_args]() -> json {
				json result = json::object();
				bool anyApplied = false;
				if (a_args.contains("gameHour") || a_args.contains("timeScale")) {
					result["time"] = ApplyTimeOnMainThread(a_args);
					anyApplied = true;
				}
				if (a_args.contains("weather") || a_args.value("release", false)) {
					result["weather"] = ApplyWeatherOnMainThread(a_args);
					anyApplied = true;
				}
				if (a_args.contains("cell") || a_args.contains("position") || a_args.contains("x") ||
					a_args.contains("angle") || a_args.contains("angleDeg") ||
					a_args.contains("yawDeg") || a_args.contains("pitchDeg")) {
					if (!a_args.value("cameraTarget", false)) {
						result["teleport"] = ApplyTeleportOnMainThread(a_args);
						anyApplied = true;
					}
				}
				if (a_args.contains("freeCamera") || a_args.contains("fov") || a_args.value("cameraTarget", false)) {
					// A player teleport with a field of view has already applied
					// the position. Only move the free camera when requested.
					const bool moveCamera = a_args.value("cameraTarget", false) || a_args.value("freeCamera", false);
					result["camera"] = ApplyCameraOnMainThread(a_args, moveCamera);
					anyApplied = true;
				}
				if (!anyApplied)
					return json{ { "error", "no scene fields provided to set" } };
				result["scene"] = BuildSceneSnapshotOnMainThread();
				return result;
			});
		}

		return json{ { "error", "unknown action (get|set_time|set_weather|teleport|camera|set)" }, { "action", action } };
	}

	// ---- rogue.buffers: diagnostic GPU buffer dumper + screenshot capture -------------

	struct ScopedComInit
	{
		bool shouldUninit = false;
		ScopedComInit()
		{
			const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
			shouldUninit = SUCCEEDED(hr);
		}
		~ScopedComInit()
		{
			if (shouldUninit)
				CoUninitialize();
		}
		ScopedComInit(const ScopedComInit&) = delete;
		ScopedComInit& operator=(const ScopedComInit&) = delete;
	};

	struct BufferSource
	{
		std::string name;
		winrt::com_ptr<ID3D11Texture2D> texture;
		DXGI_FORMAT viewFormat = DXGI_FORMAT_UNKNOWN;
		bool isHdrLinear = false;
		bool isDepth = false;
		std::string unavailableReason;
	};

	struct CapturedBufferCpu
	{
		std::string name;
		uint32_t width = 0;
		uint32_t height = 0;
		DXGI_FORMAT rawFormat = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT effectiveFormat = DXGI_FORMAT_UNKNOWN;
		bool isHdrLinear = false;
		bool isDepth = false;
		size_t rowPitch = 0;
		std::vector<uint8_t> pixels;
		std::string error;
	};

	winrt::com_ptr<ID3D11Texture2D> TextureFromSrv(ID3D11ShaderResourceView* a_srv, DXGI_FORMAT* a_outViewFormat = nullptr)
	{
		winrt::com_ptr<ID3D11Texture2D> tex;
		if (!a_srv)
			return tex;
		if (a_outViewFormat) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			a_srv->GetDesc(&srvDesc);
			*a_outViewFormat = srvDesc.Format;
		}
		winrt::com_ptr<ID3D11Resource> res;
		a_srv->GetResource(res.put());
		if (!res)
			return tex;
		res->QueryInterface(__uuidof(ID3D11Texture2D), tex.put_void());
		return tex;
	}

	winrt::com_ptr<ID3D11Texture2D> TextureFromRenderTarget(const RE::BSGraphics::RenderTargetData& a_slot)
	{
		winrt::com_ptr<ID3D11Texture2D> tex;
		if (a_slot.texture) {
			tex.copy_from(a_slot.texture);
			return tex;
		}
		if (a_slot.SRV)
			return TextureFromSrv(a_slot.SRV);
		if (a_slot.RTV) {
			winrt::com_ptr<ID3D11Resource> res;
			a_slot.RTV->GetResource(res.put());
			if (res)
				res->QueryInterface(__uuidof(ID3D11Texture2D), tex.put_void());
		}
		return tex;
	}

	BufferSource ResolveDiagnosticBufferOnMainThread(const std::string& a_name)
	{
		BufferSource src;
		src.name = a_name;
		auto* renderer = globals::game::renderer;
		if (!renderer) {
			src.unavailableReason = "BSGraphics::Renderer unavailable";
			return src;
		}

		auto& rts = renderer->GetRuntimeData().renderTargets;

		if (a_name == "hdr") {
			src.isHdrLinear = true;
			src.texture = TextureFromRenderTarget(rts[RE::RENDER_TARGETS::kMAIN]);
			if (!src.texture)
				src.unavailableReason = "kMAIN HDR render target unavailable";
			return src;
		}
		if (a_name == "albedo") {
			src.texture = TextureFromRenderTarget(rts[ALBEDO]);
			if (!src.texture)
				src.unavailableReason = "Deferred ALBEDO render target unavailable";
			return src;
		}
		if (a_name == "normal_roughness") {
			src.texture = TextureFromRenderTarget(rts[NORMALROUGHNESS]);
			if (!src.texture)
				src.unavailableReason = "Deferred NORMALROUGHNESS render target unavailable";
			return src;
		}
		if (a_name == "depth") {
			src.isDepth = true;
			if (auto* depthSrv = Util::GetCurrentSceneDepthSRV(false))
				src.texture = TextureFromSrv(depthSrv, &src.viewFormat);
			if (!src.texture) {
				auto& ds = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
				if (ds.texture)
					src.texture.copy_from(ds.texture);
				if (ds.depthSRV) {
					D3D11_SHADER_RESOURCE_VIEW_DESC d{};
					ds.depthSRV->GetDesc(&d);
					src.viewFormat = d.Format;
				}
			}
			if (!src.texture)
				src.unavailableReason = "Scene depth texture unavailable";
			return src;
		}
		if (a_name == "ao" || a_name == "gi" || a_name == "gi_y" || a_name == "gi_cocg") {
			// Capture the same history and SRVs that DeferredCompositeCS consumes.
			// An inactive provider may still have a texture allocated from an old frame.
			const auto* active = GetActiveGIBackend();
			if (!active) {
				src.unavailableReason = "No GI backend is active";
				return src;
			}
			const auto outputs = active->GetGIOutputs();
			src.isHdrLinear = a_name != "ao";
			if (outputs.valid) {
				auto* view = a_name == "ao" ? outputs.ao : a_name == "gi_cocg" ? outputs.ilCoCg :
				                                                                 outputs.ilYSh;
				src.texture = TextureFromSrv(view, &src.viewFormat);
			}
			if (!src.texture)
				src.unavailableReason = std::format("{} has no resolved {} buffer for this frame", active->GetGIBackendName(), a_name);
			return src;
		}
		if (a_name == "ssr") {
			src.isHdrLinear = true;
			auto& ssr = globals::features::screenSpaceReflections;
			if (!ssr.loaded || !ssr.settings.Enabled) {
				src.unavailableReason = "ScreenSpaceReflections is not loaded or disabled";
				return src;
			}
			if (auto* srv = ssr.GetOutputTexture()) {
				src.texture = TextureFromSrv(srv, &src.viewFormat);
			} else if (ssr.texHistory[ssr.historyIdx % 2] && ssr.texHistory[ssr.historyIdx % 2]->resource) {
				src.texture.copy_from(ssr.texHistory[ssr.historyIdx % 2]->resource.get());
			}
			if (!src.texture)
				src.unavailableReason = "ScreenSpaceReflections output texture not ready";
			return src;
		}

		src.unavailableReason = "unknown buffer name (supported: hdr, albedo, normal_roughness, depth, ao, gi, gi_cocg, ssr)";
		return src;
	}

	const char* DxgiFormatShortName(DXGI_FORMAT a_fmt)
	{
		switch (a_fmt) {
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
			return "R32G32B32A32_FLOAT";
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			return "R16G16B16A16_FLOAT";
		case DXGI_FORMAT_R16G16B16A16_UNORM:
			return "R16G16B16A16_UNORM";
		case DXGI_FORMAT_R11G11B10_FLOAT:
			return "R11G11B10_FLOAT";
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			return "R10G10B10A2_UNORM";
		case DXGI_FORMAT_R8G8B8A8_UNORM:
			return "R8G8B8A8_UNORM";
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			return "R8G8B8A8_UNORM_SRGB";
		case DXGI_FORMAT_B8G8R8A8_UNORM:
			return "B8G8R8A8_UNORM";
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			return "B8G8R8A8_UNORM_SRGB";
		case DXGI_FORMAT_R16G16_FLOAT:
			return "R16G16_FLOAT";
		case DXGI_FORMAT_R16G16_UNORM:
			return "R16G16_UNORM";
		case DXGI_FORMAT_R32_FLOAT:
			return "R32_FLOAT";
		case DXGI_FORMAT_R32_TYPELESS:
			return "R32_TYPELESS";
		case DXGI_FORMAT_D32_FLOAT:
			return "D32_FLOAT";
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
			return "R32_FLOAT_X8X24_TYPELESS";
		case DXGI_FORMAT_R24G8_TYPELESS:
			return "R24G8_TYPELESS";
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
			return "R24_UNORM_X8_TYPELESS";
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
			return "D24_UNORM_S8_UINT";
		case DXGI_FORMAT_R16_FLOAT:
			return "R16_FLOAT";
		case DXGI_FORMAT_R16_UNORM:
			return "R16_UNORM";
		case DXGI_FORMAT_R8G8_UNORM:
			return "R8G8_UNORM";
		case DXGI_FORMAT_R8_UNORM:
			return "R8_UNORM";
		default:
			return "OTHER";
		}
	}

	size_t BytesPerPixelForFormat(DXGI_FORMAT a_fmt)
	{
		switch (a_fmt) {
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
			return 16;
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM:
		case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
			return 8;
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
		case DXGI_FORMAT_R16G16_FLOAT:
		case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
			return 4;
		case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_TYPELESS:
		case DXGI_FORMAT_R8G8_UNORM:
			return 2;
		case DXGI_FORMAT_R8_UNORM:
			return 1;
		default:
			return 0;
		}
	}

	DXGI_FORMAT MakeTypedFormat(DXGI_FORMAT a_raw, DXGI_FORMAT a_view)
	{
		// The float depth value occupies the first four bytes of each
		// eight-byte depth/stencil texel. Preserve this stride during readback.
		if (a_raw == DXGI_FORMAT_D32_FLOAT_S8X24_UINT || a_raw == DXGI_FORMAT_R32G8X24_TYPELESS)
			return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
		if (a_view != DXGI_FORMAT_UNKNOWN && a_view != DXGI_FORMAT_R24G8_TYPELESS && a_view != DXGI_FORMAT_R32_TYPELESS)
			return a_view;
		switch (a_raw) {
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
			return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_UNORM;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		default:
			return a_raw;
		}
	}

	std::array<float, 4> DecodePixelFloat(DXGI_FORMAT a_fmt, const uint8_t* a_ptr)
	{
		using namespace DirectX::PackedVector;
		switch (a_fmt) {
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
			{
				float v[4];
				std::memcpy(v, a_ptr, sizeof(v));
				return { v[0], v[1], v[2], v[3] };
			}
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			{
				HALF h[4];
				std::memcpy(h, a_ptr, sizeof(h));
				return { XMConvertHalfToFloat(h[0]), XMConvertHalfToFloat(h[1]), XMConvertHalfToFloat(h[2]), XMConvertHalfToFloat(h[3]) };
			}
		case DXGI_FORMAT_R16G16B16A16_UNORM:
			{
				uint16_t u[4];
				std::memcpy(u, a_ptr, sizeof(u));
				constexpr float inv = 1.0f / 65535.0f;
				return { u[0] * inv, u[1] * inv, u[2] * inv, u[3] * inv };
			}
		case DXGI_FORMAT_R11G11B10_FLOAT:
			{
				XMFLOAT3PK pk{};
				std::memcpy(&pk.v, a_ptr, sizeof(pk.v));
				const DirectX::XMVECTOR vec = XMLoadFloat3PK(&pk);
				DirectX::XMFLOAT3 f3{};
				DirectX::XMStoreFloat3(&f3, vec);
				return { f3.x, f3.y, f3.z, 1.0f };
			}
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			{
				uint32_t v = 0;
				std::memcpy(&v, a_ptr, sizeof(v));
				return {
					static_cast<float>(v & 0x3FFu) / 1023.0f,
					static_cast<float>((v >> 10) & 0x3FFu) / 1023.0f,
					static_cast<float>((v >> 20) & 0x3FFu) / 1023.0f,
					static_cast<float>((v >> 30) & 0x3u) / 3.0f,
				};
			}
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			{
				constexpr float inv = 1.0f / 255.0f;
				return { a_ptr[0] * inv, a_ptr[1] * inv, a_ptr[2] * inv, a_ptr[3] * inv };
			}
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_UNORM:
			{
				constexpr float inv = 1.0f / 255.0f;
				return { a_ptr[2] * inv, a_ptr[1] * inv, a_ptr[0] * inv, a_fmt == DXGI_FORMAT_B8G8R8X8_UNORM ? 1.0f : a_ptr[3] * inv };
			}
		case DXGI_FORMAT_R16G16_FLOAT:
			{
				HALF h[2];
				std::memcpy(h, a_ptr, sizeof(h));
				return { XMConvertHalfToFloat(h[0]), XMConvertHalfToFloat(h[1]), 0.0f, 1.0f };
			}
		case DXGI_FORMAT_R16G16_UNORM:
			{
				uint16_t u[2];
				std::memcpy(u, a_ptr, sizeof(u));
				constexpr float inv = 1.0f / 65535.0f;
				return { u[0] * inv, u[1] * inv, 0.0f, 1.0f };
			}
		case DXGI_FORMAT_R32G32_FLOAT:
			{
				float f[2];
				std::memcpy(f, a_ptr, sizeof(f));
				return { f[0], f[1], 0.0f, 1.0f };
			}
		case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_TYPELESS:
		case DXGI_FORMAT_D32_FLOAT:
		case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
			{
				float d = 0.0f;
				std::memcpy(&d, a_ptr, sizeof(d));
				return { d, d, d, 1.0f };
			}
		case DXGI_FORMAT_R24G8_TYPELESS:
		case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
		case DXGI_FORMAT_D24_UNORM_S8_UINT:
			{
				uint32_t v = 0;
				std::memcpy(&v, a_ptr, sizeof(v));
				const float d = static_cast<float>(v & 0x00FFFFFFu) / 16777215.0f;
				return { d, d, d, 1.0f };
			}
		case DXGI_FORMAT_R16_FLOAT:
			{
				HALF h = 0;
				std::memcpy(&h, a_ptr, sizeof(h));
				const float v = XMConvertHalfToFloat(h);
				return { v, v, v, 1.0f };
			}
		case DXGI_FORMAT_R16_UNORM:
		case DXGI_FORMAT_R16_TYPELESS:
			{
				uint16_t u = 0;
				std::memcpy(&u, a_ptr, sizeof(u));
				const float v = static_cast<float>(u) / 65535.0f;
				return { v, v, v, 1.0f };
			}
		case DXGI_FORMAT_R8G8_UNORM:
			{
				constexpr float inv = 1.0f / 255.0f;
				return { a_ptr[0] * inv, a_ptr[1] * inv, 0.0f, 1.0f };
			}
		case DXGI_FORMAT_R8_UNORM:
			{
				const float v = static_cast<float>(a_ptr[0]) / 255.0f;
				return { v, v, v, 1.0f };
			}
		default:
			return { 0.0f, 0.0f, 0.0f, 1.0f };
		}
	}

	uint8_t FloatToByte(float a_v)
	{
		if (!std::isfinite(a_v))
			return 0;
		const float clamped = std::clamp(a_v, 0.0f, 1.0f);
		return static_cast<uint8_t>(std::lround(clamped * 255.0f));
	}

	float LinearToSrgb(float a_v)
	{
		if (!std::isfinite(a_v) || a_v <= 0.0f)
			return 0.0f;
		if (a_v >= 1.0f)
			return 1.0f;
		return a_v <= 0.0031308f ? a_v * 12.92f : 1.055f * std::pow(a_v, 1.0f / 2.4f) - 0.055f;
	}

	bool WriteBufferAsPng(const CapturedBufferCpu& a_buf, const std::filesystem::path& a_path, float a_exposure)
	{
		const size_t bpp = BytesPerPixelForFormat(a_buf.effectiveFormat);
		if (bpp == 0 || a_buf.width == 0 || a_buf.height == 0)
			return false;

		DirectX::ScratchImage rgbaImage;
		if (FAILED(rgbaImage.Initialize2D(DXGI_FORMAT_R8G8B8A8_UNORM, a_buf.width, a_buf.height, 1, 1)))
			return false;

		const auto* dstImg = rgbaImage.GetImage(0, 0, 0);
		if (!dstImg)
			return false;

		const float exposure = (std::isfinite(a_exposure) && a_exposure > 0.0f) ? a_exposure : 1.0f;
		for (uint32_t y = 0; y < a_buf.height; ++y) {
			const uint8_t* srcRow = a_buf.pixels.data() + static_cast<size_t>(y) * a_buf.rowPitch;
			uint8_t* dstRow = dstImg->pixels + static_cast<size_t>(y) * dstImg->rowPitch;
			for (uint32_t x = 0; x < a_buf.width; ++x) {
				auto rgba = DecodePixelFloat(a_buf.effectiveFormat, srcRow + static_cast<size_t>(x) * bpp);
				if (a_buf.isHdrLinear) {
					// Reinhard preview tone-map + sRGB gamma so HDR buffers inspect cleanly in VLM / PNG viewers.
					for (int c = 0; c < 3; ++c) {
						const float v = std::max(0.0f, rgba[c]) * exposure;
						rgba[c] = LinearToSrgb(v / (1.0f + v));
					}
					rgba[3] = 1.0f;
				} else if (a_buf.isDepth) {
					// Subtle non-linear contrast stretch so both standard and Reverse-Z depth detail remain visible.
					const float d = std::clamp(rgba[0], 0.0f, 1.0f);
					const float vis = std::pow(d, 0.35f);
					rgba = { vis, vis, vis, 1.0f };
				}
				dstRow[x * 4 + 0] = FloatToByte(rgba[0]);
				dstRow[x * 4 + 1] = FloatToByte(rgba[1]);
				dstRow[x * 4 + 2] = FloatToByte(rgba[2]);
				dstRow[x * 4 + 3] = 255;
			}
		}

		const std::filesystem::path tmp = a_path.wstring() + L".tmp";
		const HRESULT hr = DirectX::SaveToWICFile(
			*dstImg,
			DirectX::WIC_FLAGS_NONE,
			DirectX::GetWICCodec(DirectX::WIC_CODEC_PNG),
			tmp.c_str());
		if (FAILED(hr)) {
			std::error_code ec;
			std::filesystem::remove(tmp, ec);
			return false;
		}
		std::error_code ec;
		std::filesystem::rename(tmp, a_path, ec);
		if (ec) {
			std::filesystem::remove(a_path, ec);
			ec.clear();
			std::filesystem::rename(tmp, a_path, ec);
			if (ec) {
				std::filesystem::remove(tmp, ec);
				return false;
			}
		}
		return true;
	}

	bool WriteBufferAsDds(const CapturedBufferCpu& a_buf, const std::filesystem::path& a_path)
	{
		const size_t bpp = BytesPerPixelForFormat(a_buf.effectiveFormat);
		if (bpp == 0 || a_buf.width == 0 || a_buf.height == 0)
			return false;

		// DDS writers reject typeless/depth formats; promote depth to R32_FLOAT for lossless float DDS export.
		const bool promoteToFloat32 =
			a_buf.effectiveFormat == DXGI_FORMAT_R24_UNORM_X8_TYPELESS ||
			a_buf.effectiveFormat == DXGI_FORMAT_R24G8_TYPELESS ||
			a_buf.effectiveFormat == DXGI_FORMAT_D24_UNORM_S8_UINT ||
			a_buf.effectiveFormat == DXGI_FORMAT_R32_TYPELESS ||
			a_buf.effectiveFormat == DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS ||
			a_buf.effectiveFormat == DXGI_FORMAT_D32_FLOAT;

		DirectX::ScratchImage img;
		const DXGI_FORMAT outFmt = promoteToFloat32 ? DXGI_FORMAT_R32_FLOAT : a_buf.effectiveFormat;
		if (FAILED(img.Initialize2D(outFmt, a_buf.width, a_buf.height, 1, 1)))
			return false;

		const auto* dst = img.GetImage(0, 0, 0);
		if (!dst)
			return false;

		if (promoteToFloat32) {
			for (uint32_t y = 0; y < a_buf.height; ++y) {
				const uint8_t* srcRow = a_buf.pixels.data() + static_cast<size_t>(y) * a_buf.rowPitch;
				auto* dstRow = reinterpret_cast<float*>(dst->pixels + static_cast<size_t>(y) * dst->rowPitch);
				for (uint32_t x = 0; x < a_buf.width; ++x)
					dstRow[x] = DecodePixelFloat(a_buf.effectiveFormat, srcRow + static_cast<size_t>(x) * bpp)[0];
			}
		} else {
			const size_t copyBytes = std::min(dst->rowPitch, a_buf.rowPitch);
			for (uint32_t y = 0; y < a_buf.height; ++y)
				std::memcpy(dst->pixels + static_cast<size_t>(y) * dst->rowPitch, a_buf.pixels.data() + static_cast<size_t>(y) * a_buf.rowPitch, copyBytes);
		}

		const std::filesystem::path tmp = a_path.wstring() + L".tmp";
		const HRESULT hr = DirectX::SaveToDDSFile(img.GetImages(), img.GetImageCount(), img.GetMetadata(), DirectX::DDS_FLAGS_NONE, tmp.c_str());
		if (FAILED(hr)) {
			std::error_code ec;
			std::filesystem::remove(tmp, ec);
			return false;
		}
		std::error_code ec;
		std::filesystem::rename(tmp, a_path, ec);
		if (ec) {
			std::filesystem::remove(a_path, ec);
			ec.clear();
			std::filesystem::rename(tmp, a_path, ec);
			if (ec) {
				std::filesystem::remove(tmp, ec);
				return false;
			}
		}
		return true;
	}

	bool WriteBufferAsPfm(const CapturedBufferCpu& a_buf, const std::filesystem::path& a_path)
	{
		const size_t bpp = BytesPerPixelForFormat(a_buf.effectiveFormat);
		if (bpp == 0 || a_buf.width == 0 || a_buf.height == 0)
			return false;

		const bool grayscale = a_buf.isDepth ||
		                       a_buf.effectiveFormat == DXGI_FORMAT_R8_UNORM ||
		                       a_buf.effectiveFormat == DXGI_FORMAT_R16_UNORM ||
		                       a_buf.effectiveFormat == DXGI_FORMAT_R16_FLOAT ||
		                       a_buf.effectiveFormat == DXGI_FORMAT_R32_FLOAT;
		const size_t channels = grayscale ? 1u : 3u;
		const std::string header = std::format("{}\n{} {}\n-1.0\n", grayscale ? "Pf" : "PF", a_buf.width, a_buf.height);

		std::string payload;
		payload.reserve(header.size() + static_cast<size_t>(a_buf.width) * a_buf.height * channels * sizeof(float));
		payload.append(header);

		// PFM stores scanlines bottom-to-top in little-endian IEEE-754 float32 (scale = -1.0).
		std::vector<float> rowFloats(static_cast<size_t>(a_buf.width) * channels);
		for (uint32_t yInv = 0; yInv < a_buf.height; ++yInv) {
			const uint32_t y = a_buf.height - 1u - yInv;
			const uint8_t* srcRow = a_buf.pixels.data() + static_cast<size_t>(y) * a_buf.rowPitch;
			for (uint32_t x = 0; x < a_buf.width; ++x) {
				const auto rgba = DecodePixelFloat(a_buf.effectiveFormat, srcRow + static_cast<size_t>(x) * bpp);
				if (grayscale) {
					rowFloats[x] = std::isfinite(rgba[0]) ? rgba[0] : 0.0f;
				} else {
					rowFloats[x * 3 + 0] = std::isfinite(rgba[0]) ? rgba[0] : 0.0f;
					rowFloats[x * 3 + 1] = std::isfinite(rgba[1]) ? rgba[1] : 0.0f;
					rowFloats[x * 3 + 2] = std::isfinite(rgba[2]) ? rgba[2] : 0.0f;
				}
			}
			payload.append(reinterpret_cast<const char*>(rowFloats.data()), rowFloats.size() * sizeof(float));
		}
		return Util::FileHelpers::WriteFileAtomically(a_path, payload, "diagnostic PFM buffer dump");
	}

	bool IsDumpSubdirectory(const std::filesystem::path& a_root, const std::filesystem::path& a_path)
	{
		auto part = a_path.begin();
		for (const auto& rootPart : a_root) {
			if (part == a_path.end())
				return false;
#ifdef _WIN32
			if (CompareStringOrdinal(rootPart.c_str(), -1, part->c_str(), -1, TRUE) != CSTR_EQUAL)
#else
			if (rootPart != *part)
#endif
				return false;
			++part;
		}
		return part != a_path.end() && !part->empty();
	}

	std::optional<std::filesystem::path> ResolveDumpOutputDir(const std::string& a_customDir)
	{
		namespace fs = std::filesystem;
		const auto root = (Util::PathHelpers::GetDataPath() / "SKSE" / "Plugins" / "RogueShaders" / "BufferDumps").lexically_normal();
		fs::path dir;
		if (a_customDir.empty()) {
			SYSTEMTIME st{};
			GetLocalTime(&st);
			dir = std::format("{:04d}-{:02d}-{:02d}_{:02d}-{:02d}-{:02d}_{:03d}",
				st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
		} else {
			if (a_customDir.find('\0') != std::string::npos)
				return std::nullopt;
			auto normalized = a_customDir;
			std::ranges::replace(normalized, '\\', '/');
			dir = Util::PathHelpers::FromUtf8(normalized);
			if (!dir.is_absolute() && dir.has_root_path())
				return std::nullopt;
			for (const auto& part : dir.relative_path()) {
				if (part == "..")
					return std::nullopt;
				// Win32 strips trailing spaces/dots and interprets ':' as a stream separator.
				const auto& name = part.native();
				if (!name.empty() && part != "." && (name.back() == ' ' || name.back() == '.' || name.find(':') != fs::path::string_type::npos))
					return std::nullopt;
			}
		}

		const auto candidate = (dir.is_absolute() ? dir : root / dir).lexically_normal();
		if (!IsDumpSubdirectory(root, candidate))
			return std::nullopt;

		// Resolve existing ancestors (including junctions) even for new dump directories.
		std::error_code ec;
		const auto canonicalRoot = fs::weakly_canonical(root, ec);
		if (ec)
			return std::nullopt;
		const auto canonicalDir = fs::weakly_canonical(candidate, ec);
		if (ec || !IsDumpSubdirectory(canonicalRoot, canonicalDir))
			return std::nullopt;
		return canonicalDir;
	}

	json BuildBuffersResult(const json& a_args)
	{
		const std::string action = a_args.value("action", std::string("capture"));

		if (action == "status") {
			std::scoped_lock lock(g_bufferDumpStatusMutex);
			json out = g_lastBufferDump;
			out["frame_count"] = EnqueuedFrame();
			return out;
		}

		static const std::vector<std::string> kDefaultBuffers = { "hdr", "normal_roughness", "depth", "ao", "gi", "ssr" };
		static const std::vector<std::string> kAllBuffers = { "hdr", "albedo", "normal_roughness", "depth", "ao", "gi", "gi_cocg", "ssr" };

		if (action == "list") {
			return RunOnMainThread([]() -> json {
				json available = json::array();
				for (const auto& name : kAllBuffers) {
					const auto src = ResolveDiagnosticBufferOnMainThread(name);
					json item{ { "name", name }, { "available", src.texture != nullptr } };
					if (src.texture) {
						D3D11_TEXTURE2D_DESC desc{};
						src.texture->GetDesc(&desc);
						const DXGI_FORMAT eff = MakeTypedFormat(desc.Format, src.viewFormat);
						item["width"] = desc.Width;
						item["height"] = desc.Height;
						item["format"] = DxgiFormatShortName(eff);
						item["samples"] = desc.SampleDesc.Count;
					} else {
						item["reason"] = src.unavailableReason;
					}
					available.push_back(std::move(item));
				}
				const auto* backend = GetActiveGIBackend();
				return json{ { "buffers", std::move(available) }, { "frame_count", EnqueuedFrame() },
					{ "giBackend", backend ? backend->GetGIBackendName() : "" } };
			});
		}

		if (action != "capture")
			return json{ { "error", "unknown action (capture|status|list)" }, { "action", action } };

		std::vector<std::string> requestedNames;
		if (a_args.contains("buffers")) {
			if (a_args["buffers"].is_string() && a_args["buffers"].get<std::string>() == "all") {
				requestedNames = kAllBuffers;
			} else if (a_args["buffers"].is_array()) {
				for (const auto& entry : a_args["buffers"]) {
					if (!entry.is_string())
						return json{ { "error", "buffers must be an array of buffer name strings or \"all\"" } };
					const auto n = entry.get<std::string>();
					if (n == "all") {
						requestedNames = kAllBuffers;
						break;
					}
					if (!n.empty())
						requestedNames.push_back(n);
				}
			} else {
				return json{ { "error", "buffers must be an array of strings or \"all\"" } };
			}
		}
		if (requestedNames.empty())
			requestedNames = kDefaultBuffers;

		const std::string format = a_args.value("format", std::string("png"));
		const bool writePng = (format == "png" || format == "both" || format == "all");
		const bool writeDds = (format == "dds" || format == "raw" || format == "both" || format == "all");
		const bool writePfm = (format == "pfm" || format == "all");
		if (!writePng && !writeDds && !writePfm)
			return json{ { "error", "unknown format (png|dds|pfm|both|all)" }, { "format", format } };

		const bool includeScreenshot = a_args.value("includeScreenshot", true);
		const float exposure = a_args.value("exposure", 1.0f);
		const auto resolvedDir = ResolveDumpOutputDir(a_args.value("outputDir", std::string{}));
		if (!resolvedDir)
			return json{ { "error", "outputDir must stay within SKSE/Plugins/RogueShaders/BufferDumps" } };
		const auto& outDir = *resolvedDir;
		const std::string rawPrefix = a_args.value("prefix", std::string{});

		struct MainThreadCapturePack
		{
			uint frame = 0;
			std::string giBackend;
			bool screenshotRequested = false;
			std::string screenshotDir;
			std::string screenshotNote;
			std::vector<CapturedBufferCpu> captured;
			std::vector<std::pair<std::string, std::string>> skipped;
			std::string fatalError;
		};

		auto pack = std::make_shared<MainThreadCapturePack>();
		json marshaled = RunOnMainThread([pack, requestedNames, includeScreenshot]() -> json {
			pack->frame = EnqueuedFrame();
			if (const auto* backend = GetActiveGIBackend())
				pack->giBackend = backend->GetGIBackendName();
			auto* device = globals::d3d::device;
			auto* context = globals::d3d::context;
			auto* renderer = globals::game::renderer;
			if (!device || !context || !renderer) {
				pack->fatalError = "D3D11 device/context/renderer unavailable";
				return json{ { "ok", false } };
			}

			if (includeScreenshot) {
				auto* shot = &globals::features::screenshotFeature;
				if (shot->loaded) {
					shot->captureRequested.store(true, std::memory_order_release);
					pack->screenshotRequested = true;
					pack->screenshotDir = shot->screenshotPath;
				} else {
					pack->screenshotNote = "Screenshot feature is not loaded";
				}
			}

			std::vector<BufferSource> sources;
			sources.reserve(requestedNames.size());
			for (const auto& name : requestedNames) {
				auto src = ResolveDiagnosticBufferOnMainThread(name);
				if (!src.texture)
					pack->skipped.emplace_back(name, src.unavailableReason);
				else
					sources.push_back(std::move(src));
			}

			if (!sources.empty()) {
				const Util::RendererLock lock(*renderer);
				for (const auto& src : sources) {
					D3D11_TEXTURE2D_DESC srcDesc{};
					src.texture->GetDesc(&srcDesc);
					if (srcDesc.Width == 0 || srcDesc.Height == 0) {
						pack->skipped.emplace_back(src.name, "zero-sized texture");
						continue;
					}
					if (srcDesc.SampleDesc.Count > 1) {
						pack->skipped.emplace_back(src.name, "multisampled texture not supported for direct readback");
						continue;
					}
					const DXGI_FORMAT effFmt = MakeTypedFormat(srcDesc.Format, src.viewFormat);
					const size_t bpp = BytesPerPixelForFormat(effFmt);
					if (bpp == 0) {
						pack->skipped.emplace_back(src.name, std::format("unsupported DXGI format ({})", static_cast<uint32_t>(effFmt)));
						continue;
					}

					D3D11_TEXTURE2D_DESC stagingDesc = srcDesc;
					stagingDesc.MipLevels = 1;
					stagingDesc.ArraySize = 1;
					stagingDesc.Usage = D3D11_USAGE_STAGING;
					stagingDesc.BindFlags = 0;
					stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
					stagingDesc.MiscFlags = 0;

					winrt::com_ptr<ID3D11Texture2D> staging;
					if (FAILED(device->CreateTexture2D(&stagingDesc, nullptr, staging.put()))) {
						pack->skipped.emplace_back(src.name, "failed to create staging texture");
						continue;
					}
					Util::SetResourceName(staging.get(), "RemoteControl::BufferDumpStaging");

					context->CopySubresourceRegion(staging.get(), 0, 0, 0, 0, src.texture.get(), 0, nullptr);

					D3D11_MAPPED_SUBRESOURCE mapped{};
					const HRESULT mapHr = context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped);
					if (FAILED(mapHr) || !mapped.pData || mapped.RowPitch == 0) {
						if (SUCCEEDED(mapHr))
							context->Unmap(staging.get(), 0);
						pack->skipped.emplace_back(src.name, "failed to map staging texture");
						continue;
					}

					CapturedBufferCpu cpu;
					cpu.name = src.name;
					cpu.width = srcDesc.Width;
					cpu.height = srcDesc.Height;
					cpu.rawFormat = srcDesc.Format;
					cpu.effectiveFormat = effFmt;
					cpu.isHdrLinear = src.isHdrLinear;
					cpu.isDepth = src.isDepth;
					cpu.rowPitch = static_cast<size_t>(srcDesc.Width) * bpp;
					cpu.pixels.assign(cpu.rowPitch * srcDesc.Height, 0);

					const size_t bytesPerRow = std::min<size_t>(cpu.rowPitch, mapped.RowPitch);
					const size_t mappedDepth = mapped.DepthPitch != 0 ? mapped.DepthPitch : static_cast<size_t>(mapped.RowPitch) * srcDesc.Height;
					const size_t maxRows = mapped.RowPitch > 0 ? (mappedDepth / mapped.RowPitch) : 0;
					const size_t rowsToCopy = std::min<size_t>(srcDesc.Height, maxRows);
					const auto* srcBytes = static_cast<const uint8_t*>(mapped.pData);
					for (size_t row = 0; row < rowsToCopy; ++row)
						std::memcpy(cpu.pixels.data() + row * cpu.rowPitch, srcBytes + row * mapped.RowPitch, bytesPerRow);

					context->Unmap(staging.get(), 0);
					pack->captured.push_back(std::move(cpu));
				}
			}

			return json{ { "ok", true } };
		});

		if (marshaled.contains("error"))
			return marshaled;
		if (!pack->fatalError.empty())
			return json{ { "error", pack->fatalError }, { "frame_count", pack->frame } };

		// Encode and write files off the game thread and outside the renderer lock.
		Util::FileHelpers::EnsureDirectoryExists(outDir);

		const std::string prefix = rawPrefix.empty() ?
		                               std::format("frame_{}", pack->frame) :
		                               Util::FileHelpers::SanitizeFileName(rawPrefix);

		ScopedComInit comInit;
		json filesJson = json::object();
		json skippedJson = json::object();
		for (const auto& [name, reason] : pack->skipped)
			skippedJson[name] = reason;

		for (const auto& buf : pack->captured) {
			json entry{
				{ "width", buf.width },
				{ "height", buf.height },
				{ "format", DxgiFormatShortName(buf.effectiveFormat) },
			};
			bool anyWritten = false;
			if (writePng) {
				const auto pngPath = outDir / std::format("{}_{}.png", prefix, buf.name);
				if (WriteBufferAsPng(buf, pngPath, exposure)) {
					entry["png"] = Util::PathHelpers::ToGenericUtf8(pngPath);
					anyWritten = true;
				} else {
					entry["pngError"] = "failed to encode PNG";
				}
			}
			if (writeDds) {
				const auto ddsPath = outDir / std::format("{}_{}.dds", prefix, buf.name);
				if (WriteBufferAsDds(buf, ddsPath)) {
					entry["dds"] = Util::PathHelpers::ToGenericUtf8(ddsPath);
					anyWritten = true;
				} else {
					entry["ddsError"] = "failed to encode DDS";
				}
			}
			if (writePfm) {
				const auto pfmPath = outDir / std::format("{}_{}.pfm", prefix, buf.name);
				if (WriteBufferAsPfm(buf, pfmPath)) {
					entry["pfm"] = Util::PathHelpers::ToGenericUtf8(pfmPath);
					anyWritten = true;
				} else {
					entry["pfmError"] = "failed to encode PFM";
				}
			}
			if (anyWritten)
				filesJson[buf.name] = std::move(entry);
			else
				skippedJson[buf.name] = "failed to write output image";
		}

		const std::uint64_t captureId = g_bufferDumpCounter.fetch_add(1, std::memory_order_acq_rel) + 1;
		json screenshotJson{
			{ "requested", pack->screenshotRequested },
			{ "directory", pack->screenshotDir },
		};
		if (!pack->screenshotNote.empty())
			screenshotJson["note"] = pack->screenshotNote;

		json result{
			{ "status", "completed" },
			{ "captureId", captureId },
			{ "giBackend", pack->giBackend },
			{ "frame_count", pack->frame },
			{ "outputDir", Util::PathHelpers::ToGenericUtf8(outDir) },
			{ "format", format },
			{ "buffers", std::move(filesJson) },
			{ "skipped", std::move(skippedJson) },
			{ "screenshot", std::move(screenshotJson) },
		};

		{
			std::scoped_lock lock(g_bufferDumpStatusMutex);
			g_lastBufferDump = result;
		}
		logger::info("RemoteToolsRegistry: rogue.buffers capture #{} wrote {} buffer(s) to {}", captureId, result["buffers"].size(), Util::PathHelpers::ToUtf8(outDir));
		return result;
	}

	// ---- Registry catalog -------------------------------------------------------------

	std::vector<RemoteToolsRegistry::ToolDefinition> BuildToolCatalog()
	{
		using Tool = RemoteToolsRegistry::ToolDefinition;
		std::vector<Tool> tools;
		tools.reserve(10);

		tools.push_back(Tool{
			.name = "communityshaders.feature",
			.description =
				"All Community Shaders graphics-feature operations — enumerate, inspect settings, mutate settings, restore defaults, toggle on/off. Action-dispatched. "
				"list: returns an array of {name,shortName,loaded,version,category,isCore,inMenu}; features with restart-gated settings also include restartFields:[{key,label,pending}]. "
				"get: params shortName and optional effective. Returns the baseline by default. For inspection only, effective=true includes the current scene. "
				"set: params shortName, settings (object), optional replace (default false). Recursively merges objects using current keys from get, preserves omitted keys and replaces arrays and explicit nulls wholesale. "
				"Use replace=true to load a full or legacy payload directly. Omitted settings may reset to defaults. "
				"reset: params shortName, calls RestoreDefaultSettings. "
				"toggle: params shortName, enabled (boolean, OPTIONAL — omit to flip the current loaded state); flips Feature::loaded.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["list","get","set","reset","toggle"]},"shortName":{"type":"string"},"settings":{"type":"object"},"replace":{"type":"boolean","default":false},"enabled":{"type":"boolean"},"effective":{"type":"boolean"}}})"),
			.readOnly = false,
			.handler = &BuildFeatureResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.inspect",
			.description =
				"Read non-feature Community Shaders engine state. Kind-dispatched; response is a JSON object. "
				"kind=state -> {plugin,frame_count}. "
				"kind=shadercache -> {compiling,standalonePending (on-demand compiles that compiling does not count),completedTasks,totalTasks,failedTasks,currentFailedCount,frame_count}. "
				"kind=profiler -> {frame:{ms,avgMs,p95Ms,p99Ms,samples,frameGeneration} (engine-frame wall clock; presents run ~2x when frameGeneration),totalGpuMs,totalCpuMs,frame_count,passes:[{name,gpuMs,gpuAvgMs,gpuP95Ms,gpuP99Ms,cpuMs,cpuAvgMs,gpuHistory:[...]}]}; optional filter param to match pass names.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"kind":{"type":"string","enum":["state","shadercache","profiler"]},"filter":{"type":"string"}},"required":["kind"]})"),
			.readOnly = true,
			.handler = &BuildInspectResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.shadercache",
			.description =
				"Manage Community Shaders' compiled shader cache. Action-dispatched, fire-and-forget on the main thread. "
				"clear: drop the IN-MEMORY cache only; with the disk cache enabled shaders reload from Data/ShaderCache rather than recompiling, so this does NOT guarantee a recompile. "
				"deleteDisk: delete the on-disk cache AND drop the in-memory cache, forcing a full cold recompile (use this for compile benchmarks). "
				"Watch progress via communityshaders.inspect kind=shadercache and the communityshaders.shaderRecompiled event. Read-only status is communityshaders.inspect kind=shadercache.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["clear","deleteDisk"]}},"required":["action"]})"),
			.readOnly = false,
			.handler = &BuildShadercacheResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.capture",
			.description =
				"Trigger a frame capture on the next render. Kind-dispatched. "
				"kind=renderdoc: RenderDoc multi-frame capture via the in-app API, honors frames (1-120, default 1); RenderDoc must be attached/loaded (check communityshaders.feature list for DeveloperTools.loaded). "
				"kind=screenshot: lossless screenshot via the Screenshot feature; frames is ignored. Fire-and-forget — no artifact path is returned synchronously.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"kind":{"type":"string","enum":["renderdoc","screenshot"]},"frames":{"type":"number"}},"required":["kind"]})"),
			.readOnly = false,
			.handler = &BuildCaptureResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.nvperf",
			.description =
				"NVIDIA Nsight Perf GPU hardware counters per render pass (D3D11; builds with NVPERF_SUPPORT, NVIDIA GPUs only). Ranges are the perf events Community Shaders emits (engine passes need Frame Annotations enabled at startup). Action-dispatched. "
				"status -> {built,available,gpuSupported,device,chip,deviceError,library,capture:{state,captureId,sample,samples,pass,passes,error}}. "
				"metrics -> {defaults:[{metric,label}],kinds}. "
				"capture: optional metrics (array of name[:counter|ratio|throughput|active|elapsed|percycle] strings, default the defaults), ranges (array of names, trailing * = prefix; default every outermost range), samples (1-64, default 1), delayFrames (default 0), nestingLevels (1-8, default 1; each level multiplies the passes) -> {queued,captureId}; runs over the next frames, one profiler pass per frame. "
				"cancel: stop the running capture. "
				"result: optional captureId (default latest), detail (boolean: include every range of every sample) -> {pending,capture} while running, else {captureId,success,error,chip,startFrame,endFrame,samples,passesPerSample,metrics:[{metric,label}],unsupportedMetrics,summary:[{range,perFrame,incomplete,values:{label:value},perSample:{label:[one value per sample]}}],csvPath}.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["status","metrics","capture","cancel","result"]},"metrics":{"type":"array","items":{"type":"string"}},"ranges":{"type":"array","items":{"type":"string"}},"samples":{"type":"number"},"delayFrames":{"type":"number"},"nestingLevels":{"type":"number"},"captureId":{"type":"number"},"detail":{"type":"boolean"}},"required":["action"]})"),
			.readOnly = false,
			.handler = &BuildNvPerfResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.frames",
			.description =
				"Per-frame timings for benchmarks: Present-to-Present frame time, CPU time of the Present thread and of the whole process, frame-generation flag. Idle until started. Action-dispatched. "
				"start -> {id} or {error} while a recording is pending or running; recording begins at the next Present and ends at stop or after 16384 frames (full). "
				"stop -> {id,recording,frames,full}; takes effect at the next Present, so poll status until recording is false. "
				"status -> {id,recording,frames,full}. "
				"read -> {id,recording,frames,full,tscHz,presentThreadId,columns:{frameMs,presentThreadCpuMs,processCpuMs,frameGeneration}}: equal-length arrays, one entry per frame, ms rounded to 4 decimals.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["start","stop","status","read"]}},"required":["action"]})"),
			.readOnly = false,
			.handler = &BuildFramesResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.settings",
			.description =
				"Save, load, or reset the GLOBAL Community Shaders user configuration (Data/SKSE/Plugins/CommunityShaders/*.json). Action-dispatched, all fire-and-forget on the main thread. "
				"save: persist current settings (State::Save). load: re-read settings from disk and apply (State::Load). reset: restore every feature to its defaults then persist. "
				"Use after communityshaders.feature set/reset to make changes durable, or to roll an A/B session back to the saved baseline.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["save","load","reset"]}},"required":["action"]})"),
			.readOnly = false,
			.handler = &BuildSettingsResult,
		});

		tools.push_back(Tool{
			.name = "communityshaders.devflags",
			.description =
				"Named runtime booleans guarding temporary candidate code paths (DEV_FLAG(\"tmp::name\") in C++), for screening a change on and off in one launch. Flags read false until set and reset at every launch. Action-dispatched. "
				"set: params flags (object of name -> boolean; all validated before any is applied). list (default): every flag a call site has read or set. reset: every flag false. All return {flags:{name:bool}}.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["set","list","reset"]},"flags":{"type":"object","additionalProperties":{"type":"boolean"}}}})"),
			.readOnly = false,
			.handler = &BuildDevFlagsResult,
		});

		tools.push_back(Tool{
			.name = "rogue.scene",
			.description =
				"Inspect and control Skyrim scene state on the game thread for deterministic lookdev and benchmarks. Action-dispatched. "
				"get (default): returns {time:{gameHour,timeScale,day,month,year,daysPassed}, weather:{current,last,override,transitionPct,currentGameHour,mode}, location:{interior,cell,worldspace}, player:{position,angle,angleDeg}, camera:{position,forward,freeCamera,fov,stateId}, loading, frame_count}. When available, localShadows reports the room profile, shadow cache usage and placed lights. The meter reports completed luminance, frame numbers and menu state. "
				"set_time: params gameHour (0-24) and/or timeScale (>=0; 0 pauses time). "
				"set_weather: params weather (EditorID e.g. SkyrimClear or hex FormID e.g. 0x00081A), optional override (bool, default true), or release (bool). "
				"teleport: params position ([x,y,z] or x/y/z), optional angle ([rx,ry,rz] rad) / angleDeg ([dx,dy,dz]) / yawDeg / pitchDeg, optional cell (EditorID). "
				"For a cell change, request the cell first. Wait for get to report the destination and loading=false before placing the camera. "
				"camera: params freeCamera (bool), freezeTime (bool), fov (20-140), position ([x,y,z] in free cam), yaw/pitch (rad) or yawDeg/pitchDeg. freeRotation reports [pitch, yaw] (rad). "
				"set: composite action applying any subset of time, weather, teleport, and camera in one main-thread call.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["get","set_time","set_weather","teleport","camera","set"]},"gameHour":{"type":"number"},"timeScale":{"type":"number"},"weather":{"type":"string"},"override":{"type":"boolean"},"release":{"type":"boolean"},"cell":{"type":"string"},"position":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"x":{"type":"number"},"y":{"type":"number"},"z":{"type":"number"},"angle":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"angleDeg":{"type":"array","items":{"type":"number"},"minItems":3,"maxItems":3},"yaw":{"type":"number"},"pitch":{"type":"number"},"yawDeg":{"type":"number"},"pitchDeg":{"type":"number"},"freeCamera":{"type":"boolean"},"freezeTime":{"type":"boolean"},"cameraTarget":{"type":"boolean"},"fov":{"type":"number"}}})"),
			.readOnly = false,
			.handler = &BuildSceneResult,
		});

		tools.push_back(Tool{
			.name = "rogue.buffers",
			.description =
				"Dump diagnostic GPU render buffers (hdr, albedo, normal_roughness, depth, ao, gi, gi_cocg, ssr) to disk alongside an optional screenshot capture. Action-dispatched. "
				"list: inspect the active GI backend, live availability, dimensions, and DXGI format of each diagnostic buffer without writing files. "
				"capture (default): read back requested buffers (default [hdr,normal_roughness,depth,ao,gi,ssr], or \"all\") to PNG/DDS/PFM files and optionally trigger ScreenshotFeature (includeScreenshot default true); returns written file paths, skipped reasons, and screenshot status. "
				"status: return the most recent buffer dump summary.",
			.inputSchema = json::parse(R"({"type":"object","properties":{"action":{"type":"string","enum":["capture","status","list"]},"buffers":{"oneOf":[{"type":"string","enum":["all"]},{"type":"array","items":{"type":"string","enum":["hdr","albedo","normal_roughness","depth","ao","gi","gi_cocg","ssr","all"]}}]},"format":{"type":"string","enum":["png","dds","pfm","both","all"]},"outputDir":{"type":"string","description":"Subdirectory of SKSE/Plugins/RogueShaders/BufferDumps. Relative paths start there. Omit for a timestamped directory."},"prefix":{"type":"string"},"includeScreenshot":{"type":"boolean"},"exposure":{"type":"number"}}})"),
			.readOnly = false,
			.handler = &BuildBuffersResult,
		});

		return tools;
	}
}

namespace RemoteToolsRegistry
{
	const std::vector<ToolDefinition>& GetTools()
	{
		static const std::vector<ToolDefinition> s_tools = BuildToolCatalog();
		return s_tools;
	}

	const ToolDefinition* FindTool(std::string_view a_name)
	{
		for (const auto& tool : GetTools()) {
			if (tool.name == a_name)
				return &tool;
		}
		return nullptr;
	}

	std::string DumpJsonSafe(const json& a_json)
	{
		return a_json.dump(-1, ' ', false, json::error_handler_t::replace);
	}

	std::string BuildDevBenchDescriptor(const ToolDefinition& a_tool)
	{
		json desc{
			{ "description", a_tool.description },
			{ "inputSchema", a_tool.inputSchema },
		};
		if (a_tool.readOnly)
			desc["readOnly"] = true;
		return DumpJsonSafe(desc);
	}

	json Invoke(std::string_view a_name, const json& a_args)
	{
		const auto* tool = FindTool(a_name);
		if (!tool)
			return json{ { "error", "unknown tool" }, { "tool", std::string(a_name) } };

		{
			std::scoped_lock lock(g_lastRequestMutex);
			g_lastRequest = RequestRecord{ tool->name, std::filesystem::file_time_type::clock::now() };
		}

		try {
			if (!a_args.is_object())
				return json{ { "error", "invalid request" }, { "detail", "arguments must be a JSON object" } };
			return tool->handler(a_args);
		} catch (const std::exception& e) {
			return json{ { "error", "invalid request" }, { "detail", e.what() } };
		} catch (...) {
			return json{ { "error", "unknown handler error" } };
		}
	}

	std::string InvokeJsonString(std::string_view a_name, std::string_view a_argsJson)
	{
		json out;
		try {
			json args = json::object();
			if (!a_argsJson.empty())
				args = json::parse(a_argsJson);
			if (!args.is_object())
				throw std::runtime_error("arguments must be a JSON object");
			out = Invoke(a_name, args);
		} catch (const std::exception& e) {
			out = json{ { "error", "invalid request" }, { "detail", e.what() } };
		} catch (...) {
			out = json{ { "error", "unknown handler error" } };
		}
		return DumpJsonSafe(out);
	}

	void SetEventEmitter(EventEmitter a_emitter)
	{
		std::scoped_lock lock(g_eventEmitterMutex);
		g_eventEmitter = std::move(a_emitter);
	}

	void EnsureEventCallbacksInstalled()
	{
		std::call_once(g_nvperfCallbackOnce, []() {
			NvPerf::SetCompletionCallback([](const NvPerf::CaptureResult& a_result) {
				EmitEvent("communityshaders.nvperf.completed",
					json{ { "captureId", a_result.id }, { "success", a_result.success }, { "error", a_result.error } });
			});
		});
	}

	std::optional<RequestRecord> GetLastRequest()
	{
		std::scoped_lock lock(g_lastRequestMutex);
		return g_lastRequest;
	}
}
