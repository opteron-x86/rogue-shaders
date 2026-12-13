// Standalone C++20 test with src on the include path. On Windows, one
// optional argument compares every .ini in a preset tree against Win32.
#include "Features/Effects11/PresetFiles.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

using Effects11Util::TextureName;
static_assert(TextureName("/enbseries/Textures/Area.dds") == "Textures/Area.dds");
static_assert(TextureName(R"(\ENBSeries\KiSU\Font.png)") == R"(KiSU\Font.png)");
static_assert(TextureName("./enbseries/Color.png") == "Color.png");
static_assert(TextureName("enbseries/Color.png") == "Color.png");
static_assert(TextureName("Textures/LUT.png") == "Textures/LUT.png");
static_assert(TextureName("enbseries-other/Color.png") == "enbseries-other/Color.png");

#ifdef _WIN32
#	define NOMINMAX
#	include "Features/Effects11/ProfileReader.h"

namespace fs = std::filesystem;
using Effects11Util::Ini::ProfileReader;

static int Compare(const fs::path& path)
{
	const auto file = fs::absolute(path).string();
	ProfileReader reader(file);
	std::vector<char> sections(65536), keys(65536);
	GetPrivateProfileSectionNamesA(sections.data(), static_cast<DWORD>(sections.size()), file.c_str());
	int count = 0;
	for (const char* section = sections.data(); *section; section += strlen(section) + 1) {
		GetPrivateProfileStringA(section, nullptr, "", keys.data(), static_cast<DWORD>(keys.size()), file.c_str());
		for (const char* key = keys.data(); *key; key += strlen(key) + 1) {
			char expected[1024];
			const auto size = GetPrivateProfileStringA(section, key, "", expected, sizeof(expected), file.c_str());
			std::string value;
			const bool found = reader.Read(section, key, value, sizeof(expected));
			if (found != (size != 0) || value != expected) {
				std::cerr << path.filename() << " [" << section << "] " << key << " differs from Win32\n";
				std::exit(1);
			}
			++count;
		}
	}
	return count;
}
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char** argv)
{
#ifdef _WIN32
	const auto temp = fs::temp_directory_path() / ("rs-fx-" + std::to_string(GetCurrentProcessId()) + ".ini");
	assert(!fs::exists(temp));
	{
		std::ofstream ini(temp);
		ini << "[WEATHER]\nMixedCase = 3.0\nEmpty=\nDuplicate=a\nDuplicate=b\nQuoted=\"0.5\"\n"
			   "RGB= 0.5, 1, 2\n[Large]\n";
		for (int i = 0; i < 4000; ++i)
			ini << "Value" << i << "=0.75\n";
	}
	const auto file = temp.string();
	ProfileReader reader(file);
	std::string value;
	assert(reader.Read("WEATHER", "mixedcase", value) && value == "3.0");
	assert(!reader.Read("WEATHER", "missing", value) && value.empty());
	assert(!reader.Read("WEATHER", "MixedCase", value, 0) && value.empty());
	assert(!reader.Read("WEATHER", "MixedCase", value, 1) && value.empty());
	assert(!reader.Read("WEATHER", "Empty", value));
	assert(reader.Read("WEATHER", "Duplicate", value) && value == "a");
	assert(reader.Read("WEATHER", "Quoted", value) && value == "0.5");
	assert(reader.Read("WEATHER", "RGB", value, 4) && value == "0.5");
	assert(reader.Read("Large", "Value3999", value) && value == "0.75");
	assert(WritePrivateProfileStringA("WEATHER", "MixedCase", "5.0", file.c_str()));
	assert(ProfileReader(file).Read("WEATHER", "MixedCase", value) && value == "5.0");
	fs::remove(temp);
	if (argc == 2) {
		int keys = 0;
		for (const auto& entry : fs::recursive_directory_iterator(argv[1]))
			if (entry.is_regular_file() && entry.path().extension() == ".ini")
				keys += Compare(entry.path());
		assert(keys > 0);
		std::cout << keys << " profile entries match Win32\n";
	}
#endif
	std::cout << "PASS: Effects 11 preset files\n";
}
