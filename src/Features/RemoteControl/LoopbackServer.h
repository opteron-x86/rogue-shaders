#pragma once

#ifdef ENABLE_LOOPBACK_SERVER

#	include <atomic>
#	include <cstdint>
#	include <filesystem>
#	include <mutex>
#	include <string>
#	include <thread>

/**
 * @brief Embedded localhost-only WinSock2 HTTP REST + MCP JSON-RPC 2.0 server.
 *
 * Binds strictly to `127.0.0.1` on an opt-in basis (disabled by default in settings).
 * Exposes `GET /health`, `GET /tools`, `POST /tools/<name>`, and `POST /mcp`, dispatching
 * all tool calls through `RemoteToolsRegistry`. Writes `Data/SKSE/Plugins/RogueShaders/remote_runtime.json`
 * while active and cleans it up on shutdown or when `globals::game::quitGame` is signalled.
 */
class LoopbackServer
{
public:
	static constexpr std::uint16_t kDefaultPort = 17842;
	static constexpr std::uint16_t kMinPort = 1024;
	static constexpr std::uint16_t kMaxPort = 65535;
	static constexpr const char* kRuntimeJsonRelativePath = "Data/SKSE/Plugins/RogueShaders/remote_runtime.json";

	LoopbackServer() = default;
	~LoopbackServer();

	LoopbackServer(const LoopbackServer&) = delete;
	LoopbackServer& operator=(const LoopbackServer&) = delete;
	LoopbackServer(LoopbackServer&&) = delete;
	LoopbackServer& operator=(LoopbackServer&&) = delete;

	/**
	 * @brief Binds strictly to 127.0.0.1:<a_port> and starts the background accept/serve thread.
	 *
	 * Synchronously validates Winsock initialization, socket bind, and listen so bind failures
	 * are reported immediately via `GetLastError()`.
	 *
	 * @param a_port Loopback TCP port (clamped/validated to [1024, 65535]).
	 * @return True if the server is now listening on `127.0.0.1:<a_port>`.
	 */
	bool Start(std::uint16_t a_port);

	/**
	 * @brief Stops the server thread, closes the listening socket, and cleans up `remote_runtime.json`.
	 *
	 * Idempotent and safe to call from UI toggles, shutdown hooks, or the destructor.
	 */
	void Stop();

	/** @brief True while the listening socket and server loop are active. */
	bool IsRunning() const noexcept { return running.load(std::memory_order_acquire); }

	/** @brief Returns the currently bound port, or 0 when stopped. */
	std::uint16_t GetBoundPort() const noexcept { return boundPort.load(std::memory_order_acquire); }

	/** @brief Returns the most recent startup/bind error message (empty on success). */
	std::string GetLastError() const;

	/** @brief Returns the total number of HTTP requests served during the current run. */
	std::uint64_t GetRequestCount() const noexcept { return requestCount.load(std::memory_order_relaxed); }

	/** @brief Resolves the runtime metadata JSON path (`Data/SKSE/Plugins/RogueShaders/remote_runtime.json`). */
	static std::filesystem::path GetRuntimeJsonPath();

private:
	void RunLoop();
	void CloseListenSocketLocked();
	void WriteRuntimeFile(std::uint16_t a_port) const;
	void CleanupRuntimeFile() const;
	void SetLastError(std::string a_error);

	mutable std::mutex lifecycleMutex;
	mutable std::mutex errorMutex;
	std::mutex socketMutex;

	std::thread workerThread;
	// Stored as uintptr_t so WinSock2.h does not leak into public headers.
	std::uintptr_t listenSocket = static_cast<std::uintptr_t>(~std::uintptr_t{ 0 });
	bool wsaInitialized = false;

	std::atomic<bool> stopRequested{ false };
	std::atomic<bool> running{ false };
	std::atomic<std::uint16_t> boundPort{ 0 };
	std::atomic<std::uint64_t> requestCount{ 0 };
	std::string lastError;
};

#endif  // ENABLE_LOOPBACK_SERVER
