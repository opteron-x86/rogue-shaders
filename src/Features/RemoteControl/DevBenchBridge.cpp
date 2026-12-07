#include "Features/RemoteControl/DevBenchBridge.h"

#include "Features/RemoteControl/RemoteToolsRegistry.h"

// Thin C-ABI adapter forwarding RemoteToolsRegistry into the external devbench host when
// compiled with DEVBENCH_BRIDGE_ENABLED. All tool implementations live in
// RemoteToolsRegistry.cpp so they compile and run identically with or without DevBench::API.

#ifdef DEVBENCH_BRIDGE_ENABLED

#	include <DevBenchAPI.h>

#	include <string>
#	include <vector>

namespace
{
	/**
	 * @brief C-ABI trampoline invoking a RemoteToolsRegistry::ToolDefinition safely without exceptions.
	 */
	void RegistryToolHandler(void* a_userData, const char* a_argsJson, void* a_sink, DevBenchAPI::WriteFn a_write)
	{
		const auto* tool = static_cast<const RemoteToolsRegistry::ToolDefinition*>(a_userData);
		const std::string_view toolName = tool ? std::string_view(tool->name) : std::string_view{};
		const std::string_view argsView = a_argsJson ? std::string_view(a_argsJson) : std::string_view{};
		const std::string dumped = RemoteToolsRegistry::InvokeJsonString(toolName, argsView);
		a_write(a_sink, dumped.c_str());
	}

	// Keep built descriptor strings alive for process lifetime in case devbench retains pointers.
	const std::vector<std::string>& GetStaticDescriptors()
	{
		static const std::vector<std::string> s_descriptors = []() {
			const auto& tools = RemoteToolsRegistry::GetTools();
			std::vector<std::string> out;
			out.reserve(tools.size());
			for (const auto& tool : tools)
				out.push_back(RemoteToolsRegistry::BuildDevBenchDescriptor(tool));
			return out;
		}();
		return s_descriptors;
	}
}

namespace DevBenchBridge
{
	void Install()
	{
		RemoteToolsRegistry::EnsureEventCallbacksInstalled();

		auto* dvb = DevBenchAPI::GetDevBenchInterface001();
		if (!dvb) {
			logger::info("DevBenchBridge: devbench not present; external C-ABI registration skipped");
			return;
		}
		logger::info("DevBenchBridge: devbench build {} present — registering {} tools", dvb->GetBuildNumber(), RemoteToolsRegistry::GetTools().size());

		RemoteToolsRegistry::SetEventEmitter([](const char* a_eventName, const nlohmann::json& a_payload) {
			if (auto* host = DevBenchAPI::GetDevBenchInterface001()) {
				const std::string dumped = RemoteToolsRegistry::DumpJsonSafe(a_payload);
				host->EmitEvent(a_eventName, dumped.c_str());
			}
		});

		const auto& tools = RemoteToolsRegistry::GetTools();
		const auto& descriptors = GetStaticDescriptors();
		for (std::size_t i = 0; i < tools.size(); ++i) {
			dvb->RegisterTool(
				tools[i].name.c_str(),
				descriptors[i].c_str(),
				&RegistryToolHandler,
				const_cast<void*>(static_cast<const void*>(&tools[i])));
		}
	}

	std::optional<Request> GetLastRequest()
	{
		if (const auto rec = RemoteToolsRegistry::GetLastRequest())
			return Request{ rec->tool, rec->time };
		return std::nullopt;
	}
}

#else

namespace DevBenchBridge
{
	void Install()
	{
		RemoteToolsRegistry::EnsureEventCallbacksInstalled();
	}

	std::optional<Request> GetLastRequest()
	{
		if (const auto rec = RemoteToolsRegistry::GetLastRequest())
			return Request{ rec->tool, rec->time };
		return std::nullopt;
	}
}

#endif
