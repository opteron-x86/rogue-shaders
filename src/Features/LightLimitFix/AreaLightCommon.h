#pragma once

#include "Features/LightLimitFix.h"

namespace LLFArea
{
	inline std::string NormalizeLower(std::string_view a_str, bool a_normalizePath = false)
	{
		std::string out;
		out.reserve(a_str.size());
		for (unsigned char c : a_str) {
			if (a_normalizePath && c == '/')
				out.push_back('\\');
			else
				out.push_back(static_cast<char>(std::tolower(c)));
		}
		return out;
	}

	inline float SanitizeFloat(float a_val, float a_min, float a_max, float a_default)
	{
		return std::isfinite(a_val) ? std::clamp(a_val, a_min, a_max) : a_default;
	}

	inline bool ContainsAnySubstring(const std::string& a_haystack, const std::vector<std::string>& a_needles)
	{
		if (a_haystack.empty())
			return false;
		for (const auto& needle : a_needles) {
			if (a_haystack.find(needle) != std::string::npos)
				return true;
		}
		return false;
	}

	inline float ComputeAreaLightTimeFactor(LightLimitFix::AreaLightTimeMode a_mode, float a_hour, bool a_interior)
	{
		auto smooth01 = [](float a_edge0, float a_edge1, float a_x) {
			const float t = std::clamp((a_x - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
			return t * t * (3.0f - 2.0f * t);
		};

		// Day factor: 0 at night, ramps up 05:30-07:30, 1 midday, ramps down 18:00-20:00
		float dayFactor = 0.0f;
		if (a_hour >= 5.5f && a_hour <= 20.0f) {
			if (a_hour < 7.5f)
				dayFactor = smooth01(5.5f, 7.5f, a_hour);
			else if (a_hour > 18.0f)
				dayFactor = 1.0f - smooth01(18.0f, 20.0f, a_hour);
			else
				dayFactor = 1.0f;
		}

		switch (a_mode) {
		case LightLimitFix::AreaLightTimeMode::Night:
			return a_interior ? 1.0f : (1.0f - dayFactor);
		case LightLimitFix::AreaLightTimeMode::Day:
			return dayFactor;
		case LightLimitFix::AreaLightTimeMode::InteriorWindow:
			return a_interior ? std::lerp(0.28f, 1.0f, dayFactor) : (1.0f - dayFactor) * 0.65f;
		case LightLimitFix::AreaLightTimeMode::Always:
		default:
			return 1.0f;
		}
	}

	/** @brief Transform catalog dimensions from fixture-local coordinates to the active reference. */
	inline LightLimitFix::TrackedAreaLight BuildFixture(const LightLimitFix::AreaLightRule& rule, const RE::NiAVObject& root, RE::FormID a_refID)
	{
		const float scale = std::clamp(root.world.scale, 0.05f, 10.0f);

		LightLimitFix::TrackedAreaLight tracked{};
		tracked.refID = a_refID;
		tracked.worldCenter = root.world.translate + (root.world.rotate * rule.localOffset) * scale;
		tracked.worldHalfU = (root.world.rotate * rule.axisU) * (rule.halfWidth * scale);
		tracked.worldHalfV = (root.world.rotate * rule.axisV) * (rule.halfHeight * scale);
		tracked.color = rule.color;
		tracked.intensity = rule.intensity;
		tracked.maxDistance = std::clamp(rule.maxDistance * std::sqrt(scale), 64.0f, 4096.0f);
		tracked.tubeRadius = rule.tubeRadius * scale;
		tracked.type = rule.shape;
		tracked.flags = rule.twoSided ? LightLimitFix::AREA_LIGHT_FLAG_TWO_SIDED : 0u;
		tracked.flicker = rule.flicker;
		tracked.flickerPhase = static_cast<float>(tracked.refID & 0xFFFFu) * 0.0173f;
		tracked.timeMode = rule.timeMode;
		tracked.boundingRadius = std::max(rule.halfWidth, rule.halfHeight) * scale + tracked.maxDistance;

		return tracked;
	}

	/** @brief Validate and normalize a plugin-qualified local form key, or return an empty string. */
	std::string CanonicalKey(const std::string& a_key);
	/** @brief Parse an override with finite values and a portable plugin-qualified local form key. */
	bool ReadOverride(LightLimitFix::NativeOverrides& a_out, const std::string& a_key, const json& a_value);
}
