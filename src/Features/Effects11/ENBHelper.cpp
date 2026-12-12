#include "ENBHelper.h"

#include "Globals.h"
#include "Utils/WeatherContext.h"

// ENB Helper functionality
// Based on ENBHelperSE by aers (https://github.com/xSyphel/ENBHelperSE)
// Original code licensed under MIT License - Copyright (c) 2021 aers

namespace ENBHelper
{
	namespace
	{
		WeatherInfo cachedWeather;
		LocationInfo cachedLocation;
		TimeInfo cachedTime;

		int32_t GetClassification(std::uint8_t flags)
		{
			using Flags = RE::TESWeather::WeatherDataFlag;
			if (flags & static_cast<std::uint8_t>(Flags::kPleasant))
				return 0;
			if (flags & static_cast<std::uint8_t>(Flags::kCloudy))
				return 1;
			if (flags & static_cast<std::uint8_t>(Flags::kRainy))
				return 2;
			if (flags & static_cast<std::uint8_t>(Flags::kSnow))
				return 3;
			return -1;
		}
	}

	void Update()
	{
		const auto& scene = WeatherContext::Get();
		cachedWeather.currentWeatherFormID = scene.weather.currentWeatherId;
		cachedWeather.outgoingWeatherFormID = scene.weather.previousWeatherId;
		cachedWeather.weatherTransition = scene.weather.lerp;
		cachedWeather.currentClassification = GetClassification(scene.currentFlags);
		cachedWeather.outgoingClassification = GetClassification(scene.previousFlags);
		cachedTime.skyMode = scene.skyMode;
		cachedTime.gameHour = scene.hour;
		const auto* calendar = globals::game::calendar;
		cachedTime.dayOfYear = calendar ? calendar->GetDay() + (calendar->GetMonth() - 1) * 30.0f : 0.0f;
		cachedLocation.locationFormID = scene.location;
		cachedLocation.isInterior = scene.interiorCell;
		cachedLocation.worldSpaceFormID = scene.interiorCell ? 0 : scene.worldspace;
	}
}
