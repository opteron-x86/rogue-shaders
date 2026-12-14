#pragma once

#include <chrono>
#include <utility>

namespace ShaderTrace
{
#ifdef ENABLE_LOOPBACK_SERVER
	// Only the presenting thread installs a sink. Worker compiles must
	// never write to the frame buffer or count as synchronous work.
	inline thread_local void (*record)(const char*, double) = nullptr;
#endif

	template <auto Compiler, class... Args>
	inline auto Compile([[maybe_unused]] const char* stage, Args&&... args)
	{
#ifdef ENABLE_LOOPBACK_SERVER
		if (record) {
			const auto start = std::chrono::steady_clock::now();
			const auto hr = Compiler(std::forward<Args>(args)...);
			record(stage, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
			return hr;
		}
#endif
		return Compiler(std::forward<Args>(args)...);
	}
}
