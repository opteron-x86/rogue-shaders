#pragma once

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

struct InteriorSunSettings
{
	bool ForceDoubleSidedRendering = true;
	float InteriorShadowDistance = 5000;
	float WindowGlowMultiplier = 1.0f;
	bool EnableColoredWindowShadows = true;
	float ColoredShadowSaturation = 1.0f;
	bool DetectOpenings = false;
	bool TraceOpeningRims = false;
	float MinimumOpeningWidth = 16.0f;
	float MaximumOpeningWidth = 0.0f;
	float MinimumDepthDrop = 64.0f;
	int MinimumRimCoverage = 60;
	float GlobalDirectionalIntensity = 1.0f;
	float InteriorDirectionalIntensity = 1.0f;
	float GlobalVolumetricIntensity = 1.0f;
	float InteriorVolumetricIntensity = 1.0f;

	/** @brief Keep preset and scene values within the same ranges as the UI. */
	void Sanitize()
	{
		const auto bounded = [](float value, float low, float high, float fallback) {
			return std::isfinite(value) ? std::clamp(value, low, high) : fallback;
		};
		InteriorShadowDistance = bounded(InteriorShadowDistance, 1000.0f, 8000.0f, 5000.0f);
		ColoredShadowSaturation = bounded(ColoredShadowSaturation, 0.0f, 2.0f, 1.0f);
		WindowGlowMultiplier = bounded(WindowGlowMultiplier, 0.0f, 5.0f, 1.0f);
		MinimumOpeningWidth = bounded(MinimumOpeningWidth, 1.0f, 128.0f, 16.0f);
		MaximumOpeningWidth = bounded(MaximumOpeningWidth, 0.0f, 128.0f, 0.0f);
		MinimumDepthDrop = bounded(MinimumDepthDrop, 8.0f, 512.0f, 64.0f);
		MinimumRimCoverage = std::clamp(MinimumRimCoverage, 1, 100);
		for (auto* intensity : { &GlobalDirectionalIntensity, &InteriorDirectionalIntensity, &GlobalVolumetricIntensity, &InteriorVolumetricIntensity })
			*intensity = bounded(*intensity, 0.0f, 5.0f, 1.0f);
	}

	/** @brief Effective directional multiplier for the current cell. */
	float GetDirectionalIntensity(bool active) const { return active ? GlobalDirectionalIntensity * InteriorDirectionalIntensity : 1.0f; }
	/** @brief Effective scattering multiplier for the current cell. */
	float GetVolumetricIntensity(bool active) const { return active ? GlobalVolumetricIntensity * InteriorVolumetricIntensity : 1.0f; }
};

namespace InteriorSunWindows
{
	/** @brief Normalize DDS and NIF paths as they appear in both meshes and mappings. */
	inline std::string NormalizePath(std::string_view path, std::string_view directory)
	{
		std::string result;
		result.reserve(path.size());
		for (char c : path) {
			if (c == '\\' || c == '/') {
				if (result.empty() || result.back() == '/')
					continue;
				c = '/';
			} else if (c >= 'A' && c <= 'Z') {
				c = static_cast<char>(c - 'A' + 'a');
			}
			result.push_back(c);
		}
		if (result.starts_with("data/"))
			result.erase(0, 5);
		if (!result.empty() && !result.starts_with(directory))
			result.insert(0, directory);
		return result;
	}

	/** @brief Mesh restrictions and optional sibling mask for one diffuse texture. */
	struct Rule
	{
		std::optional<std::vector<std::string>> whitelist;
		std::vector<std::string> blacklist;
		bool transmitOnly{};
		std::optional<bool> colored;
		std::string maskFile;

		/** @brief A blacklist entry wins even when the mesh is explicitly allowed. */
		bool Matches(std::string_view mesh) const
		{
			return (!whitelist || std::ranges::find(*whitelist, mesh) != whitelist->end()) &&
			       std::ranges::find(blacklist, mesh) == blacklist.end();
		}

		/** @brief Accept a sibling DDS name, null for diffuse alpha, or an object with mesh rules. */
		static std::optional<Rule> Parse(const nlohmann::json& value)
		{
			const auto readMeshes = [](const nlohmann::json& list, std::vector<std::string>& meshes) {
				if (!list.is_array())
					return false;
				for (const auto& item : list) {
					if (!item.is_string())
						return false;
					auto mesh = NormalizePath(item.get_ref<const std::string&>(), "meshes/");
					if (!mesh.ends_with(".nif"))
						return false;
					meshes.push_back(std::move(mesh));
				}
				return true;
			};

			Rule rule;
			const auto* mask = &value;
			if (value.is_object()) {
				if ((value.contains("whitelist") && !readMeshes(value.at("whitelist"), rule.whitelist.emplace())) ||
					(value.contains("blacklist") && !readMeshes(value.at("blacklist"), rule.blacklist)))
					return std::nullopt;
				if (const auto it = value.find("transmitOnly"); it != value.end()) {
					if (!it->is_boolean())
						return std::nullopt;
					rule.transmitOnly = it->get<bool>();
				}
				if (const auto it = value.find("colored"); it != value.end()) {
					if (!it->is_boolean())
						return std::nullopt;
					rule.colored = it->get<bool>();
				}
				mask = value.contains("mask") ? &value.at("mask") : nullptr;
			}
			if (mask && !mask->is_null()) {
				if (!mask->is_string())
					return std::nullopt;
				rule.maskFile = mask->get<std::string>();
				if (rule.maskFile.find_first_of("/\\:") != std::string::npos || rule.maskFile.find('\0') != std::string::npos ||
					!NormalizePath(rule.maskFile, "").ends_with(".dds"))
					return std::nullopt;
			}
			return rule;
		}
	};

	/** @brief PBR replacements inherit the ordinary mapping unless explicitly overridden. */
	template <class Map>
	auto FindRule(const Map& rules, std::string_view path)
	{
		const auto key = NormalizePath(path, "textures/");
		auto it = rules.find(key);
		constexpr std::string_view pbr = "textures/pbr/";
		if (it == rules.end() && key.starts_with(pbr))
			it = rules.find("textures/" + key.substr(pbr.size()));
		return it;
	}
}
