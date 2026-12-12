// Standalone C++20. Include src and nlohmann/json. Exercise the same bounded writer as the editor.
#include "Features/LightLimitFix/NativeOverrideFile.h"

#include <cassert>
#include <chrono>
#include <iostream>

int main()
{
	namespace fs = std::filesystem;
	using namespace NativeOverrideFile;
	using json = nlohmann::json;

	const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto dir = fs::temp_directory_path() / ("rs-native-overrides-" + std::to_string(id));
	if (!fs::create_directory(dir))
		return 2;
	const auto file = dir / "Profile" / "NativeEmitters.json";
	const auto temp = file.parent_path() / "NativeEmitters.json.tmp";
	const auto read = [&] { return json::parse(std::ifstream(file, std::ios::binary)); };

	json doc{ { "version", 1 }, { "overrides", json::object() } };
	auto& rows = doc.at("overrides");
	rows["0x801~absent.esp"] = { { "strength", 0.25f }, { "offset", { 1.f, 2.f, 3.f } } };
	assert(!Save(file, temp, doc));
	assert(read() == doc && !fs::exists(temp));

	// A compact imported file can cross the limit when the editor expands omitted offsets.
	for (int i = 0; i < 40000; ++i)
		rows["0x" + std::to_string(i + 1000) + "~skyrim.esm"] = { { "strength", 1.f }, { "offset", { 0.f, 0.f, 0.f } } };
	assert(doc.dump(2).size() > MaxBytes && doc.dump().size() <= MaxBytes);
	assert(!Save(file, temp, doc));
	assert(fs::file_size(file) <= MaxBytes && read() == doc);
	const auto saved = doc;

	// Oversized or unencodable documents never open a destination. A denied rename
	// must also clean the staging file without writing directly to the destination.
	for (int i = 40000; i < 90000; ++i)
		rows["0x" + std::to_string(i + 1000) + "~skyrim.esm"] = { { "strength", 1.f }, { "offset", { 0.f, 0.f, 0.f } } };
	assert(Save(file, temp, doc) == std::errc::file_too_large);
	assert(Save(file, temp, json(std::string(1, '\xFF'))) == std::errc::illegal_byte_sequence);
	assert(Save(file.parent_path(), temp, json::object()));
	assert(!fs::exists(temp) && read() == saved);

	fs::remove(file);
	fs::remove(file.parent_path());
	fs::remove(dir);
	std::cout << "Native override compact round trip and failed save preservation passed\n";
}
