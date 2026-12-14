#include "Utils/ShaderTrace.h"
#include <atomic>
#include <cassert>
#include <string_view>
#include <thread>

namespace
{
	std::atomic_int calls{}, events{};

	int TestCompile(int& input, int status)
	{
		++calls;
		++input;
		return status;
	}

	void Compile()
	{
		int value = 0;
		const auto hr = ShaderTrace::Compile<TestCompile>("FXC.Test", value, -1);
		assert(hr == -1 && value == 1);
	}
}

int main()
{
	Compile();
#ifdef ENABLE_LOOPBACK_SERVER
	ShaderTrace::record = [](const char* label, double ms) {
		assert(std::string_view(label) == "FXC.Test" && ms >= 0.0);
		++events;
	};
#endif
	std::thread worker(Compile);
	Compile();
	worker.join();
#ifdef ENABLE_LOOPBACK_SERVER
	ShaderTrace::record = nullptr;
	assert(events == 1);
#else
	assert(events == 0);
#endif
	Compile();
	assert(calls == 4);
}
