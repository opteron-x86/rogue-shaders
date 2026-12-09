#pragma once

#ifdef ENABLE_LOOPBACK_SERVER
#	include "Features/RemoteControl/LoopbackServer.h"
#endif

#include <cstdint>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace NvPerf
{
	struct CaptureResult;
}

/**
 * @brief Embedded loopback MCP/REST server (dev opt-in), external devbench bridge, and Nsight Perf panels.
 *
 * A component of the Developer Tools feature, not a standalone feature itself. Exposes
 * Community Shaders and Rogue Shaders tools (`communityshaders.*`, `rogue.scene`, `rogue.buffers`)
 * through the optional external devbench SKSE plugin (`DevBenchBridge`) and, when compiled with
 * `ENABLE_LOOPBACK_SERVER`, the opt-in localhost LoopbackServer (127.0.0.1 HTTP REST + MCP JSON-RPC 2.0),
 * plus hosts the Nsight Perf UI.
 */
class RemoteControl
{
public:
	static constexpr std::uint16_t kDefaultLoopbackPort = 17842;
	static constexpr std::uint16_t kMinLoopbackPort = 1024;
	static constexpr std::uint16_t kMaxLoopbackPort = 65535;

	static RemoteControl* GetSingleton();

	/** @brief Persisted opt-in settings for the embedded loopback MCP/REST server. */
	struct Settings
	{
		bool enableLoopbackServer = false;                  ///< Opt-in localhost MCP/REST server; disabled by default.
		std::uint16_t loopbackPort = kDefaultLoopbackPort;  ///< TCP port bound strictly to 127.0.0.1.
	} settings;

	/**
	 * @brief Registers tools into devbench (when present) and starts the loopback server if compiled in and opted in.
	 *
	 * Called from `DeveloperTools::DataLoaded` after plugins and features have finished loading.
	 */
	void DataLoaded();

	/** @brief Persists RemoteControl settings into Developer Tools' settings JSON. */
	void SaveSettings(nlohmann::json& o_json);

	/** @brief Loads RemoteControl settings from Developer Tools' settings JSON and reconciles server state. */
	void LoadSettings(nlohmann::json& o_json);

	/** @brief Resets RemoteControl settings to defaults (loopback server disabled) and stops the server. */
	void RestoreDefaultSettings();

	/** @brief Starts, restarts, or stops the embedded loopback server to match `settings` (no-op without `ENABLE_LOOPBACK_SERVER`). */
	void SyncLoopbackServerState();

	/** @brief True when this build was compiled with the embedded loopback server (`ENABLE_LOOPBACK_SERVER`). */
	static bool IsLoopbackServerBuilt();

	/** @brief True while the embedded localhost MCP/REST server is actively listening. */
	bool IsLoopbackServerRunning() const
	{
#ifdef ENABLE_LOOPBACK_SERVER
		return loopbackServer.IsRunning();
#else
		return false;
#endif
	}

	/** @brief Returns the active loopback server port, or 0 when stopped or compiled out. */
	std::uint16_t GetLoopbackServerPort() const
	{
#ifdef ENABLE_LOOPBACK_SERVER
		return loopbackServer.GetBoundPort();
#else
		return 0;
#endif
	}

	/** @brief True when the devbench host's cross-plugin interface is present. */
	static bool IsDevBenchHostPresent();

	/** @brief True when this build was compiled with the devbench bridge. */
	static bool IsDevBenchBridgeBuilt();

	/** @brief Renders the Remote Control panel: embedded loopback server controls (when built), devbench host status, and tool list. */
	void DrawDevBenchPanel();

	/** @brief Renders the Nsight Perf tab: GPU support, the capture's metrics and ranges, recent captures and the viewed result. */
	void DrawNvPerfPanel();

	/** @brief Port the devbench host bound, read from its runtime.json at most every two seconds; 0 when unknown. */
	static int GetDevBenchPort();

	/** @brief Starts an Nsight Perf capture with the panel's metrics, ranges and counts. @return False with the panel's error set when it could not start. */
	bool RequestNvPerfCapture();

	/** @brief Records the latest Nsight Perf result in the recent captures list when it is new. Cheap; call every frame the panel's card shows. */
	void UpdateNvPerfHistory();

	RemoteControl() = default;
	~RemoteControl();

	RemoteControl(const RemoteControl&) = delete;
	RemoteControl& operator=(const RemoteControl&) = delete;
	RemoteControl(RemoteControl&&) = delete;
	RemoteControl& operator=(RemoteControl&&) = delete;

private:
#ifdef ENABLE_LOOPBACK_SERVER
	LoopbackServer loopbackServer;
	bool dataLoaded = false;
	int portInput = LoopbackServer::kDefaultPort;
#endif

	// The Nsight Perf section's inputs. UI state only: nothing here is saved.
	struct NvPerfPanel
	{
		std::vector<char> defaultMetricEnabled;  // per NvPerf::DefaultMetrics() entry
		std::string extraMetrics;                // comma-separated name[:kind]
		std::string ranges;                      // comma-separated range filters
		int samples = 1;
		int delayFrames = 0;
		int nestingLevels = 1;
		std::string requestError;

		/** @brief A finished capture and when it was first seen. */
		struct RecentCapture
		{
			std::shared_ptr<const NvPerf::CaptureResult> result;
			std::filesystem::file_time_type time;
		};
		std::vector<RecentCapture> recent;  // newest first
		std::uint64_t viewedCaptureId = 0;  // 0: the newest
	} nvperfPanel;

	static constexpr std::size_t kMaxRecentNvPerfCaptures = 8;

	/** @brief The recent captures table of the Nsight Perf panel. */
	void DrawRecentNvPerfCaptures(NvPerfPanel& a_panel);
};
