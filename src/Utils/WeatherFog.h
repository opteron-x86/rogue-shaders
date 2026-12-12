#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace WeatherFog
{
	inline float DistanceScale(float value)
	{
		return std::isfinite(value) ? std::clamp(value, 0.5f, 1.5f) : 1.0f;
	}

	struct Sample
	{
		std::uint32_t weather = 0;
		float scale = 1.0f;

		float ForWeather(std::uint32_t current) const
		{
			return current && current == weather ? DistanceScale(scale) : 1.0f;
		}
	};

	// Sky::UpdateColors can retain the prior frame's distances on an early return.
	// Restore only our own pair before the engine computes the next blend.
	struct Distances
	{
		void Restore(const void* sky, float& start, float& end)
		{
			if (owner && owner == sky && start == appliedStart && end == appliedEnd) {
				start = originalStart;
				end = originalEnd;
			}
			owner = nullptr;
		}

		void Apply(const void* sky, float& start, float& end, float scale)
		{
			scale = DistanceScale(scale);
			if (!sky || scale == 1.0f || end <= 0.0f || end <= start ||
				!std::isfinite(start * scale) || !std::isfinite(end * scale))
				return;
			owner = sky;
			originalStart = start;
			originalEnd = end;
			start = appliedStart = start * scale;
			end = appliedEnd = end * scale;
		}

	private:
		const void* owner = nullptr;
		float originalStart{}, originalEnd{}, appliedStart{}, appliedEnd{};
	};
}
