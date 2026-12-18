#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace WeatherContext
{
	using Id = std::uint32_t;

	/// Engine weather endpoints with eased and linear progress toward the current weather.
	struct Blend
	{
		Id currentWeatherId = 0;
		Id previousWeatherId = 0;
		float lerp = 0.f;
		float rawLerp = 1.f;
	};

	/// Retain IDs, never pointers. Skyrim can release the outgoing form before finishing a blend.
	struct History
	{
		Id previous = 0;

		/// Fall back to eased progress when the engine's linear fraction is unavailable.
		Blend Observe(Id current, Id outgoing, float fraction, float rawFraction = std::numeric_limits<float>::quiet_NaN())
		{
			if (!current) {
				previous = 0;
				return {};
			}
			const float progress = std::isfinite(fraction) ? std::clamp(fraction, 0.f, 1.f) : 1.f;
			if (progress >= 1.f || outgoing == current) {
				previous = current;
				return { current, 0, 1.f };
			}
			if (outgoing)
				previous = outgoing;
			if (previous == current)
				return { current, 0, 1.f };
			const float raw = std::isfinite(rawFraction) ? std::clamp(rawFraction, 0.f, 1.f) : progress;
			return { current, previous, progress, previous ? raw : 1.f };
		}
	};

	/// Per-frame weather and player location shared by scene and lighting consumers.
	struct Snapshot
	{
		Blend weather;
		Id cell = 0;
		Id worldspace = 0;
		Id location = 0;
		Id cellWorldspace = 0;  // Effects 11's location table uses the parent cell.
		Id cellLocation = 0;
		float hour = 12.f;
		float sunGlare = 1.f;
		std::uint32_t skyMode = 0;
		std::uint8_t currentFlags = 0;
		std::uint8_t previousFlags = 0;
		bool interior = false;
		bool interiorCell = false;
		bool skyLitCell = false;
		bool fullSky = false;
		Id region = 0;
		/// Player world Z in Skyrim game units.
		float worldZ = 0.f;
		/// Exterior world Z minus Physical Sky's sea level in game units. Zero indoors where Z is cell-local.
		/// Without Physical Sky, exterior altitude equals worldZ.
		float altitude = 0.f;
	};

	/// Weather properties that can transition independently.
	enum class Channel : std::uint8_t
	{
		Clouds = 0,
		Wind,
		Atmosphere,
		Fog,
		Lighting,
		Exposure,
		Precipitation,
		Wetness,
		Lightning,
		Count
	};

	inline constexpr std::size_t kChannelCount = static_cast<std::size_t>(Channel::Count);
	inline constexpr std::array<std::string_view, kChannelCount> kChannelNames = {
		"clouds", "wind", "atmosphere", "fog", "lighting",
		"exposure", "precipitation", "wetness", "lightning"
	};

	/// Match an exact lowercase channel name from a preset.
	constexpr std::optional<Channel> ParseChannel(std::string_view name)
	{
		for (std::size_t i = 0; i < kChannelCount; ++i)
			if (kChannelNames[i] == name)
				return static_cast<Channel>(i);
		return std::nullopt;
	}

	/// Resolved weather owns its names so a preset reload cannot invalidate them.
	struct State
	{
		std::string currentFamily;
		std::string previousFamily;
		std::string activeBiome;
		bool valid = false;
		bool usedFallback = false;
		bool previousUsedFallback = false;
		std::array<float, kChannelCount> channelWeights = [] {
			std::array<float, kChannelCount> weights{};
			weights.fill(1.f);
			return weights;
		}();
		float altitudeMeters = 0.f;

		/// Clamp blend weights and preserve finite altitudes, including those below sea level.
		void Sanitize()
		{
			for (auto& weight : channelWeights)
				weight = std::isfinite(weight) ? std::clamp(weight, 0.f, 1.f) : 1.f;
			if (!std::isfinite(altitudeMeters))
				altitudeMeters = 0.f;
		}
	};

	/// Filter each end independently. A missing indoor endpoint denotes the Interior Only layer.
	template <class IsWindowWeather>
	Blend ForScene(const Snapshot& scene, IsWindowWeather isWindowWeather)
	{
		auto blend = scene.weather;
		if (scene.interior && !scene.skyLitCell)
			return {};
		if (blend.currentWeatherId && isWindowWeather(blend.currentWeatherId) != scene.interior)
			blend.currentWeatherId = 0;
		if (blend.previousWeatherId && isWindowWeather(blend.previousWeatherId) != scene.interior)
			blend.previousWeatherId = 0;
		return blend.currentWeatherId || blend.previousWeatherId ? blend : Blend{};
	}

	struct Sun
	{
		float x = 0.f, y = 0.f, z = 0.f;
		float visibility = 0.f;
		bool valid = false;
	};

	struct Optics
	{
		float rain = 0.f;
		float wetness = 0.f;
		std::optional<float> sunAltitudeDegrees;
		bool lightning = false;
	};

	/// Render thread only. Scene Manager and the two post-processing backends share one observation.
	const Snapshot& Get();
	/// Publish resolved weather on the render thread.
	void PublishState(State state);
	/// Last published weather with live altitude, invalid until first publication after reset.
	const State& GetState();
	/// The exposure meter can read the synced sun without polling the wetness simulation.
	const Sun& GetSun();
	/// Invalidate render-thread observations on the next frame after a new game or save load.
	void RequestReset();
	bool LightningActive();
	/// Sample optical signals on demand, after weather lighting and wetness have updated.
	const Optics& GetOptics();
	/// Clear render-thread weather observations.
	void Reset();
}
