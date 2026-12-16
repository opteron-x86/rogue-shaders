#include "SceneHandoff.h"

#include <array>
#include <nlohmann/json.hpp>

#include "FeatureOverridePolicy.h"
#include "Features/Effects11.h"
#include "Features/PostProcessing.h"
#include "Features/ProceduralAurora.h"
#include "Globals.h"

namespace E11Handoff
{
	namespace
	{
		using FeatureOverride::Slot;

		struct Entry
		{
			std::string_view shortName;
			Slot slot;
		};

		constexpr std::array entries{
			Entry{ "ImageBasedLighting", Slot::IBL },
			Entry{ "CloudShadows", Slot::CloudShadows },
			Entry{ "ExponentialHeightFog", Slot::HeightFog },
			Entry{ "ProceduralAurora", Slot::ProceduralAurora },
			Entry{ "PhysicalSky", Slot::PhysicalSky },
			Entry{ "ScreenSpaceReflections", Slot::SSR },
			Entry{ "PostProcessing.DoF", Slot::PostDoF },
			Entry{ "PostProcessing.Bloom", Slot::PostBloom },
			Entry{ "PostProcessing.Adaptation", Slot::PostAdaptation }
		};
		static_assert(entries.size() == static_cast<size_t>(Feature::Count));
		static_assert([] {
			uint64_t mask = 0;
			for (const auto& entry : entries)
				mask |= FeatureOverride::Bit(entry.slot);
			return mask == FeatureOverride::HandoffSlots;
		}());

		/** @brief An Effects 11 setting a feature replaces; an empty key covers its whole category. */
		struct E11Setting
		{
			Feature feature;
			std::string_view category;
			std::string_view key;
		};

		constexpr std::array kE11Settings{
			E11Setting{ Feature::IBL, "IMAGEBASEDLIGHTING", {} },
			E11Setting{ Feature::IBL, "EFFECT", "EnableImageBasedLighting" },
			E11Setting{ Feature::CloudShadows, "CLOUDSHADOWS", {} },
			E11Setting{ Feature::CloudShadows, "EFFECT", "EnableCloudShadows" },
			E11Setting{ Feature::HeightFog, "ENVIRONMENT", "FogColorMultiplier" },
			E11Setting{ Feature::HeightFog, "ENVIRONMENT", "FogColorCurve" },
			E11Setting{ Feature::HeightFog, "ENVIRONMENT", "FogAmountMultiplier" },
			E11Setting{ Feature::HeightFog, "ENVIRONMENT", "FogCurveMultiplier" },
			E11Setting{ Feature::HeightFog, "ENVIRONMENT", "FogColorFilter" },
			E11Setting{ Feature::HeightFog, "ENVIRONMENT", "FogColorFilterAmount" },
			E11Setting{ Feature::ProceduralAurora, "SKY", "AuroraBorealisIntensity" },
			E11Setting{ Feature::ProceduralAurora, "SKY", "AuroraBorealisCurve" },
			E11Setting{ Feature::SSR, "REFLECTION", {} },
			E11Setting{ Feature::SSR, "EFFECT", "EnableReflection" },
			E11Setting{ Feature::PostDoF, "DEPTHOFFIELD", {} },
			E11Setting{ Feature::PostDoF, "EFFECT", "EnableDepthOfField" },
			E11Setting{ Feature::PostBloom, "EFFECT", "EnableBloom" },
			E11Setting{ Feature::PostAdaptation, "ADAPTATION", {} },
			E11Setting{ Feature::PostAdaptation, "EFFECT", "EnableAdaptation" },
		};

		/** @brief Whether CS replaces this feature's E11 settings; disabled/unloaded targets leave E11 settings active. */
		bool ReplacesE11Settings(Feature feature)
		{
			if (!globals::features::effects11.IsHandedOff(feature))
				return false;
			if (feature == Feature::ProceduralAurora)
				return globals::features::proceduralAurora.IsActive();
			if (feature == Feature::PostDoF || feature == Feature::PostBloom || feature == Feature::PostAdaptation)
				return globals::features::postProcessing.loaded;
			return true;
		}
	}

	uint64_t SlotBit(Feature feature)
	{
		assert(feature < Feature::Count);
		return FeatureOverride::Bit(entries[static_cast<size_t>(feature)].slot);
	}

	std::string_view GetShortName(Feature feature)
	{
		assert(feature < Feature::Count);
		return entries[static_cast<size_t>(feature)].shortName;
	}

	std::optional<Feature> FromShortName(std::string_view shortName)
	{
		for (size_t i = 0; i < entries.size(); ++i) {
			if (entries[i].shortName == shortName)
				return static_cast<Feature>(i);
		}
		return std::nullopt;
	}

	bool IsE11SettingHandedOff(std::string_view category, std::string_view key)
	{
		return std::ranges::any_of(kE11Settings, [&](const E11Setting& setting) {
			return setting.category == category && (setting.key.empty() || setting.key == key) && ReplacesE11Settings(setting.feature);
		});
	}

	nlohmann::json ToManifest()
	{
		auto manifest = nlohmann::json::object();
		for (size_t i = 0; i < entries.size(); ++i) {
			if (globals::features::effects11.IsHandedOff(static_cast<Feature>(i)))
				manifest[std::string(entries[i].shortName)] = true;
		}
		return manifest;
	}

	void ApplyManifest(const nlohmann::json& sceneControl)
	{
		uint64_t mask = 0;
		if (sceneControl.is_object()) {
			for (const auto& entry : entries) {
				const auto value = sceneControl.find(entry.shortName);
				if (value != sceneControl.end() && value->is_boolean() && value->get<bool>())
					mask |= FeatureOverride::Bit(entry.slot);
			}
		}
		globals::features::effects11.SetHandoffMask(mask);
	}
}
