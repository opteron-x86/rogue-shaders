// Standalone host checks for the shipped preset and the exterior-to-interior handoff.
#include "CSEditor/SceneManager/RoomProfiles.h"
#include "CSEditor/SceneManager/WeatherFamilies.h"
#include "Utils/LightSaturation.h"
#include "Utils/NativeDaylight.h"
#include "Utils/WeatherFog.h"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>

namespace
{
	using namespace WeatherContext::Native;
	using Json = nlohmann::json;
	constexpr std::array names{ "Dawn", "Sunrise", "Day", "Sunset", "Dusk", "Night" };
	constexpr std::array plugins{ "Skyrim.esm", "Update.esm", "Dawnguard.esm", "HearthFires.esm", "Dragonborn.esm" };

	std::uint32_t Resolve(const std::string& form)
	{
		size_t split;
		const auto local = std::stoul(form, &split, 16);
		assert(local != 0 && local <= 0xFFFFFF && form.at(split) == '~');
		const auto plugin = std::ranges::find(plugins, form.substr(split + 1));
		assert(plugin != plugins.end());
		return static_cast<std::uint32_t>(local | ((plugin - plugins.begin()) << 24));
	}

	template <class F>
	void Reject(F&& compile)
	{
		try {
			compile();
			assert(false && "malformed input accepted");
		} catch (const std::invalid_argument&) {
			// Expected validation failure.
		} catch (const Json::exception&) {
			// Missing fields or invalid types.
		}
	}

	void TestTransmission()
	{
		constexpr auto nan = std::numeric_limits<float>::quiet_NaN();
		Conditions sky;
		const auto cold = sky.Evaluate(12.f, 48.f, false);
		assert(cold.valid && !cold.retained && cold.r == Conditions::neutral[0]);
		assert(!sky.Evaluate(nan, 49.f, true).valid);
		assert(!sky.Evaluate(12.f, nan, false).retained);

		const auto rain = DefaultTint(4);
		assert(rain[0] < DefaultTint(2)[0] && DefaultTint(8)[1] < DefaultTint(1)[1]);
		const auto mixed = Mix(DefaultTint(1), rain, 0.25f);
		assert(std::abs(mixed[0] - 0.80f) < 1e-5f);
		sky.Observe({ { 2, 1, 0.25f }, 4, 1 }, { 6, 8, 18, 20 }, 48.f);
		auto outdoors = sky.Evaluate(12.f, 48.f, true);
		assert(!outdoors.retained && outdoors.day == 1 && outdoors.r == mixed[0]);
		const auto dawn = sky.Evaluate(7.f, 49.f, false);
		assert(dawn.retained && dawn.day == 0.5f && dawn.r > dawn.b);
		assert(sky.Evaluate(19.f, 49.f, false).r == dawn.r);
		auto night = sky.Evaluate(0.f, 48.1f, false);
		assert(night.day == 0 && night.b > night.r && night.b < 0.1f);
		assert(night.r == sky.Evaluate(24.f, 48.1f, false).r);
		assert(night.transmissionR == outdoors.transmissionR);
		// Reloading a different preset in the same room re-evaluates both
		// weather IDs, without refreshing the age of the observation.
		const auto changed = sky.Evaluate(12.f, 48.1f, false, [](WeatherContext::Id id) -> std::optional<Tint> {
			return id == 1 ? Tint{ 1, 1, 1 } : Tint{ 0, 0, 0 };
		});
		assert(changed.retained && changed.transmissionR == .75f);
		assert(sky.Evaluate(12.f, 48.1f, false).transmissionR == outdoors.transmissionR);
		assert(!sky.Evaluate(12.f, 47.f, false).retained);
		assert(!sky.Evaluate(12.f, nan, false).retained);

		sky.Observe({ { 2, 0, 1.f }, 4, 0 }, { nan, 7, 12, 12 }, 48.f);
		assert(sky.hours.IsValid() && sky.hours.dayEnd == SolarHours{}.dayEnd);
		assert(sky.Evaluate(12.f, 49.f, false).r == rain[0]);
		auto last = rain[0];
		for (int i = 0; i <= 3000; ++i) {
			const auto light = sky.Evaluate(12.f, 49.f + i * 0.001f, false);
			assert(light.valid && light.r >= last && light.r - last < 0.001f);
			last = light.r;
		}
		assert(last == cold.r && !sky.Evaluate(12.f, 52.f, false).retained);
	}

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

	void TestWeather(const Json& data)
	{
		const auto compile = [](const Json& document) {
			return WeatherFamilies::Compile(document, names, [](const std::string& plugin) { return std::ranges::find(plugins, plugin) != plugins.end(); }, Resolve);
		};
		const auto plan = compile(data);
		assert(plan.inactiveReason.empty() && plan.controls.size() == 18 && plan.families.size() == 11);
		size_t count = 0;
		for (const auto& group : plan.families) {
			assert(group.windowTransmission && group.exterior.periodic && group.exterior.periods.size() == names.size());
			for (const auto& period : group.exterior.periods)
				assert(period.size() == plan.controls.size() && !plan.Documents(period).empty());
			for (auto& target : group.targets) {
				assert(target.weather && !target.exteriorPeer);
				++count;
			}
		}
		assert(count == 61);
		for (const auto& bad : { Json{}, Json{ 1, 1 }, Json{ -1, 0, 0 }, Json{ 1, 1, 2.1 }, Json{ "1", 0, 0 }, Json{ true, 1, 1 } }) {
			auto copy = data;
			copy.at("families").begin().value()["windowTransmission"] = bad;
			Reject([&] { compile(copy); });
		}
	}

	void TestRooms(const Json& data, bool darkInteriors, bool lux)
	{
		size_t total = 0;
		auto profiles = RoomProfiles::Compile(data, Resolve);
		assert(profiles.size() == 17);
		for (const auto& profile : profiles) {
			// Dark rooms also control directional and volumetric light and the adaptation floor.
			const auto hasShadowCurve = profile.settings.at("PostProcessing").contains("Local Exposure");
			assert(!profile.cells.empty() && profile.count == (lux ? (hasShadowCurve ? 15 : 14) : (darkInteriors ? 16 : 13)));
			assert(lux || profile.newCellKeywords.empty());
			if (lux)
				assert(!profile.settings.contains("LightLimitFix"));
			if (darkInteriors || lux) {
				const auto& linear = profile.settings.at("LinearLighting");
				assert(linear.contains("directionalLightMult") && linear.contains("volumetricLightMult"));
				assert(profile.settings.at("PostProcessing").at("Histogram Auto Exposure").at("settings").at("AdaptationRange").contains("x"));
			}
			total += profile.cells.size();
			if (profile.name == "Inns")
				assert(std::ranges::find(profile.cells, 0x1605Eu) != profile.cells.end());
			if (profile.name == "Homes")
				assert(std::ranges::find(profile.cells, 0x16BDDu) != profile.cells.end());
			if (profile.name == "Temples")
				assert(std::ranges::find(profile.cells, 0x16A03u) != profile.cells.end());
			if (profile.name == "Crypts")
				assert(std::ranges::find(profile.cells, 0xDD216u) != profile.cells.end());
			if (!lux && profile.name == "Nordic ruins")
				assert(profile.settings.at("LightLimitFix").at("NativeWindowIntensity") == 0);
		}
		assert(total == 515);
		if (lux) {
			auto budget = profiles;
			const auto large = RoomProfiles::MatchNewCells(budget, [](auto visit) {
				for (uint32_t i = 0; i < 5000; ++i)
					visit(0x22000800u + i, [](const auto& k) { return k == "LocTypeInn"; });
			});
			assert(large.skipped > 0 && large.matched + large.skipped == 5000);
			size_t entries = 0;
			for (const auto& p : budget)
				entries += p.cells.size() * p.count;
			assert(entries <= RoomProfiles::MaxEntries);
			const auto result = RoomProfiles::MatchNewCells(profiles, [](auto visit) {
				const auto nordic = [](const auto& k) { return k == "LocTypeDungeon" || k == "LocSetNordicRuin"; };
				visit(0x1605Eu, nordic);  // Explicit inn wins.
				visit(0x30000800u, nordic);
				visit(0x30000800u, nordic);                                                 // Duplicate registration.
				visit(0x30000801u, [](const auto& k) { return k == "LocSetNordicRuin"; });  // No dungeon tag.
				visit(0x30000802u, [](const auto& k) { return k == "LocTypeDungeon" || k == "LocSetNordicRuin" || k == "LocSetDwarvenRuin"; });
			});
			assert(result.matched == 1 && !result.skipped);
			const auto nordic = std::ranges::find(profiles, "Nordic ruins", &RoomProfiles::Profile::name);
			assert(nordic != profiles.end() && nordic->cells.back() == 0x30000800u);
		} else {
			RoomProfiles::MatchNewCells(profiles, [](auto) { assert(false && "Unexpected scan"); });
		}
		const auto missing = RoomProfiles::Compile(data, [](const auto&) { return 0u; });
		assert(std::ranges::all_of(missing, [](const auto& p) { return p.cells.empty(); }));
		Reject([&] { RoomProfiles::Compile(data, [](const auto&) { return 1u; }); });

		const auto invalid = [&](const Json& doc) { Reject([&] { RoomProfiles::Compile(doc, Resolve); }); };
		auto copy = data;
		for (const auto& keys : { Json::array(), Json::array({ "LocTypeDungeon", "LocTypeDungeon" }), Json::array({ "" }), Json::array({ 1 }) }) {
			copy.at("profiles").at("Inns")["newCellKeywords"] = keys;
			invalid(copy);
		}
		copy = data;
		copy.at("profiles").at("Inns")["cells"].push_back("0x1605E~Skyrim.esm");
		invalid(copy);
		copy = data;
		auto& room = copy.at("profiles").at("Inns");
		for (const auto& bad : { Json{}, Json{ "bad" }, Json{ { "Feature", 1 } }, Json{ { "Feature", { { "b", false } } } },
				 Json{ { "Feature", { { "_feature", 0 } } } }, Json{ { "Feature", { { "a/b", 2 } } } } }) {
			room["settings"] = bad;
			invalid(copy);
		}
		room["settings"] = Json::object();
		for (int i = 0; i < 65; ++i)
			room["settings"]["Feature"][std::to_string(i)] = 0;
		invalid(copy);
	}

	Json Load(const std::filesystem::path& path)
	{
		std::ifstream stream(path);
		assert(stream);
		return Json::parse(stream);
	}
}

int main(int argc, char** argv)
{
	const std::filesystem::path root = argc > 1 ? argv[1] : "package/SKSE/Plugins/CommunityShaders/Presets/Rogue Native";
	TestTransmission();
	TestFogCurve();
	TestLightColor();
	TestWeather(Load(root / "Weather" / "Families.json"));
	TestRooms(Load(root / "Locations" / "Rooms.json"), root.filename() == "Rogue Native - Darker Interiors", root.filename() == "Rogue Lux");
	std::cout << "Rogue Native daylight, weather and room checks passed\n";
}
