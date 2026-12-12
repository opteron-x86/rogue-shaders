// Standalone host test. Pass one or more shipped Weather/Families.json paths.
#include "CSEditor/SceneManager/WeatherFamilies.h"
#include "Utils/SceneBlend.h"
#include "Utils/WeatherContext.h"
#include "Utils/WeatherFog.h"

#include <array>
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
	TestInteriors();
	TestFog();
	for (int i = 1; i < argc; ++i) {
		std::ifstream file(argv[i]);
		assert(file);
		TestPack(nlohmann::json::parse(file));
	}
	std::cout << "Weather transitions, interior routing, plugin guards and family expansion passed.\n";
}
