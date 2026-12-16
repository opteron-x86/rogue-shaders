// Standalone C++20 checks for the production split policy and shared shader math.
#include "../src/Features/InteriorSun/Settings.h"
#include "../src/Features/ShadowOptimizations/ShadowSplits.h"

#include <bit>
#include <cassert>
#include <limits>

namespace PCSS
{
	using std::clamp;
	using std::max;
}
#include "../package/Shaders/Common/PCSS.hlsli"

namespace WindowShadow
{
	using uint = std::uint32_t;
	float asfloat(uint bits) { return std::bit_cast<float>(bits); }
	uint asuint(float value) { return std::bit_cast<uint>(value); }
	float rcp(float value) { return 1.0f / value; }
	float saturate(float value) { return std::clamp(value, 0.0f, 1.0f); }
	float round(float value) { return std::nearbyint(value); }
}
#include "../package/Shaders/Common/WindowShadow.hlsli"

namespace
{
	void TestPracticalSplits()
	{
		using namespace ShadowSplits;
		const Range full{ 8, 8000 };
		const auto linear = Practical(full, 8, 8000, 0, 3);
		const auto logarithmic = Practical(full, 8, 8000, 1, 3);
		const auto practical = Practical(full, 8, 8000, 0.75f, 3);
		assert(linear.end[0] == 2672);
		assert(std::abs(logarithmic.end[0] - 80) < 0.001f);
		assert(std::abs(logarithmic.end[1] - 800) < 0.001f);
		assert(std::abs(practical.end[0] - 728) < 0.001f);
		assert(Practical(full, 8, 8000, -1, 3) == linear);
		assert(Practical(full, 8, 8000, 2, 3) == logarithmic);
		assert(Practical(full, 8, 8000, std::numeric_limits<float>::quiet_NaN(), 3) == practical);
		assert(Practical(full, 8, 8, 1, 3) == Layout{});
		assert(Practical(full, 8, 8000, 1, 4) == Layout{});
		assert(Practical({}, 8, 8000, 1, 2) == Layout{});
		for (auto count : { 2u, 3u })
			for (float lambda : { 0.0f, 0.75f, 1.0f })
				for (auto range : { Range{ 0.1f, 1.0f }, Range{ 3, 600 }, full, Range{ 10000, 20000 } }) {
					const auto splits = Practical(range, 8, 8000, lambda, count);
					assert(splits.start[0] == 8 && splits.end[count - 1] == 8000);
					for (uint32_t i = 1; i < count; ++i) {
						assert(splits.start[i] > splits.start[i - 1]);
						assert(splits.start[i] < splits.end[i - 1]);
						assert(splits.end[i - 1] < splits.end[i]);
						for (float slopeSq : { 0.2f, 1.3f, 4.0f }) {
							const auto sphere = Fit(splits.start[i], splits.end[i], slopeSq);
							for (float z : { splits.start[i], splits.end[i] })
								assert(std::hypot(z - sphere.centerDepth, z * std::sqrt(slopeSq)) <= sphere.extent);
						}
					}
				}
	}

	void TestCacheStability()
	{
		using namespace ShadowSplits;
		History history;
		assert(!history.Update({ 8, 0 }));
		assert(!history.Update({ 1, std::numeric_limits<float>::infinity() }));
		// Straddle two bucket boundaries for long enough that an EMA alone
		// would cross them repeatedly, even under a slow oscillation.
		assert(history.Update({ 20, 4160 }));
		const auto stable = history.stable;
		const auto cached = Practical(stable, 4, 8000, 0.75f, 3);
		for (int frame = 0; frame < 600; ++frame) {
			const float jitter = frame % 60 < 30 ? -1.0f : 1.0f;
			assert(!history.Update({ 20 + jitter, 4160 + 6 * jitter }));
			assert(history.stable == stable);
			const auto live = Practical(history.stable, 4, 8000, 0.75f, 3);
			assert(live == cached);
			for (auto i : { 1, 2 })
				assert(!SpanChanged(Fit(live.start[i], live.end[i], 1.2f).extent, Fit(cached.start[i], cached.end[i], 1.2f).extent));
		}
		history.Update({ 8, 900 });
		assert(history.filtered.maxZ > 900 && history.filtered.maxZ < 4166);
		for (int i = 0; i < 100; ++i)
			history.Update({ 8, 900 });
		const auto changed = Practical(history.stable, 4, 8000, 0.75f, 3);
		assert(changed.end[0] < cached.end[0]);
		assert(SpanChanged(Fit(changed.start[1], changed.end[1], 1.2f).extent, Fit(cached.start[1], cached.end[1], 1.2f).extent));
		assert(!SpanChanged(1050, 1000) && SpanChanged(1051, 1000));
	}

	void TestPenumbra()
	{
		constexpr float texel = 1.0f / 1024;
		for (bool directional : { true, false }) {
			const auto radius = [&](float z) { return PCSS::Penumbra(0.8f, z, 0.01f, texel, directional); };
			assert(radius(0.8f) == 1.5f * texel && radius(0.9f) == radius(0.8f));
			assert(radius(0.7f) <= radius(0.6f) && radius(0.5f) < radius(0.3f));
			assert(std::isfinite(radius(0)) && radius(0) <= 12 * texel);
			assert(PCSS::Penumbra(0.8f, 0.1f, 1, texel, directional) == 12 * texel);
			assert(PCSS::Penumbra(0.8f, 0.8f, 0.01f, texel, directional, 2.5f * texel) == 2.5f * texel);
			assert(PCSS::Penumbra(0.8f, 0.8f, 0.01f, texel, directional, 20.0f * texel) == 12.0f * texel);
		}
		assert(PCSS::Penumbra(0.8f, 0.4f, 0.01f, texel, false) == 0.01f);
	}

	void TestTransmission()
	{
		using namespace WindowShadow;
		const std::array<float, 3> rgb{ 1, 0.5f, 0.125f };
		for (float c : rgb) {
			const float encoded = Transmission(c, 0.5f, 0.25f, 1, true);
			assert(encoded == c * 0.75f);
			assert(ApplyTransmission(encoded, true) == encoded);
			assert(ApplyTransmission(encoded, false) == 1);
			assert(Transmission(c, 0.5f, 0, 0, true) == 0.5f);
			assert(Transmission(c, 0.5f, 1, 1, true) == 0);
			assert(Transmission(c, 0.5f, 0, 1, false) == 1);
			assert(Transmission(c, 0.5f, 1, 1, false) == c);
		}
		InteriorSunSettings settings;
		settings.ColoredShadowSaturation = std::numeric_limits<float>::infinity();
		settings.Sanitize();
		assert(settings.ColoredShadowSaturation == 1 && settings.EnableColoredWindowShadows);
		using InteriorSunWindows::Rule;
		assert(!Rule::Parse({ { "colored", 1 } }));
		assert(!Rule::Parse(nullptr)->colored.has_value());
		assert(Rule::Parse({ { "colored", false } })->colored == false);
	}
}

int main()
{
	TestPracticalSplits();
	TestCacheStability();
	TestPenumbra();
	TestTransmission();
}
