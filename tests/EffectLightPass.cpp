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
	static_assert(IsLitParticle(mist));
	static_assert(IsLitParticle(EffectStart + Lighting + Particles));
	static_assert(!IsLitParticle(mist - Lighting));
	static_assert(!IsLitParticle(mist - Particles));
	static_assert(!IsLitParticle(mist + Membrane));
	static_assert(!IsLitParticle(mist - EffectStart));  // Utility.
	static_assert(!IsLitParticle(mist + 0x08000001u));  // Lighting shader.
	static_assert(!IsLitParticle(0));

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
	assert(DetachedLightSlot<Light>(nullptr, 5) == -1);
	Light* one[]{ &detached };
	assert(DetachedLightSlot(one, 0) == -1);
	assert(DetachedLightSlot(one, 1) == 0);
	one[0] = &attached;
	assert(DetachedLightSlot(one, 1) == -1);
	Light* unlit[]{ nullptr, &detached };
	assert(DetachedLightSlot(unlit, 2) == -1);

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
			assert(DetachedLightSlot(lights.data(), count) == (first < count ? first : -1));
			assert(before == lights);
		}
	}
	std::cout << "Lit particle technique and 186624 scene-light layouts passed\n";
}
