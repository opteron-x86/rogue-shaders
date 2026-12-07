#pragma once

#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief Transport-agnostic registry of Community Shaders and Rogue Shaders remote tools.
 *
 * Hosts all `communityshaders.*` and `rogue.*` tool definitions, JSON schemas, and execution
 * handlers independent of any specific transport. Both the optional external DevBench C-ABI
 * bridge (`DevBenchBridge`) and the embedded localhost HTTP/MCP server (`LoopbackServer`)
 * dispatch through this registry.
 */
namespace RemoteToolsRegistry
{
	/** @brief Metadata and handler for a single remote tool. */
	struct ToolDefinition
	{
		std::string name;                                              ///< Namespaced tool name, e.g. "communityshaders.feature" or "rogue.scene".
		std::string description;                                       ///< Tool documentation shown to MCP/REST clients.
		nlohmann::json inputSchema;                                    ///< JSON Schema object describing accepted arguments.
		bool readOnly = false;                                         ///< Hint that the tool does not mutate engine or feature state.
		std::function<nlohmann::json(const nlohmann::json&)> handler;  ///< Synchronous JSON handler (may marshal to the game thread).
	};

	/** @brief Most recent tool invocation observed through any transport. */
	struct RequestRecord
	{
		std::string tool;                      ///< Invoked tool name.
		std::filesystem::file_time_type time;  ///< Timestamp (file clock, compatible with Util::FormatTimeAgo).
	};

	/** @brief Optional callback for forwarding asynchronous tool events (e.g. to DevBenchAPI). */
	using EventEmitter = std::function<void(const char* a_eventName, const nlohmann::json& a_payload)>;

	/**
	 * @brief Returns the immutable list of all registered remote tools.
	 *
	 * Lazily initialized on first call and thread-safe. Returned element addresses remain stable
	 * for the lifetime of the process so C-ABI trampolines may store `const ToolDefinition*`.
	 */
	const std::vector<ToolDefinition>& GetTools();

	/** @brief Finds a tool by exact name, or nullptr if not registered. */
	const ToolDefinition* FindTool(std::string_view a_name);

	/**
	 * @brief Invokes a tool with a parsed JSON arguments object.
	 *
	 * Records the request timestamp, catches all exceptions, and always returns a JSON value
	 * (returning `{"error": ...}` on invalid arguments, missing tools, or handler errors).
	 */
	nlohmann::json Invoke(std::string_view a_name, const nlohmann::json& a_args);

	/**
	 * @brief Parses a JSON string, invokes the named tool, and returns a UTF-8-safe JSON response.
	 *
	 * Never throws; suitable for C-ABI boundaries and HTTP handlers.
	 */
	std::string InvokeJsonString(std::string_view a_name, std::string_view a_argsJson);

	/** @brief Dumps JSON replacing any invalid UTF-8 sequences so serialization never throws. */
	std::string DumpJsonSafe(const nlohmann::json& a_json);

	/** @brief Builds a DevBench-compatible descriptor JSON string (`{description, readOnly?, inputSchema}`). */
	std::string BuildDevBenchDescriptor(const ToolDefinition& a_tool);

	/** @brief Registers or clears an event emitter (e.g. DevBenchBridge forwarding to DevBenchAPI). */
	void SetEventEmitter(EventEmitter a_emitter);

	/** @brief Ensures the NvPerf completion callback is wired to emit through the active emitter. */
	void EnsureEventCallbacksInstalled();

	/** @brief Returns the most recent tool invocation across all transports, if any. Thread-safe. */
	std::optional<RequestRecord> GetLastRequest();
}
