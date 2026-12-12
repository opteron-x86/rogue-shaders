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

	inline float FalloffScale(float value)
	{
		return std::isfinite(value) ? std::clamp(value, 0.5f, 3.0f) : 1.0f;
	}

	struct Sample
	{
		std::uint32_t weather = 0;
		float scale = 1.0f;
		float falloff = 1.0f;
		std::uint32_t cell = 0;

		bool MatchesRoom(std::uint32_t current) const
		{
			return current && current == cell && !weather;
		}

		float ForWeather(std::uint32_t current) const
		{
			return current && current == weather && !cell ? DistanceScale(scale) : 1.0f;
		}

		float FalloffForWeather(std::uint32_t current) const
		{
			return current && current == weather && !cell ? FalloffScale(falloff) : 1.0f;
		}
	};

	// Track the power separately. The sky may have refreshed just the distances or
	// just the exponent. Never compound a previous frame's change in either case.
	struct Falloff
	{
		void Restore(const void* sky, float& power)
		{
			if (owner && owner == sky && power == applied)
				power = original;
			owner = nullptr;
		}

		void Apply(const void* sky, float& power, float scale)
		{
			scale = FalloffScale(scale);
			if (!sky || scale == 1.f || !(power > 0.f) || !std::isfinite(power * scale))
				return;
			owner = sky;
			original = power;
			power = applied = power * scale;
		}

	private:
		const void* owner = nullptr;
		float original{}, applied{};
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
