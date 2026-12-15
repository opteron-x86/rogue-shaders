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
	static_assert(Key{ 10, 2, 1, 3 } != Key{ 10, 2, 1, 4 });
	constexpr auto small = Size("effects/fxfirewithembers02.nif");
	constexpr auto large = Size("effects/fxfirewithemberslogs04.nif");
	static_assert(small.radius == 18.f && small.height == 49.f);
	static_assert(large.z == 22.f && large.height == 73.f);
	static_assert(Size(R"(Meshes\_PGPatcher_Dups\2\Clutter\WoodFires\CampFire01LandBurning.nif)").kind == Kind::Campfire);
	static_assert(Size("clutter/woodfires/campfire01burning.nif").Fits(3.f));
	constexpr auto camp = "clutter/woodfires/campfire01burning.nif";
	constexpr auto stack = Size(camp, "textures/effects/fxfireatlas02.dds");
	static_assert(stack.height > Size(camp, mainAtlas).height);
	static_assert(stack.z == Size(camp, "textures/effects/fxfirecolumnanimloop.dds").z);
	static_assert(stack.Fits(1.f) && !stack.Fits(4.f));
	static_assert(Size("clutter/woodfires/campfire01.nif").kind == Kind::Unknown);
	static_assert(Size("effects/fxfirepit01.nif").kind == Kind::Pit);
	static_assert(Size("clutter/giant/giantcampfire01burningnoland.nif").Fits(1.f));
	constexpr auto barePile = "clutter/giant/giantcampfire01burningnoland.nif";
	constexpr auto stock = Size(barePile, "textures/effects/fxfirescrolltile02.dds");
	constexpr auto embers = Size(barePile, mainAtlas);
	static_assert(stock.kind == Kind::Giant && stock.radius == 168.f && stock.height == 464.f);
	static_assert(embers.kind == Kind::Giant && embers.radius == 128.f && embers.height == 365.f);
	static_assert(Size(barePile, "textures/effects/fxfireanim04loop.dds").height == stock.height);
	static_assert(Size("clutter/giant/giantcampfire01burning.nif", mainAtlas).height == stock.height);
	static_assert(Size("architecture/solitude/clutter/slighthousefire.nif").height == 670.f);
	static_assert(!Size("clutter/giant/giantcampfire01burning.nif").Fits(2.f));
	static_assert(!Size("fx/play/effects/fxfirewithembers02.nif").Fits(1.f));
	static_assert(!Size("effects/fxfirewithembers02toggle.nif").Fits(1.f));
	static_assert(!Size("effects/tg09nocturnalfxfirepurple.nif").Fits(1.f));
	static_assert(!Size("effects/fxfiresovngarde.nif").Fits(1.f));
	static_assert(!Size("actors/atronachflame/character assets/atronachflame.nif").Fits(1.f));
	static_assert(!Size("_pgpatcher_dups/../effects/fxfirewithembers01.nif").Fits(1.f));
	static_assert(!Size("_pgpatcher_dups/0123").Fits(1.f));
	static_assert(!Size("_pgpatcher_dups//effects/fxfirewithembers01.nif").Fits(1.f));
	static_assert(Classify("textures/effects/fxfireatlas02.dds", "FlamesSmall02-Emitter", "FlamesSmall02", true) == Layer::Flame);
	static_assert(Classify("textures/effects/fxfirecolumnanimloop.dds", "Firearticles01-Emitter", "Firearticles01", true) == Layer::Flame);
	static_assert(Classify("textures/effects/fxfirecolumnanimloop.dds", "Firearticles01-Emitter", "Firearticles", true) == Layer::Other);
	static_assert(Classify(mainAtlas, "FXfireWithEmbers:8", "pFXfireWithEmbers:8", true) == Layer::Flame);
	static_assert(Classify(mainAtlas, "Flames03-02", ":84", true) == Layer::Flame);
	static_assert(Classify(mainAtlas, "Flames03-03", ":84", true) == Layer::Other);
	static_assert(Classify("textures/effects/fxfireatlas04.dds", "L2_Flames01", "L2_Flames01:3", false) == Layer::Flame);
	static_assert(Classify("textures/effects/fxfireatlas04.dds", "L2_Flames01", "L2_Flames01:4", false) == Layer::Other);
	static_assert(Classify("textures/effects/glowslightflash.dds", "Glow01", "Glow01:0", false) == Layer::Halo);
	static_assert(Classify("textures/effects/glowslightflash.dds", "Glow02", "Glow02:0", false) == Layer::Halo);
	static_assert(Classify("textures/effects/glowslightflash.dds", "Glow02", "Glow02:1", false) == Layer::Other);
	static_assert(Classify("textures/effects/woodfires01_g.dds", "Glow", "Glow:2", false) == Layer::Other);
	constexpr auto hand = "textures/effects/fxfireatlas04.dds";
	static_assert(AddOnName("AddOnNode49@#0", true));
	static_assert(AddOnName("AddOnNode49@#12", true));
	static_assert(AddOnName("AddOnNode46", false));
	static_assert(!AddOnName("AddOnNode46", true));
	static_assert(!AddOnName("AddOnNode49@#", true));
	static_assert(!AddOnName("AddOnNode490", true));
	static_assert(!AddOnName("AddOnNode49@#a", true));
	static_assert(!AddOnName("AddOnNode46:0", false));
	static_assert(MasterTorchEmitterName("AddOnNode46"));
	static_assert(MasterTorchEmitterName("addonnode46@#12"));
	static_assert(MasterTorchEmitterName("AddOnNode46:0"));
	static_assert(MasterTorchEmitterName("ADDONNODE46:123"));
	static_assert(MasterTorchEmitterName("TorchFire"));
	static_assert(!MasterTorchEmitterName("AddOnNode46:"));
	static_assert(!MasterTorchEmitterName("AddOnNode46:1a"));
	static_assert(!MasterTorchEmitterName("AddOnNode46@#"));
	static_assert(!MasterTorchEmitterName("AddOnNode460"));
	static_assert(!MasterTorchEmitterName("AddOnNode49"));
	static_assert(!MasterTorchEmitterName("TorchFireSpell"));

	constexpr auto stockTorch = R"(Meshes\Weapons\Torch\Torch.nif)";
	constexpr auto embersTorch = R"(Meshes\_PGPatcher_Dups\4\EmbersXD\MX_Torch01.nif)";
	constexpr auto wallTorch = R"(Clutter\Common\TorchSconce01.nif)";
	static_assert(IsTorchModelPath(stockTorch, true) && IsTorchModelPath(stockTorch, false));
	static_assert(IsTorchModelPath(embersTorch, true) && !IsTorchModelPath(embersTorch, false));
	static_assert(IsTorchModelPath(wallTorch, false) && !IsTorchModelPath(wallTorch, true));
	static_assert(IsTorchModelPath("clutter/common/torchpermanent01.nif", false));
	static_assert(IsTorchModelPath("clutter/common/removabletorch01.nif", false));
	static_assert(IsTorchModelPath("Lux/WallTorch02.nif", false));
	static_assert(IsTorchModelPath("SMIM/Weapons/Torch/alternate.nif", false));
	static_assert(!IsTorchModelPath("weapons/torch/lantern.nif", true));
	static_assert(!IsTorchModelPath("clutter/torchlamp.nif", true));
	static_assert(!IsTorchModelPath("clutter/candletorch.nif", true));
	static_assert(!IsTorchModelPath("clutter/common/walltorchlantern.nif", false));
	static_assert(!IsTorchModelPath("clutter/common/sconce.nif", false));
	static_assert(!IsTorchModelPath("", true));

	constexpr auto embersFlame = R"(Textures\EmbersHD\MX_TorchFire01.dds)";
	static_assert(Attached(embersFlame, "TorchFire", "TorchFire01", "", true) == Attachment::Sconce);
	static_assert(IsTorchFlameFallback(embersFlame, "TorchFire01", false));
	static_assert(IsTorchFlameFallback("textures/Inferno/FireAtlas.dds", "Particles", true));
	static_assert(IsTorchFlameFallback("Textures/Lux/GlowSoft.dds", "Billboard01", false));
	static_assert(IsTorchFlameFallback("textures/rudy/torch.dds", "Flame01", false));
	static_assert(IsTorchFlameFallback("textures/effects/flame.dds", "", true));
	static_assert(!IsTorchFlameFallback("textures/effects/torch.dds", "Shaft", false));
	static_assert(!IsTorchFlameFallback("textures/effects/dust.dds", "TorchFire", true));
	static_assert(!IsTorchFlameFallback("textures/magic/fire.dds", "Flames", true));
	static_assert(!IsTorchFlameFallback("textures/effects/fireSmoke.dds", "Flame", false));
	static_assert(!IsTorchFlameFallback("textures/EmbersHD/mx_TorchEmbers.dds", "Flame", true));
	static_assert(!IsTorchFlameFallback("textures/effects/glowsoft01.dds", "pFireEmberCloud01", true));
	static_assert([] {
		for (auto shape : { "Smoke", "Ash", "Spark", "Ember", "Distortion", "Refraction", "Heat", "Vapor", "Magic", "Spell", "Ward", "Water" })
			if (IsTorchFlameFallback(embersFlame, shape, true))
				return false;
		return true;
	}());
	constexpr auto fire = R"(textures\effects\gradients\GradFireExplosion.dds)";
	constexpr auto torch = R"(textures\effects\gradients\GradFlame01.dds)";
	static_assert(Attached(hand, "BillBoardNode", "pFireballCore04", fire, true) == Attachment::Hand);
	static_assert(Attached(hand, "BillBoardNode", "pFireballCore04", torch, true) == Attachment::None);
	static_assert(Attached(hand, "BillBoardNode", "pFireballCore04", fire, false) == Attachment::None);
	static_assert(Attached(hand, "Spell", "pFireballCore04", fire, true) == Attachment::None);
	static_assert(Attached(hand, "pFireballCore05-Emitter", "pFireballCore05", torch, true) == Attachment::Torches);
	static_assert(Attached(hand, "pFireballCore05-Emitter", "pFireballCore05", fire, true) == Attachment::None);
	static_assert(Attached("textures/embershd/mx_torchfire01.dds", "TorchFire", "TorchFire01", "", true) == Attachment::Sconce);
	static_assert(Attached("textures/effects/glowsoft01.dds", "BillBoardNode", "pFireEmberCloud01", "", true) == Attachment::Hand);
	static_assert(Attached("textures/effects/glowsoft01.dds", "BillBoardNode", "Glow", "", true) == Attachment::None);
	static_assert(Attached("textures/effects/candleflame01.dds", "CandleFlame01-Emitter", "CandleFlame01", "", true) == Attachment::Candles);
	static_assert(Attached("textures/effects/candleflame01.dds", "CandleFlame01-Emitter", "CandleGlow01", "", true) == Attachment::None);
	static_assert(small.Fits(3.27f));  // JK's Dragonsreach with Lux
	static_assert(large.Fits(3.f));
	static_assert(!large.Fits(3.27f));
	static_assert(!small.Fits(0.24f));
	static_assert(!small.Fits(5.f));
	static_assert(!small.Fits(std::numeric_limits<float>::quiet_NaN()));
	static_assert(!small.Fits(std::numeric_limits<float>::infinity()));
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
