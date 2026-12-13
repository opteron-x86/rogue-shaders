// Standalone C++20 tests of the draw whitelist and packed smoke bounds.
#include "Features/SparseVolumetrics/HearthSource.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <iostream>
#include <limits>

namespace
{
	using namespace HearthSource;
	using LLFInteriorEffects::FireModel;
	constexpr auto mainAtlas = R"(textures\EmbersHD\mx_fireatlas02.dds)";
	constexpr auto smoke = R"(textures\EmbersHD\mx_smoke02.dds)";
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:1", "pFXfireWithEmbers:1", true) == Layer::Flame);
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:3", "pFXfireWithEmbers:2", true) == Layer::Flame);
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:1", "pFXfireWithEmbers:2", true) == Layer::Other);
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:1", "pFXfireWithEmbers:1", false) == Layer::Other);
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:1", "Sparks", true) == Layer::Other);
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:1", "", true) == Layer::Other);
	static_assert(Classify(smoke, "SmokeSm01", "SmokeSm", true) == Layer::Smoke);
	static_assert(Classify(smoke, "Smoke02", "Smoke", true) == Layer::Smoke);
	static_assert(Classify(smoke, "Smoke02", "Smoke", false) == Layer::Other);
	static_assert(Classify(smoke, "Smoke02", "Spell", true) == Layer::Other);
	static_assert(Classify("textures/effects/fxfireatlas04.dds", "Flames02grant04", "Flames02grant04:1", false) == Layer::Flame);
	static_assert(Classify("textures/effects/vaportile01.dds", "Flames02grant04", "Flames02grant04:0", false) == Layer::Other);
	static_assert(LiteFlame("textures/effects/vaportile01.dds", "Flames02grant07", "Flames02grant07:0", R"(Textures\Effects\gradients\GradFlame01.dds)"));
	static_assert(!LiteFlame("textures/effects/vaportile01.dds", "Flames02grant07", "Flames02grant07:0", "textures/effects/gradients/gradhotcoals.dds"));
	static_assert(FireModel("Skyrim.esm", 0xCD823, R"(Effects\FXFireWithEmbers01_lite.nif)"));
	static_assert(!FireModel("unrelated.esp", 0xCD823, R"(Effects\FXFireWithEmbers01_lite.nif)"));
	static_assert(!FireModel("Skyrim.esm", 0xCD823, R"(Effects\FXFireWithEmbers01.nif)"));
	static_assert(Key{ 10, 2, 1 } != Key{ 10, 2, 7 });
	static_assert(Key{ 10, 2, 1 } != Key{ 12, 2, 1 });
	static_assert(Key{ 10, 2, 1 } != Key{ 10, 3, 1 });
	static_assert(Size(0x33DA9).Fits(3.27f));  // JK's Dragonsreach with Lux
	static_assert(Size(0xE92FF).Fits(3.f));
	static_assert(!Size(0xE92FF).Fits(3.27f));
	static_assert(!Size(0x33DA9).Fits(0.24f));
	static_assert(!Size(0x33DA9).Fits(5.f));
	static_assert(!Size(0x33DA9).Fits(std::numeric_limits<float>::quiet_NaN()));
	static_assert(!Size(0x33DA9).Fits(std::numeric_limits<float>::infinity()));
}

int main()
{
	// All nonempty projected occupancy masks on one 16-voxel axis,
	// including both halo voxels. Verify the full trilinear footprint.
	constexpr unsigned masks = (1u << 18) - 1;
	for (unsigned bits = 1; bits <= masks; ++bits) {
		const unsigned lo = std::max(std::countr_zero(bits) - 2, 0);
		const unsigned hi = std::min<unsigned>(std::bit_width(bits), 16);
		assert(lo < hi);
		unsigned packed = 0;
		for (unsigned i = 0; i < 3; i++)
			packed |= lo << (5 * i) | hi << (15 + 5 * i);
		for (unsigned i = 0; i < 3; i++) {
			assert(((packed >> (5 * i)) & 31) == lo);
			assert(((packed >> (15 + 5 * i)) & 31) == hi);
		}
		for (unsigned i = 0; i < 18; i++) {
			if (bits & (1u << i)) {
				const float center = static_cast<float>(i) - .5f;
				assert(lo <= std::max(0.f, center - 1.f));
				assert(hi >= std::min(16.f, center + 1.f));
			}
		}
	}
	std::cout << masks << " nonempty voxel masks checked\n";
}
