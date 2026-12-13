// Standalone host test. Pass the shipped native.json and optionally any other native catalog paths.
#include "Features/LightLimitFix/NativePolicy.h"
#include "Features/LightLimitFix/RoomLighting.h"
#include "Utils/NativeDaylight.h"

#include <nlohmann/json.hpp>

#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <string>
#include <vector>

namespace
{
	using namespace NativePolicy;

	void TestRoomLighting()
	{
		using namespace RoomLighting;
		static_assert(ParseSource("daylight") == Source::Daylight);
		static_assert(ParseSource("window") == Source::Window);
		static_assert(ParseSource("fill") == Source::Fill);
		static_assert(ParseSource("unlit") == Source::Unlit);
		static_assert(ParseSource("sky_fill") == Source::SkyFill);
		static_assert(ParseSource("candle") == Source::Candle);
		static_assert(ParseSource("candlelight") == Source::Unmanaged);
		static_assert(ParseSource("") == Source::Unmanaged);
		static_assert(NearbySource(0x0103611F) == Source::Unmanaged);
		static_assert(NearbySource(0x3611F) == Source::Candle);
		static_assert(NearbySource(0x1D4EC) == Source::Unmanaged);  // Torch
		static_assert(NearbySource(0xB9522) == Source::Window);
		static_assert(ShadowBudget(0, 0) == 0 && ShadowBudget(4, 2) == 0 && ShadowBudget(8, 0) == 4);
		static_assert(ShadowBudget(16, 4) == 6 && ShadowBudget(64, 6) == 6);
		static_assert(ShadowBudget(16, 11) == 5 && ShadowBudget(16, 16) == 0 && ShadowBudget(16, 21) == 0);
		static_assert(PlacedBudget(16, 11, ShadowBudget(16, 11), 8) == 0);
		static_assert(PlacedBudget(16, 4, 6, 8) == 6 && PlacedBudget(8, 2, 4, 4) == 0);
		static_assert(PlacedBudget(16, 11, 0, 8) == 5 && PlacedBudget(16, 17, 0, 8) == 0);
		static_assert(PlacedBudget(32, 2, 0, -1) == 0 && PlacedBudget(32, 3, 0, 20) == 8);
		static_assert(ProjectionRadius(400.f, false) == 400.f && ProjectionRadius(400.f, true) == 460.f);
		static_assert(ProjectionRadius(1500.f, true) == 1600.f);
		static_assert(MatchesFixture(7, 7, 90.f * 90.f, 0.f) && !MatchesFixture(7, 8, 10.f, 0.f));
		static_assert(MatchesFixture(0, 0, 50.f * 50.f, 0.f) && !MatchesFixture(0, 0, 60.f * 60.f, 0.f));
		static_assert(!MatchesFixture(1, 0, 1.f, 0.f) && !MatchesFixture(1, 1, 113.f * 113.f, 0.f));
		static_assert(MatchesFixture(0, 0, 19.f * 19.f + 59.f * 59.f, 59.f));
		static_assert(MatchesFixture(0, 0, 8.f * 8.f + 61.f * 61.f, -61.f));
		static_assert(!MatchesFixture(0, 0, 66.f * 66.f + 38.f * 38.f, 38.f));
		static_assert(!MatchesFixture(0, 0, 97.f * 97.f, 97.f));
		static_assert(SteadyFixtureGroup(0x2EDF5) == "fire" && SteadyFixtureGroup(0xF7CC2) == "dwemer");
		static_assert(SteadyFixtureGroup(0x102EDF5).empty() && SteadyFixtureGroup(0x75DCF).empty());
		static_assert(AboveFire(0, 0, 125.f * 125.f + 28.f * 28.f, 125.f));
		static_assert(!AboveFire(1, 2, 100.f, 10.f) && !AboveFire(1, 1, 100.f, -10.f));
		static_assert(!AboveFire(0, 0, 137.f * 137.f, 137.f) && !AboveFire(0, 0, 37.f * 37.f, 0.f));
		static_assert(IsPractical(Source::PracticalCandle) && !IsPractical(Source::Candle));
		static_assert(BelowChandelier(0, 0, 139.f * 139.f, -47.f));
		static_assert(!BelowChandelier(1, 2, 80.f * 80.f, -47.f));
		static_assert(!BelowChandelier(0, 0, 139.f * 139.f, 47.f));
		static_assert(CandleBias(180.f, true) > CandleBias(180.f, false));
		static_assert(CandleBias(1024.f, false) == 96.f * 96.f);
		static_assert(CandleBias(64.f, false) == 40.f * 40.f);
		static_assert(IsCSLightWindow("LP_Light[CS Light\\CS Light -  Interior Windows Whiterun|DefaultSunlight01NS]#2"));
		static_assert(IsCSLightWindow("LP_Light[cs light/cs light - interior windows solitude|Sun]#1"));
		static_assert(!IsCSLightWindow("LP_Light[CS Light\\CS Light - Glowing Mushrooms|Glow]#1"));
		static_assert(!IsCSLightWindow("LP_Light[Lux CS Patch\\Interior Windows Whiterun|Sun]#1"));
		static_assert(!IsCSLightWindow("LP_Light[CS Light - Interior Windows Test"));
		static_assert(!IsCSLightWindow("CS Light - Interior Windows Whiterun"));
		static_assert(!ReuseDepth(0.f, 0, false, 0.f));
		static_assert(ReuseDepth(0.025f, 3, true, 0.f));
		static_assert(!ReuseDepth(0.04f, 4, true, 0.f));
		static_assert(ReuseDepth(0.04f, 4, false, 0.f));
		static_assert(!ReuseDepth(0.11f, 5, false, 0.f));
		static_assert(!ReuseDepth(0.01f, 1, true, 0.001f));
		static_assert(!ReuseDepth(0.f, 6, true, 0.f));
		static_assert(!ReuseDepth(0.f, 15, false, 0.f));
		static_assert(StairSlot(Dragonsreach, 0x010DCBAA, 0xCD823) == NoFixture);
		static_assert(StairSlot(Dragonsreach, 0xDCBAA, 0x8278C) == NoFixture);
		static_assert(StairSlot(0x16A04, 0xDCBAA, 0xCD823) == NoFixture);
		for (size_t i = 0; i < StairFires.size(); ++i)
			assert(StairSlot(Dragonsreach, StairFires[i], 0xCD823) == i);
		assert(WindowScale(0.f, 0.f, 1.f) == 1.f);
		assert(WindowScale(0.02f, 0.07f, 1.f) == 1.f);
		assert(WindowScale(1.f, 0.07f, 1.f) == 0.07f);
		assert(WindowScale(2.f, 0.07f, 0.f) == 1.f);
		assert(WindowScale(2.f, 0.5f, 0.5f) == 0.625f);
		assert(Flicker(2.f, 1.f, 0.f) == 1.f);
		assert(CandleReach(100.f, 0.35f) == 100.f);
		assert(CandleReach(347.f, 1.f) == 347.f);
		assert(CandleReach(347.f, 0.35f) < 210.f);
		for (int i = 0; i <= 100; ++i) {
			const float x = static_cast<float>(i) * 0.01f;
			assert(WindowScale(x, 0.5f, 1.f) <= 1.f && WindowScale(x, 0.5f, 1.f) >= 0.f);
			assert(Flicker(x, 1.f, 0.1f) <= 1.1f && Flicker(x, 1.f, 0.1f) >= 0.9f);
			assert(CandleReach(347.f, x) >= 136.f && CandleReach(347.f, x) <= 347.f);
		}
	}

	void TestPanels()
	{
		assert(!LookupPanel(0) && !LookupPanel(0x0105D1B1) && !LookupPanel(0x5D1B2));
		assert(LookupPanel(0x5D1B1)->opacity == 0.88f);
		assert(LookupPanel(0x5D618)->trimX == 7.0f && LookupPanel(0xC8307)->trimX == 7.0f);
		uint32_t previous = 0;
		for (const auto& panel : SolidPanels) {
			assert(panel.baseID > previous && LookupPanel(panel.baseID) == &panel);
			assert(panel.opacity > 0.0f && panel.opacity <= 1.0f);
			assert(panel.trimX >= 0.0f && panel.trimX <= 7.0f);
			assert(panel.filename.ends_with(".nif"));
			assert(panel.filename.find("door") == std::string_view::npos);
			assert(panel.filename.find("win") == std::string_view::npos);
			previous = panel.baseID;
		}
		const auto score = [](float n, float u = 0, float v = 0, bool floor = false) {
			return PanelScore(n, u, v, 8, 128, 160, 256, floor);
		};
		assert(score(14) == 0 && score(-8) == 0);  // Skip an embedded fixture.
		assert(score(270) == 0 && score(60, 480) == 0 && score(60, 0, 480) == 0);
		assert(score(-90) == score(90));
		assert(score(40) > score(190));
		assert(score(96) > score(96, 175) && score(96, 175) > 0);
		assert(score(80) > score(80, 0, 0, true));  // A nearby partition outranks the floor.
	}

	void TestWindowGlass()
	{
		assert(IsWindowTexture("textures\\architecture\\whiterun\\wrwindows01.dds"));
		assert(IsWindowTexture("data\\textures\\architecture\\farmhouse\\farmwindowinterior01.dds"));
		assert(IsWindowTexture("architecture\\solitude\\swindow02.dds"));
		assert(!IsWindowTexture("textures\\architecture\\whiterun\\wrwoodfloorint01.dds"));
		assert(!IsWindowTexture("textures\\mymod\\architecture\\whiterun\\wrwindows01.dds"));
		assert(!IsWindowTexture("textures\\architecture\\whiterun\\wrwindows01_g.dds"));
		assert(StockWindowWeather(0x7548Eu) == 0x7548Fu);
		assert(StockWindowWeather(0x75492u) == 0x75491u);
		assert(StockWindowWeather(0x6ED59u) == 0);     // Inverted day/night magic.
		assert(StockWindowWeather(0x4D7FDu) == 0);     // Actual exterior weather.
		assert(StockWindowWeather(0x0107548Eu) == 0);  // Another plugin.
		WeatherContext::Native::Conditions sky;
		sky.Observe({ { 2, 0, 1.0f }, 4, 0 }, {}, 1.0f);  // Rain outside.
		const auto noon = sky.Evaluate(12.0f, 1.0f, false);
		const auto night = sky.Evaluate(0.0f, 1.0f, false);
		assert(noon.retained && noon.transmissionR < noon.transmissionB);
		assert(PaneTransmission(noon.r) == PaneTransmission(noon.transmissionR));
		assert(PaneTransmission(night.r) < PaneTransmission(noon.r));
		assert(PaneTransmission(night.b) > PaneTransmission(night.r));
		assert(PaneTransmission(night.transmissionR) == PaneTransmission(noon.transmissionR));
		assert(PaneTransmission(1.0f) == 1.0f);
		assert(PaneTransmission(10.0f) == 1.35f);
		assert(PaneTransmission(-1.0f) == 0.12f);
	}

	void TestBulbCoverage()
	{
		assert(QuadBounds(30, 40, 256) == 306.0f);
		assert(QuadBounds(83, 25, 420) > 83 + 420);
		for (float bulb : { 1.0f, 32.0f, 128.0f, 512.0f, 65536.0f }) {
			for (float fixture : { 0.5f, 4.0f, 24.0f, 96.0f, 4096.0f }) {
				assert(BulbTransmission(0.0f, bulb, fixture) == 0.0f);
				float previous = 0;
				for (int i = 1; i <= 1000; ++i) {
					const float d = static_cast<float>(i) * 0.1f;
					const float value = BulbTransmission(d * d, bulb, fixture);
					assert(value >= previous && value <= 1.0f);
					previous = value;
				}
				assert(previous == 1.0f);
			}
		}
		assert(ScanFade(0.0f, 512.0f) == 1.0f);
		assert(ScanFade(512.0f * 512.0f, 512.0f) == 0.0f);
		assert(ScanFade(600.0f * 600.0f, 512.0f) == 0.0f);
		for (int distance = 0; distance < 512; ++distance) {
			const float d = static_cast<float>(distance);
			assert(ScanFade(d * d, 512.0f) >= ScanFade((d + 1) * (d + 1), 512.0f));
		}
	}

	void TestAdmission()
	{
		const float occupied = Score(10000.0f, 36.0f, 1.0f, 1.0f, true);
		assert(occupied > Score(9500.0f, 36.0f, 1.0f, 1.0f, false));
		assert(occupied < Score(6000.0f, 36.0f, 1.0f, 1.0f, false));
		std::vector<Candidate> candidates;
		for (uint32_t i = 1; i <= 12; ++i)
			candidates.push_back({ i, 13 - i, 1, 1.0f });
		Admit(candidates, 6);
		for (const auto& c : candidates)
			assert(c.admitted == (c.refID <= 6));  // Deterministic ties and reuse of unclaimed room slots.
		for (auto& c : candidates) {
			if (c.refID > 9) {
				c.room = 2;
				c.score = 0.1f;
			}
		}
		Admit(candidates, 6);
		for (const auto& c : candidates)
			assert(c.admitted == (c.refID <= 4 || c.refID == 10 || c.refID == 11));

		// A fading incumbent occupies one slot until retirement, even when the new candidate is brighter.
		std::array<Candidate, 2> pair{ Candidate{ 0, 11, 1, 1.0f, 1.0f, 1.0f }, Candidate{ 1, 12, 1, 2.0f } };
		Admit(pair, 1);
		for (int i = 0; i < 30; ++i) {
			Advance(pair, 1, 1.0f / 60.0f);
			assert(pair[0].fade * pair[1].fade == 0.0f);
			if (i < 5)
				assert(pair[0].fade == 0 && pair[1].fade > 0);
		}
		assert(pair[0].refID == 12 && pair[0].fade == 1.0f);
	}

	void TestBudgetChurn()
	{
		std::mt19937 random(0x524F4755u);
		std::vector<Candidate> candidates(300);
		for (uint32_t i = 0; i < candidates.size(); ++i)
			candidates[i] = { i, 1000 + i, i % 9, 0.0f };
		for (int frame = 0; frame < 3000; ++frame) {
			const int requested = static_cast<int>(random() % 50) - 3;
			const int budget = std::clamp(requested, 1, MaxLights);
			for (auto& c : candidates)
				c.score = static_cast<float>(random() % 32);
			std::shuffle(candidates.begin(), candidates.end(), random);
			Admit(candidates, requested);
			Advance(candidates, requested, 1.0f / static_cast<float>(30 + random() % 180));
			int admitted = 0, visible = 0;
			for (const auto& c : candidates) {
				assert(c.fade >= 0.0f && c.fade <= 1.0f);
				admitted += c.admitted;
				visible += c.fade > 0.0f;
			}
			assert(admitted == budget);
			assert(visible == budget);
		}
	}

	void TestCatalog(const char* a_path, bool a_fixtures)
	{
		std::ifstream file(a_path);
		assert(file);
		const auto doc = nlohmann::json::parse(file);
		assert(doc.at("native") == true);
		std::set<std::string> ids;
		std::set<std::string> models;
		for (const auto& rule : doc.at("emitters")) {
			assert(ids.insert(rule.at("id")).second);
			assert(rule.at("width") > 0.0 && rule.at("max_distance") >= 32.0);
			assert(rule.at("intensity") > 0.0 && rule.at("intensity") <= 20.0);
			assert(rule.at("color").size() == 3 && rule.at("local_offset").size() == 3);
			if (!a_fixtures)
				continue;
			const auto& group = rule.at("group");
			assert(group == "candle" || group == "fire" || group == "dwemer");
			assert(rule.at("flicker") >= 0 && rule.at("flicker") <= 0.05);
			assert(rule.at("merge_radius") > 0 && rule.at("merge_radius") < rule.at("max_distance"));
			if (rule.at("shape") == "tube")
				assert(rule.at("tube_radius") > 0.0);
			for (const auto& model : rule.at("match_models")) {
				const auto name = model.get<std::string>();
				assert(name.ends_with(".nif") && models.insert(name).second);
				for (const char* cold : { "off", "unlit", "nocandle", "toggle", "withembers03", "empt", "stand.nif" })
					assert(name.find(cold) == std::string::npos);
			}
		}
		if (a_fixtures) {
			assert(models.contains("clutter/ruins/ruinsfloorcandlelampsmon.nif"));
			assert(models.contains("clutter/common/candlelanternwithcandle01.nif"));
			assert(models.contains("effects/fxfirewithembers01.nif"));
			assert(!models.contains("clutter/common/candlelantern01.nif"));
			assert(!models.contains("clutter/imperial/impbrazier01.nif"));
		}
		std::cout << a_path << " passed " << ids.size() << " rules\n";
	}
}

int main(int argc, char** argv)
{
	assert(argc >= 2);
	TestPanels();
	TestRoomLighting();
	TestWindowGlass();
	TestBulbCoverage();
	TestAdmission();
	TestBudgetChurn();
	for (int i = 1; i < argc; ++i)
		TestCatalog(argv[i], i == 1);
	std::cout << "Native light coverage, ranking, room allocation, transitions and catalog checks passed\n";
}
