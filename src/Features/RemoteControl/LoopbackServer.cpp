#include "Features/RemoteControl/LoopbackServer.h"

#ifdef ENABLE_LOOPBACK_SERVER

#	include "Features/RemoteControl.h"
#	include "Features/RemoteControl/RemoteToolsRegistry.h"
#	include "Globals.h"
#	include "Plugin.h"
#	include "State.h"
#	include "Utils/FileSystem.h"

#	ifndef _WINSOCKAPI_
#		include <WinSock2.h>
#		include <ws2tcpip.h>
#	else
// PCH already included <winsock.h>; ws2_32.lib provides the WinSock 2.2 runtime implementation.
#		ifndef SD_SEND
#			define SD_SEND 0x01
#		endif
#		ifndef SO_EXCLUSIVEADDRUSE
#			define SO_EXCLUSIVEADDRUSE (static_cast<int>(~SO_REUSEADDR))
#		endif
#	endif

#	include <nlohmann/json.hpp>

#	include <algorithm>
#	include <array>
#	include <cctype>
#	include <charconv>
#	include <cstdint>
#	include <format>
#	include <string>
#	include <string_view>
#	include <unordered_map>

namespace
{
	using json = nlohmann::json;

	constexpr size_t kMaxHeaderBytes = 16u * 1024u;
	constexpr size_t kMaxBodyBytes = 2u * 1024u * 1024u;
	constexpr DWORD kSocketRecvTimeoutMs = 3000;
	constexpr DWORD kSocketSendTimeoutMs = 5000;
	constexpr const char* kDefaultMcpProtocolVersion = "2024-11-05";

	constexpr SOCKET ToNativeSocket(std::uintptr_t a_handle) noexcept
	{
		return static_cast<SOCKET>(a_handle);
	}

	constexpr std::uintptr_t FromNativeSocket(SOCKET a_socket) noexcept
	{
		return static_cast<std::uintptr_t>(a_socket);
	}

	std::string ToLowerAscii(std::string_view a_text)
	{
		std::string out(a_text);
		std::ranges::transform(out, out.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
		return out;
	}

	std::string_view TrimAscii(std::string_view a_sv)
	{
		while (!a_sv.empty() && (a_sv.front() == ' ' || a_sv.front() == '\t' || a_sv.front() == '\r' || a_sv.front() == '\n'))
			a_sv.remove_prefix(1);
		while (!a_sv.empty() && (a_sv.back() == ' ' || a_sv.back() == '\t' || a_sv.back() == '\r' || a_sv.back() == '\n'))
			a_sv.remove_suffix(1);
		return a_sv;
	}

	int HexDigitValue(char a_ch) noexcept
	{
		if (a_ch >= '0' && a_ch <= '9')
			return a_ch - '0';
		if (a_ch >= 'a' && a_ch <= 'f')
			return 10 + (a_ch - 'a');
		if (a_ch >= 'A' && a_ch <= 'F')
			return 10 + (a_ch - 'A');
		return -1;
	}

	std::string UrlDecode(std::string_view a_input)
	{
		std::string out;
		out.reserve(a_input.size());
		for (size_t i = 0; i < a_input.size(); ++i) {
			if (a_input[i] == '%' && i + 2 < a_input.size()) {
				const int hi = HexDigitValue(a_input[i + 1]);
				const int lo = HexDigitValue(a_input[i + 2]);
				if (hi >= 0 && lo >= 0) {
					out.push_back(static_cast<char>((hi << 4) | lo));
					i += 2;
					continue;
				}
			}
			out.push_back(a_input[i]);
		}
		return out;
	}

	bool MatchesPrefixWithOptionalPort(std::string_view a_value, std::string_view a_prefix)
	{
		if (a_value == a_prefix)
			return true;
		if (!a_value.starts_with(a_prefix) || a_value.size() <= a_prefix.size() + 1 || a_value[a_prefix.size()] != ':')
			return false;
		const std::string_view portPart = a_value.substr(a_prefix.size() + 1);
		return portPart.size() <= 5 && std::ranges::all_of(portPart, [](unsigned char ch) { return std::isdigit(ch) != 0; });
	}

	bool IsLoopbackHostHeader(std::string_view a_host)
	{
		const std::string lower = ToLowerAscii(TrimAscii(a_host));
		if (lower.empty())
			return true;
		return MatchesPrefixWithOptionalPort(lower, "127.0.0.1") ||
		       MatchesPrefixWithOptionalPort(lower, "localhost") ||
		       MatchesPrefixWithOptionalPort(lower, "[::1]");
	}

	bool IsLoopbackOriginHeader(std::string_view a_origin)
	{
		const std::string lower = ToLowerAscii(TrimAscii(a_origin));
		if (lower.empty())
			return true;
		// Reject "Origin: null" (sandboxed iframes / opaque origins) and any non-loopback hostnames.
		return MatchesPrefixWithOptionalPort(lower, "http://127.0.0.1") ||
		       MatchesPrefixWithOptionalPort(lower, "https://127.0.0.1") ||
		       MatchesPrefixWithOptionalPort(lower, "http://localhost") ||
		       MatchesPrefixWithOptionalPort(lower, "https://localhost") ||
		       MatchesPrefixWithOptionalPort(lower, "http://[::1]") ||
		       MatchesPrefixWithOptionalPort(lower, "https://[::1]");
	}

	struct HttpRequest
	{
		std::string method;
		std::string path;
		std::string query;
		std::unordered_map<std::string, std::string> headers;
		std::string body;
	};

	struct HttpResponse
	{
		int status = 200;
		const char* reason = "OK";
		std::string contentType = "application/json; charset=utf-8";
		std::string body;
	};

	bool SendAll(SOCKET a_socket, std::string_view a_data)
	{
		size_t sentTotal = 0;
		while (sentTotal < a_data.size()) {
			const int chunk = static_cast<int>(std::min<size_t>(a_data.size() - sentTotal, 65536u));
			const int sent = send(a_socket, a_data.data() + sentTotal, chunk, 0);
			if (sent <= 0)
				return false;
			sentTotal += static_cast<size_t>(sent);
		}
		return true;
	}

	void SendHttpResponse(SOCKET a_socket, const HttpResponse& a_resp)
	{
		std::string wire = std::format(
			"HTTP/1.1 {} {}\r\n"
			"Content-Type: {}\r\n"
			"Content-Length: {}\r\n"
			"Connection: close\r\n"
			"Cache-Control: no-store\r\n"
			"\r\n",
			a_resp.status,
			a_resp.reason,
			a_resp.contentType,
			a_resp.body.size());
		wire.append(a_resp.body);
		(void)SendAll(a_socket, wire);
	}

	HttpResponse JsonResponse(int a_status, const char* a_reason, const json& a_payload)
	{
		return HttpResponse{
			.status = a_status,
			.reason = a_reason,
			.body = RemoteToolsRegistry::DumpJsonSafe(a_payload),
		};
	}

	enum class ReadStatus
	{
		Ok,
		Incomplete,
		ClosedOrTimeout,
		BadRequest,
		PayloadTooLarge,
	};

	// Decode while checking framing. Resume at the first unfinished chunk on
	// each recv, never searching payload bytes for a terminal chunk.
	struct ChunkedBodyDecoder
	{
		size_t pos = 0;
		std::string decoded;

		ReadStatus HasCompleteChunkedBody(std::string_view a_raw, size_t a_maxBodyBytes)
		{
			while (pos < a_raw.size()) {
				const size_t lineEnd = a_raw.find("\r\n", pos);
				const bool partial = lineEnd == std::string_view::npos;
				auto line = a_raw.substr(pos, partial ? std::string_view::npos : lineEnd - pos);
				if (partial && line.ends_with('\r'))
					line.remove_suffix(1);
				if (line.find_first_of("\r\n") != std::string_view::npos)
					return ReadStatus::BadRequest;
				if (line.size() > kMaxHeaderBytes)
					return ReadStatus::PayloadTooLarge;
				const auto sizeToken = TrimAscii(line.substr(0, line.find(';')));
				if (partial && sizeToken.empty())
					return ReadStatus::Incomplete;
				size_t chunkLen = 0;
				const auto [ptr, ec] = std::from_chars(sizeToken.data(), sizeToken.data() + sizeToken.size(), chunkLen, 16);
				if (ec == std::errc::result_out_of_range || chunkLen > a_maxBodyBytes - decoded.size())
					return ReadStatus::PayloadTooLarge;
				if (ec != std::errc{} || ptr != sizeToken.data() + sizeToken.size())
					return ReadStatus::BadRequest;
				if (partial)
					return ReadStatus::Incomplete;

				const size_t dataPos = lineEnd + 2;
				const auto rest = a_raw.substr(dataPos);
				if (chunkLen == 0) {
					if (rest.starts_with("\r\n"))
						return ReadStatus::Ok;
					const size_t end = rest.find("\r\n\r\n");
					if ((end == std::string_view::npos ? rest.size() : end) > kMaxHeaderBytes)
						return ReadStatus::PayloadTooLarge;
					return end == std::string_view::npos ? ReadStatus::Incomplete : ReadStatus::Ok;
				}
				if (rest.size() > chunkLen && rest[chunkLen] != '\r')
					return ReadStatus::BadRequest;
				if (rest.size() < 2 || chunkLen > rest.size() - 2)
					return ReadStatus::Incomplete;
				if (rest.substr(chunkLen, 2) != "\r\n")
					return ReadStatus::BadRequest;
				decoded.append(rest.substr(0, chunkLen));
				pos = dataPos + chunkLen + 2;
			}
			return ReadStatus::Incomplete;
		}
	};

	ReadStatus ReadHttpRequest(SOCKET a_socket, HttpRequest& a_out)
	{
		std::string buffer;
		buffer.reserve(4096);
		size_t headerEnd = std::string::npos;

		std::array<char, 4096> chunk{};
		while (headerEnd == std::string::npos) {
			const int n = recv(a_socket, chunk.data(), static_cast<int>(chunk.size()), 0);
			if (n <= 0)
				return buffer.empty() ? ReadStatus::ClosedOrTimeout : ReadStatus::BadRequest;
			buffer.append(chunk.data(), static_cast<size_t>(n));
			headerEnd = buffer.find("\r\n\r\n");
			if (headerEnd == std::string::npos && buffer.size() > kMaxHeaderBytes)
				return ReadStatus::PayloadTooLarge;
		}
		if (headerEnd > kMaxHeaderBytes)
			return ReadStatus::PayloadTooLarge;

		const std::string_view headerBlock(buffer.data(), headerEnd);
		const size_t firstLineEnd = headerBlock.find("\r\n");
		const std::string_view requestLine = firstLineEnd == std::string_view::npos ? headerBlock : headerBlock.substr(0, firstLineEnd);

		const size_t sp1 = requestLine.find(' ');
		if (sp1 == std::string_view::npos)
			return ReadStatus::BadRequest;
		const size_t sp2 = requestLine.find(' ', sp1 + 1);
		if (sp2 == std::string_view::npos)
			return ReadStatus::BadRequest;

		a_out.method = std::string(requestLine.substr(0, sp1));
		const std::string_view target = requestLine.substr(sp1 + 1, sp2 - (sp1 + 1));
		if (const size_t q = target.find('?'); q != std::string_view::npos) {
			a_out.path = std::string(target.substr(0, q));
			a_out.query = std::string(target.substr(q + 1));
		} else {
			a_out.path = std::string(target);
		}

		if (firstLineEnd != std::string_view::npos) {
			size_t linePos = firstLineEnd + 2;
			while (linePos < headerBlock.size()) {
				const size_t nextEnd = headerBlock.find("\r\n", linePos);
				const std::string_view line = nextEnd == std::string_view::npos ?
				                                  headerBlock.substr(linePos) :
				                                  headerBlock.substr(linePos, nextEnd - linePos);
				if (const size_t colon = line.find(':'); colon != std::string_view::npos) {
					std::string key = ToLowerAscii(TrimAscii(line.substr(0, colon)));
					std::string val(TrimAscii(line.substr(colon + 1)));
					a_out.headers[std::move(key)] = std::move(val);
				}
				if (nextEnd == std::string_view::npos)
					break;
				linePos = nextEnd + 2;
			}
		}

		std::string bodyRaw = buffer.substr(headerEnd + 4);
		const auto teIt = a_out.headers.find("transfer-encoding");
		const bool isChunked = teIt != a_out.headers.end() && ToLowerAscii(teIt->second).find("chunked") != std::string::npos;

		if (isChunked) {
			ChunkedBodyDecoder decoder;
			for (;;) {
				// Bound wire overhead separately so a full-size body still fits.
				if (bodyRaw.size() > kMaxBodyBytes + kMaxHeaderBytes)
					return ReadStatus::PayloadTooLarge;
				const auto status = decoder.HasCompleteChunkedBody(bodyRaw, kMaxBodyBytes);
				if (status == ReadStatus::Ok)
					a_out.body = std::move(decoder.decoded);
				if (status != ReadStatus::Incomplete)
					return status;
				const int n = recv(a_socket, chunk.data(), static_cast<int>(chunk.size()), 0);
				if (n <= 0)
					return ReadStatus::BadRequest;
				bodyRaw.append(chunk.data(), static_cast<size_t>(n));
			}
		}

		size_t contentLength = 0;
		if (const auto clIt = a_out.headers.find("content-length"); clIt != a_out.headers.end()) {
			const auto sv = TrimAscii(clIt->second);
			const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), contentLength);
			if (ec != std::errc{} || ptr != sv.data() + sv.size())
				return ReadStatus::BadRequest;
			if (contentLength > kMaxBodyBytes)
				return ReadStatus::PayloadTooLarge;
		}

		while (bodyRaw.size() < contentLength) {
			const int n = recv(a_socket, chunk.data(), static_cast<int>(chunk.size()), 0);
			if (n <= 0)
				return ReadStatus::BadRequest;
			bodyRaw.append(chunk.data(), static_cast<size_t>(n));
			if (bodyRaw.size() > kMaxBodyBytes)
				return ReadStatus::PayloadTooLarge;
		}
		if (bodyRaw.size() > contentLength)
			bodyRaw.resize(contentLength);
		a_out.body = std::move(bodyRaw);
		return ReadStatus::Ok;
	}

	json BuildToolsArrayJson(bool a_includeReadOnly)
	{
		json list = json::array();
		for (const auto& tool : RemoteToolsRegistry::GetTools()) {
			json entry{
				{ "name", tool.name },
				{ "description", tool.description },
				{ "inputSchema", tool.inputSchema },
			};
			if (a_includeReadOnly)
				entry["readOnly"] = tool.readOnly;
			else if (tool.readOnly)
				entry["annotations"] = json{ { "readOnlyHint", true } };
			list.push_back(std::move(entry));
		}
		return list;
	}

	json JsonRpcError(const json& a_id, int a_code, std::string a_message, const json& a_data = nullptr)
	{
		json err{
			{ "code", a_code },
			{ "message", std::move(a_message) },
		};
		if (!a_data.is_null())
			err["data"] = a_data;
		return json{
			{ "jsonrpc", "2.0" },
			{ "id", a_id },
			{ "error", std::move(err) },
		};
	}

	HttpResponse HandleMcpPost(const std::string& a_body)
	{
		json req;
		try {
			req = json::parse(a_body);
		} catch (const std::exception& e) {
			return JsonResponse(200, "OK", JsonRpcError(nullptr, -32700, "Parse error", e.what()));
		}

		if (!req.is_object())
			return JsonResponse(200, "OK", JsonRpcError(nullptr, -32600, "Invalid Request: expected JSON object"));

		const bool hasId = req.contains("id") && !req["id"].is_null();
		const json id = hasId ? req["id"] : json(nullptr);
		const std::string method = req.value("method", std::string{});
		const json params = req.contains("params") && req["params"].is_object() ? req["params"] : json::object();

		if (method.empty())
			return JsonResponse(200, "OK", JsonRpcError(id, -32600, "Invalid Request: missing 'method'"));

		// JSON-RPC notifications (no id) require no response payload.
		if (!hasId || method.starts_with("notifications/")) {
			return HttpResponse{
				.status = 202,
				.reason = "Accepted",
				.body = {},
			};
		}

		if (method == "initialize") {
			std::string proto = kDefaultMcpProtocolVersion;
			if (params.contains("protocolVersion") && params["protocolVersion"].is_string()) {
				const std::string clientProto = params["protocolVersion"].get<std::string>();
				if (clientProto.starts_with("2024-") || clientProto.starts_with("2025-"))
					proto = clientProto;
			}
			const std::string versionStr = std::format("{}.{}.{}", Plugin::VERSION.major(), Plugin::VERSION.minor(), Plugin::VERSION.patch());
			return JsonResponse(200, "OK", json{
											   { "jsonrpc", "2.0" },
											   { "id", id },
											   { "result", {
															   { "protocolVersion", proto },
															   { "capabilities", {
																					 { "tools", { { "listChanged", false } } },
																				 } },
															   { "serverInfo", {
																				   { "name", "rogue-shaders" },
																				   { "title", "Rogue Shaders (Community Shaders)" },
																				   { "version", versionStr },
																			   } },
														   } },
										   });
		}

		if (method == "ping") {
			return JsonResponse(200, "OK", json{
											   { "jsonrpc", "2.0" },
											   { "id", id },
											   { "result", json::object() },
										   });
		}

		if (method == "tools/list") {
			return JsonResponse(200, "OK", json{
											   { "jsonrpc", "2.0" },
											   { "id", id },
											   { "result", { { "tools", BuildToolsArrayJson(/*a_includeReadOnly=*/false) } } },
										   });
		}

		if (method == "tools/call") {
			const std::string toolName = params.value("name", std::string{});
			if (toolName.empty())
				return JsonResponse(200, "OK", JsonRpcError(id, -32602, "Invalid params: missing 'name'"));
			if (!RemoteToolsRegistry::FindTool(toolName))
				return JsonResponse(200, "OK", JsonRpcError(id, -32602, std::format("Invalid params: unknown tool '{}'", toolName)));

			json arguments = json::object();
			if (params.contains("arguments") && !params["arguments"].is_null()) {
				if (!params["arguments"].is_object())
					return JsonResponse(200, "OK", JsonRpcError(id, -32602, "Invalid params: 'arguments' must be an object"));
				arguments = params["arguments"];
			}

			const json toolResult = RemoteToolsRegistry::Invoke(toolName, arguments);
			const bool isError = toolResult.is_object() && toolResult.contains("error") && toolResult["error"].is_string();
			const std::string textPayload = RemoteToolsRegistry::DumpJsonSafe(toolResult);

			json mcpResult{
				{ "content", json::array({ json{ { "type", "text" }, { "text", textPayload } } }) },
				{ "isError", isError },
			};
			if (toolResult.is_object())
				mcpResult["structuredContent"] = toolResult;

			return JsonResponse(200, "OK", json{
											   { "jsonrpc", "2.0" },
											   { "id", id },
											   { "result", std::move(mcpResult) },
										   });
		}

		return JsonResponse(200, "OK", JsonRpcError(id, -32601, std::format("Method not found: {}", method)));
	}

	HttpResponse RouteHttpRequest(const HttpRequest& a_req, std::uint16_t a_port)
	{
		// Reject DNS rebinding or cross-origin browser requests.
		if (const auto it = a_req.headers.find("host"); it != a_req.headers.end() && !IsLoopbackHostHeader(it->second))
			return JsonResponse(403, "Forbidden", json{ { "error", "non-loopback Host header rejected" } });
		if (const auto it = a_req.headers.find("origin"); it != a_req.headers.end() && !IsLoopbackOriginHeader(it->second))
			return JsonResponse(403, "Forbidden", json{ { "error", "non-loopback Origin header rejected" } });

		if (a_req.path == "/health") {
			if (a_req.method != "GET")
				return JsonResponse(405, "Method Not Allowed", json{ { "error", "use GET /health" } });
			const std::string versionStr = std::format("{}.{}.{}", Plugin::VERSION.major(), Plugin::VERSION.minor(), Plugin::VERSION.patch());
			return JsonResponse(200, "OK", json{
											   { "status", "ok" },
											   { "service", "RogueShaders-RemoteControl" },
											   { "plugin", "CommunityShaders" },
											   { "version", versionStr },
											   { "host", "127.0.0.1" },
											   { "port", a_port },
											   { "pid", static_cast<std::uint32_t>(GetCurrentProcessId()) },
											   { "frame_count", globals::state ? globals::state->frameCountAtomic.load(std::memory_order_relaxed) : 0u },
											   { "toolCount", RemoteToolsRegistry::GetTools().size() },
											   { "devbenchHostPresent", RemoteControl::IsDevBenchHostPresent() },
										   });
		}

		if (a_req.path == "/tools" || a_req.path == "/tools/") {
			if (a_req.method != "GET")
				return JsonResponse(405, "Method Not Allowed", json{ { "error", "use GET /tools" } });
			return JsonResponse(200, "OK", json{
											   { "tools", BuildToolsArrayJson(/*a_includeReadOnly=*/true) },
										   });
		}

		constexpr std::string_view kToolsPrefix = "/tools/";
		if (a_req.path.starts_with(kToolsPrefix)) {
			if (a_req.method != "POST")
				return JsonResponse(405, "Method Not Allowed", json{ { "error", "use POST /tools/<name>" } });
			const std::string toolName = UrlDecode(std::string_view(a_req.path).substr(kToolsPrefix.size()));
			if (!RemoteToolsRegistry::FindTool(toolName))
				return JsonResponse(404, "Not Found", json{ { "error", "unknown tool" }, { "tool", toolName } });

			json args = json::object();
			if (!TrimAscii(a_req.body).empty()) {
				try {
					args = json::parse(a_req.body);
				} catch (const std::exception& e) {
					return JsonResponse(400, "Bad Request", json{ { "error", "invalid JSON body" }, { "detail", e.what() } });
				}
				if (!args.is_object())
					return JsonResponse(400, "Bad Request", json{ { "error", "request body must be a JSON object" } });
			}

			const json result = RemoteToolsRegistry::Invoke(toolName, args);
			return JsonResponse(200, "OK", result);
		}

		if (a_req.path == "/mcp") {
			if (a_req.method != "POST")
				return JsonResponse(405, "Method Not Allowed", json{ { "error", "use POST /mcp" } });
			return HandleMcpPost(a_req.body);
		}

		return JsonResponse(404, "Not Found", json{
												  { "error", "not found" },
												  { "path", a_req.path },
												  { "endpoints", json::array({ "GET /health", "GET /tools", "POST /tools/<name>", "POST /mcp" }) },
											  });
	}
}

LoopbackServer::~LoopbackServer()
{
	Stop();
}

std::filesystem::path LoopbackServer::GetRuntimeJsonPath()
{
	return Util::PathHelpers::GetDataPath() / "SKSE" / "Plugins" / "RogueShaders" / "remote_runtime.json";
}

std::string LoopbackServer::GetLastError() const
{
	std::scoped_lock lock(errorMutex);
	return lastError;
}

void LoopbackServer::SetLastError(std::string a_error)
{
	std::scoped_lock lock(errorMutex);
	lastError = std::move(a_error);
}

void LoopbackServer::CloseListenSocketLocked()
{
	SOCKET s = ToNativeSocket(listenSocket);
	if (s != INVALID_SOCKET) {
		listenSocket = FromNativeSocket(INVALID_SOCKET);
		closesocket(s);
	}
}

void LoopbackServer::WriteRuntimeFile(std::uint16_t a_port) const
{
	json toolNames = json::array();
	for (const auto& tool : RemoteToolsRegistry::GetTools())
		toolNames.push_back(tool.name);

	const json payload{
		{ "running", true },
		{ "host", "127.0.0.1" },
		{ "port", a_port },
		{ "pid", static_cast<std::uint32_t>(GetCurrentProcessId()) },
		{ "plugin", "CommunityShaders" },
		{ "protocol", "mcp-http-jsonrpc-2.0" },
		{ "endpoints", {
						   { "health", "/health" },
						   { "tools", "/tools" },
						   { "call", "/tools/<name>" },
						   { "mcp", "/mcp" },
					   } },
		{ "tools", std::move(toolNames) },
	};

	const auto path = GetRuntimeJsonPath();
	Util::FileHelpers::EnsureDirectoryExists(path.parent_path());
	Util::FileHelpers::WriteJsonAtomically(path, payload, 2, "RogueShaders loopback runtime metadata");
}

void LoopbackServer::CleanupRuntimeFile() const
{
	const auto path = GetRuntimeJsonPath();
	std::error_code ec;
	if (!std::filesystem::exists(path, ec))
		return;
	if (std::filesystem::remove(path, ec) && !ec)
		return;

	// If another reader holds the file open, overwrite it atomically as stopped.
	const json stopped{
		{ "running", false },
		{ "host", "127.0.0.1" },
		{ "port", 0 },
		{ "pid", static_cast<std::uint32_t>(GetCurrentProcessId()) },
		{ "tools", json::array() },
	};
	Util::FileHelpers::WriteJsonAtomically(path, stopped, 2, "RogueShaders loopback stopped metadata");
}

bool LoopbackServer::Start(std::uint16_t a_port)
{
	Stop();

	std::scoped_lock lock(lifecycleMutex);
	SetLastError({});

	if (a_port < kMinPort) {
		SetLastError(std::format("Port {} is below minimum allowed port {}", a_port, kMinPort));
		return false;
	}

	WSADATA wsaData{};
	if (const int wsaErr = WSAStartup(MAKEWORD(2, 2), &wsaData); wsaErr != 0) {
		SetLastError(std::format("WSAStartup failed (code {})", wsaErr));
		logger::error("LoopbackServer: {}", GetLastError());
		return false;
	}
	wsaInitialized = true;

	SOCKET sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (sock == INVALID_SOCKET) {
		const int err = WSAGetLastError();
		WSACleanup();
		wsaInitialized = false;
		SetLastError(std::format("socket() failed (WSA error {})", err));
		logger::error("LoopbackServer: {}", GetLastError());
		return false;
	}

	const BOOL exclusive = TRUE;
	(void)setsockopt(sock, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));

	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // Strictly 127.0.0.1
	addr.sin_port = htons(a_port);

	if (bind(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
		const int err = WSAGetLastError();
		closesocket(sock);
		WSACleanup();
		wsaInitialized = false;
		SetLastError(std::format("bind(127.0.0.1:{}) failed (WSA error {})", a_port, err));
		logger::error("LoopbackServer: {}", GetLastError());
		return false;
	}

	if (listen(sock, 16) == SOCKET_ERROR) {
		const int err = WSAGetLastError();
		closesocket(sock);
		WSACleanup();
		wsaInitialized = false;
		SetLastError(std::format("listen(127.0.0.1:{}) failed (WSA error {})", a_port, err));
		logger::error("LoopbackServer: {}", GetLastError());
		return false;
	}

	RemoteToolsRegistry::EnsureEventCallbacksInstalled();

	{
		std::scoped_lock sockLock(socketMutex);
		listenSocket = FromNativeSocket(sock);
	}
	stopRequested.store(false, std::memory_order_release);
	boundPort.store(a_port, std::memory_order_release);
	requestCount.store(0, std::memory_order_relaxed);
	running.store(true, std::memory_order_release);

	WriteRuntimeFile(a_port);
	workerThread = std::thread(&LoopbackServer::RunLoop, this);
	logger::info("LoopbackServer: listening on http://127.0.0.1:{} (REST + MCP)", a_port);
	return true;
}

void LoopbackServer::Stop()
{
	std::scoped_lock lock(lifecycleMutex);

	stopRequested.store(true, std::memory_order_release);
	{
		std::scoped_lock sockLock(socketMutex);
		CloseListenSocketLocked();
	}

	if (workerThread.joinable()) {
		if (workerThread.get_id() != std::this_thread::get_id())
			workerThread.join();
		else
			workerThread.detach();
	}

	const bool wasRunning = running.exchange(false, std::memory_order_acq_rel);
	boundPort.store(0, std::memory_order_release);
	CleanupRuntimeFile();

	if (wsaInitialized) {
		WSACleanup();
		wsaInitialized = false;
	}

	if (wasRunning)
		logger::info("LoopbackServer: stopped");
}

void LoopbackServer::RunLoop()
{
	const std::uint16_t port = boundPort.load(std::memory_order_acquire);

	while (!stopRequested.load(std::memory_order_acquire) &&
		   !globals::game::quitGame.load(std::memory_order_acquire)) {
		SOCKET s = INVALID_SOCKET;
		{
			std::scoped_lock sockLock(socketMutex);
			s = ToNativeSocket(listenSocket);
		}
		if (s == INVALID_SOCKET)
			break;

		fd_set readSet{};
		FD_ZERO(&readSet);
		FD_SET(s, &readSet);

		timeval tv{};
		tv.tv_sec = 0;
		tv.tv_usec = 100000;  // 100ms poll so OnGameWindowClose / Stop() exits promptly

		const int ready = select(0, &readSet, nullptr, nullptr, &tv);
		if (ready == 0)
			continue;
		if (ready == SOCKET_ERROR) {
			if (stopRequested.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire))
				break;
			const int err = WSAGetLastError();
			if (err == WSAEINTR)
				continue;
			logger::warn("LoopbackServer: select() returned error {}", err);
			break;
		}

		sockaddr_in peer{};
		int peerLen = sizeof(peer);
		SOCKET client = accept(s, reinterpret_cast<sockaddr*>(&peer), &peerLen);
		if (client == INVALID_SOCKET) {
			if (stopRequested.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire))
				break;
			continue;
		}

		// Defense-in-depth: enforce loopback peer even though socket is bound to 127.0.0.1.
		if (ntohl(peer.sin_addr.s_addr) != INADDR_LOOPBACK) {
			closesocket(client);
			continue;
		}

		(void)setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&kSocketRecvTimeoutMs), sizeof(kSocketRecvTimeoutMs));
		(void)setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&kSocketSendTimeoutMs), sizeof(kSocketSendTimeoutMs));
		const BOOL noDelay = TRUE;
		(void)setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));

		HttpRequest req;
		const ReadStatus status = ReadHttpRequest(client, req);
		if (status == ReadStatus::Ok) {
			requestCount.fetch_add(1, std::memory_order_relaxed);
			const HttpResponse resp = RouteHttpRequest(req, port);
			SendHttpResponse(client, resp);
		} else if (status == ReadStatus::PayloadTooLarge) {
			SendHttpResponse(client, JsonResponse(413, "Payload Too Large", json{ { "error", "request exceeds size limit" } }));
		} else if (status == ReadStatus::BadRequest) {
			SendHttpResponse(client, JsonResponse(400, "Bad Request", json{ { "error", "malformed HTTP request" } }));
		}

		shutdown(client, SD_SEND);
		closesocket(client);
	}

	// Clean up immediately whenever the loop exits on its own (OnGameWindowClose or socket error),
	// without waiting for Stop() / destructor.
	if (!stopRequested.load(std::memory_order_acquire)) {
		{
			std::scoped_lock sockLock(socketMutex);
			CloseListenSocketLocked();
		}
		running.store(false, std::memory_order_release);
		boundPort.store(0, std::memory_order_release);
		CleanupRuntimeFile();
		if (globals::game::quitGame.load(std::memory_order_acquire))
			logger::info("LoopbackServer: stopped on game window close");
		else
			logger::warn("LoopbackServer: listener stopped unexpectedly");
	}
}

#endif  // ENABLE_LOOPBACK_SERVER
