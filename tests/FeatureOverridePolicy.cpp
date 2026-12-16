// Standalone C++20 test with src on the include path.
#include "FeatureOverridePolicy.h"

#include <cassert>
#include <iostream>
#include <thread>
#include <type_traits>

using namespace FeatureOverride;

static_assert(std::is_trivial_v<ExternalOverlaySnapshot> && std::is_standard_layout_v<ExternalOverlaySnapshot>);
static_assert(Bit(Slot::None) == 0 && Bit(Slot::Count) == 0);
static_assert(Bit(static_cast<Slot>(64)) == 0);

int main()
{
	assert(!IsOwned(Slot::None) && !IsOwned(Slot::CloudShadows));
	assert(!GetSnapshot().loaded);

	// A selected pipeline can be waiting for shader reload or suspended in a menu.
	Publish(ResolveMask(true, false, false, false, 0), {});
	assert(IsOwned(Slot::PostProcessingPipeline) && !IsOwned(Slot::LinearLighting));
	Publish(ResolveMask(true, true, false, true, 0), {});
	assert(IsOwned(Slot::LinearLighting) && !IsOwned(Slot::ProceduralSun));
	assert(!IsOwned(Slot::RainRefraction) && !IsOwned(Slot::HearthFlames));

	constexpr std::array stages{ Slot::IBL, Slot::CloudShadows, Slot::HeightFog, Slot::ProceduralAurora,
		Slot::PhysicalSky, Slot::SSR, Slot::PostDoF, Slot::PostBloom, Slot::PostAdaptation };
	// Every combination, including replacement of an existing manifest with an empty one.
	for (unsigned flags = 0; flags < (1u << stages.size()); ++flags) {
		uint64_t handedOff = 0;
		for (size_t i = 0; i < stages.size(); ++i)
			if (flags & (1u << i))
				handedOff |= Bit(stages[i]);
		Publish(ResolveMask(true, true, true, false, handedOff), {});
		for (size_t i = 0; i < stages.size(); ++i)
			assert(IsOwned(stages[i]) == !(flags & (1u << i)));
		assert(IsOwned(Slot::RainRefraction) && IsOwned(Slot::LightLimitFix) && IsOwned(Slot::HearthFlames));
		assert(!IsOwned(Slot::ProceduralSun));
	}

	constexpr auto full = ResolveMask(true, true, true, true, 0);
	ExternalOverlaySnapshot preset{};
	preset.loaded = true;
	preset.ssr = { true, false, 1.5f };
	preset.fire = { 2.0f, 0.75f };
	preset.rain = { true, 3.f, .5f };
	Publish(full, preset);
	assert(IsOwned(Slot::ProceduralSun) && IsOwned(Slot::SSR));
	assert(IsOwned(Slot::IBL) && !GetSnapshot().ibl.enabled);
	const auto saved = GetSnapshot();
	assert(saved.ssr.active && !saved.ssr.enabled && saved.ssr.specularMult == 1.5f);
	assert(saved.fire.intensity == 2.f && saved.rain.motionTransparency == .5f);
	assert(!IsOwned(Slot::HDRDisplay));
	SetAutoHDR(true);
	assert(IsOwned(Slot::HDRDisplay) && IsOwned(Slot::SSR));
	SetAutoHDR(false);
	assert(!IsOwned(Slot::HDRDisplay) && IsOwned(Slot::SSR));
	Publish(0, {});
	assert(!IsOwned(Slot::SSR) && !GetSnapshot().ssr.active && saved.ssr.active);

	// Mix fast mask reads with complete copies. A torn copy would mix different generations.
	std::atomic<unsigned> ready{};
	std::atomic<bool> done{};
	std::array<std::thread, 4> readers;
	for (auto& reader : readers) {
		reader = std::thread([&] {
			++ready;
			do {
				assert(!IsOwned(Slot::None));
				const auto copy = GetSnapshot();
				assert(copy.cloudOpacity == copy.fire.intensity);
				assert(copy.ssr.specularMult == copy.pointLighting.intensity);
				assert(copy.cloudOpacity == copy.pointLighting.intensity);
			} while (!done.load());
		});
	}
	while (ready.load() != readers.size())
		std::this_thread::yield();
	for (unsigned i = 1; i <= 50000; ++i) {
		preset.cloudOpacity = preset.fire.intensity = preset.ssr.specularMult = preset.pointLighting.intensity = static_cast<float>(i);
		Publish((i & 1) ? full : 0, preset);
	}
	done = true;
	for (auto& reader : readers)
		reader.join();
	assert(GetSnapshot().pointLighting.intensity == 50000.f);
	std::cout << "PASS: external feature override policy\n";
}
