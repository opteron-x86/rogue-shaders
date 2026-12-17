// Run from the repository root. Include src, generated headers, CommonLibSSE-NG/include and the nlohmann / ClibUtil headers.
#include "Presets/DefaultPackSelection.h"

#ifndef _WIN32
#	define SI_NO_CONVERSION
#endif
#include <ClibUtil/detail/SimpleIni.h>
#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <map>

// Version.h's unrelated Windows file-version declaration expects a PCH type.
namespace stl
{
	struct zwstring;
}
using namespace std::literals::string_view_literals;
#include <REL/Version.h>

// Generated registration depends on the REL::Version declaration above.
#include "FeatureVersions.h"

namespace
{
	namespace fs = std::filesystem;
	using namespace DefaultPackSelection;
	using json = nlohmann::json;

	std::optional<json> Read(const fs::path& path)
	{
		std::ifstream input(path);
		if (!input)
			return std::nullopt;
		auto object = json::parse(input, nullptr, false);
		return object.is_object() ? std::optional(std::move(object)) : std::nullopt;
	}

	struct Fixture
	{
		fs::path root = fs::temp_directory_path() / ("rs-default-pack-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		fs::path data = root / "Data";
		fs::path shared = data / "SKSE/Plugins/CommunityShaders";
		fs::path packs = shared / "Presets";
		fs::path native = packs / kNativePack;
		fs::path ini = data / "Shaders/Features";

		Fixture()
		{
			if (!fs::create_directory(root))
				throw std::runtime_error("Failed to create private preset test directory");
			fs::create_directories(packs);
			fs::create_directories(ini);
			for (const auto& folder : fs::directory_iterator("features")) {
				const auto files = folder.path() / "Shaders/Features";
				if (fs::is_directory(files))
					for (const auto& file : fs::directory_iterator(files))
						if (file.path().extension() == ".ini" && file.path().stem() != "Effects11")
							fs::copy_file(file.path(), ini / file.path().filename());
			}
			for (const auto id : kDefaultPackIds) {
				const auto from = id == "Default Physical Sky"    ? "features/Physical Sky" :
				                  id == "Default Post Processing" ? "features/Post Processing" :
				                                                    "package";
				const auto source = fs::path(from) / "SKSE/Plugins/CommunityShaders/Presets" / id;
				if (id == kNativePack) {
					fs::copy(source, native, fs::copy_options::recursive);
					fs::copy(source.parent_path() / kDarkInteriors, packs / kDarkInteriors, fs::copy_options::recursive);
					fs::copy(source.parent_path() / kLuxPack, packs / kLuxPack, fs::copy_options::recursive);
					fs::copy(source.parent_path() / kWeatherPack, packs / kWeatherPack, fs::copy_options::recursive);
				} else {
					fs::create_directories(packs / id / "Baseline");
					fs::copy_file(source / (std::string(id) + ".json"), packs / id / (std::string(id) + ".json"));
					fs::copy_file(source / "Baseline/PostProcessing.json", packs / id / "Baseline/PostProcessing.json");
				}
			}
			fs::copy("features/Light Limit Fix/AreaLights", shared / "AreaLights", fs::copy_options::recursive);
		}

		~Fixture() { fs::remove_all(root); }

		std::optional<std::string> Select(bool clean = true) const
		{
			return Choose(clean, [&](const std::string& id) {
				const auto manifest = Read(packs / id / (id + ".json"));
				if (!manifest)
					return false;
				return AssetIssue(id, *manifest, packs / id, data, Read, [&](const std::string& name) {
					const auto& versions = FeatureVersions::FEATURE_MINIMAL_VERSIONS;
					const auto minimum = versions.find(name);
					return minimum != versions.end() && HasCompatibleVersion<CSimpleIniA>(ini / (name + ".ini"),
															[&](const std::string& version) { return REL::Version(version) >= minimum->second; });
				}).empty();
			});
		}
	};

	void TestProfiles(const Fixture& fixture)
	{
		const auto profile = fixture.shared / "Profiles/Test";
		const auto legacy = fixture.packs / "_active.json";
		fs::create_directories(profile / "SceneSettings");
		assert(IsCleanProfile(profile, {}));
		std::ofstream(legacy) << R"({"activePackId":"Lumina Lighting"})";
		assert(!fixture.Select(IsCleanProfile(fixture.shared, legacy)));
		assert(fixture.Select(IsCleanProfile(profile, {})) == kNativePack);
		for (const auto* file : { "SceneSettings/SceneManager.json", "SceneSettings/TimeOfDay.json",
				 "SceneSettings/InteriorOnly.json", "SceneSettings/Location.json", "NativeEmitters.json" }) {
			std::ofstream(profile / file) << "{}";
			assert(!fixture.Select(IsCleanProfile(profile, {})));
			fs::remove(profile / file);
		}
		const auto settings = profile / "SettingsUser.json";
		for (const auto* state : { "", "{", "{}", R"({"Presets":{"activePackId":"","baselinePackIds":[]}})",
				 R"({"Presets":{"activePackId":"Pi-Cho Filmic","baselinePackIds":["Pi-Cho Filmic"]}})",
				 R"({"Presets":{"activePackId":"Lumina Lighting","baselinePackIds":["Lumina Lighting"]},"Disable at Boot":{"Effects11":true}})" }) {
			std::ofstream(settings) << state;
			assert(!fixture.Select(IsCleanProfile(profile, {})));
			assert(fs::file_size(settings) == std::string_view(state).size());
		}
	}

	void TestSelection(const Fixture& fixture)
	{
		const auto& [root, data, shared, packs, native, ini] = fixture;
		assert(!fs::exists(ini / "Effects11.ini") && !fs::exists(packs / "Lumina Lighting"));
		assert(fixture.Select() == kNativePack);
		const auto manifest = Read(native / "Rogue Native.json").value();
		assert(manifest.at("backends").at("effects11") == false);
		assert(!manifest.at("disableAtBoot").contains("Effects11"));
		assert(!manifest.contains("requiredPlugins") || manifest.at("requiredPlugins").empty());

		static_assert(IsNativePack(kDarkInteriors) && !IsNativePack("Rogue Native - Custom"));
		const auto dark = packs / kDarkInteriors;
		const auto darkManifest = Read(dark / (std::string(kDarkInteriors) + ".json")).value();
		const auto darkIssue = [&]() { return NativeAssetIssue(kDarkInteriors, darkManifest, dark, data, Read); };
		assert(darkIssue().empty());
		const auto layer = "InteriorOnly/" + std::string(kDarkInteriors) + "_PostProcessing.json";
		fs::rename(dark / layer, root / "hidden");
		assert(darkIssue() == layer);
		assert(fixture.Select() == kNativePack);
		fs::rename(root / "hidden", dark / layer);
		assert(!Choose(true, [](const std::string& id) { return id == kDarkInteriors; }));
		static_assert(IsNativePack(kLuxPack));
		const auto lux = packs / kLuxPack;
		const auto luxManifest = Read(lux / "Rogue Lux.json").value();
		assert(luxManifest.at("requiredPlugins") == nlohmann::json::array({ "Lux.esp" }));
		assert(NativeAssetIssue(kLuxPack, luxManifest, lux, data, Read).empty());
		assert(!Choose(true, [](const std::string& id) { return id == kLuxPack; }));

		static_assert(IsNativePack(kWeatherPack));
		const auto weather = packs / kWeatherPack;
		const auto weatherManifest = Read(weather / "Rogue Weather.json").value();
		assert(weatherManifest.at("backends").at("effects11") == false);
		assert(NativeAssetIssue(kWeatherPack, weatherManifest, weather, data, Read).empty());
		assert(!Choose(true, [](const std::string& id) { return id == kWeatherPack; }));

		const auto removeAndRestore = [&](const fs::path& path) {
			fs::rename(path, root / "hidden");
			const auto result = fixture.Select();
			assert(result != kNativePack);
			assert(!fixture.Select(false));
			fs::rename(root / "hidden", path);
		};
		for (const auto& feature : manifest.at("requiredFeatures")) {
			const auto path = ini / (feature.get<std::string>() + ".ini");
			removeAndRestore(path);
			fs::rename(path, root / "original");
			std::ofstream(path) << "[Info]\nVersion = 0-0-0";
			assert(fixture.Select() != kNativePack);
			fs::remove(path);
			fs::rename(root / "original", path);
		}
		// Earlier packaged binaries must not quietly satisfy Native's new contracts.
		for (const auto& [name, version] : std::map<std::string, std::string>{
				 { "LightLimitFix", "3-6-0" }, { "LinearLighting", "1-4-0" }, { "PostProcessing", "1-5-0" },
				 { "RadianceCascadesGI", "0-4-1" }, { "SceneManager", "1-2-0" }, { "VolumetricLighting", "1-0-0" } }) {
			const auto path = ini / (name + ".ini");
			fs::rename(path, root / "original");
			std::ofstream(path) << "[Info]\nVersion = " << version;
			assert(fixture.Select() != kNativePack);
			fs::remove(path);
			fs::rename(root / "original", path);
		}
		for (const auto* file : { "Rogue Native.json", "Weather/Families.json", "Locations/Rooms.json",
				 "Baseline/RadianceCascadesGI.json", "Baseline/LightLimitFix.json", "Baseline/PostProcessing.json", "Baseline/VolumetricLighting.json",
				 "InteriorOnly/Rogue Native_LinearLighting.json", "InteriorOnly/Rogue Native_RadianceCascadesGI.json",
				 "InteriorOnly/Rogue Native_PostProcessing.json" })
			removeAndRestore(native / file);
		for (const auto* file : { "defaults.json", "native.json", "rogue-rooms.json" })
			removeAndRestore(shared / "AreaLights" / file);
		fs::rename(shared / "AreaLights", data / "AreaLights");
		assert(fixture.Select() == kNativePack);
		for (const auto* text : { "{}", "{", R"({"native":true,"emitters":[]})", R"({"emitters":[{}]})", R"({"native":true,"emitters":[{}]})" }) {
			std::ofstream(data / "AreaLights/native.json") << text;
			assert(fixture.Select() == "Default Physical Sky");
		}
		fs::copy_file("features/Light Limit Fix/AreaLights/native.json", data / "AreaLights/native.json", fs::copy_options::overwrite_existing);
		for (const auto* text : { "bad", "[Info]", "[Info]\nVersion = bad", "[Info]\nVersion = 0-0-0" }) {
			std::ofstream(ini / "RadianceCascadesGI.ini") << text;
			assert(fixture.Select() == "Default Physical Sky");
		}
		for (const auto* id : { "Default Physical Sky", "Default Post Processing" }) {
			assert(fixture.Select() == id);
			fs::remove(packs / id / "Baseline/PostProcessing.json");
		}
		assert(!fixture.Select());
	}

	void TestBootChanges()
	{
		const BootToggles defaults{ { "Effects11", false }, { "RadianceCascadesGI", true }, { "PhysicalSky", true } };
		const BootToggles before{ { "Effects11", false }, { "RadianceCascadesGI", true }, { "PhysicalSky", false }, { "Other", true } };
		const BootToggles native{ { "RadianceCascadesGI", false }, { "PhysicalSky", true } };
		BootToggles current = before, owned, originals;
		const auto transition = [&](const BootToggles& next, const BootToggles& explicitChanges = {}) {
			auto changes = ChangeBootLayer(owned, next, explicitChanges, originals, [&](const auto& name) { return current.at(name); }, [&](const auto& name) { return defaults.at(name); });
			for (const auto& [name, disabled] : changes)
				current[name] = disabled;
			owned = next;
			assert(!changes.contains("Other"));
		};

		transition(native, native);
		assert(!current.at("Effects11") && !current.at("RadianceCascadesGI"));
		assert(!originals.contains("Effects11"));
		originals = json::parse(json(originals).dump()).get<BootToggles>();
		transition({}, {});
		assert(current == before && originals.empty());

		transition(native, native);
		auto stacked = native;
		stacked.at("PhysicalSky") = false;
		transition(stacked, { { "PhysicalSky", false } });
		assert(!current.at("PhysicalSky"));
		transition(native);
		assert(current.at("PhysicalSky"));
		transition({});
		assert(current == before && originals.empty());

		current.at("Effects11") = true;
		transition(native, native);
		assert(current.at("Effects11"));
		current.at("Effects11") = false;
		transition({});
		assert(current == before && originals.empty());

		// An old pack can be removed even if its disabled features never loaded.
		owned = { { "PhysicalSky", false } };
		transition({});
		assert(current.at("PhysicalSky"));
	}
}

int main()
{
	const Fixture fixture;
	TestProfiles(fixture);
	TestSelection(fixture);
	TestBootChanges();
	std::cout << "PASS: default pack selection, upgrades, missing assets, fallbacks and boot choices\n";
}
