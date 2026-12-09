// Remote Control: devbench bridge status and Nsight Perf panels, shown as tabs of the
// Developer Tools feature (src/Features/DeveloperTools.cpp).
//
// The plugin's Model Context Protocol tools register into the external devbench host (the
// devbench SKSE plugin, https://github.com/alandtse/devbench) via DevBenchBridge
// (src/Features/RemoteControl/DevBenchBridge.cpp), exposed over both MCP and REST. This feature is a read-only
// panel: it reports whether devbench is present, what was registered, and the port
// devbench bound, so users can confirm the integration without leaving the game. It also
// hosts the Nsight Perf capture controls (Features/RemoteControl/NvPerf), which the devbench
// tool communityshaders.nvperf drives too.

#include "Features/RemoteControl.h"

#ifdef ENABLE_LOOPBACK_SERVER
#	include "Features/DeveloperTools.h"
#endif
#include "Features/RemoteControl/DevBenchBridge.h"
#include "Features/RemoteControl/NvPerf.h"
#include "Features/RemoteControl/NvPerfHost.h"
#include "Features/RemoteControl/RemoteToolsRegistry.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/AdvancedSettingsRenderer.h"
#include "Menu/ThemeManager.h"
#ifdef ENABLE_LOOPBACK_SERVER
#	include "State.h"
#endif
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
#include "Utils/UI.h"

#include <imgui.h>
#include <imgui_stdlib.h>
#include <nlohmann/json.hpp>
#include <shellapi.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <sstream>

using json = nlohmann::json;

#ifdef DEVBENCH_BRIDGE_ENABLED
#	include <DevBenchAPI.h>
#endif

#ifdef ENABLE_LOOPBACK_SERVER
static_assert(RemoteControl::kDefaultLoopbackPort == LoopbackServer::kDefaultPort);
static_assert(RemoteControl::kMinLoopbackPort == LoopbackServer::kMinPort);
static_assert(RemoteControl::kMaxLoopbackPort == LoopbackServer::kMaxPort);
#endif

namespace
{
	// devbench writes the host port it bound to here on startup. We only read it for
	// display; the bridge itself talks to devbench in-process via the C-ABI, not the port.
	constexpr const char* kRuntimeJsonPath = "Data/SKSE/Plugins/devbench/runtime.json";

	/**
	 * @brief Retrieves the bound port from devbench's runtime configuration.
	 * @return The port number from runtime.json, or 0 if the file is missing, unreadable, or malformed.
	 */
	int ReadDevBenchPort()
	{
		std::error_code ec;
		if (!std::filesystem::exists(kRuntimeJsonPath, ec))
			return 0;
		try {
			std::ifstream in(kRuntimeJsonPath);
			if (!in)
				return 0;
			json runtime = json::parse(in, nullptr, /*allow_exceptions=*/false);
			if (runtime.is_discarded() || !runtime.is_object())
				return 0;
			return runtime.value("port", 0);
		} catch (...) {
			return 0;  // malformed runtime.json is non-fatal — just hide the port
		}
	}

	/**
	 * @brief Splits a comma-separated list, trimming spaces and dropping empty entries.
	 */
	std::vector<std::string> SplitList(const std::string& a_text)
	{
		std::vector<std::string> parts;
		std::stringstream stream(a_text);
		for (std::string part; std::getline(stream, part, ',');) {
			const auto first = part.find_first_not_of(" \t");
			if (first == std::string::npos)
				continue;
			parts.push_back(part.substr(first, part.find_last_not_of(" \t") - first + 1));
		}
		return parts;
	}

	bool IsTimeMetric(const NvPerf::MetricRequest& a_metric)
	{
		return a_metric.name == "gpu__time_duration";
	}
}

/**
 * @brief Obtains the singleton instance.
 * @return RemoteControl* The global singleton instance.
 */
RemoteControl* RemoteControl::GetSingleton()
{
	return &globals::features::remoteControl;
}

RemoteControl::~RemoteControl()
{
#ifdef ENABLE_LOOPBACK_SERVER
	loopbackServer.Stop();
#endif
}

/**
 * @brief Registers the plugin's tools into the devbench host and starts the opt-in loopback server if compiled in and enabled.
 *
 * Idempotent and inert when the external host is absent and the embedded server is disabled or compiled out.
 */
void RemoteControl::DataLoaded()
{
#ifdef ENABLE_LOOPBACK_SERVER
	dataLoaded = true;
#endif
	DevBenchBridge::Install();
	SyncLoopbackServerState();
}

void RemoteControl::SaveSettings(json& o_json)
{
	o_json["EnableLoopbackServer"] = settings.enableLoopbackServer;
	o_json["LoopbackPort"] = settings.loopbackPort;
}

void RemoteControl::LoadSettings(json& o_json)
{
	settings = {};
	if (o_json.contains("EnableLoopbackServer") && o_json["EnableLoopbackServer"].is_boolean())
		settings.enableLoopbackServer = o_json["EnableLoopbackServer"].get<bool>();
	if (o_json.contains("LoopbackPort") && o_json["LoopbackPort"].is_number_integer()) {
		const int port = std::clamp(
			o_json["LoopbackPort"].get<int>(),
			static_cast<int>(kMinLoopbackPort),
			static_cast<int>(kMaxLoopbackPort));
		settings.loopbackPort = static_cast<std::uint16_t>(port);
	}
#ifdef ENABLE_LOOPBACK_SERVER
	portInput = static_cast<int>(settings.loopbackPort);
	if (dataLoaded)
		SyncLoopbackServerState();
#endif
}

void RemoteControl::RestoreDefaultSettings()
{
	settings = {};
#ifdef ENABLE_LOOPBACK_SERVER
	portInput = static_cast<int>(settings.loopbackPort);
	SyncLoopbackServerState();
#endif
}

void RemoteControl::SyncLoopbackServerState()
{
#ifdef ENABLE_LOOPBACK_SERVER
	if (settings.enableLoopbackServer) {
		if (!loopbackServer.IsRunning() || loopbackServer.GetBoundPort() != settings.loopbackPort) {
			if (!loopbackServer.Start(settings.loopbackPort))
				settings.enableLoopbackServer = false;
		}
	} else if (loopbackServer.IsRunning()) {
		loopbackServer.Stop();
	}
#endif
}

bool RemoteControl::IsLoopbackServerBuilt()
{
#ifdef ENABLE_LOOPBACK_SERVER
	return true;
#else
	return false;
#endif
}

bool RemoteControl::IsDevBenchHostPresent()
{
#ifdef DEVBENCH_BRIDGE_ENABLED
	return DevBenchAPI::GetDevBenchInterface001() != nullptr;
#else
	return false;
#endif
}

bool RemoteControl::IsDevBenchBridgeBuilt()
{
#ifdef DEVBENCH_BRIDGE_ENABLED
	return true;
#else
	return false;
#endif
}

/**
 * @brief Renders the devbench integration status panel and tool list.
 *
 * Displays connection status, host build number, bound port, and the set of devbench-exposed tools
 * (feature management, engine inspection, shader cache control, capture, and settings). Shows a
 * warning if the devbench host is not detected or if the build was compiled without the devbench
 * bridge.
 */
int RemoteControl::GetDevBenchPort()
{
	// runtime.json I/O + JSON parse every frame would hitch the UI, and devbench may bind after the panel
	// first opens, so re-read on a coarse interval. QPC, not std::chrono.
	static int cachedPort = -1;       // -1 = not yet read
	static LONGLONG lastReadQpc = 0;  // ticks at last read
	LARGE_INTEGER freq, nowQpc;
	QueryPerformanceFrequency(&freq);
	QueryPerformanceCounter(&nowQpc);
	if (cachedPort < 0 || nowQpc.QuadPart - lastReadQpc > 2 * freq.QuadPart) {  // > 2s
		cachedPort = ReadDevBenchPort();
		lastReadQpc = nowQpc.QuadPart;
	}
	return std::max(cachedPort, 0);
}

void RemoteControl::DrawDevBenchPanel()
{
	const auto& theme = Menu::GetSingleton()->GetTheme().StatusPalette;
#if defined(ENABLE_LOOPBACK_SERVER) || defined(DEVBENCH_BRIDGE_ENABLED)
	const float uiScale = Util::GetUIScale();
	const float buttonGap = ThemeManager::Constants::BUTTON_SPACING * uiScale;
#endif

	ImGui::TextWrapped("%s",
#ifdef ENABLE_LOOPBACK_SERVER
		T("feature.remote_control.devbench.description",
			"Exposes Community Shaders and Rogue Shaders graphics-feature, inspect, scene, "
			"buffer-dump, capture, profiler, shader-cache, and settings tools to AI assistants "
			"over MCP and REST — either via the opt-in embedded localhost server or through "
			"the external devbench SKSE plugin."));
#else
		T("feature.remote_control.devbench.description_external_only",
			"Exposes Community Shaders and Rogue Shaders graphics-feature, inspect, scene, "
			"buffer-dump, capture, profiler, shader-cache, and settings tools to AI assistants "
			"over MCP and REST through the external devbench SKSE plugin."));
#endif
	ImGui::Spacing();

#ifdef ENABLE_LOOPBACK_SERVER
	// Embedded Loopback MCP/REST Server (opt-in, strictly 127.0.0.1)
	{
		Util::SectionCard loopbackCard(
			"##LoopbackServerCard",
			ICON_TI_ARROWS_EXCHANGE,
			T("feature.remote_control.loopback.title", "Embedded Loopback MCP / REST Server"));

		ImGui::TextWrapped("%s",
			T("feature.remote_control.loopback.description",
				"Lightweight WinSock2 HTTP server bound strictly to 127.0.0.1 (disabled by default). "
				"Serves GET /health, GET /tools, POST /tools/<name>, and POST /mcp (JSON-RPC 2.0)."));
		ImGui::Spacing();

		bool enableServer = settings.enableLoopbackServer;
		if (ImGui::Checkbox(T("feature.remote_control.loopback.enable", "Enable Embedded Loopback Server"), &enableServer)) {
			settings.enableLoopbackServer = enableServer;
			SyncLoopbackServerState();
			if (globals::state) {
				globals::state->InvalidateEditsUnderBaselines(&globals::features::developerTools);
				globals::state->CheckFeatureSettingsChanged(&globals::features::developerTools);
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s",
				T("feature.remote_control.loopback.enable_tooltip",
					"Opt-in local server for automated visual lookdev, profiling, and MCP clients. "
					"Only accepts loopback connections from 127.0.0.1 and shuts down cleanly on game exit."));
		}

		ImGui::SetNextItemWidth(ImGui::GetFontSize() * ThemeManager::Constants::FONTS_PAGE_ROLE_LIST_FONT_SIZES);
		if (ImGui::InputInt(T("feature.remote_control.loopback.port", "Loopback Port"), &portInput, 1, 100)) {
			portInput = std::clamp(
				portInput,
				static_cast<int>(LoopbackServer::kMinPort),
				static_cast<int>(LoopbackServer::kMaxPort));
		}
		const bool portDirty = portInput != static_cast<int>(settings.loopbackPort);
		if (ImGui::IsItemDeactivatedAfterEdit() && portDirty) {
			settings.loopbackPort = static_cast<std::uint16_t>(portInput);
			SyncLoopbackServerState();
			if (globals::state) {
				globals::state->InvalidateEditsUnderBaselines(&globals::features::developerTools);
				globals::state->CheckFeatureSettingsChanged(&globals::features::developerTools);
			}
		}
		ImGui::SameLine(0.0f, buttonGap);
		{
			Util::DisableGuard noPortChange(!portDirty);
			if (Util::Button(T("feature.remote_control.loopback.apply_port", "Apply Port"))) {
				settings.loopbackPort = static_cast<std::uint16_t>(portInput);
				SyncLoopbackServerState();
				if (globals::state) {
					globals::state->InvalidateEditsUnderBaselines(&globals::features::developerTools);
					globals::state->CheckFeatureSettingsChanged(&globals::features::developerTools);
				}
			}
		}

		ImGui::Spacing();
		if (loopbackServer.IsRunning()) {
			const std::uint16_t activePort = loopbackServer.GetBoundPort();
			const std::string restUrl = std::format("http://127.0.0.1:{}", activePort);
			const std::string mcpUrl = std::format("http://127.0.0.1:{}/mcp", activePort);

			ImGui::TextColored(
				theme.SuccessColor,
				T("feature.remote_control.loopback.status_running", "Listening on http://127.0.0.1:%u (%llu requests served)"),
				static_cast<unsigned int>(activePort),
				static_cast<unsigned long long>(loopbackServer.GetRequestCount()));

			if (Util::Button(T("feature.remote_control.loopback.copy_rest", "Copy REST URL")))
				ImGui::SetClipboardText(restUrl.c_str());
			ImGui::SameLine(0.0f, buttonGap);
			if (Util::Button(T("feature.remote_control.loopback.copy_mcp", "Copy MCP URL")))
				ImGui::SetClipboardText(mcpUrl.c_str());

			ImGui::TextDisabled(
				T("feature.remote_control.loopback.runtime_path", "Runtime discovery file: %s"),
				LoopbackServer::kRuntimeJsonRelativePath);
		} else if (const std::string err = loopbackServer.GetLastError(); !err.empty()) {
			ImGui::TextColored(
				theme.Error,
				T("feature.remote_control.loopback.status_error", "Loopback server error: %s"),
				err.c_str());
		} else {
			ImGui::TextColored(
				theme.Disable,
				"%s",
				T("feature.remote_control.loopback.status_stopped", "Stopped (opt-in; enable above to bind 127.0.0.1)."));
		}

		if (const auto request = RemoteToolsRegistry::GetLastRequest()) {
			ImGui::Text(
				T("feature.remote_control.devbench.last_request", "Last request: %s, %s"),
				request->tool.c_str(),
				Util::FormatTimeAgo(request->time).c_str());
		} else {
			ImGui::TextDisabled("%s", T("feature.remote_control.devbench.no_requests", "No requests yet this session."));
		}
	}
#endif  // ENABLE_LOOPBACK_SERVER

	// External devbench host status (preserved for compatibility when DevBench::API is built)
	{
		Util::SectionCard devbenchCard(
			"##ExternalDevBenchCard",
			ICON_TI_ROBOT,
			T("feature.remote_control.devbench.host_title", "External devbench Host"));

#ifdef DEVBENCH_BRIDGE_ENABLED
		auto* dvb = DevBenchAPI::GetDevBenchInterface001();
		if (dvb) {
			ImGui::TextColored(theme.SuccessColor, T("feature.remote_control.devbench.host_present", "devbench host present (build %u)"), dvb->GetBuildNumber());

			const int port = GetDevBenchPort();
			if (port > 0) {
				const std::string endpoint = std::format("http://127.0.0.1:{}", port);
				ImGui::AlignTextToFramePadding();
				ImGui::Text(T("feature.remote_control.devbench.rest_endpoint", "REST endpoint: %s"), endpoint.c_str());
				ImGui::SameLine(0.0f, buttonGap);
				if (Util::Button(T("feature.remote_control.devbench.copy_endpoint", "Copy")))
					ImGui::SetClipboardText(endpoint.c_str());
				ImGui::TextDisabled("%s", T("feature.remote_control.devbench.mcp_hint", "MCP clients connect through devbench's own bridge executable, which forwards to this endpoint."));
			} else {
				ImGui::TextDisabled(
					T("feature.remote_control.devbench.port_unknown", "Port unknown — devbench writes it to %s once it binds."),
					kRuntimeJsonPath);
			}
#	ifndef ENABLE_LOOPBACK_SERVER
			if (const auto request = RemoteToolsRegistry::GetLastRequest()) {
				ImGui::Text(
					T("feature.remote_control.devbench.last_request", "Last request: %s, %s"),
					request->tool.c_str(),
					Util::FormatTimeAgo(request->time).c_str());
			} else {
				ImGui::TextDisabled("%s", T("feature.remote_control.devbench.no_requests", "No requests yet this session."));
			}
#	endif
		} else {
#	ifdef ENABLE_LOOPBACK_SERVER
			ImGui::TextColored(theme.Warning, "%s",
				T("feature.remote_control.devbench.host_not_detected",
					"devbench host not detected. Install the devbench SKSE plugin or use the embedded loopback server above."));
#	else
			ImGui::TextColored(theme.Warning, "%s",
				T("feature.remote_control.devbench.host_not_detected_no_loopback",
					"devbench host not detected. Install the devbench SKSE plugin to connect AI assistants over MCP and REST."));
#	endif
		}
#else
#	ifdef ENABLE_LOOPBACK_SERVER
		ImGui::TextColored(theme.Disable, "%s",
			T("feature.remote_control.devbench.bridge_disabled_fallback",
				"External devbench C-ABI bridge was not compiled in (DEVBENCH_BRIDGE=OFF). "
				"All tools remain available through the embedded loopback server above."));
#	else
		ImGui::TextColored(theme.Warning, "%s",
			T("feature.remote_control.devbench.bridge_disabled",
				"This build was compiled without the devbench bridge "
				"(DEVBENCH_BRIDGE=OFF). No tools are registered."));
#	endif
#endif

		if (Util::Button(T("menu.advanced.development_conditions", "Development Conditions")))
			AdvancedSettingsRenderer::RunDevelopmentConditions();
		Util::AddTooltip(AdvancedSettingsRenderer::GetDevelopmentConditionsTooltip());
	}

	// Shared tool catalog (live from RemoteToolsRegistry)
	{
		Util::SectionCard toolsCard(
			"##RemoteToolsCard",
			ICON_TI_TOOLS,
			T("feature.remote_control.tools.title", "Registered Tools"));

		const auto& tools = RemoteToolsRegistry::GetTools();
		ImGui::TextDisabled(
			T("feature.remote_control.tools.count", "%zu tools registered for MCP and REST:"),
			tools.size());
		ImGui::Spacing();

		if (ImGui::BeginTable("##RemoteToolsTable", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingFixedFit)) {
			ImGui::TableSetupColumn(T("feature.remote_control.tools.col_name", "Tool"));
			ImGui::TableSetupColumn(T("feature.remote_control.tools.col_desc", "Summary"), ImGuiTableColumnFlags_WidthStretch);
			ImGui::TableHeadersRow();
			for (const auto& tool : tools) {
				ImGui::PushID(tool.name.c_str());
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(tool.name.c_str());
				ImGui::TableNextColumn();
				// Show first sentence in the table row and full documentation on hover.
				const auto dotPos = tool.description.find(". ");
				const std::string shortSummary = dotPos != std::string::npos ?
				                                     tool.description.substr(0, dotPos + 1) :
				                                     tool.description;
				ImGui::TextWrapped("%s", shortSummary.c_str());
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextWrapped("%s", tool.description.c_str());
				ImGui::PopID();
			}
			ImGui::EndTable();
		}

		ImGui::TextDisabled("%s",
			T("feature.remote_control.devbench.console_note", "Note: the console tool is provided by devbench itself, not this plugin."));
	}
}

#define I18N_KEY_PREFIX "feature.remote_control.nvperf."

bool RemoteControl::RequestNvPerfCapture()
{
	auto& panel = nvperfPanel;
	const auto defaults = NvPerf::DefaultMetrics();
	if (panel.defaultMetricEnabled.size() != defaults.size())
		panel.defaultMetricEnabled.assign(defaults.size(), 1);

	NvPerf::CaptureConfiguration configuration;
	for (std::size_t i = 0; i < defaults.size(); ++i)
		if (panel.defaultMetricEnabled[i])
			configuration.metrics.push_back(defaults[i]);
	panel.requestError.clear();
	for (const auto& text : SplitList(panel.extraMetrics)) {
		NvPerf::MetricRequest metric;
		if (!NvPerf::ParseMetric(text, metric, panel.requestError))
			break;
		configuration.metrics.push_back(std::move(metric));
	}
	if (panel.requestError.empty() && configuration.metrics.empty())
		panel.requestError = T(TKEY("no_metrics"), "Select at least one metric.");
	configuration.ranges = SplitList(panel.ranges);
	configuration.samples = static_cast<std::uint32_t>(panel.samples);
	configuration.delayFrames = static_cast<std::uint32_t>(panel.delayFrames);
	configuration.nestingLevels = static_cast<std::uint16_t>(panel.nestingLevels);
	std::uint64_t id = 0;
	if (panel.requestError.empty())
		NvPerf::RequestCapture(configuration, id, panel.requestError);
	return panel.requestError.empty();
}

void RemoteControl::UpdateNvPerfHistory()
{
	auto& recent = nvperfPanel.recent;
	auto latest = NvPerf::LatestResult();
	if (!latest || (!recent.empty() && recent.front().result->id == latest->id))
		return;
	recent.insert(recent.begin(), { std::move(latest), std::filesystem::file_time_type::clock::now() });
	if (recent.size() > kMaxRecentNvPerfCaptures)
		recent.resize(kMaxRecentNvPerfCaptures);
	nvperfPanel.viewedCaptureId = 0;  // follow the new capture
}

/**
 * @brief Lists the captures of this session, newest first: picking one shows its summary below, and each row opens
 * its CSV or the folder holding it.
 */
void RemoteControl::DrawRecentNvPerfCaptures(NvPerfPanel& a_panel)
{
	if (a_panel.recent.empty())
		return;
	const auto& theme = Menu::GetSingleton()->GetTheme().StatusPalette;
	ImGui::Separator();
	ImGui::TextUnformatted(T(TKEY("recent"), "Recent captures"));
	if (!ImGui::BeginTable("##NvPerfRecent", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit))
		return;
	ImGui::TableSetupColumn(T(TKEY("recent_capture"), "Capture"));
	ImGui::TableSetupColumn(T(TKEY("recent_when"), "When"));
	ImGui::TableSetupColumn(T(TKEY("recent_result"), "Result"), ImGuiTableColumnFlags_WidthStretch);
	ImGui::TableSetupColumn(T(TKEY("recent_actions"), "Files"));
	ImGui::TableHeadersRow();
	const std::uint64_t viewed = a_panel.viewedCaptureId ? a_panel.viewedCaptureId : a_panel.recent.front().result->id;
	for (const auto& recent : a_panel.recent) {
		const auto& result = *recent.result;
		ImGui::PushID(static_cast<int>(result.id));
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		const std::string label = std::format("#{}", result.id);
		if (Util::Selectable(label.c_str(), result.id == viewed, ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap))
			a_panel.viewedCaptureId = result.id;
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(Util::FormatTimeAgo(recent.time).c_str());
		ImGui::TableNextColumn();
		if (result.success)
			ImGui::Text(T(TKEY("recent_ok"), "%zu ranges, %u samples"), result.summary.size(), result.samples);
		else
			ImGui::TextColored(theme.Error, "%s", result.error.c_str());
		ImGui::TableNextColumn();
		{
			Util::DisableGuard noCsv(result.csvPath.empty());
			if (ImGui::SmallButton(T(TKEY("open_csv"), "Open CSV")))
				ShellExecuteW(nullptr, L"open", result.csvPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
			ImGui::SameLine();
			if (ImGui::SmallButton(T(TKEY("show_in_folder"), "Show in folder"))) {
				const std::wstring args = L"/select,\"" + result.csvPath.wstring() + L"\"";
				ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
			}
		}
		ImGui::PopID();
	}
	ImGui::EndTable();
}

/**
 * @brief Renders the Nsight Perf capture controls and the recent captures and the viewed capture's per-range summary.
 *
 * The profiler library is probed the first time the section is opened. A capture runs over the next frames on the
 * render thread; this panel only requests it and reads its status, so it works with or without the devbench host.
 */
void RemoteControl::DrawNvPerfPanel()
{
	const auto& theme = Menu::GetSingleton()->GetTheme().StatusPalette;
	auto& panel = nvperfPanel;

	ImGui::TextWrapped("%s", T(TKEY("description"), "Measures NVIDIA GPU hardware counters (time, unit throughput, warp stalls) over the frame's perf events with the Nsight Perf SDK. Each frame is one profiler pass; a sample takes as many frames as its metrics need passes. Also drivable through the devbench tool communityshaders.nvperf."));
	ImGui::Spacing();

	NvPerf::Probe();
	const auto device = NvPerf::GetDeviceInfo();
	if (!device.built) {
		ImGui::TextColored(theme.Warning, T(TKEY("not_built"), "This build was compiled without Nsight Perf: %s."), NvPerf::Host::BuildHint());
		return;
	}
	if (!device.gpuSupported) {
		ImGui::TextColored(theme.Warning, T(TKEY("unavailable"), "Nsight Perf is unavailable: %s"), device.error.c_str());
		ImGui::TextDisabled(T(TKEY("library_path"), "Library: %s"), Util::PathHelpers::ToUtf8(device.libraryPath).c_str());
		return;
	}
	ImGui::TextColored(theme.SuccessColor, T(TKEY("device"), "%s (chip %s)"), device.deviceName.c_str(), device.chipName.c_str());

	const auto defaults = NvPerf::DefaultMetrics();
	if (panel.defaultMetricEnabled.size() != defaults.size())
		panel.defaultMetricEnabled.assign(defaults.size(), 1);

	ImGui::InputTextWithHint(T(TKEY("ranges"), "Ranges"), T(TKEY("ranges_hint"), "every outermost range"), &panel.ranges);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("ranges_tooltip"), "Comma-separated perf event names; a trailing * matches every name with that prefix."));
		ImGui::Text("%s", T(TKEY("ranges_tooltip2"), "Ranges are measured to the nesting depth below; empty measures every outermost range."));
		ImGui::Text("%s", T(TKEY("ranges_tooltip3"), "Engine passes (shadow maps, BSShaderAccumulator batches) only exist when Frame Annotations was enabled at startup."));
	}
	if (ImGui::TreeNode(T(TKEY("metrics"), "Metrics"))) {
		for (std::size_t i = 0; i < defaults.size(); ++i) {
			bool enabled = panel.defaultMetricEnabled[i] != 0;
			if (ImGui::Checkbox(NvPerf::FormatMetric(defaults[i]).c_str(), &enabled))
				panel.defaultMetricEnabled[i] = enabled ? 1 : 0;
		}
		ImGui::InputTextWithHint(T(TKEY("extra_metrics"), "Extra metrics"), "sm__cycles_active:elapsed, ...", &panel.extraMetrics);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", T(TKEY("extra_metrics_tooltip"), "Comma-separated name[:counter|ratio|throughput|active|elapsed|percycle]."));
		ImGui::TreePop();
	}
	ImGui::SliderInt(T(TKEY("samples"), "Samples"), &panel.samples, 1, 16);
	ImGui::SliderInt(T(TKEY("nesting"), "Nesting levels"), &panel.nestingLevels, 1, 4);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("nesting_tooltip"), "Selected ranges nested this deep are measured too. Each level multiplies the passes."));
	ImGui::SliderInt(T(TKEY("delay"), "Delay (frames)"), &panel.delayFrames, 0, 600);

	const auto status = NvPerf::GetStatus();
	const bool busy = status.state == NvPerf::CaptureState::Waiting || status.state == NvPerf::CaptureState::Capturing ||
	                  status.state == NvPerf::CaptureState::Decoding;
	if (busy) {
		if (Util::Button(T(TKEY("cancel"), "Cancel capture")))
			NvPerf::CancelCapture();
	} else if (Util::Button(T(TKEY("capture"), "Capture"))) {
		RequestNvPerfCapture();
	}
	if (!panel.requestError.empty())
		ImGui::TextColored(theme.Error, "%s", panel.requestError.c_str());

	switch (status.state) {
	case NvPerf::CaptureState::Waiting:
		ImGui::TextColored(theme.InfoColor, T(TKEY("status_waiting"), "Capture %llu: waiting to start"), status.captureId);
		break;
	case NvPerf::CaptureState::Capturing:
		ImGui::TextColored(theme.InfoColor, T(TKEY("status_capturing"), "Capture %llu: sample %u/%u, pass %zu/%zu"), status.captureId, status.sample + 1,
			status.samples, status.pass + 1, status.passes);
		break;
	case NvPerf::CaptureState::Decoding:
		ImGui::TextColored(theme.InfoColor, T(TKEY("status_decoding"), "Capture %llu: sample %u/%u, decoding"), status.captureId, status.sample + 1,
			status.samples);
		break;
	default:
		break;
	}

	UpdateNvPerfHistory();
	DrawRecentNvPerfCaptures(panel);

	// The picked capture, else the newest
	std::shared_ptr<const NvPerf::CaptureResult> result = panel.recent.empty() ? nullptr : panel.recent.front().result;
	for (const auto& recent : panel.recent)
		if (recent.result->id == panel.viewedCaptureId)
			result = recent.result;
	if (!result)
		return;
	ImGui::Separator();
	if (result->success)
		ImGui::TextColored(theme.SuccessColor, T(TKEY("result_ok"), "Capture %llu: %zu ranges, frames %llu-%llu, %u samples x %zu passes"), result->id,
			result->rangeResults.size(), result->startFrame, result->endFrame, result->samples, result->passesPerSample);
	else
		ImGui::TextColored(theme.Error, T(TKEY("result_failed"), "Capture %llu failed: %s"), result->id, result->error.c_str());
	for (const auto& metric : result->unsupportedMetrics)
		ImGui::TextColored(theme.Warning, T(TKEY("unsupported_metric"), "Unavailable on this GPU: %s"), NvPerf::FormatMetric(metric).c_str());

	if (!result->summary.empty()) {
		const int columns = static_cast<int>(result->metrics.size()) + 2;
		const float height = std::min(ImGui::GetTextLineHeightWithSpacing() * (static_cast<float>(result->summary.size()) + 2.0f), 400.0f);
		if (ImGui::BeginTable("##NvPerfSummary", columns,
				ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY | ImGuiTableFlags_Resizable,
				ImVec2(0.0f, height))) {
			ImGui::TableSetupScrollFreeze(1, 1);
			ImGui::TableSetupColumn(T(TKEY("column_range"), "Range"), ImGuiTableColumnFlags_WidthFixed, 260.0f);
			ImGui::TableSetupColumn(T(TKEY("column_count"), "Per frame"), ImGuiTableColumnFlags_WidthFixed);
			for (const auto& metric : result->metrics) {
				const std::string label = IsTimeMetric(metric) ? std::string(T(TKEY("column_time"), "GPU time (ms)")) : metric.name;
				ImGui::TableSetupColumn(label.c_str(), ImGuiTableColumnFlags_WidthFixed);
			}
			ImGui::TableHeadersRow();
			for (const auto& entry : result->summary) {
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(entry.name.c_str());
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(entry.name.c_str());
				ImGui::TableNextColumn();
				ImGui::Text("%.3g", entry.occurrencesPerFrame);
				for (std::size_t m = 0; m < result->metrics.size(); ++m) {
					ImGui::TableNextColumn();
					const double value = m < entry.values.size() ? entry.values[m] : std::nan("");
					if (std::isnan(value))
						ImGui::TextDisabled("-");
					else
						ImGui::Text("%.4g", IsTimeMetric(result->metrics[m]) ? value / 1.0e6 : value);
				}
			}
			ImGui::EndTable();
		}
	}
	ImGui::TextDisabled(T(TKEY("csv_path"), "Every range of every sample: %s"), Util::PathHelpers::ToUtf8(result->csvPath).c_str());
	ImGui::SameLine();
	if (ImGui::SmallButton(T(TKEY("copy_path"), "Copy path")))
		ImGui::SetClipboardText(Util::PathHelpers::ToUtf8(result->csvPath).c_str());
}

#undef I18N_KEY_PREFIX
