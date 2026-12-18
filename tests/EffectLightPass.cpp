// Standalone C++20 test of the light list consumed by a queued effect pass.
#include "Features/LightLimitFix/EffectLightPass.h"

#include <array>
#include <cassert>
#include <iostream>

namespace
{
	using namespace LLFEffectPass;

	// The Riverwood mill mist pass from the transition crash.
	constexpr auto mist = 0x400510F3u;
	// SmallCookingPot "jet04" is a lit triangle mesh in Candlehearth Hall.
	constexpr auto jet = 0x401D017Fu;
	static_assert(((jet - EffectStart) & Particles) == 0u);
	static_assert(UsesEffectLights(jet));
	static_assert(UsesEffectLights(mist));
	static_assert(UsesEffectLights(EffectStart + Lighting + Particles));
	static_assert(!UsesEffectLights(mist - Lighting));
	static_assert(UsesEffectLights(mist - Particles));
	static_assert(!UsesEffectLights(mist + Membrane));
	static_assert(!UsesEffectLights(jet + Membrane));
	static_assert(!UsesEffectLights(jet - Lighting));
	static_assert(!UsesEffectLights(mist - EffectStart));  // Utility.
	static_assert(!UsesEffectLights(mist + 0x08000001u));  // Lighting shader.
	static_assert(!UsesEffectLights(0));

	struct Light
	{
		const int* light;
	};
}

int main()
{
	const int value = 0;
	Light attached{ &value };
	Light detached{};
	Light* const states[]{ nullptr, &attached, &detached };
	constexpr auto live = [](const Light*) { return true; };
	assert(DetachedLightSlot<Light>(nullptr, 5, live) == -1);
	Light* one[]{ &detached };
	assert(DetachedLightSlot(one, 0, live) == -1);
	assert(DetachedLightSlot(one, 1, live) == 0);
	one[0] = &attached;
	assert(DetachedLightSlot(one, 1, live) == -1);
	Light* unlit[]{ nullptr, &detached };
	assert(DetachedLightSlot(unlit, 2, live) == -1);
	Light removed{ &value };
	Light* queued[]{ &attached, nullptr, &removed };
	const auto current = [&](const Light* entry) { return entry != &removed; };
	assert(DetachedLightSlot(queued, 3, live) == -1);
	assert(DetachedLightSlot(queued, 3, current) == 2);
	assert(DetachedLightSlot(queued, 2, current) == -1);

	// Check every combination of empty, attached and detached slots, including
	// a sixth light that the effect cannot address. The list must stay untouched.
	for (int pattern = 0; pattern < 729; ++pattern) {
		std::array<Light*, 6> lights{};
		int code = pattern;
		int first = -1;
		for (int i = 0; i < 6; ++i) {
			const int state = code % 3;
			code /= 3;
			lights[i] = states[state];
			if (state == 2 && first < 0 && i < 5 && lights[0])
				first = i;
		}
		const auto before = lights;
		for (int count = 0; count <= 255; ++count) {
			assert(DetachedLightSlot(lights.data(), count, live) == (first < count ? first : -1));
			assert(before == lights);
		}
	}
	std::cout << "Lit mesh and particle techniques and 186624 scene-light layouts passed\n";
}
