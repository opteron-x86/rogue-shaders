// Build with C++20, src and the nlohmann-json include directory.
#include "Utils/FeatureSettingsMigration.h"

#include <cassert>

using nlohmann::json;
using Util::Settings::FindFeatureMerge;
using Util::Settings::MigrateFeatureSettings;

int main()
{
	// A profile can contain only the old sections. All 19 keys must survive.
	json profile = json::parse(R"({
		"Hair Backlighting": {
			"Enable": 0, "Strength": 3.5, "ScatterWidth": 0.75, "EdgeFalloff": 1.5,
			"InteriorGlow": 0.4, "Absorption": 2, "DarkBoost": 8, "DarkThreshold": 0.2, "HeadOcclusion": 0.8
		},
		"Vanilla Fresnel": {
			"Enable": 1, "EnableGGX": 1, "EnableDynamicCubemapsConversion": 1, "EnableEyeSpecialHandling": 0,
			"RoughnessMultiplier": 0.5, "SpecularRoughnessBlend": 0.2, "BaseF0Multiplier": 0.4, "MinF0": 0.03,
			"CubemapToF0Multiplier": 2, "ComplexMaterialF0Multiplier": 3
		}
	})");
	auto hair = profile.at("Hair Backlighting");
	auto materials = profile.at("Vanilla Fresnel");
	hair.erase("Enable");
	hair["EnableBacklighting"] = 0;
	materials.erase("Enable");
	materials["EnableVanillaFresnel"] = 1;
	const json expected = { { "Hair Specular", hair }, { "Extended Materials", materials } };
	MigrateFeatureSettings(profile);
	assert(profile == expected);
	MigrateFeatureSettings(profile);
	assert(profile == expected);

	json mixed = json::parse(R"({
		"Hair Specular": {"Enabled": 0, "EnableBacklighting": 1, "Strength": 0},
		"Hair Backlighting": {"Enable": 0, "Strength": 5, "DarkBoost": 7, "HairMode": 0},
		"Extended Materials": {"EnableParallax": 1, "EnableVanillaFresnel": 0, "MinF0": 0},
		"Vanilla Fresnel": {"Enable": 1, "MinF0": 0.04, "EnableGGX": true, "EnableTerrain": 1},
		"Menu": {"Visible": false}
	})");
	MigrateFeatureSettings(mixed);
	assert(mixed == json::parse(R"({
		"Hair Specular": {"Enabled": 0, "EnableBacklighting": 1, "Strength": 0, "DarkBoost": 7},
		"Extended Materials": {"EnableParallax": 1, "EnableVanillaFresnel": 0, "MinF0": 0, "EnableGGX": true},
		"Menu": {"Visible": false}
	})"));

	json disabled = json::parse(R"({
		"Disable at Boot": {"HairBacklighting": true, "VanillaFresnel": true, "HairSpecular": false},
		"Vanilla Fresnel": {"Enable": 1, "EnableGGX": 1}
	})");
	MigrateFeatureSettings(disabled);
	assert(disabled == json::parse(R"({
		"Disable at Boot": {"HairSpecular": false},
		"Hair Specular": {"EnableBacklighting": 0},
		"Extended Materials": {"EnableVanillaFresnel": 0, "EnableGGX": 1}
	})"));

	json malformed = json::parse(R"({
		"Hair Specular": [], "Hair Backlighting": {"Strength": "bad", "ScatterWidth": 0.5},
		"Vanilla Fresnel": null, "Extended Materials": {"EnableTerrain": 1}
	})");
	MigrateFeatureSettings(malformed);
	assert(malformed == json::parse(R"({"Hair Specular":{"ScatterWidth":0.5},"Extended Materials":{"EnableTerrain":1}})"));

	// Per-feature packs and scene entries use short names.
	assert(!FindFeatureMerge("HairSpecular"));
	assert(!FindFeatureMerge("ExtendedMaterials"));
	for (const auto* name : { "HairBacklighting", "VanillaFresnel" }) {
		const auto* merge = FindFeatureMerge(name);
		assert(merge && FindFeatureMerge(merge->section) == merge);
		json baseline = json::object();
		merge->Import(json{ { "Enable", 0 } }, baseline);
		assert(baseline.size() == 1 && baseline.at(merge->toggle) == 0);
	}

	// Cloud weather and engine-synchronized bolt settings keep their original addresses.
	json storm = json::parse(R"({
		"Physical Sky": {"enabled": false, "proceduralSun": true, "vanillaSun": {"diskIntensity": 0},
			"lightningIntensity": 1.25, "lightning": {"rate": 3, "color": [0.5, 0.7, 1]}},
		"Procedural Lightning": {"Enabled": true, "MaxRestrikes": 3, "Color": [1, 0.9, 0.8]},
		"Procedural Sun": {"enabled": 1, "sunDiskAngularRadius": 0.03, "diskIntensity": 42,
			"edgeSoftness": 0.3, "haloEnabled": 0, "haloAngularWidth": 0.04, "haloIntensity": 0.2,
			"haloFalloff": 7, "cloudOcclusionStrength": 2, "lightningIntensity": 0, "sunDiskRad": 0}
	})");
	auto expectedStorm = storm;
	expectedStorm["Physical Sky"]["vanillaSun"] = json::parse(R"({
		"enableVanillaSkySunDisc": 1, "sunDiskAngularRadius": 0.03, "diskIntensity": 0, "edgeSoftness": 0.3,
		"haloEnabled": 0, "haloAngularWidth": 0.04, "haloIntensity": 0.2, "haloFalloff": 7, "cloudOcclusionStrength": 2
	})");
	expectedStorm.erase("Procedural Sun");
	MigrateFeatureSettings(storm);
	MigrateFeatureSettings(storm);
	assert(storm == expectedStorm);
	assert(!FindFeatureMerge("ProceduralLightning"));
	const auto* sun = FindFeatureMerge("ProceduralSun");
	assert(sun && sun == FindFeatureMerge("Procedural Sun"));
	assert(sun->TargetKey("enabled") == "enableVanillaSkySunDisc" && sun->TargetKey("Enable").empty());
	json sunBaseline = json::object();
	sun->Import(json{ { "enabled", true }, { "haloFalloff", "bad" }, { "enabledOther", false } }, sunBaseline);
	assert(sunBaseline == json::parse(R"({"vanillaSun":{"enableVanillaSkySunDisc":true}})"));

	json boot = json::parse(R"({
		"Disable at Boot": {"ProceduralSun": true, "PhysicalSky": false, "ProceduralLightning": true},
		"ProceduralSun": {"enabled": 1, "haloIntensity": 2}
	})");
	MigrateFeatureSettings(boot);
	assert(boot == json::parse(R"({
		"Disable at Boot": {"PhysicalSky": false, "ProceduralLightning": true},
		"Physical Sky": {"vanillaSun": {"enableVanillaSkySunDisc": 0, "haloIntensity": 2}}
	})"));

	json vanillaOnly = json::parse(R"({
		"Disable at Boot": {"PhysicalSky": true, "ProceduralSun": false},
		"Physical Sky": {"enabled": true, "lightningIntensity": 2.0},
		"Procedural Sun": {"enabled": 1}
	})");
	MigrateFeatureSettings(vanillaOnly);
	MigrateFeatureSettings(vanillaOnly);
	assert(vanillaOnly == json::parse(R"({
		"Disable at Boot": {"PhysicalSky": false},
		"Physical Sky": {"enabled": false, "lightningIntensity": 2.0, "vanillaSun": {"enableVanillaSkySunDisc": 1}}
	})"));
}
