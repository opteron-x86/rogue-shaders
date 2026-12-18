#pragma once

#include <algorithm>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Util::Settings
{
	/** @brief Maps a retired feature's persisted settings to its parent. */
	struct FeatureMerge
	{
		const char* section;
		const char* shortName;
		const char* parentSection;
		const char* parentName;
		const char* toggle;
		std::span<const std::string_view> fields;
		const char* legacyToggle = "Enable";
		const char* group = nullptr;

		/** @brief Map a legacy scene key without allowing it to address unrelated parent fields. */
		std::string_view TargetKey(std::string_view key) const
		{
			if (key == legacyToggle)
				return toggle;
			return std::ranges::find(fields, key) != fields.end() ? key : std::string_view{};
		}

		nlohmann::json& Destination(nlohmann::json& parent) const
		{
			auto& target = group ? parent[group] : parent;
			if (!target.is_object())
				target = nlohmann::json::object();
			return target;
		}

		/** @brief Only import recognized keys, so a stray parent key cannot change unrelated settings. */
		void Import(const nlohmann::json& legacy, nlohmann::json& parent) const
		{
			if (!legacy.is_object())
				return;
			for (const auto& [key, value] : legacy.items()) {
				const auto target = TargetKey(key);
				if (target.empty() || !(value.is_number() || value.is_boolean()))
					continue;
				auto& dest = Destination(parent);
				if (!dest.contains(target))
					dest[target] = value;
			}
		}
	};

	inline constexpr std::string_view backlightingFields[] = {
		"Strength", "ScatterWidth", "EdgeFalloff", "InteriorGlow", "Absorption", "DarkBoost", "DarkThreshold", "HeadOcclusion"
	};
	inline constexpr std::string_view fresnelFields[] = {
		"EnableGGX", "EnableDynamicCubemapsConversion", "EnableEyeSpecialHandling", "RoughnessMultiplier",
		"SpecularRoughnessBlend", "BaseF0Multiplier", "MinF0", "CubemapToF0Multiplier", "ComplexMaterialF0Multiplier"
	};
	inline constexpr std::string_view sunFields[] = {
		"sunDiskAngularRadius", "diskIntensity", "edgeSoftness", "haloEnabled", "haloAngularWidth",
		"haloIntensity", "haloFalloff", "cloudOcclusionStrength"
	};
	inline constexpr FeatureMerge proceduralSunMerge{
		"Procedural Sun", "ProceduralSun", "Physical Sky", "PhysicalSky", "enableVanillaSkySunDisc", sunFields, "enabled", "vanillaSun"
	};
	inline constexpr FeatureMerge featureMerges[] = {
		proceduralSunMerge,
		{ "Hair Backlighting", "HairBacklighting", "Hair Specular", "HairSpecular", "EnableBacklighting", backlightingFields },
		{ "Vanilla Fresnel", "VanillaFresnel", "Extended Materials", "ExtendedMaterials", "EnableVanillaFresnel", fresnelFields }
	};

	/** @brief Resolves old Baseline filenames, scene addresses and pack requirements. */
	inline const FeatureMerge* FindFeatureMerge(std::string_view name)
	{
		for (const auto& merge : featureMerges)
			if (name == merge.shortName || name == merge.section)
				return &merge;
		return nullptr;
	}

	/** @brief Legacy packs that enable the sun need its parent shader. An explicit parent boot flag wins. */
	inline void MigrateProceduralSunBootToggle(std::unordered_map<std::string, bool>& boot)
	{
		if (auto sun = boot.extract(proceduralSunMerge.shortName); !sun.empty() && !sun.mapped())
			boot.try_emplace(proceduralSunMerge.parentName, false);
	}

	/** @brief Migrate before layering defaults. Explicit parent values always win, including zero. */
	inline void MigrateFeatureSettings(nlohmann::json& settings)
	{
		if (!settings.is_object())
			return;

		const auto boot = settings.find("Disable at Boot");
		for (const auto& merge : featureMerges) {
			bool disabled = false;
			if (boot != settings.end() && boot->is_object()) {
				if (const auto flag = boot->find(merge.shortName); flag != boot->end()) {
					disabled = *flag == true;
					boot->erase(flag);
				}
			}

			const auto legacy = settings.find(merge.section);
			const auto shortSection = settings.find(merge.shortName);
			if (disabled || (legacy != settings.end() && legacy->is_object()) || (shortSection != settings.end() && shortSection->is_object())) {
				auto& parent = settings[merge.parentSection];
				if (!parent.is_object())
					parent = nlohmann::json::object();
				if (disabled) {
					auto& target = merge.Destination(parent);
					if (!target.contains(merge.toggle))
						target[merge.toggle] = 0u;
				}
				if (legacy != settings.end())
					merge.Import(*legacy, parent);
				if (shortSection != settings.end())
					merge.Import(*shortSection, parent);
				// A formerly independent sun can be on even when the physical atmosphere was
				// disabled at boot. Load its shader define, keeping the atmosphere off at runtime.
				if (merge.shortName == std::string_view(proceduralSunMerge.shortName) && !disabled &&
					boot != settings.end() && boot->is_object() && boot->contains(merge.parentName) && boot->at(merge.parentName) == true) {
					const auto group = parent.find(merge.group);
					if (group != parent.end() && group->is_object()) {
						const auto flag = group->find(merge.toggle);
						if (flag != group->end() && (*flag == true || *flag == 1)) {
							(*boot)[merge.parentName] = false;
							parent["enabled"] = false;
						}
					}
				}
			}
			settings.erase(merge.section);
			settings.erase(merge.shortName);
		}
	}
}
