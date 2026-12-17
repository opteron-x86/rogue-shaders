// Pass Weather/Families.json from Rogue Weather or Lumina. NativeWeather.cpp covers Rogue Native and Rogue Lux.
#include "CSEditor/SceneManager/WeatherFamilies.h"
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

namespace
{
	using namespace WeatherFamilies;
	constexpr std::array names{ "Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night" };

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

	void TestRogueWeather(const Json& doc)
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
		const auto plan = Compile(doc, names, [](const auto&) { return true; }, resolveWeather, resolveRegion, evaluate);
		assert(plan.families.size() == 11 && plan.controls.size() == 41);
		assert(weather.size() == 61 && region.size() == 20 && plan.biomes.size() == 7);
		for (const auto& family : plan.families)
			assert(family.exterior.periodic);
	}

	void TestPack(const Json& doc)
	{
		std::set<std::string> mods{ "NAT-ENB.esp", "NAT-CS.esp" };
		const auto loaded = [&](const auto& plugin) { return mods.contains(plugin); };
		std::map<std::string, Id> ids;
		const auto lookup = [&](const std::string& key) -> Id {
			const auto plugin = key.substr(key.find('~') + 1);
			if (plugin.starts_with("Helios") && !loaded(plugin))
				return 0;
			return ids.try_emplace(key, static_cast<Id>(ids.size() + 1)).first->second;
		};
		const auto compile = [&](const Json& data) { return Compile(data, names, loaded, lookup); };
		const auto count = [](const auto& plan) {
			std::size_t n = 0;
			for (const auto& family : plan.families)
				n += family.targets.size();
			return n;
		};
		mods.erase("NAT-CS.esp");
		assert(!compile(doc).inactiveReason.empty() && ids.empty());
		mods.insert("NAT-CS.esp");
		mods.insert("NAT-CS.ENB.esp");
		assert(!compile(doc).inactiveReason.empty() && ids.empty());
		mods.erase("NAT-CS.ENB.esp");
		assert(count(compile(doc)) == 72);
		mods.insert("Helios.esp");
		assert(count(compile(doc)) == 73);
		mods.insert("Helios_NAT III.esp");
		const auto plan = compile(doc);
		assert(plan.families.size() == 9 && count(plan) == 91 && ids.size() == 91);
		const auto profileAt = [&](const std::string& form) -> const Profile& {
			const auto id = ids.at(form);
			for (const auto& family : plan.families)
				for (const auto& target : family.targets)
					if (target.weather == id)
						return target.exteriorPeer ? family.window : family.exterior;
			throw std::runtime_error("Missing form " + form);
		};
		const auto& clear = profileAt("0x23667~NAT-ENB.esp").periods.at(2);
		const auto& storm = profileAt("0x10A23C~Skyrim.esm").periods.at(2);
		const auto& indoor = profileAt("0x9BD~Helios_NAT III.esp").periods.at(2);
		const auto checkMidpoint = [](const Json& from, const Json& to, float expected) {
			assert(SceneBlend::IsBlendable(from) && SceneBlend::IsBlendable(to));
			assert(SceneBlend::Interpolate(from, to, 0.f) == from);
			assert(SceneBlend::Interpolate(from, to, 1.f) == to);
			const auto middle = SceneBlend::Interpolate(from, to, 0.5f).get<float>();
			assert(std::abs(middle - expected) < 1e-6f);
			assert(std::abs(SceneBlend::Interpolate(to, from, 0.5f).get<float>() - middle) < 1e-6f);
		};
		checkMidpoint(clear.at("ExposureCompensation"), storm.at("ExposureCompensation"), -0.10f);
		checkMidpoint(clear.at("HighlightSuppression"), storm.at("HighlightSuppression"), 0.425f);
		checkMidpoint(clear.at("SkyWeight"), storm.at("SkyWeight"), 0.28f);
		checkMidpoint(indoor.at("ExposureCompensation"), 0.f, 0.02f);
		const bool lighting = doc.at("version") == 2;
		if (lighting) {
			checkMidpoint(clear.at("GIStrength"), storm.at("GIStrength"), 0.95f);
			checkMidpoint(clear.at("GISaturation"), storm.at("GISaturation"), 0.85f);
			checkMidpoint(clear.at("SkyRadianceWeight"), storm.at("SkyRadianceWeight"), 0.125f);
			checkMidpoint(clear.at("FogDistance"), storm.at("FogDistance"), 0.95f);
			checkMidpoint(clear.at("Sunlight"), storm.at("Sunlight"), 0.93f);
			checkMidpoint(clear.at("Saturation"), storm.at("Saturation"), 0.97f);
			checkMidpoint(clear.at("BloomMix"), storm.at("BloomMix"), 0.0055f);
			assert(plan.controls.size() == 12);
			for (const auto& a : plan.families)
				for (const auto& b : plan.families)
					for (std::size_t i = 0; i < names.size(); ++i)
						for (const auto& [key, value] : a.exterior.periods[i].items()) {
							const auto from = value.get<float>(), to = b.exterior.periods[i].at(key).get<float>();
							for (int step = 0; step <= 20; ++step) {
								const float weight = step * 0.05f;
								const auto blended = SceneBlend::Interpolate(from, to, weight).get<float>();
								assert(std::abs(blended - std::lerp(from, to, weight)) < 1e-5f);
							}
						}
			std::cout << "All 81 weather pairs passed across six periods, 12 controls and 21 blend weights.\n";
		}
		std::cout << "Clear to storm at 50% passed (-0.10 EV, 0.425 highlight suppression, 0.28 sky weight).\n";
		for (const auto& family : plan.families) {
			const auto& group = doc.at("families").at(family.name);
			assert(family.exterior.periods.size() == names.size());
			for (std::size_t i = 0; i < names.size(); ++i) {
				const auto& period = family.exterior.periods[i];
				for (const auto& value : period)
					assert(SceneBlend::IsBlendable(value));
				const auto docs = plan.Documents(period);
				const auto& grouped = docs.at("PostProcessing");
				assert(grouped.at("_feature") == "PostProcessing");
				if (lighting) {
					assert(docs.size() == 3 && period.size() == plan.controls.size());
					for (const auto& [alias, address] : plan.controls) {
						const Json* setting = &docs.at(address.front());
						assert(setting->at("_feature") == address.front());
						for (std::size_t j = 1; j < address.size(); ++j)
							setting = &setting->at(address[j]);
						assert(*setting == period.at(alias));
					}
					if (family.window.periodic) {
						const auto window = plan.Documents(family.window.periods.at(i));
						assert(window.size() == 2 && !window.contains("LinearLighting"));
						assert(!window.at("RadianceCascadesGI").contains("SkyRadianceWeight"));
					}
				} else {
					assert(grouped.at("Histogram Auto Exposure").at("settings") == period);
				}
				assert(period.at("SkyWeight") == group.at("exterior").at("base").at("SkyWeight"));
				if (i == 5)
					assert(period.at("ExposureCompensation") == group.at("exterior").at("Night").at("ExposureCompensation"));
			}
			for (const auto& target : family.targets)
				if (target.exteriorPeer) {
					assert(family.window.periods[5].at("ExposureCompensation") == 0);
					assert(std::any_of(family.targets.begin(), family.targets.end(), [&](const Target& t) {
						return t.weather == target.exteriorPeer && t.exteriorPeer == 0;
					}));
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
		bad["version"] = lighting ? 1 : 2;
		invalid(bad);
		if (lighting) {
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
		bad["families"]["Snow"]["forms"][doc.at("families").at("Clear").at("forms").begin().key()] = nullptr;
		invalid(bad);
		bad = doc;
		bad["families"]["Clear"]["forms"].begin().value() = "0xAA1~Helios.esp";
		invalid(bad);
		bad = doc;
		bad["families"]["Fog"].erase("window");
		invalid(bad);
	}
}

int main(int argc, char** argv)
{
	assert(argc >= 2);
	TestHistory();
	TestModePrecedence();
	TestPeriodicFamilyDefaults();
	TestFallbackOverlay();
	TestInteriors();
	TestFog();
	TestWeatherMath();
	TestV3();
	for (int i = 1; i < argc; ++i) {
		std::ifstream file(argv[i]);
		assert(file);
		const auto doc = nlohmann::json::parse(file);
		if (doc.at("version") == 3)
			TestRogueWeather(doc);
		else
			TestPack(doc);
	}
	std::cout << "Weather transitions, interior routing, plugin guards and family expansion passed.\n";
}
