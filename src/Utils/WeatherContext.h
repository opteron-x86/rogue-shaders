#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

namespace WeatherContext
{
	using Id = std::uint32_t;

	struct Blend
	{
		Id currentWeatherId = 0;
		Id previousWeatherId = 0;
		float lerp = 0.f;
	};

	// Retain IDs, never pointers. Skyrim can release the outgoing form before finishing a blend.
	struct History
	{
		Id previous = 0;

		Blend Observe(Id current, Id outgoing, float fraction)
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
			return previous == current ? Blend{ current, 0, 1.f } : Blend{ current, previous, progress };
		}
	};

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

	/// RGB is a linear sRGB irradiance multiplier, including time of day and cloud attenuation.
	/// Only authored daylight emitters consume this value. It is never a room-wide ambient term.
	struct Daylight
	{
		float r = 0.f, g = 0.f, b = 0.f;
		float day = 0.f;
		bool valid = false;
		bool retained = false;
		/// Weather alone. Stock sunlight emittance already accounts for the time of day.
		float transmissionR = 1.f, transmissionG = 1.f, transmissionB = 1.f;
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
	/// The exposure meter can read the synced sun without polling the wetness simulation.
	const Sun& GetSun();
	const Daylight& GetDaylight();
	/// Invalidate retained exterior conditions across new games and save loads, including same-cell loads.
	void ClearDaylight();
	bool LightningActive();
	/// Sample optical signals on demand, after weather lighting and wetness have updated.
	const Optics& GetOptics();
	void Reset();
}
