#pragma once

#include "WeatherContext.h"

#include <array>
#include <limits>

namespace WeatherContext::Native
{
	using Tint = std::array<float, 3>;

	struct SolarHours
	{
		float nightEnd = 5.5f;
		float dayStart = 8.f;
		float dayEnd = 18.f;
		float nightStart = 21.f;

		bool IsValid() const
		{
			return nightEnd >= 0.f && nightEnd < dayStart && dayStart <= dayEnd &&
			       dayEnd < nightStart && nightStart <= 24.f;
		}
	};

	inline Tint Mix(const Tint& a, const Tint& b, float fraction)
	{
		return { std::lerp(a[0], b[0], fraction), std::lerp(a[1], b[1], fraction), std::lerp(a[2], b[2], fraction) };
	}

	// Optional weather mods may have no family. Use their precipitation flags only for window light.
	inline Tint DefaultTint(std::uint8_t flags)
	{
		if (flags & 0x04)  // Rain
			return { 0.35f, 0.44f, 0.54f };
		if (flags & 0x08)  // Snow
			return { 0.64f, 0.76f, 0.87f };
		if (flags & 0x02)  // Cloud
			return { 0.57f, 0.66f, 0.75f };
		return { 0.95f, 0.99f, 1.f };
	}

	inline float Smooth(float x)
	{
		x = std::clamp(x, 0.f, 1.f);
		return x * x * (3.f - 2.f * x);
	}

	/// Interior skies often contain an FX weather. Remember IDs and flags, never
	/// the form pointers or a preset's tint. A preset can change while indoors.
	struct WindowSky
	{
		Blend weather;
		std::uint8_t currentFlags = 0;
		std::uint8_t previousFlags = 0;
		/// Retain zenith transmission so the current hour alone controls the solar tint and ramp.
		std::optional<Tint> zenithTransmittance = std::nullopt;
	};

	struct Conditions
	{
		static constexpr Tint neutral{ 0.81f, 0.86f, 0.93f };
		WindowSky outside;
		SolarHours hours;
		float lastExteriorTime = std::numeric_limits<float>::quiet_NaN();

		void Observe(WindowSky sky, SolarHours climate, float time)
		{
			outside = sky;
			hours = climate.IsValid() ? climate : SolarHours{};
			lastExteriorTime = time;
		}

		using Lookup = std::optional<Tint> (*)(Id);

		Daylight Evaluate(float hour, float time, bool exterior, Lookup lookup = nullptr) const
		{
			if (!std::isfinite(hour))
				return {};
			const float age = time - lastExteriorTime;
			// On a long wait indoors, ease toward an ordinary sky instead of keeping a storm forever.
			const float keep = exterior                         ? 1.f :
			                   std::isfinite(age) && age >= 0.f ? 1.f - Smooth((age - 1.f) / 3.f) :
			                                                      0.f;
			Tint light = neutral;
			if (keep > 0.f && outside.weather.currentWeatherId) {
				const auto fromPack = [lookup](Id id, std::uint8_t flags) {
					if (lookup) {
						if (const auto tint = lookup(id))
							return *tint;
					}
					return DefaultTint(flags);
				};
				auto tint = fromPack(outside.weather.currentWeatherId, outside.currentFlags);
				if (const auto prior = outside.weather.previousWeatherId)
					tint = Mix(fromPack(prior, outside.previousFlags), tint, outside.weather.lerp);
				if (outside.zenithTransmittance)
					for (std::size_t i = 0; i < tint.size(); ++i)
						tint[i] *= (*outside.zenithTransmittance)[i];
				light = Mix(neutral, tint, keep);
			}
			const auto morning = Smooth((hour - hours.nightEnd) / (hours.dayStart - hours.nightEnd));
			const auto evening = Smooth((hours.nightStart - hour) / (hours.nightStart - hours.dayEnd));
			const auto day = morning * evening;
			// A warm horizon and a dim, cool night. Keep the ramp continuous through midnight.
			const float horizon = 4.f * day * (1.f - day);
			const auto solar = Mix({ 0.021f, 0.036f, 0.069f }, { 1.f, 1.f, 1.f }, day);
			const auto tintAtHour = Mix(solar, { solar[0] * 1.23f, solar[1] * 0.82f, solar[2] * 0.63f }, horizon);
			return { tintAtHour[0] * light[0], tintAtHour[1] * light[1], tintAtHour[2] * light[2],
				day, true, !exterior && keep > 0.f, light[0], light[1], light[2] };
		}
	};
}
