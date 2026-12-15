// Standalone C++20 test with nlohmann/json.hpp on the include path.
#include "../src/Features/InteriorSun/Settings.h"

#include <bit>
#include <cassert>
#include <cstdint>
#include <limits>
#include <unordered_map>

// Use the shader's actual packing and comparison code with host equivalents of the HLSL intrinsics.
namespace WindowShadow
{
	using uint = std::uint32_t;
	float asfloat(uint bits) { return std::bit_cast<float>(bits); }
	uint asuint(float value) { return std::bit_cast<uint>(value); }
	float rcp(float value) { return 1.0f / value; }
	float saturate(float value) { return std::clamp(value, 0.0f, 1.0f); }
	float round(float value) { return std::nearbyint(value); }
}
#include "../package/Shaders/Common/WindowShadow.hlsli"

namespace
{
	void TestIntensity()
	{
		InteriorSunSettings settings;
		assert(settings.GetDirectionalIntensity(true) == 1.0f);
		assert(settings.GetVolumetricIntensity(true) == 1.0f);
		settings.GlobalDirectionalIntensity = 2.0f;
		settings.InteriorDirectionalIntensity = 0.75f;
		settings.GlobalVolumetricIntensity = 3.0f;
		settings.InteriorVolumetricIntensity = 4.0f;
		settings.Sanitize();
		assert(settings.GetDirectionalIntensity(true) == 1.5f);
		assert(settings.GetVolumetricIntensity(true) == 12.0f);
		// Exteriors and interiors without Interior Sun both pass false.
		assert(settings.GetDirectionalIntensity(false) == 1.0f);
		assert(settings.GetVolumetricIntensity(false) == 1.0f);
		settings.GlobalDirectionalIntensity = -1.0f;
		settings.InteriorDirectionalIntensity = 7.0f;
		settings.GlobalVolumetricIntensity = std::numeric_limits<float>::quiet_NaN();
		settings.InteriorVolumetricIntensity = std::numeric_limits<float>::infinity();
		settings.WindowGlowMultiplier = 20.0f;
		settings.MinimumOpeningWidth = 0.0f;
		settings.MaximumOpeningWidth = -5.0f;
		settings.MinimumDepthDrop = 600.0f;
		settings.MinimumRimCoverage = -1;
		settings.Sanitize();
		assert(settings.GetDirectionalIntensity(true) == 0.0f && settings.InteriorDirectionalIntensity == 5.0f);
		assert(settings.GetVolumetricIntensity(true) == 1.0f);
		assert(settings.WindowGlowMultiplier == 5.0f);
		assert(settings.MinimumOpeningWidth == 1.0f && settings.MaximumOpeningWidth == 0.0f);
		assert(settings.MinimumDepthDrop == 512.0f && settings.MinimumRimCoverage == 1);
	}

	void TestEntries()
	{
		using namespace WindowShadow;
		assert(!Open(0.0f) && KeepCaster(0.0f, 0.0f));
		assert(asuint(Encode(0.0f, true)) == 0x3f80001fu);
		assert(asuint(Encode(-1.0f, false)) == 0x3f000000u);
		assert(asuint(Encode(1.0f, false)) == 0x40000000u);
		float previous = 0.0f;
		for (float z : { -8.0f, -1.0f, -0.4f, -0.1f, 0.0f, 0.25f, 0.6173f, 1.0f }) {
			const auto entry = Encode(z, true);
			assert(Encode(z, false) > previous);
			assert(EntryDepth(entry) == Encode(z, false));
			assert(ReachesPane(z, entry) && !ReachesPane(z - 0.001f, entry));
			assert(Open(entry) && Coverage(entry) == 1.0f);
			previous = entry;
		}
		assert(!Open(std::max(Encode(-0.4f, true), Encode(-0.1f, false))));
		assert(Open(std::max(Encode(0.75f, true), Encode(0.25f, false))));
		const float glass = EncodePane(0.4f, 0.25f, 0.5f);
		const float lead = EncodePane(0.4f, 0.75f, 0.5f);
		const float trellis = EncodePane(0.4f, 0.25f, 0.5f, true);
		assert(Open(glass) && !Open(lead));
		assert(Coverage(glass) == 11.0f / 15.0f && Coverage(lead) == 4.0f / 15.0f);
		assert((asuint(trellis) ^ asuint(glass)) == 0x20u);
		assert(EntryDepth(glass) == EntryDepth(lead) && EntryDepth(glass) == EntryDepth(trellis));
		assert(Open(trellis) && Coverage(trellis) == Coverage(glass));
		assert(KeepCaster(0.2f, trellis) && !KeepCaster(0.2f, glass) && KeepCaster(0.6f, glass));
		assert(!Open(EncodePane(0.4f, 0.5f, 0.5f)));
		assert(Coverage(EncodePane(0.4f, 0.0f, 0.0f)) == 0.0f);
		assert(Coverage(EncodePane(0.4f, 1.0f, 1.0f)) == 0.0f);
	}

	void TestMappings()
	{
		using namespace InteriorSunWindows;
		using nlohmann::json;
		const auto mappings = json::parse(R"({
			"Data\\Textures\\City\\Glass.DDS": {
				"mask": "Glass_Alpha.dds", "transmitOnly": true,
				"whitelist": ["Meshes/City/Hall.nif", "city/tower.nif"],
				"blacklist": ["DATA\\Meshes\\CITY\\Tower.nif"]
			},
			"city/plain.dds": null,
			"city/roof.dds": "RoofMask.DDS",
			"city/blocked.dds": {"whitelist":[]},
			"city/slat.dds": {"mask":null,"blacklist":["City/Tower.nif"]}
		})");
		std::unordered_map<std::string, Rule> rules;
		for (const auto& [source, value] : mappings.items()) {
			auto parsed = Rule::Parse(value);
			assert(parsed);
			rules.emplace(NormalizePath(source, "textures/"), std::move(*parsed));
		}
		const auto hall = NormalizePath(R"(\DATA\MeSHes\CITY\\Hall.NIF)", "meshes/");
		const auto tower = NormalizePath("CITY/Tower.Nif", "meshes/");
		assert(hall == "meshes/city/hall.nif");
		const auto glass = FindRule(rules, "textures/pbr/City//GLASS.dds");
		assert(glass != rules.end() && glass == FindRule(rules, R"(citY\GLASS.DDS)"));
		assert(glass->second.Matches(hall) && !glass->second.Matches(tower) && !glass->second.Matches(""));
		assert(glass->second.transmitOnly && glass->second.maskFile == "Glass_Alpha.dds");
		const auto& plain = rules.at("textures/city/plain.dds");
		assert(plain.Matches("") && plain.maskFile.empty() && !plain.transmitOnly);
		assert(rules.at("textures/city/roof.dds").maskFile == "RoofMask.DDS");
		assert(!rules.at("textures/city/blocked.dds").Matches(hall));
		const auto& slat = rules.at("textures/city/slat.dds");
		assert(slat.Matches(hall) && !slat.Matches(tower) && slat.maskFile.empty());
		assert(FindRule(rules, "unknown.dds") == rules.end());
		assert(!Rule::Parse({ { "whitelist", "hall.nif" } }));
		assert(!Rule::Parse({ { "blacklist", json::array({ "hall.dds" }) } }));
		assert(!Rule::Parse({ { "transmitOnly", "true" } }));
		assert(!Rule::Parse("../escaped.dds") && !Rule::Parse(R"(dir\mask.dds)") && !Rule::Parse("mask.png"));
	}
}

int main()
{
	TestIntensity();
	TestEntries();
	TestMappings();
}
