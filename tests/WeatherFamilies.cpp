// Standalone C++20 tests. Optionally pass Weather/Families.json files to compile.
#include "CSEditor/SceneManager/WeatherFamilies.h"
#include "Utils/LightSaturation.h"
#include "Utils/SceneBlend.h"
#include "Utils/WeatherContext.h"
#include "Utils/WeatherFog.h"

#include <array>
#include <bitset>
#include <cassert>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <set>

namespace
{
	using namespace WeatherFamilies;
	constexpr std::array names{ "Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night" };

	void TestLightColor()
	{
		struct Color
		{
			float red, green, blue;
			bool operator==(const Color&) const = default;
		};
		assert(LightSaturation::Clamp(std::numeric_limits<float>::quiet_NaN()) == 1.f);
		assert(LightSaturation::Clamp(1.1f) == 1.f && LightSaturation::Clamp(-.1f) == 0.f);
		WeatherFog::Tint<Color> tint;
		int sky{};
		const Color unmodified{ 0.08f, 0.19f, 0.8f };
		Color fog = unmodified;
		for (int i = 0; i < 100; ++i) {
			tint.Restore(&sky, fog);
			assert(fog == unmodified);
			tint.Apply(&sky, fog, 0.78f);
			assert(fog == LightSaturation::Apply(unmodified, 0.78f, false));
		}
		fog.red = 0.2f;
		tint.Restore(&sky, fog);
		assert(fog.red == 0.2f);
		for (bool aces : { false, true }) {
			for (const auto rgb : { Color{ 9, 0, 0 }, Color{ 0, .1f, 0 }, Color{ 0, 0, 3 }, Color{ .08f, .19f, .8f } }) {
				assert(LightSaturation::Apply(rgb, 1.f, aces) == rgb);
				const auto gray = LightSaturation::Apply(rgb, 0.f, aces);
				assert(gray.red == gray.green && gray.green == gray.blue);
				for (int i = 0; i <= 1000; ++i) {
					const float sat = i / 1000.f;
					const auto tinted = LightSaturation::Apply(rgb, sat, aces);
					assert(std::abs(LightSaturation::Apply(tinted, 0.f, aces).red - gray.red) < 1.e-6f);
					assert(std::abs((tinted.red - tinted.blue) - sat * (rgb.red - rgb.blue)) < 2.e-6f);
				}
			}
		}
	}

	void TestFogCurve()
	{
		const WeatherFog::Exterior clear{ 1.06f, 1.72f, 0.0795f };
		const WeatherFog::Exterior storm{ 0.81f, 1.1f, 0.05f };
		for (auto scene : { clear, storm }) {
			for (float weather : { 0.f, 0.5f, 1.f }) {
				const auto same = WeatherFog::Resolve({}, scene, weather);
				assert(same.distance == scene.distance && same.falloff == scene.falloff && same.rays == scene.rays);
			}
		}
		const auto tuned = WeatherFog::Resolve(WeatherFog::ClearAir, clear, 0.f);
		assert(std::abs(tuned.distance - 1.25f) < 0.005f && std::abs(tuned.falloff - 2.2f) < 0.005f);
		assert(std::abs(tuned.rays - 0.055f) < 0.001f);
		const auto mist = WeatherFog::Resolve(WeatherFog::ClearAir, storm, 0.f);
		assert(mist.distance > storm.distance && mist.distance < 1.f);
		auto controls = WeatherFog::ClearAir;
		controls.weatherIntensity = 2.f;
		assert(WeatherFog::Resolve(controls, clear, 0.f).distance == tuned.distance);
		const auto rain = WeatherFog::Resolve(controls, clear, 1.f);
		const auto blend = WeatherFog::Resolve(controls, clear, 0.5f);
		assert(rain.distance < blend.distance && blend.distance < tuned.distance);
		controls.clarity = std::numeric_limits<float>::quiet_NaN();
		controls.distanceFog = 0.f;
		controls.sunScattering = -1.f;
		controls.Sanitize();
		assert(controls.clarity == 1.f && controls.distanceFog == 0.67f && controls.sunScattering == 0.f);
		const WeatherFog::Sample tinted{ 0x81A, 1.f, 1.f, 0, 0.78f };
		assert(tinted.SaturationForWeather(0x81A) == 0.78f && tinted.SaturationForWeather(0x81B) == 1.f);
		const WeatherFog::Sample sample{ 0x81A, 1.06f, 1.7f };
		const WeatherFog::Sample inn{ 0, 1.09f, 1.6f, 0x1234 };
		static_assert(sizeof(WeatherFog::Sample) == 16);
		assert(inn.MatchesRoom(0x1234) && !inn.MatchesRoom(0x3210));
		assert(!inn.MatchesRoom(0) && !sample.MatchesRoom(0x81A));
		assert(inn.ForWeather(0x1234) == 1.f && inn.FalloffForWeather(0) == 1.f);
		assert(sample.FalloffForWeather(0x81A) == 1.7f);
		assert(sample.FalloffForWeather(0xC8220) == 1.f && sample.FalloffForWeather(0) == 1.f);
		assert(WeatherFog::FalloffScale(std::numeric_limits<float>::infinity()) == 1.f);
		assert(WeatherFog::FalloffScale(100.f) == 3.f && WeatherFog::FalloffScale(-1.f) == 0.5f);
		int sky{}, other{};
		float power = 0.5f;
		WeatherFog::Falloff curve;
		for (int frame = 0; frame < 10000; ++frame) {
			curve.Restore(&sky, power);
			assert(power == 0.5f);
			curve.Apply(&sky, power, sample.falloff);
			assert(power == 0.85f);
		}
		// A new game value supersedes the one applied last frame.
		power = 1.2f;
		curve.Restore(&sky, power);
		assert(power == 1.2f);
		curve.Apply(&sky, power, 2.f);
		curve.Restore(&other, power);
		assert(power == 2.4f);
		power = 0;
		curve.Apply(&sky, power, 2.f);
		assert(power == 0);
	}

	void TestFog()
	{
		constexpr Id clear = 123, storm = 456;
		const WeatherFog::Sample sample{ storm, 0.9f };
		assert(sample.ForWeather(clear) == 1.0f && sample.ForWeather(0) == 1.0f);
		assert(WeatherFog::Sample{}.ForWeather(storm) == 1.0f);
		assert(WeatherFog::DistanceScale(-1.f) == 0.5f && WeatherFog::DistanceScale(9.f) == 1.5f);
		assert(WeatherFog::DistanceScale(std::numeric_limits<float>::quiet_NaN()) == 1.f);
		WeatherFog::Distances fog;
		int sky{}, other{};
		float start = -100.f, end = 6000.f;
		for (int i = 0; i < 10000; ++i) {
			fog.Restore(&sky, start, end);
			assert(start == -100.f && end == 6000.f);
			fog.Apply(&sky, start, end, sample.ForWeather(storm));
			assert(start == -90.f && end == 5400.f);
		}
		// The scale goes neutral when entering a room or switching weather.
		fog.Restore(&sky, start, end);
		fog.Apply(&sky, start, end, sample.ForWeather(clear));
		assert(start == -100.f && end == 6000.f);
		fog.Apply(&sky, start, end, 0.5f);
		end = 4000.f;
		fog.Restore(&sky, start, end);
		assert(start == -50.f && end == 4000.f);
		fog.Apply(&sky, start, end, 0.5f);
		fog.Restore(&other, start, end);
		assert(start == -25.f && end == 2000.f);
		start = 2500.f;
		fog.Apply(&sky, start, end, 0.5f);
		assert(start == 2500.f && end == 2000.f);
		end = std::numeric_limits<float>::max();
		fog.Apply(&sky, start, end, 1.5f);
		assert(start == 2500.f && std::isfinite(end));
	}

	void TestModePrecedence()
	{
		enum Source
		{
			Overwrite,
			User
		};
		enum Period
		{
			Day,
			Night,
			Flat
		};
		struct Entry
		{
			Source source;
			Period period;
		};
		std::vector<Entry> entries{ { Overwrite, Day }, { Overwrite, Night } };
		assert(InferPeriodMode(entries, Overwrite, Flat) == true);
		assert(!InferPeriodMode(entries, User, Flat).has_value());
		entries.push_back({ User, Flat });
		assert(InferPeriodMode(entries, User, Flat) == false);
		assert(InferPeriodMode(entries, Overwrite, Flat) == true);
		entries = { { Overwrite, Flat }, { User, Day }, { User, Night } };
		assert(InferPeriodMode(entries, User, Flat) == true);
		assert(InferPeriodMode(entries, Overwrite, Flat) == false);
	}

	void TestPeriodicFamilyDefaults()
	{
		enum Source
		{
			Overwrite,
			User
		};
		enum Period
		{
			Dawn,
			Sunrise,
			Day,
			Sunset,
			Dusk,
			Night,
			Count
		};
		struct Entry
		{
			Source source;
			Period period;
			std::string_view sourcePath;
			std::string_view key;
			Json value;
		};
		constexpr std::string_view family = "Families.json", exact = "Weather/SPID/clouds.json";
		const auto cirrus = Json::parse(R"({"states":[{"value":{"cover":0.6},"weight":1.0}]})");
		std::vector<Entry> entries{
			{ Overwrite, Count, exact, "cloudLayer", cirrus },
			{ Overwrite, Count, exact, "cloudMap", 0.6f },
			{ Overwrite, Count, family, "fog", 0.0018f },
			{ Overwrite, Dawn, family, "fog", 0.00297f },
			{ Overwrite, Day, family, "fog", 0.0018f },
			{ Overwrite, Day, family, "cloudMap", 0.1f },
		};
		const auto collect = [&](bool periodic, bool v3, bool overwriteOnly = false) {
			std::map<std::string_view, std::array<Json, Count>> slots;
			ForEachPeriodEntry(entries, periodic, v3 ? &family : nullptr, [&](const Entry& entry, int first, int last) {
				if (overwriteOnly && entry.source != Overwrite)
					return;
				for (int i = first; i < last; ++i)
					slots[entry.key][i] = entry.value;
			});
			return slots;
		};
		// Discovery chooses the mode before appending the family entries.
		const std::vector<Entry> exactEntries(entries.begin(), entries.begin() + 2);
		assert(FamilyPeriodMode(exactEntries, false, true, true, false));  // Copied flat seed
		assert(!FamilyPeriodMode(exactEntries, false, true, true, true));  // Exported off switch
		assert(FamilyPeriodMode(exactEntries, true, true, true, true));
		assert(FamilyPeriodMode(exactEntries, std::nullopt, true, true, true));
		for (auto metadata : { std::optional<bool>{}, std::optional{ false } }) {
			const bool periodic = FamilyPeriodMode(exactEntries, metadata, true, true);
			assert(periodic && !FamilyPeriodMode(exactEntries, metadata, true, false));
			assert(!FamilyPeriodMode(exactEntries, metadata, false, true));
			const auto slots = collect(periodic, true);
			const auto& fog = slots.at("fog");
			assert(fog[Dawn] == 0.00297f && fog[Day] == 0.0018f && fog[Night].is_null());
			assert(std::abs(SceneBlend::Interpolate(fog[Dawn], fog[Day], 0.5f).get<float>() - 0.002385f) < 1e-8f);
			for (int i = 0; i < Count; ++i) {
				assert(slots.at("cloudLayer")[i] == cirrus);
				assert(slots.at("cloudMap")[i] == 0.6f);
			}
			assert(entries.size() == 6);
		}
		assert(collect(true, false).at("cloudMap")[Day] == 0.1f);
		entries.push_back({ Overwrite, Day, exact, "cloudMap", 0.4f });
		assert(collect(true, true).at("cloudMap")[Day] == 0.4f);
		entries.push_back({ User, Day, {}, "cloudMap", 0.8f });
		entries.push_back({ User, Dawn, {}, "cloudMap", nullptr });  // Tombstone
		const auto edited = collect(true, true).at("cloudMap");
		assert(edited[Day] == 0.8f && edited[Dawn].is_null() && edited[Night] == 0.6f);
		// Revert sees the exact periodic value at Day and the inherited flat seed at Dawn.
		const auto inherited = collect(true, true, true).at("cloudMap");
		assert(inherited[Day] == 0.4f && inherited[Dawn] == 0.6f);
		assert(collect(true, false, true).at("cloudMap")[Dawn].is_null());
		const auto flat = collect(false, true);
		assert(flat.at("cloudMap")[Day] == 0.6f && flat.at("fog")[Dawn] == 0.0018f);
		entries.push_back({ User, Count, {}, "cloudMap", 0.9f });
		assert(collect(false, true).at("cloudMap")[Day] == 0.9f);
		assert(collect(true, true).at("cloudMap")[Day] == 0.8f);
	}

	void TestFallbackOverlay()
	{
		enum Source
		{
			Overwrite,
			User
		};
		enum Period
		{
			Sunset = 3,
			Count = 6
		};
		struct Entry
		{
			Source source;
			Period period;
			std::string_view sourcePath;
			std::string_view key;
			Json value;
			bool paused = false;
			bool deleted = false;
		};
		struct Values : std::array<std::optional<Json>, Count>
		{
			std::bitset<Count> user;
		};
		using Map = std::map<std::string_view, Values>;
		Map fallback;
		for (int slot = 0; slot < Count; ++slot) {
			fallback["fog"][slot] = 0.1f * slot;
			fallback["wind"][slot] = 2.f;
			fallback["rain"][slot] = 0.5f;
			fallback["haze"][slot] = 0.4f;
		}
		constexpr std::string_view family = "Families.json";
		std::vector<Entry> entries{
			{ User, Sunset, {}, "fog", 0.9f },
			{ User, Sunset, {}, "wind", 4.f, true },
			{ Overwrite, Count, "clouds.json", "clouds", 0.6f },
			{ User, Sunset, {}, "rain", 0.f, false, true },
		};
		PeriodValueCache<Map> cache;
		int builds = 0;
		const auto overlay = [&](const Map* profile, int revision, bool periodic) -> const Map& {
			return cache.Get(revision, profile, [&](Map& values) {
				++builds;
				OverlayPeriodValues(entries, periodic, profile ? &family : nullptr, values, &Entry::key, &Entry::value);
			});
		};
		const auto& values = overlay(&fallback, 1, true);
		for (int slot = 0; slot < Count; ++slot) {
			assert(values.at("fog")[slot] == (slot == Sunset ? 0.9f : 0.1f * slot));
			assert(values.at("fog").user[slot] == (slot == Sunset));
			assert(values.at("wind")[slot] == 2.f && !values.at("wind").user[slot]);
			assert(values.at("haze")[slot] == 0.4f);
			assert(values.at("clouds")[slot] == 0.6f && !values.at("clouds").user[slot]);
			assert(values.at("rain")[slot].has_value() == (slot != Sunset));
			assert(!values.at("rain").user[slot]);
		}
		assert(!fallback.contains("clouds") && fallback.at("rain")[Sunset] == 0.5f);
		overlay(&fallback, 1, true);
		assert(builds == 1);
		// Same form and revision, but no exterior profile, then a different flag class.
		assert(!overlay(nullptr, 1, true).contains("haze"));
		Map snow = fallback;
		snow.at("haze")[Sunset] = 0.8f;
		assert(overlay(&snow, 1, true).at("haze")[Sunset] == 0.8f);
		assert(overlay(&fallback, 1, true).at("haze")[Sunset] == 0.4f);
		entries.push_back({ User, Count, {}, "wind", 3.f });
		const auto& flat = overlay(&fallback, 2, false);
		assert(flat.at("wind").user.all() && flat.at("wind")[Sunset] == 3.f);
		assert(flat.at("fog")[Sunset] == fallback.at("fog")[Sunset]);
		assert(flat.at("rain")[Sunset] == 0.5f);
	}

	void TestHistory()
	{
		constexpr Id clear = 0x02000800, snow = 0x03000800;
		WeatherContext::History history;
		assert(history.Observe(clear, 0, 1.f).previousWeatherId == 0);
		assert(history.Observe(snow, 0, 0.1f).previousWeatherId == clear);
		auto blend = history.Observe(snow, clear, 0.45f);
		assert(blend.previousWeatherId == clear && blend.currentWeatherId == snow && blend.lerp == 0.45f);
		blend = history.Observe(snow, 0, 0.9f);
		assert(blend.previousWeatherId == clear && blend.lerp == 0.9f);
		assert(history.Observe(snow, clear, 1.01f).previousWeatherId == 0);
		assert(history.Observe(snow, snow, 0.2f).lerp == 1.f);
		assert(history.Observe(clear, snow, -1.f).lerp == 0.f);
		assert(history.Observe(clear, snow, std::numeric_limits<float>::quiet_NaN()).lerp == 1.f);
		assert(history.Observe(0, snow, 0.5f).currentWeatherId == 0);
		assert(history.Observe(clear, 0, 0.4f).previousWeatherId == 0);
	}

	void TestInteriors()
	{
		constexpr Id outside = 0x040009BD, window = 0xFE0019BD, unrelated = 0xFE0029BD;
		WeatherContext::Snapshot scene;
		const auto resolve = [&] { return WeatherContext::ForScene(scene, [](Id id) { return id == window; }); };
		scene.weather = { outside, 0, 1.f };
		assert(resolve().currentWeatherId == outside);
		scene.interior = true;
		assert(resolve().currentWeatherId == 0);
		scene.weather = { window, outside, 0.6f };
		assert(resolve().currentWeatherId == 0 && resolve().lerp == 0.f);
		scene.skyLitCell = true;
		assert(resolve().currentWeatherId == window && resolve().previousWeatherId == 0 && resolve().lerp == 0.6f);
		scene.weather = { unrelated, window, 0.25f };
		assert(resolve().currentWeatherId == 0 && resolve().previousWeatherId == window && resolve().lerp == 0.25f);
		scene.weather = { unrelated, outside, 0.5f };
		assert(resolve().currentWeatherId == 0 && resolve().previousWeatherId == 0 && resolve().lerp == 0.f);
		scene.interior = false;
		scene.weather = { outside, window, 0.4f };
		assert(resolve().currentWeatherId == outside && resolve().previousWeatherId == 0);
	}

	void TestWeatherMath()
	{
		assert(!ClassifyWeatherFlags(0) && !ClassifyWeatherFlags(0x30));
		assert(ClassifyWeatherFlags(0x31) == FallbackClass::Pleasant);
		assert(ClassifyWeatherFlags(3) == FallbackClass::Cloudy);
		assert(ClassifyWeatherFlags(7) == FallbackClass::Rainy);
		assert(ClassifyWeatherFlags(15) == FallbackClass::Snow);

		const ChannelWindow window{ 0.25f, 0.75f };
		assert(EvaluateChannelProgress(window, 0.f) == 0.f);
		assert(EvaluateChannelProgress(window, 0.25f) == 0.f);
		assert(EvaluateChannelProgress(window, 0.375f) == 0.25f);
		assert(EvaluateChannelProgress(window, 0.75f) == 1.f);
		assert(EvaluateChannelProgress(window, 1.f) == 1.f);
		assert(EvaluateChannelProgress({ 0.5f, 0.5f }, 0.49f) == 0.f);
		assert(EvaluateChannelProgress({ 0.5f, 0.5f }, 0.5f) == 1.f);
		assert(IsRisingTransition(1, 2, 3.f, 1.f));
		assert(!IsRisingTransition(2, 1, 1.f, 3.f));
		assert(!IsRisingTransition(1, 1, 3.f, 1.f));
		assert(!IsRisingTransition({}, 2, 3.f, 1.f));
		assert(IsRisingTransition(1, {}, 2.f, 2.f));
		assert(IsRisingTransition({}, {}, {}, 0.f));

		assert(QuantizeAltitude(110.f, 100.f, 20.f, false) == 110.f);
		assert(QuantizeAltitude(110.f, 100.f, 0.f, true) == 110.f);
		assert(QuantizeAltitude(119.f, 100.f, 20.f, true) == 100.f);
		assert(QuantizeAltitude(120.f, 100.f, 20.f, true) == 120.f);
		assert(QuantizeAltitude(81.f, 100.f, 20.f, true) == 100.f);
		assert(QuantizeAltitude(80.f, 100.f, 20.f, true) == 80.f);
		const auto nan = std::numeric_limits<float>::quiet_NaN();
		assert(QuantizeAltitude(nan, 100.f, 20.f, false) == 0.f);
		assert(QuantizeAltitude(nan, 100.f, 20.f, true) == 100.f);
		assert(QuantizeAltitude(nan, nan, 20.f, true) == 0.f);
		assert(QuantizeAltitude(10.f, nan, 20.f, true) == 10.f);
		assert(ComputeAltitudeFactor(-200.f, -100.f, 400.f) == 0.f);
		assert(ComputeAltitudeFactor(100.f, -100.f, 400.f) == 0.5f);
		assert(ComputeAltitudeFactor(400.f, -100.f, 400.f) == 1.f);
		assert(ComputeAltitudeFactor(100.f, 0.f, 0.f) == 0.f);
		assert(ComputeAltitudeFactor(100.f, 0.f, std::numeric_limits<float>::quiet_NaN()) == 0.f);

		const auto midway = BlendModifier({}, { 3.f, -2.f }, 0.5f);
		assert(midway.mul == 2.f && midway.add == -1.f);
		assert(ApplyModifier(4.f, midway) == 7.f);
		assert(ApplyModifier(4.f, {}) == 4.f);
	}

	void TestV3()
	{
		const auto doc = Json::parse(R"({
			"version": 3,
			"channels": {
				"sky": {"prefixes": [["PhysicalSky"]]},
				"clouds": {"prefixes": [["PhysicalSky", "cloudLayer"]]},
				"front": {"rise": [0.1, 0.5], "fall": [0.5, 0.9]}
			},
			"controls": {
				"Haze": {"kind": "opacAerosol", "channel": "front"},
				"Cloud": {"path": ["PhysicalSky", "cloudLayer", "low", "densityScale"], "channel": "front"},
				"Sway": ["TreeWind", "Amplitude"]
			},
			"fallbacks": {"rainy": "Storm", "snow": "Storm"},
			"biomes": {"Coast": {
				"regions": ["shore", "optional"],
				"mods": {"Sway": {"mul": 2, "add": 1}, "Haze": {"mul": 0.5}}
			}},
			"altitude": {
				"seaLevel": -500, "range": 10000, "deadband": 125,
				"mods": {"Sway": {"addAtTop": 2}, "Haze": {"mulAtTop": 0.25}}
			},
			"families": {"Storm": {
				"severity": 4, "forms": {"rain": "indoor"}, "windowTransmission": [1, 1, 1],
				"exterior": {
					"base": {"Haze": {"type": "maritime_clean", "loading": 2, "humidity": 85}, "Cloud": 1, "Sway": 10},
					"Day": {"Haze": {"type": "continental_clean"}},
					"Night": {"Sway": 5}
				},
				"window": {"base": {"Haze": {"type": "urban"}}}
			}}
		})");
		const auto loaded = [](const std::string&) { return true; };
		const auto weather = [](const std::string& key) { return key == "rain" ? 1u : 2u; };
		const auto region = [](const std::string& key) { return key == "optional" ? 0u : 42u; };
		std::vector<AerosolSpec> seen;
		const auto evaluate = [&](const AerosolSpec& spec) {
			seen.push_back(spec);
			return AerosolOptics{ { spec.loading, 3.f, 4.f }, { 5.f, 6.f, spec.humidity }, 0.75f };
		};
		const auto compile = [&](const Json& data) { return Compile(data, names, loaded, weather, region, evaluate); };
		const auto plan = compile(doc);
		assert(seen.size() == 3 && seen[0].type == "maritime" && seen[1].type == "continental" && seen[2].type == "urban");
		assert(seen[1].loading == 1.f && seen[1].humidity == 50.f);
		assert(plan.controlSpecs.size() == 3 && plan.controls.size() == 9);
		assert(plan.controlSpecs.at("Haze").kind == ControlKind::OpacAerosol);
		assert(plan.controlSpecs.at("Sway").kind == ControlKind::Scalar);
		assert(plan.fallbacks[static_cast<std::size_t>(FallbackClass::Rainy)] == "Storm");
		assert(plan.fallbacks[static_cast<std::size_t>(FallbackClass::Snow)] == "Storm");
		assert(plan.fallbacks[static_cast<std::size_t>(FallbackClass::Pleasant)].empty());
		assert(plan.families.size() == 1);
		const auto& family = plan.families.front();
		assert(family.severity == 4 && family.targets.size() == 2 && family.windowTransmission);
		assert(family.window.base.size() == 7 && family.exterior.base.size() == 9);
		const auto& periods = family.exterior.periods;
		assert(periods.size() == names.size() && periods[0] == family.exterior.base);
		const auto docs = plan.Documents(family.exterior.base);
		assert(docs.size() == 2 && docs.at("TreeWind").at("Amplitude") == 10);
		const auto& sky = docs.at("PhysicalSky");
		assert(sky.at("_feature") == "PhysicalSky" && sky.at("cloudLayer").at("low").at("densityScale") == 1);
		assert(sky.at("aerosolScatter") == Json::parse(R"({"x":2,"y":3,"z":4})"));
		assert(sky.at("aerosolAbsorption") == Json::parse(R"({"x":5,"y":6,"z":85})"));
		assert(sky.at("aerosolPhaseG") == 0.75f);
		assert(periods[2].size() == 9 && plan.Documents(periods[2]).at("PhysicalSky").at("aerosolScatter").at("x") == 1);
		assert(periods[5].size() == 9 && plan.Documents(periods[5]).at("PhysicalSky") == sky);

		assert(plan.channels.at("front").rise.start == 0.1f && plan.channels.at("front").fall.end == 0.9f);
		assert(plan.addressChannels.size() == 8);
		assert(ResolveChannelForAddress(plan, { "PhysicalSky", "cloudLayer", "low", "densityScale" }) == "front");
		assert(ResolveChannelForAddress(plan, { "PhysicalSky", "cloudLayer", "low", "altitude" }) == "clouds");
		assert(ResolveChannelForAddress(plan, { "PhysicalSky", "trMix" }) == "sky");
		const Address sway{ "TreeWind", "Amplitude" };
		assert(!ResolveChannelForAddress(plan, sway));
		assert(plan.biomes.size() == 1 && plan.biomes[0].name == "Coast" && plan.biomes[0].regions == std::vector<Id>{ 42 });
		const auto& mods = plan.biomes[0].addressMods;
		const auto& altitude = plan.altitude;
		assert(altitude.enabled && altitude.seaLevel == -500 && altitude.range == 10000 && altitude.deadband == 125);
		assert(mods.size() == 7 && altitude.addressMods.size() == 7);
		assert(ApplyModifier(10, mods.at(sway)) == 21);
		assert(altitude.addressMods.at(sway).mulAtTop == 1 && altitude.addressMods.at(sway).addAtTop == 2);
		for (const auto* group : { "aerosolScatter", "aerosolAbsorption" }) {
			for (const auto* axis : { "x", "y", "z" }) {
				const Address address{ "PhysicalSky", group, axis };
				assert(plan.addressChannels.at(address) == "front");
				assert(mods.at(address).mul == 0.5f && altitude.addressMods.at(address).mulAtTop == 0.25f);
			}
		}
		const Address phase{ "PhysicalSky", "aerosolPhaseG" };
		assert(plan.addressChannels.at(phase) == "front" && !mods.contains(phase) && !altitude.addressMods.contains(phase));

		const auto invalid = [&](const char* pointer, const Json& value) {
			auto bad = doc;
			bad[Json::json_pointer(pointer)] = value;
			try {
				compile(bad);
			} catch (const std::invalid_argument&) {
				return;
			}
			assert(false && "Bad v3 manifest accepted");
		};
		invalid("/unexpected", true);
		invalid("/controls/Cloud/channel", "missing");
		invalid("/channels/front/rise", { 0.8, 0.2 });
		invalid("/channels/front/fall", { -0.1, 1 });
		invalid("/channels/front/rise", { 0, 1.01 });
		invalid("/channels/front/fall/1", std::numeric_limits<double>::quiet_NaN());
		invalid("/channels/sky/prefixes/0", Json::array());
		invalid("/channels/sky/prefixes/0/0", "_private");
		invalid("/channels/sky/prefixes/0/0", "A/B");
		invalid("/channels/front/prefixes", Json::array({ Address{ "PhysicalSky", "cloudLayer" } }));
		invalid("/families/Storm/severity", 1.5);
		invalid("/families/Storm/severity", std::numeric_limits<std::uint64_t>::max());
		invalid("/families/Storm/exterior/base/_opac0", 1);
		invalid("/families/Storm/exterior/base/Haze/type", "custom");
		invalid("/families/Storm/exterior/base/Haze/loading", 11);
		invalid("/families/Storm/exterior/base/Haze/loading", -0.1);
		invalid("/families/Storm/exterior/Day/Haze/humidity", 99.000001);
		invalid("/families/Storm/exterior/Day/Haze/humidity", 100);
		invalid("/families/Storm/window/base/Haze/loading", std::numeric_limits<double>::infinity());
		invalid("/controls/Other", { "PhysicalSky", "aerosolScatter", "z" });
		invalid("/controls/Other", { "PhysicalSky", "aerosolAbsorption" });
		invalid("/controls/Other", phase);
		invalid("/biomes/Coast/mods/Haze/add", -1);
		invalid("/biomes/Coast/mods/Haze/mul", -0.01);
		invalid("/biomes/Coast/mods/Unknown", { { "mul", 2 } });
		invalid("/biomes/Other", Json::parse(R"({"regions":["alias"],"mods":{}})"));
		invalid("/fallbacks/cloudy", "Missing");
		invalid("/fallbacks/aurora", "Storm");
		invalid("/fallbacks/Rainy", "Storm");
		invalid("/altitude/range", 0);
		invalid("/altitude/deadband", -1);
		invalid("/altitude/mods/Haze/addAtTop", 1);
		invalid("/altitude/mods/Haze/mulAtTop", -0.01);
		invalid("/altitude/mods/Sway/mulAtTop", std::numeric_limits<double>::max());

		for (const auto bad : { -1.f, std::numeric_limits<float>::infinity() }) {
			for (const auto member : { &AerosolOptics::scatter, &AerosolOptics::absorption }) {
				AerosolOptics optics;
				(optics.*member)[2] = bad;
				try {
					Compile(doc, names, loaded, weather, region, [&](const auto&) { return optics; });
					assert(false && "Invalid aerosol coefficient accepted");
				} catch (const std::invalid_argument&) {
				}
			}
		}

		auto simple = doc;
		simple.erase("biomes");
		try {
			Compile(simple, names, loaded, weather);
			assert(false && "Missing aerosol callback");
		} catch (const std::invalid_argument& e) {
			assert(std::string_view(e.what()).find("evaluateAerosol") != std::string_view::npos);
		}
		simple["controls"].erase("Haze");
		simple["altitude"]["mods"].erase("Haze");
		auto& storm = simple["families"]["Storm"];
		storm.erase("severity");
		storm["exterior"]["base"].erase("Haze");
		storm["exterior"].erase("Day");
		storm["window"]["base"] = { { "Sway", 2 } };
		const auto scalar = Compile(simple, names, loaded, weather);
		assert(scalar.families.at(0).severity == 0 && scalar.families.at(0).exterior.base.size() == 2);

		// A fallback can still supply a profile when none of its optional forms resolve.
		simple["fallbacks"] = { { "Pleasant", "Storm" } };
		simple["altitude"] = { { "mods", Json::object() } };
		const auto fallback = Compile(simple, names, loaded, [](const auto&) { return 0u; });
		assert(fallback.families.size() == 1 && fallback.families.front().targets.empty());
		assert(fallback.fallbacks[0] == "Storm");
		assert(fallback.altitude.seaLevel == -14500 && fallback.altitude.range == 45000 && fallback.altitude.deadband == 250);
		storm["forms"] = Json::object();
		const auto only = Compile(simple, names, loaded, weather);
		assert(only.families.size() == 1 && only.families.front().targets.empty());
		simple.erase("fallbacks");
		try {
			Compile(simple, names, loaded, weather);
			assert(false && "Empty forms without a fallback accepted");
		} catch (const std::invalid_argument&) {
		}
	}

	void TestManifest(const Json& doc)
	{
		std::map<std::string, Id> weather, region;
		const auto lookup = [](auto& ids, const auto& key) {
			return ids.try_emplace(key, static_cast<Id>(ids.size() + 1)).first->second;
		};
		const auto resolveWeather = [&](const auto& key) { return lookup(weather, key); };
		const auto resolveRegion = [&](const auto& key) { return lookup(region, key); };
		// Stand in for the game's OPAC evaluator while exercising the compiler's scalar expansion.
		const auto evaluate = [](const AerosolSpec& spec) {
			return AerosolOptics{ { spec.loading, 3.f, 4.f }, { 5.f, 6.f, spec.humidity }, 0.75f };
		};
		// Simulate a load order with the required plugins and no conflicting plugins.
		const auto mods = doc.value("requires", std::set<std::string>{});
		const auto loaded = [&](const auto& plugin) { return mods.contains(plugin); };
		const auto plan = Compile(doc, names, loaded, resolveWeather, resolveRegion, evaluate);
		assert(plan.inactiveReason.empty() && !plan.families.empty());
	}

	void TestLegacyPack(const Json& doc)
	{
		std::set<std::string> mods;
		const auto loaded = [&](const auto& plugin) { return mods.contains(plugin); };
		std::map<std::string, Id> ids;
		const auto lookup = [&](const std::string& key) -> Id {
			if (key.ends_with("~Helios.esp") && !loaded("Helios.esp"))
				return 0;
			return ids.try_emplace(key, static_cast<Id>(ids.size() + 1)).first->second;
		};
		const auto compile = [&](const Json& data) { return Compile(data, names, loaded, lookup); };
		assert(compile(doc).inactiveReason == "requires Weather.esp" && ids.empty());
		mods.insert("Weather.esp");
		mods.insert("Conflict.esp");
		assert(compile(doc).inactiveReason == "excludes Conflict.esp" && ids.empty());
		mods.erase("Conflict.esp");
		const auto exteriorOnly = compile(doc);
		assert(exteriorOnly.families.size() == 2 && ids.size() == 2);
		for (const auto& family : exteriorOnly.families)
			assert(family.targets.size() == 1 && !family.targets.front().exteriorPeer);

		mods.insert("Helios.esp");
		const auto plan = compile(doc);
		assert(plan.families.size() == 2 && ids.size() == 4);
		const bool v2 = doc.at("version") == 2;
		assert(plan.controls.size() == (v2 ? 5u : 0u));
		for (const auto& family : plan.families) {
			const auto& group = doc.at("families").at(family.name);
			const auto& forms = group.at("forms");
			const auto exterior = ids.at(forms.begin().key());
			const auto window = ids.at(forms.begin().value().get<std::string>());
			assert(family.targets.size() == 2);
			assert(family.targets[0].weather == exterior && !family.targets[0].exteriorPeer);
			assert(family.targets[1].weather == window && family.targets[1].exteriorPeer == exterior);
			assert(family.exterior.periodic && family.window.periodic);
			for (std::size_t i = 0; i < names.size(); ++i) {
				const auto& period = family.exterior.periods.at(i);
				assert(period.at("SkyWeight") == group.at("exterior").at("base").at("SkyWeight"));
				const auto& other = (family.name == "Clear" ? plan.families.back() : plan.families.front()).exterior.periods.at(i);
				for (const auto& [key, value] : period.items()) {
					assert(SceneBlend::IsBlendable(value));
					const auto from = value.get<float>(), to = other.at(key).get<float>();
					for (int step = 0; step <= 20; ++step) {
						const float weight = step * 0.05f;
						const auto blended = SceneBlend::Interpolate(from, to, weight).get<float>();
						assert(std::abs(blended - std::lerp(from, to, weight)) < 1e-5f);
					}
				}
				const auto docs = plan.Documents(period);
				const auto& post = docs.at("PostProcessing");
				assert(post.at("_feature") == "PostProcessing");
				const auto& settings = post.at("Histogram Auto Exposure").at("settings");
				assert(settings.at("SkyWeight") == period.at("SkyWeight"));
				assert(settings.at("ExposureCompensation") == (i == 5 ? -1 : 0));
				const auto indoor = plan.Documents(family.window.periods.at(i));
				assert(indoor.size() == 1);
				assert(indoor.at("PostProcessing").at("Histogram Auto Exposure").at("settings").at("ExposureCompensation") == (i == 5 ? 0 : 1));
				if (v2) {
					assert(docs.at("RadianceCascadesGI").at("GIStrength") == 1);
					assert(docs.at("RadianceCascadesGI").at("SkyRadianceWeight") == (i == 5 ? 0 : 1));
					assert(post.at("COD Bloom").at("settings").at("BlendFactor") == 0.01);
				} else {
					assert(settings == period);
				}
			}
		}

		const auto invalid = [&](Json bad) {
			try {
				compile(bad);
			} catch (const std::exception&) {
				return;
			}
			assert(false && "Bad family manifest accepted");
		};
		Json bad = doc;
		bad["version"] = v2 ? 1 : 2;
		invalid(bad);
		if (v2) {
			for (Json address : std::array<Json, 6>{
					 Json::array(), Json{ "Feature" }, Json{ "A", "_feature" }, Json{ "A", "B/C" },
					 Json{ "RadianceCascadesGI", "GIStrength" }, Json{ "PostProcessing", "COD Bloom" } }) {
				bad = doc;
				bad["controls"]["Bad"] = address;
				invalid(bad);
			}
			bad = doc;
			bad["families"]["Clear"]["exterior"]["base"]["Unknown"] = 1.f;
			invalid(bad);
			bad = doc;
			bad["families"]["Clear"]["exterior"]["base"].erase("SkyRadianceWeight");
			invalid(bad);
		}
		bad = doc;
		bad["families"]["Clear"]["exterior"]["Midnight"] = { { "SkyWeight", 1 } };
		invalid(bad);
		for (Json value : std::array<Json, 4>{ false, nullptr, "text", std::numeric_limits<double>::max() }) {
			bad = doc;
			bad["families"]["Clear"]["exterior"]["base"]["SkyWeight"] = value;
			invalid(bad);
		}
		bad = doc;
		bad["families"]["Snow"]["forms"]["clear"] = nullptr;
		invalid(bad);
		bad = doc;
		bad["families"]["Clear"]["forms"]["clear"] = "snow~Helios.esp";
		invalid(bad);
		bad = doc;
		bad["families"]["Clear"].erase("window");
		invalid(bad);
	}

	void TestV1AndV2()
	{
		auto doc = Json::parse(R"({
			"version": 1,
			"requires": ["Weather.esp"],
			"excludes": ["Conflict.esp"],
			"feature": "PostProcessing",
			"path": ["Histogram Auto Exposure", "settings"],
			"families": {
				"Clear": {
					"forms": {"clear": "clear~Helios.esp"},
					"exterior": {"base": {"SkyWeight": 0.5, "ExposureCompensation": 0.0}, "Night": {"ExposureCompensation": -1.0}},
					"window": {"base": {"ExposureCompensation": 1.0}, "Night": {"ExposureCompensation": 0.0}}
				}
			}
		})");
		auto& families = doc["families"];
		families["Snow"] = families.at("Clear");
		families["Snow"]["forms"] = { { "snow", "snow~Helios.esp" } };
		families["Snow"]["exterior"]["base"]["SkyWeight"] = 0.25;
		TestLegacyPack(doc);

		doc["version"] = 2;
		doc.erase("feature");
		doc.erase("path");
		doc["controls"] = Json::parse(R"({
			"SkyWeight": ["PostProcessing", "Histogram Auto Exposure", "settings", "SkyWeight"],
			"ExposureCompensation": ["PostProcessing", "Histogram Auto Exposure", "settings", "ExposureCompensation"],
			"GIStrength": ["RadianceCascadesGI", "GIStrength"],
			"SkyRadianceWeight": ["RadianceCascadesGI", "SkyRadianceWeight"],
			"Bloom": ["PostProcessing", "COD Bloom", "settings", "BlendFactor"]
		})");
		for (auto& family : families) {
			auto& exterior = family["exterior"];
			exterior["base"]["GIStrength"] = 1.f;
			exterior["base"]["SkyRadianceWeight"] = 1.f;
			exterior["base"]["Bloom"] = 0.01;
			exterior["Night"]["SkyRadianceWeight"] = 0.f;
		}
		TestLegacyPack(doc);
	}
}

int main(int argc, char** argv)
{
	TestHistory();
	TestModePrecedence();
	TestPeriodicFamilyDefaults();
	TestFallbackOverlay();
	TestInteriors();
	TestFog();
	TestFogCurve();
	TestLightColor();
	TestWeatherMath();
	TestV1AndV2();
	TestV3();
	for (int i = 1; i < argc; ++i) {
		std::ifstream file(argv[i]);
		assert(file);
		const auto doc = nlohmann::json::parse(file);
		TestManifest(doc);
	}
	std::cout << "Weather transitions, interior routing, plugin guards and family expansion passed.\n";
}
