#pragma once

#include "Utils/SceneBlend.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>
#include <vector>

namespace LutBlend
{
	// Two times of day × two weather endpoints × two locations.
	inline constexpr std::size_t kMaxSlots = 8;

	struct WeightedPath
	{
		std::string path;
		float weight;
	};

	/** @brief Extracts a scene LUT path, ignoring other SceneBlend payloads. */
	inline std::string ExtractStatePath(const nlohmann::json& value)
	{
		if (value.is_object()) {
			if (const auto it = value.find("path"); it != value.end() && it->is_string())
				return it->get<std::string>();
		}
		return {};
	}

	/** @brief Combines repeated paths and preserves partial coverage for fades to and from identity. */
	inline std::vector<WeightedPath> Resolve(const SceneBlend& blend)
	{
		std::vector<WeightedPath> paths;
		for (const auto& state : blend.states) {
			if (!state.is_object() || !state.contains("value") || !state.contains("weight") || !state["weight"].is_number())
				continue;
			const float weight = state["weight"].get<float>();
			if (!std::isfinite(weight) || weight <= 0.f)
				continue;
			auto path = ExtractStatePath(state["value"]);
			if (path.empty())
				continue;
			if (auto existing = std::ranges::find(paths, path, &WeightedPath::path); existing != paths.end())
				existing->weight += weight;
			else
				paths.push_back({ std::move(path), weight });
		}

		std::stable_sort(paths.begin(), paths.end(), [](const auto& a, const auto& b) { return a.weight > b.weight; });
		if (paths.size() > kMaxSlots) {
			// Custom presets can exceed the texture cache. A hard cut at the
			// eighth path would pop whenever two weak endpoints traded places.
			// Fade only that tail to identity, preserving stronger looks exactly.
			const float cutoff = paths[kMaxSlots].weight;
			paths.resize(kMaxSlots);
			for (auto& candidate : paths) {
				const float t = std::clamp((candidate.weight - cutoff) / cutoff, 0.f, 1.f);
				candidate.weight *= t * t * (3.f - 2.f * t);
			}
			std::erase_if(paths, [](const auto& candidate) { return candidate.weight <= 0.f; });
		}
		return paths;
	}
}
