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

	inline constexpr std::string_view kDefaultRoguePack = "Rogue Default PS";
	inline constexpr std::array<std::string_view, 3> kDefaultPackIds{
		kDefaultRoguePack, "Default Physical Sky", "Default Post Processing"
	};

	constexpr bool IsDefaultPackId(std::string_view id)
	{
		return std::ranges::find(kDefaultPackIds, id) != kDefaultPackIds.end();
	}

	// Shipped defaults have no Effects 11 payload. Keep the user's preset even if Post Processing must wait for restart.
	constexpr bool UsesPostProcessingPipeline(std::string_view id)
	{
		return IsDefaultPackId(id);
	}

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
		for (const auto* file : { "SettingsUser.json", "SceneSettings/SceneManager.json",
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

	/** @brief A missing or incompatible file, or empty when this shipped default can be selected. */
	template <class ReadObject, class HasFeature>
	std::string AssetIssue(std::string_view id, const nlohmann::json& manifest, const std::filesystem::path& pack,
		ReadObject read, HasFeature installed)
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
