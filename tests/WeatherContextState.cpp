// Standalone C++20 checks for weather observations, published values and window light.
#include "Utils/WeatherContext.h"

#include "Utils/NativeDaylight.h"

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
		assert(!state.valid && !state.usedFallback && !state.hasPhysicalTransmittance);
		for (std::size_t i = 0; i < kChannelCount; ++i) {
			assert(ParseChannel(kChannelNames[i]) == static_cast<Channel>(i));
			assert(state.channelWeights[i] == 1.f);
		}
		for (float value : state.sunTransmittance)
			assert(value == 1.f);
		state.channelWeights = { -0.1f, 0.4f, 1.2f, invalid, infinity, -infinity, 1.f, 1.f, 1.f };
		state.sunTransmittance = { -0.5f, invalid, 1.2f };
		state.cloudCover = state.humidity = state.aerosolLoading = invalid;
		state.windSpeed = state.fogDensity = infinity;
		state.precipitation = state.stormIntensity = state.altitudeMeters = -infinity;
		state.Sanitize();
		assert((state.channelWeights == std::array{ 0.f, 0.4f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f }));
		assert((state.sunTransmittance == std::array{ 0.f, 1.f, 1.2f }));
		assert(!state.cloudCover && !state.humidity && !state.aerosolLoading && !state.windSpeed);
		assert(!state.fogDensity && !state.precipitation && !state.stormIntensity && !state.altitudeMeters);
		state.altitudeMeters = -5.f;
		state.windSpeed = 12.f;
		state.Sanitize();
		assert(state.altitudeMeters == -5.f && state.windSpeed == 12.f);
	}

	void TestRetainedZenithLight()
	{
		using namespace WeatherContext::Native;
		Conditions sky;
		// Approximate clear-sky zenith transmission with the default atmosphere.
		const Tint zenith{ 0.861323f, 0.830571f, 0.736392f };
		const WindowSky clear{ { 1 }, 1, 0, zenith };
		sky.Observe(clear, {}, 23.f);
		const auto night = sky.Evaluate(23.f, 23.f, false);
		assert(night.retained && night.day == 0.f);
		assert(night.b > night.g && night.g > night.r && night.r > 0.f);
		assert(night.b == 0.069f * zenith[2]);

		const auto noon = sky.Evaluate(12.f, 36.f, true);
		assert(night.transmissionR == noon.transmissionR && night.transmissionG == noon.transmissionG &&
			   night.transmissionB == noon.transmissionB);

		// Enter at 05:54, with the sun still below the horizon. Only the retention
		// fade can change the weather tint as the room brightens toward 08:00.
		sky.Observe(clear, {}, 5.9f);
		const auto entry = sky.Evaluate(5.9f, 5.9f, true);
		const auto dawn = sky.Evaluate(6.9f, 6.9f, false);
		const auto morning = sky.Evaluate(7.9f, 7.9f, false);
		assert(dawn.retained && morning.retained);
		assert(dawn.transmissionR == entry.transmissionR && dawn.transmissionG == entry.transmissionG &&
			   dawn.transmissionB == entry.transmissionB);
		assert(dawn.r > 0.5f && dawn.g > 0.35f && dawn.b > 0.25f);
		assert(morning.r > 0.75f && morning.g > 0.75f && morning.b > 0.7f);
		const auto faded = Mix(Conditions::neutral, { entry.transmissionR, entry.transmissionG, entry.transmissionB }, 1.f - Smooth(1.f / 3.f));
		assert(morning.transmissionR == faded[0] && morning.transmissionG == faded[1] && morning.transmissionB == faded[2]);
	}

	void TestAtmosphere()
	{
		using namespace WeatherContext::Native;
		Conditions sky;
		const Tint transmission{ 0.8f, 0.5f, 0.25f };
		const auto tint = Mix(DefaultTint(1), DefaultTint(4), 0.25f);
		sky.Observe({ { 2, 1, 0.25f, 0.4f }, 4, 1, transmission }, {}, 48.f);
		const auto exterior = sky.Evaluate(12.f, 48.f, true);
		assert(exterior.r == tint[0] * transmission[0] && exterior.g == tint[1] * transmission[1] && exterior.b == tint[2] * transmission[2]);
		const auto room = sky.Evaluate(12.f, 49.f, false);
		assert(room.retained && room.r == exterior.r && room.g == exterior.g && room.b == exterior.b);
		const auto changed = sky.Evaluate(12.f, 49.f, false, [](Id) -> std::optional<Tint> { return Tint{ 1.f, 1.f, 1.f }; });
		assert(changed.transmissionR == transmission[0] && changed.transmissionG == transmission[1] && changed.transmissionB == transmission[2]);
		const auto faded = sky.Evaluate(12.f, 50.5f, false);
		assert(faded.retained && faded.r == std::lerp(Conditions::neutral[0], exterior.r, 0.5f));
		const auto expired = sky.Evaluate(12.f, 52.f, false);
		assert(!expired.retained && expired.r == Conditions::neutral[0]);
		sky.Observe({ { 2, 1, 0.25f }, 4, 1 }, {}, 53.f);
		const auto native = sky.Evaluate(12.f, 53.f, true);
		assert(native.r == tint[0] && native.g == tint[1] && native.b == tint[2]);
	}
}

int main()
{
	TestProgress();
	TestState();
	TestAtmosphere();
	TestRetainedZenithLight();
	std::cout << "Weather context state checks passed\n";
}
