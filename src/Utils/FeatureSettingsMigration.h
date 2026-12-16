#pragma once

#include <algorithm>
#include <nlohmann/json.hpp>
#include <span>
#include <string>
#include <string_view>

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

		/** @brief Only import recognized keys, so a stray parent key cannot change unrelated settings. */
		void Import(const nlohmann::json& legacy, nlohmann::json& parent) const
		{
			if (!legacy.is_object())
				return;
			for (const auto& [key, value] : legacy.items()) {
				if (key != "Enable" && std::ranges::find(fields, key) == fields.end())
					continue;
				const std::string target = key == "Enable" ? toggle : key;
				if (!parent.contains(target) && (value.is_number() || value.is_boolean()))
					parent[target] = value;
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
	inline constexpr FeatureMerge featureMerges[] = {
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
			if (disabled || (legacy != settings.end() && legacy->is_object())) {
				auto& parent = settings[merge.parentSection];
				if (!parent.is_object())
					parent = nlohmann::json::object();
				if (disabled && !parent.contains(merge.toggle))
					parent[merge.toggle] = 0u;
				if (legacy != settings.end())
					merge.Import(*legacy, parent);
			}
			settings.erase(merge.section);
		}
	}
}
