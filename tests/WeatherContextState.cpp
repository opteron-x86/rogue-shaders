// Standalone C++20 checks for weather observations and published values.
#include "Utils/WeatherContext.h"

#include <cassert>
#include <iostream>
#include <type_traits>

namespace
{
	using namespace WeatherContext;
	constexpr float invalid = std::numeric_limits<float>::quiet_NaN();
	constexpr float infinity = std::numeric_limits<float>::infinity();

	void TestProgress()
	{
		static_assert(Blend{ 2, 1, 0.25f }.rawLerp == 1.f);
		History history;
		const auto unknown = history.Observe(1, 0, 0.5f, 0.2f);
		assert(!unknown.previousWeatherId && unknown.rawLerp == 1.f);
		assert(history.Observe(1, 0, 1.f).rawLerp == 1.f);
		const auto start = history.Observe(2, 0, 0.1f, 0.25f);
		assert(start.previousWeatherId == 1 && start.lerp == 0.1f && start.rawLerp == 0.25f);
		assert(history.Observe(2, 1, 0.3f).rawLerp == 0.3f);
		for (float raw : { invalid, infinity, -infinity })
			assert(history.Observe(2, 1, 0.4f, raw).rawLerp == 0.4f);
		assert(history.Observe(2, 1, 0.5f, -1.f).rawLerp == 0.f);
		assert(history.Observe(2, 1, 0.5f, 2.f).rawLerp == 1.f);
		const auto retained = history.Observe(2, 0, 0.9f, 0.75f);
		assert(retained.previousWeatherId == 1 && retained.rawLerp == 0.75f);
		assert(history.Observe(2, 1, 1.f, 0.9f).rawLerp == 1.f);
		assert(history.Observe(2, 2, 0.1f, 0.2f).rawLerp == 1.f);
		assert(history.Observe(2, 1, invalid, 0.5f).rawLerp == 1.f);
		assert(history.Observe(0, 1, 0.5f, 0.5f).rawLerp == 1.f && !history.previous);
	}

	void TestState()
	{
		static_assert(kChannelCount == 9);
		static_assert(ParseChannel("clouds") == Channel::Clouds);
		static_assert(ParseChannel("lightning") == Channel::Lightning);
		static_assert(!ParseChannel("Wind") && !ParseChannel("") && !ParseChannel("fog "));
		static_assert(std::is_same_v<decltype(State::currentFamily), std::string>);
		static_assert(std::is_same_v<decltype(State::previousFamily), std::string>);
		static_assert(std::is_same_v<decltype(State::activeBiome), std::string>);
		const Snapshot scene;
		assert(!scene.region && scene.worldZ == 0.f && scene.altitude == 0.f);
		State state;
		assert(!state.valid && !state.usedFallback && !state.previousUsedFallback);
		for (std::size_t i = 0; i < kChannelCount; ++i) {
			assert(ParseChannel(kChannelNames[i]) == static_cast<Channel>(i));
			assert(state.channelWeights[i] == 1.f);
		}
		state.channelWeights = { -0.1f, 0.4f, 1.2f, invalid, infinity, -infinity, 1.f, 1.f, 1.f };
		state.altitudeMeters = -infinity;
		state.Sanitize();
		assert((state.channelWeights == std::array{ 0.f, 0.4f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f }));
		assert(state.altitudeMeters == 0.f);
		state.altitudeMeters = -5.f;
		state.Sanitize();
		assert(state.altitudeMeters == -5.f);
	}
}

int main()
{
	TestProgress();
	TestState();
	std::cout << "Weather context state checks passed\n";
}
