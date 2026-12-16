#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace SnowCoverExternal
{
	struct Params
	{
		float mapScaleX = 0.0f;
		float mapScaleY = 0.0f;
		float mapOffsetX = 0.0f;
		float mapOffsetY = 0.0f;
		float mapZscale = 0.0f;
		float heightOffset = 0.0f;
		float seasonalAltitude = 0.0f;
		float blendSmoothness = 1.0f;
		float weather = 0.0f;
		float minAngle = 0.0f;
		float maxAngle = 1.0f;
	};

	inline bool AreInputsFinite(float a_x, float a_y, float a_landZ, float a_normalZ, float a_waterZ)
	{
		return std::isfinite(a_x) && std::isfinite(a_y) && std::isfinite(a_landZ) &&
		       std::isfinite(a_normalZ) && std::isfinite(a_waterZ);
	}

	inline float Sample(const Params& a_params, const uint8_t* a_texels, uint32_t a_width, uint32_t a_height, size_t a_texelCount,
		float a_x, float a_y, float a_landZ, float a_normalZ, float a_waterZ)
	{
		if (!AreInputsFinite(a_x, a_y, a_landZ, a_normalZ, a_waterZ))
			return 0.0f;

		float map = 0.5f;
		if (a_texels && a_width > 0 && a_height > 0 &&
			a_texelCount >= static_cast<size_t>(a_width) * static_cast<size_t>(a_height)) {
			const float u = std::clamp(a_x * a_params.mapScaleX + a_params.mapOffsetX, 0.0f, 1.0f) * static_cast<float>(a_width) - 0.5f;
			const float v = std::clamp(a_y * a_params.mapScaleY + a_params.mapOffsetY, 0.0f, 1.0f) * static_cast<float>(a_height) - 0.5f;
			const float u0f = std::floor(u);
			const float v0f = std::floor(v);
			const float fx = u - u0f;
			const float fy = v - v0f;
			const auto clampIndex = [](float a_value, uint32_t a_size) {
				return static_cast<size_t>(std::clamp(static_cast<int64_t>(a_value), int64_t{ 0 }, static_cast<int64_t>(a_size) - 1));
			};
			const size_t x0 = clampIndex(u0f, a_width);
			const size_t x1 = clampIndex(u0f + 1.0f, a_width);
			const size_t y0 = clampIndex(v0f, a_height);
			const size_t y1 = clampIndex(v0f + 1.0f, a_height);
			const auto texel = [a_texels, a_width](size_t a_tx, size_t a_ty) {
				return static_cast<float>(a_texels[a_ty * a_width + a_tx]) / 255.0f;
			};
			const float top = std::lerp(texel(x0, y0), texel(x1, y0), fx);
			const float bottom = std::lerp(texel(x0, y1), texel(x1, y1), fx);
			map = std::lerp(top, bottom, fy);
		}

		const float environment = (a_landZ - a_params.heightOffset + (map - 0.5f) * a_params.mapZscale + a_params.seasonalAltitude) / std::max(a_params.blendSmoothness, 1.0f);
		const float weather = std::clamp(a_params.weather * std::max(a_params.minAngle, a_normalZ), -1.0f, 1.0f);
		const float slope = std::clamp((a_normalZ - a_params.minAngle) / std::max(a_params.maxAngle - a_params.minAngle, 1e-4f), 0.0f, 1.0f);
		const float water = std::clamp((a_waterZ - a_landZ + 64.0f) / 72.0f, 0.0f, 1.0f);
		const float waterFade = water * water * (3.0f - 2.0f * water);
		return std::max(std::clamp(std::max(environment, weather), 0.0f, 1.0f) - waterFade, 0.0f) * slope * slope * (3.0f - 2.0f * slope);
	}
}
