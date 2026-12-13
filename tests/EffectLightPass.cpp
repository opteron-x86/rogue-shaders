// Standalone C++20 test of the light list consumed by a queued effect pass.
#include "Features/LightLimitFix/EffectLightPass.h"
#include "Features/LightLimitFix/InteriorEffects.h"

#include <array>
#include <cassert>
#include <iostream>

namespace
{
	using namespace LLFInteriorEffects;
	static_assert(Mask(false, false, false) == 0);
	static_assert(Mask(true, true, false) == (Glow | LowMist));
	static_assert(Mask(false, false, true) == Beam);
	static_assert(TextureLayers(R"(Textures\Effects\GlowSoft01.DDS)") == Glow);
	constexpr auto shared = TextureLayers("textures/effects/cloudtilelight.dds");
	static_assert(shared == (LowMist | Beam));
	static_assert(TextureLayers("textures/effects/cloudtilelight_dim.dds") == Beam);
	static_assert(TextureLayers("textures/effects/dusttiny.dds") == None);
	static_assert(TextureLayers("textures/effects/dusttiny_dimmer.dds") == None);
	static_assert(TextureLayers("textures/effects/cloudtest.dds") == Beam);
	static_assert(TextureLayers("textures/effects/smokeparticles01.dds") == None);
	static_assert(TextureLayers("textures/effects/fxfireanim04loop.dds") == None);
	static_assert(TextureLayers("textures/mod/glowsoft01.dds") == None);
	static_assert(TextureLayers(R"(textures\effects\GlowSlightFlash.dds)") == Glow);
	static_assert(TextureLayers(R"(textures\effects\CandleGlow01.dds)") == Glow);
	static_assert(TextureLayers(R"(textures\effects\CandleFlame01.dds)") == None);
	static_assert(CandleGlow(R"(textures\effects\CandleGlow01.dds)", "CandleGlow01"));
	static_assert(!CandleGlow(CandleGlowTexture, "CandleFlame01"));
	static_assert(!CandleGlow("textures/mod/candleglow01.dds", "CandleGlow01"));
	static_assert(!CandleGlow("textures/effects/candleflame01.dds", "CandleGlow01"));
	static_assert(TextureLayers(R"(Textures\EmbersHD\mx_lightglow05.dds)") == FireDisc);
	static_assert((FireDisc & Mask(true, true, true)) == 0);
	static_assert(TextureLayers("textures/embershd/mx_fireatlas02.dds") == None);
	static_assert(TextureLayers("textures/embershd/mx_smoke02.dds") == None);
	constexpr auto campfire = "clutter/woodfires/campfire01burning.nif";
	static_assert(EmbersFireDisc("Skyrim.esm", 0x35F49, campfire, "mx_glow01", "Glow01:0"));
	static_assert(!EmbersFireDisc("Skyrim.esm", 0x35F49, campfire, "Glow01", "Glow01:0"));
	static_assert(!EmbersFireDisc("Skyrim.esm", 0x35F49, campfire, "mx_glow01", "mx_logs"));
	static_assert(!EmbersFireDisc("Other.esp", 0x35F49, campfire, "mx_glow01", "Glow01:0"));
	constexpr auto bowl = R"(Effects\FXFireWithEmbers01_Lite.NIF)";
	static_assert(EmbersFireDisc("Skyrim.esm", 0xCD823, bowl, "Glow01", "Glow01:0"));
	static_assert(!EmbersFireDisc("Unrelated.esp", 0xCD823, bowl, "Glow01", "Glow01:0"));
	static_assert(!EmbersFireDisc("Skyrim.esm", 0xCD823, bowl, "Smoke02", "Glow01:0"));
	static_assert(!EmbersFireDisc("Skyrim.esm", 0xCD823, bowl, "Glow01", "EmbersPile"));
	static_assert(!EmbersFireDisc("Skyrim.esm", 0x33DA9, bowl, "Glow01", "Glow01:0"));
	static_assert(!EmbersFireDisc("Skyrim.esm", 0x1094AB, "effects/fxfiresovngarde.nif", "glow", "glow:0"));
	static_assert(EmbersFireDisc("Embers XD.esp", 0x19F741, "effects/fxfirewithembers01_brazier.nif", "Glow01", "Glow01:0"));
	static_assert(EmbersFireDisc("Embers XD.esp", 0x135210, "effects/fxfirepit01.nif", "Glow03", "Glow01:0"));
	static_assert(!EmbersFireDisc("Embers XD.esp", 0x135210, "effects/fxfirepit01.nif", "Glow04", "Glow01:0"));
	static_assert(FireGlow(0x33DA4, R"(Effects\FXfireWithEmbers01.nif)", "glow:0"));
	static_assert(FireGlow(0xCD823, "effects/fxfirewithembers01_lite.nif", "Glow04:0"));
	static_assert(!FireGlow(0xCD823, "effects/fxfirewithembers01_lite.nif", "Flames02grant07:0"));
	static_assert(!FireGlow(0x01033DA4, "effects/fxfirewithembers01.nif", "glow:0"));
	static_assert(!FireGlow(0x33DA4, "other/fxfirewithembers01.nif", "glow:0"));
	constexpr auto shaft = R"(Effects\Ambient\FXAmbBeamDust01.nif)";
	static_assert(IsStockEffect(shared & Beam, 0x65121, shaft));
	static_assert(!IsStockEffect(shared & LowMist, 0x65121, shaft));
	static_assert(!IsStockEffect(shared & Beam, 0x7776F, "effects/ambient/fxmistlow01long.nif"));
	static_assert(!IsStockEffect(shared, 0x65128, shaft));
	static_assert(!IsStockEffect(shared, 0x65121, "effects/ambient/fxambbeamdust05.nif"));
	static_assert(IsStockEffect(Beam, 0xA696E, "effects/ambient/fxambbeamdustbig_dim02.nif"));
	static_assert(!IsStockEffect(Beam, 0x01065121, shaft));

	constexpr auto roundGlow = R"(Effects\Ambient\FXGlowFillRndLitBrt.nif)";
	static_assert(IsStockEffect(Glow, 0x2EB11, roundGlow));
	static_assert(IsStockEffect(Glow, 0x75DD8, "effects/ambient/fxglowflatrndxdim.nif"));
	static_assert(IsStockEffect(LowMist, 0x7776F, "effects/ambient/fxmistlow01long.nif"));
	static_assert(IsStockEffect(LowMist, 0x16442, "effects/ambient/fxmistlow02adjust.nif"));
	static_assert(IsStockEffect(LowMist, 0xAAEDA, "effects/ambient/fxmistlow01long_inverted.nif"));
	static_assert(IsStockEffect(Beam, 0xA6C3B, "effects/ambient/fxambbeamslowfog00.nif"));
	static_assert(IsStockEffect(Beam, 0xA6C4E, "effects/ambient/fxambbeamslowfogbig_dim04.nif"));
	static_assert(IsStockEffect(Beam, 0xAA8F6, "effects/ambient/fxambbeamslowfogbrt01.nif"));
	static_assert(!IsStockEffect(Glow, 0x12EB11, roundGlow));
	static_assert(!IsStockEffect(Glow, 0x0102EB11, roundGlow));
	static_assert(!IsStockEffect(Glow, 0x2EB11, "effects/mod/fxglowfillrndlitbrt.nif"));
	static_assert(!IsStockEffect(LowMist, 0x2EB11, roundGlow));
	static_assert(!IsStockEffect(LowMist, 0x7776F, "effects/ambient/fxmistlow01longwet.nif"));
	static_assert(!IsStockEffect(Beam, 0xA6C3B, "effects/ambient/fxambbeamslowfog01.nif"));
	static_assert(!IsStockEffect(Beam, 0xA6C4F, "effects/ambient/fxambbeamslowfogbig_dim05.nif"));
	static_assert(!IsStockEffect(Beam, 0, ""));
}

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
