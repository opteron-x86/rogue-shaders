#pragma once

// Client-side bridge to the external devbench host (https://github.com/alandtse/devbench).
// Forwards the transport-agnostic tools from RemoteToolsRegistry into devbench over its
// cross-plugin C-ABI when compiled with -DDEVBENCH_BRIDGE_ENABLED.
//
// When built without DEVBENCH_BRIDGE_ENABLED, Install() is a no-op while all tools remain
// available through the embedded LoopbackServer and RemoteToolsRegistry.

#include <filesystem>
#include <optional>
#include <string>

namespace DevBenchBridge
{
	/**
	 * @brief Registers Community Shaders and Rogue Shaders tools with the external devbench host.
	 *
	 * Fetches the devbench interface (after kPostLoad) and registers every tool in
	 * RemoteToolsRegistry. No-op if devbench is absent or the bridge was built disabled.
	 */
	void Install();

	/** @brief One tool call routed to Community Shaders / Rogue Shaders through any remote transport. */
	struct Request
	{
		std::string tool;                     /**< @brief Registered tool name, e.g. communityshaders.feature or rogue.scene. */
		std::filesystem::file_time_type time; /**< @brief When it arrived (file clock, for Util::FormatTimeAgo). */
	};

	/** @brief The most recent tool call across remote transports; nullopt before the first one. Thread-safe. */
	std::optional<Request> GetLastRequest();
}
