#pragma once

#include "LightSaturation.h"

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

	struct Atmosphere
	{
		float clarity = 1.f;
		float distanceFog = 1.f;
		float sunScattering = 1.f;
		float fogColorSaturation = 1.f;
		float weatherIntensity = 1.f;

		void Sanitize()
		{
			const auto limit = [](float value, float low, float high) {
				return std::isfinite(value) ? std::clamp(value, low, high) : 1.f;
			};
			clarity = limit(clarity, 0.5f, 1.75f);
			distanceFog = limit(distanceFog, 0.67f, 1.6f);
			sunScattering = limit(sunScattering, 0.f, 2.f);
			fogColorSaturation = LightSaturation::Clamp(fogColorSaturation);
			weatherIntensity = limit(weatherIntensity, 0.f, 2.f);
		}
	};

	inline constexpr Atmosphere ClearAir{ 1.28f, 0.85f, 0.69f, 0.78f, 1.f };

	struct Exterior
	{
		float distance, falloff, rays;
	};

	// The scene has already mixed time of day and weather. Use that distance
	// to recognize mist even in custom weathers without precipitation flags.
	inline Exterior Resolve(Atmosphere controls, Exterior scene, float precipitation)
	{
		controls.Sanitize();
		const float distance = DistanceScale(scene.distance);
		const float mist = std::clamp((1.f - distance) / 0.18f, 0.f, 1.f);
		const float weight = std::max(mist, std::clamp(precipitation, 0.f, 1.f));
		const float intensity = (controls.weatherIntensity - 1.f) * weight;
		// Keep some visibility loss in storms, but always allow manual tuning.
		const float influence = 1.f - 0.7f * weight * std::min(1.f, controls.weatherIntensity);
		return {
			DistanceScale(distance * (1.f - 0.18f * intensity) / std::lerp(1.f, controls.distanceFog, influence)),
			FalloffScale(scene.falloff * (1.f - 0.25f * intensity) * std::lerp(1.f, controls.clarity, influence)),
			scene.rays * controls.sunScattering
		};
	}

	// The render and sky threads exchange one 16-byte sample. Only one ID is
	// applicable at a time. Color precision matches the UI's three decimals.
	struct Sample
	{
		std::uint32_t target = 0;
		float scale = 1.0f;
		float falloff = 1.0f;
		std::uint16_t saturation = 1000;
		bool interior = false;

		Sample() = default;
		Sample(std::uint32_t weather, float distance, float power = 1.f, std::uint32_t cell = 0, float tint = 1.f) :
			target(cell ? cell : weather), scale(distance), falloff(power),
			saturation(static_cast<std::uint16_t>(LightSaturation::Clamp(tint) * 1000.f + 0.5f)), interior(cell != 0)
		{}

		bool MatchesRoom(std::uint32_t current) const
		{
			return current && current == target && interior;
		}

		bool MatchesWeather(std::uint32_t current) const
		{
			return current && current == target && !interior;
		}

		float ForWeather(std::uint32_t current) const
		{
			return MatchesWeather(current) ? DistanceScale(scale) : 1.0f;
		}

		float FalloffForWeather(std::uint32_t current) const
		{
			return MatchesWeather(current) ? FalloffScale(falloff) : 1.0f;
		}

		float SaturationForWeather(std::uint32_t current) const
		{
			return MatchesWeather(current) ? saturation / 1000.f : 1.f;
		}
	};
	static_assert(sizeof(Sample) == 16);

	template <typename Color>
	struct Tint
	{
		void Restore(const void* sky, Color& color)
		{
			if (owner && owner == sky && color.red == applied.red && color.green == applied.green && color.blue == applied.blue)
				color = original;
			owner = nullptr;
		}

		void Apply(const void* sky, Color& color, float saturation)
		{
			if (!sky || saturation == 1.f)
				return;
			owner = sky;
			original = color;
			color = applied = LightSaturation::Apply(color, saturation, false);
		}

	private:
		const void* owner = nullptr;
		Color original{}, applied{};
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
