#include "Utils/ShaderPrefetch.h"

#include <array>
#include <cassert>
#include <chrono>
#include <fstream>

int main(int argc, char** argv)
{
	using namespace Util::ShaderPrefetch;
	struct Macro
	{
		const char* Name;
		const char* Definition;
	};
	const auto key = [](std::array<Macro, 3> macros) {
		return Key("A.hlsl", "ps_5_0", "main", 1, macros);
	};
	const std::array<Macro, 3> macros{ Macro{ "A", "x" }, Macro{ "B", "" }, Macro{} };
	const auto original = key(macros);
	assert(original == key(macros));
	assert(original != key({ Macro{ "A", "x B" }, Macro{}, Macro{} }));
	assert(original != key({ macros[0], Macro{ "B", nullptr }, Macro{} }));
	assert(original != key({ macros[1], macros[0], Macro{} }));
	assert(original != Key("a.hlsl", "ps_5_0", "main", 1, macros));
	assert(original != Key("A.hlsl", "ps_5_0", "main", 0, macros));
	assert(original != Key("A.hlsl", "vs_5_0", "main", 1, macros));
	assert(original != Key("A.hlsl", "ps_5_0", "other", 1, macros));

	assert(argc == 2);
	namespace fs = std::filesystem;
	const fs::path dir = argv[1];
	const auto file = dir / "test-prefetch.hlsl";
	const auto include = dir / "test-prefetch.hlsli";
	std::ofstream(file) << "source";
	std::ofstream(include) << "include";
	Sources sources;
	assert(!sources.Unchanged());
	sources.Track(file);
	sources.Track(include);
	sources.Track(file);
	assert(sources.Unchanged());
	const auto last = fs::last_write_time(include);
	fs::last_write_time(include, last - std::chrono::seconds(5));
	assert(!sources.Unchanged());
	fs::last_write_time(include, last);
	assert(sources.Unchanged());
	fs::remove(file);
	assert(!sources.Unchanged());
	fs::remove(include);
}
