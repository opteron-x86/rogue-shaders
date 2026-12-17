#pragma once

#include <algorithm>
#include <array>
#include <exception>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace DefaultPackSelection
{
	using BootToggles = std::unordered_map<std::string, bool>;

	inline constexpr std::string_view kNativePack = "Rogue Native";
	inline constexpr std::string_view kDarkInteriors = "Rogue Native - Darker Interiors";
	inline constexpr std::string_view kLuxPack = "Rogue Lux";
	inline constexpr std::string_view kWeatherPack = "Rogue Weather";
	constexpr bool IsNativePack(std::string_view id)
	{
		return id == kNativePack || id == kDarkInteriors || id == kLuxPack || id == kWeatherPack;
	}

	// Darker Interiors, Lux and Weather are explicit choices only.
	inline constexpr std::array<std::string_view, 3> kDefaultPackIds{
		kNativePack, "Default Physical Sky", "Default Post Processing"
	};

	// An empty profile directory is normal on first run. A settings file, even
	// an unreadable one, or an earlier standalone scene edit is user state.
	inline bool IsCleanProfile(const std::filesystem::path& root, const std::filesystem::path& legacyState)
	{
		const auto absent = [](const std::filesystem::path& path) {
			std::error_code error;
			return !std::filesystem::exists(path, error) && !error;
		};
		if (!legacyState.empty() && !absent(legacyState))
			return false;
		for (const auto* file : { "SettingsUser.json", "NativeEmitters.json", "SceneSettings/SceneManager.json",
				 "SceneSettings/InteriorOnly.json", "SceneSettings/TimeOfDay.json", "SceneSettings/Location.json" })
			if (!absent(root / file))
				return false;
		return true;
	}

	/** @brief Read the same [Info] version as Feature::Load before features initialize. */
	template <class Ini, class Supported>
	bool HasCompatibleVersion(const std::filesystem::path& path, Supported supported)
	{
		Ini ini;
		ini.SetUnicode();
		if (ini.LoadFile(path.c_str()) < 0)
			return false;
		const auto* value = ini.GetValue("Info", "Version");
		if (!value || !*value)
			return false;
		try {
			std::string version(value);
			std::replace(version.begin(), version.end(), '-', '.');
			return supported(version);
		} catch (const std::exception&) {
			return false;
		}
	}

	// Read through the same Data tree as the emitter loader. It accepts both
	// the current plugin-relative catalogs and the original Data/AreaLights.
	template <class ReadObject>
	std::string NativeAssetIssue(std::string_view id, const nlohmann::json& manifest, const std::filesystem::path& pack,
		const std::filesystem::path& data, ReadObject read)
	{
		const auto requirements = manifest.find("requiredFeatures");
		const auto boot = manifest.find("disableAtBoot");
		if (requirements == manifest.end() || !requirements->is_array() || boot == manifest.end() || !boot->is_object())
			return std::string(id) + ".json";
		for (const auto* name : { "LightLimitFix", "LinearLighting", "PostProcessing", "SkySync", "SceneManager",
				 "RadianceCascadesGI", "CloudShadows", "WetnessEffects", "Skylighting", "VolumetricLighting" }) {
			if (std::find(requirements->begin(), requirements->end(), name) == requirements->end() ||
				!boot->contains(name) || boot->at(name) != false)
				return std::string(id) + ".json";
			if (std::string_view(name) == "SceneManager")
				continue;
			const std::string path = "Baseline/" + std::string(name) + ".json";
			const auto baseline = read(pack / path);
			if (!baseline || baseline->empty())
				return path;
		}
		for (const auto* feature : { "RadianceCascadesGI", "LinearLighting", "PostProcessing" }) {
			const auto path = "InteriorOnly/" + std::string(id) + "_" + feature + ".json";
			const auto layer = read(pack / path);
			if (!layer || !layer->contains("_feature") || layer->at("_feature") != feature)
				return path;
		}
		const auto hasEntries = [&](const char* path, const char* key) {
			const auto layer = read(pack / path);
			return layer && layer->contains(key) && layer->at(key).is_object() && !layer->at(key).empty();
		};
		if (!hasEntries("Weather/Families.json", "families"))
			return "Weather/Families.json";
		if (!hasEntries("Locations/Rooms.json", "profiles"))
			return "Locations/Rooms.json";
		for (const auto* name : { "defaults.json", "native.json", "rogue-rooms.json" }) {
			bool found = false;
			for (const auto* folder : { "SKSE/Plugins/CommunityShaders/AreaLights", "AreaLights" }) {
				const auto catalog = read(data / folder / name);
				if (!catalog || !catalog->contains("emitters") || !catalog->at("emitters").is_array() || catalog->at("emitters").empty())
					continue;
				const auto& rules = catalog->at("emitters");
				if (std::none_of(rules.begin(), rules.end(), [](const auto& rule) {
						return rule.is_object() && rule.contains("id") && rule.at("id").is_string() && !rule.at("id").empty();
					}))
					continue;
				if (std::string_view(name) != "defaults.json" && (!catalog->contains("native") || catalog->at("native") != true))
					continue;
				found = true;
				break;
			}
			if (!found)
				return "AreaLights/" + std::string(name);
		}
		return {};
	}

	/** @brief A missing or incompatible file, or empty when this shipped default can be selected. */
	template <class ReadObject, class HasFeature>
	std::string AssetIssue(std::string_view id, const nlohmann::json& manifest, const std::filesystem::path& pack,
		const std::filesystem::path& data, ReadObject read, HasFeature installed)
	{
		const auto requirements = manifest.find("requiredFeatures");
		if (requirements == manifest.end() || !requirements->is_array() || requirements->empty())
			return std::string(id) + ".json";
		for (const auto& feature : *requirements) {
			if (!feature.is_string())
				return std::string(id) + ".json";
			const auto& name = feature.get_ref<const std::string&>();
			if (!installed(name))
				return "Shaders/Features/" + name + ".ini";
		}
		if (IsNativePack(id))
			return NativeAssetIssue(id, manifest, pack, data, read);
		const auto baseline = read(pack / "Baseline/PostProcessing.json");
		return baseline && !baseline->empty() ? "" : "Baseline/PostProcessing.json";
	}

	/** @brief Restrict automatic changes to the first boot of a genuinely empty profile. */
	template <class Available>
	std::optional<std::string> Choose(bool clean, Available available)
	{
		if (clean)
			for (const auto id : kDefaultPackIds)
				if (available(std::string(id)))
					return std::string(id);
		return std::nullopt;
	}

	// Preserve the original user setting through any number of stacked
	// Baselines. Once a user changes a pack-owned value, removal leaves it alone.
	template <class Current, class Default>
	BootToggles ChangeBootLayer(const BootToggles& previous, const BootToggles& next, const BootToggles& reapplied,
		BootToggles& originals, Current currentValue, Default defaultValue)
	{
		BootToggles changes;
		auto names = previous;
		names.insert(next.begin(), next.end());
		for (const auto& [name, ignored] : names) {
			const auto old = previous.find(name);
			const auto requested = next.find(name);
			const bool explicitChange = reapplied.contains(name);
			if (!explicitChange && old != previous.end() && requested != next.end() && old->second == requested->second)
				continue;

			const bool current = currentValue(name);
			const bool userChanged = old != previous.end() && old->second != current;
			if (userChanged)
				originals.erase(name);
			if (userChanged && !explicitChange) {
				if (requested != next.end())
					originals.emplace(name, current);
				continue;
			}

			// A pre-upgrade pack has no snapshot. Use the registered feature
			// default, which is available even when that feature never loaded.
			const bool original = old != previous.end() && !userChanged ? defaultValue(name) : current;
			if (requested != next.end()) {
				if (old == previous.end())
					originals[name] = current;
				else
					originals.try_emplace(name, original);
				if (current != requested->second)
					changes.emplace(name, requested->second);
			} else {
				const auto saved = originals.find(name);
				const bool restored = saved == originals.end() ? original : saved->second;
				if (current != restored)
					changes.emplace(name, restored);
				originals.erase(name);
			}
		}
		return changes;
	}
}
