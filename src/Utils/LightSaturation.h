#pragma once

#include <algorithm>
#include <cmath>

// Shared by the directional and six ambient colors, before shading. The working
// space luminance weights mirror Color::RGBToLuminance in Common/Color.hlsli.
struct LightSaturation
{
	float directional = 1.f;
	float ambient = 1.f;

	static float Clamp(float value)
	{
		return std::isfinite(value) ? std::clamp(value, 0.f, 1.f) : 1.f;
	}

	template <typename Color>
	static Color Apply(Color color, float saturation, bool aces)
	{
		if (saturation >= 1.f)
			return color;
		const float y = aces ?
		                    color.red * 0.2722287168f + color.green * 0.6740817658f + color.blue * 0.0536895174f :
		                    color.red * 0.2125f + color.green * 0.7154f + color.blue * 0.0721f;
		return { std::lerp(y, color.red, saturation), std::lerp(y, color.green, saturation), std::lerp(y, color.blue, saturation) };
	}
};
