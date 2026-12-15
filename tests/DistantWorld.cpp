// Host-side coverage for world activation. Link the Dynamic LOD core
// SeasonSwapCatalog, BosSwapCatalog, StaticObjectTypes, BsaArchive, Decompress,
// PbrCatalog and DiskCache, discarding unused sections.
#include "Features/StreamLOD/SeasonalModels.h"
#include "Features/StreamLOD/StaticCellFades.h"
#include "Features/StreamLOD/StaticModelInfo.h"
#include "Features/StreamLOD/TreeVariant.h"
#include "streamlod/BosSwapCatalog.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/NifLoader.h"
#include "streamlod/PathPatterns.h"
#include "streamlod/RuleCatalog.h"

#include <cassert>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>

using namespace streamlod;

static void CheckSeasonCatalog()
{
	namespace fs = std::filesystem;
	const auto id = std::chrono::steady_clock::now().time_since_epoch().count();
	const auto root = fs::temp_directory_path() / ("rs-seasons-" + std::to_string(id));
	const auto seasons = root / "Seasons";
	fs::create_directories(seasons);

	VirtualFileSystem vfs;
	vfs.AddLooseRoot(root);
	for (const char* file : { "Serialization.ini", "Trees_SNOW.ini", "Trees_NOSNOW.ini", "NearWINTER.ini" })
		std::ofstream(seasons / file) << "[Winter]\nPine|Ignored\n";
	assert(SeasonSwapCatalog::LoadFromVfs(vfs).FilesParsed() == 0);

	// The VFS must see an auto-generated file created after initial discovery.
	std::ofstream(seasons / "MainFormSwap_WIN.ini") << "[Trees]\nPine|AutoPine\n";
	assert(SeasonSwapCatalog::LoadFromVfs(vfs).RuleCount() == 1);
	std::ofstream(seasons / "MyTreesWIN.ini") << "[Tree]\nPine|SnowPine\n[Static]\nRock|Ice\n"
												 "[wOrLdSpAcEs]\n BrumaWorld ; mod\nBRUMAWORLD\nIgnore=Value\n"
												 "[LandTexture]\nSoil|Snow\n";
	std::ofstream(seasons / "MyTreesSPR.ini") << "[Tree]\nPine|SpringPine\n[Worldspaces]\nSpringWorld\n";
	std::ofstream(seasons / "MyTreesSUM.INI") << "[Tree]\nPine|SummerPine\n";
	std::ofstream(seasons / "MyTreesAUT.ini") << "[Tree]\nPine|AutumnPine\n";

	const auto unconfigured = SeasonSwapCatalog::LoadFromVfs(vfs);
	assert(!unconfigured.Config().configFound);
	assert(unconfigured.Config().perSeason[static_cast<size_t>(Season::Winter)].worldspacesLower.empty());
	assert(unconfigured.Config().IsWorldspaceEnabledForSeason(Season::Winter, "Tamriel"));
	assert(unconfigured.ResolveFormSwap(Season::Winter, 0, "Pine", "Tamriel"));

	fs::create_directories(root / "SKSE" / "Plugins");
	const auto config = root / "SKSE" / "Plugins" / "po3_SeasonsOfSkyrim.ini";
	std::ofstream(config) << "[Winter]\nWorldspaces = Tamriel\n[Spring]\nWorldspaces = *\n";
	const auto catalog = SeasonSwapCatalog::LoadFromVfs(vfs);
	assert(catalog.Config().configFound && catalog.FilesParsed() == 5 && catalog.RuleCount() == 7);
	const auto stats = catalog.ComputeStats();
	assert(stats.treeRules == 5 && stats.staticRules == 1 && stats.landTextureRules == 1);
	const auto& worlds = catalog.Config().perSeason[static_cast<size_t>(Season::Winter)].worldspacesLower;
	assert(worlds.size() == 2 && worlds[0] == "tamriel" && worlds[1] == "brumaworld");
	assert(catalog.Config().perSeason[static_cast<size_t>(Season::Spring)].worldspacesLower.empty());
	assert(!catalog.ResolveFormSwap(Season::Winter, 0, "Pine", "SpringWorld"));
	assert(catalog.ResolveFormSwap(Season::Winter, 0, "Rock", "BRUMAWORLD", SeasonFormCategory::Static));
	assert(catalog.ResolveFormSwap(Season::Winter, 0, "Soil", "Tamriel", SeasonFormCategory::LandTexture));
	const auto checkTree = [&](Season season, std::string_view target) {
		const auto swap = catalog.ResolveFormSwap(season, 0, "Pine", "BrumaWorld", SeasonFormCategory::Tree);
		assert(swap && swap->targetEditorId == target);
	};
	checkTree(Season::Winter, "SnowPine");
	checkTree(Season::Spring, "SpringPine");
	checkTree(Season::Summer, "SummerPine");
	checkTree(Season::Autumn, "AutumnPine");

	std::ofstream(seasons / "More_WIN.ini") << "[Worldspaces]\nAnotherWorld\n";
	const auto extended = SeasonSwapCatalog::LoadFromVfs(vfs);
	assert(extended.ResolveFormSwap(Season::Winter, 0, "Soil", "AnotherWorld"));
	assert(extended.ComputeFingerprint() != catalog.ComputeFingerprint());

	std::ofstream(config) << "[Winter]\nSkip Tree = true\n";
	assert(SeasonSwapCatalog::LoadFromVfs(vfs).RuleCount() == 6);
	fs::remove_all(root);

	SeasonSwapCatalog aliases;
	aliases.ParseIni(
		"[Activator]\nA|B\n[MovableStatic]\nC|D\n[Movable Static]\nE|F\n"
		"[VisualEffect]\nG|H\n[Visual Effect]\nI|J\n[Form]\nK|L\n[Land Texture]\nM|N\n",
		{}, Season::Winter);
	assert(aliases.RuleCount() == 7);
	assert(aliases.ComputeStats().staticRules == 3 && aliases.ComputeStats().landTextureRules == 1);
}

static void CheckTreeVariants()
{
	constexpr std::string_view pine = "meshes\\pine.nif";
	StaticModelExtra extra{};
	assert(adapter::BuildTreeVariantKey(pine, nullptr) == pine);
	assert(adapter::BuildTreeVariantKey(pine, &extra) == pine);
	extra.alternateTextures = { { "Trunk", 1, 9 }, { "Needles", 0, 12 } };
	const auto key = adapter::BuildTreeVariantKey(pine, &extra);
	assert(key == "meshes\\pine.nif|alt:0:Needles:12|alt:1:Trunk:9");
	std::reverse(extra.alternateTextures.begin(), extra.alternateTextures.end());
	assert(adapter::BuildTreeVariantKey(pine, &extra) == key);

	adapter::TreeTextureOverrides job;
	assert(job.CacheKey(pine) == pine);
	{
		auto index = std::make_shared<WorldIndex>();
		index->textureSets[12].diffusePath = "snow.dds";
		index->textureSets[12].rmaosOrSpecPath = "snow_rmaos.dds";
		job.Capture(&extra, { index, &index->textureSets }, key);
	}
	++extra.alternateTextures.front().textureSetFormId;
	assert(adapter::BuildTreeVariantKey(pine, &extra) != key);
	assert(job.CacheKey(pine) == key);
	NifModel model;
	model.submeshes.resize(2);
	model.submeshes[0].name = "needles";
	model.submeshes[1].name = "Trunk";
	job.Apply(model, nullptr);
	assert(model.submeshes[0].material.textureSlots[0] == "snow.dds");
	assert(model.submeshes[0].material.pbr.rmaosPath == "snow_rmaos.dds");
	assert(model.submeshes[1].material.textureSlots[0].empty());
}

static void CheckCellFades()
{
	// Placements are sorted by signed Y, then X. Model 1 appears in
	// opposite corners. Empty cells must never pick up their successor.
	const std::array<adapter::SpatialCellEntry, 4> cells{ {
		{ -4, -5, 0, 2 }, { -2, -5, 2, 1 }, { -1, -2, 3, 1 }, { 3, 2, 4, 2 }
	} };
	const std::array<std::uint32_t, 6> ids{ 0, 1, 2, 3, 1, 4 };
	std::array<std::uint8_t, 5> fading{};
	ActiveCellGrid grid{ -4, -5, 8, (1ull << 63) | 3u, true };
	auto color = grid;
	assert(adapter::SharedCullHandoffMask(grid, color) == 0);
	color.attachedMask = 1;
	assert(adapter::SharedCullHandoffMask(grid, color) == ((1ull << 63) | 2u));
	assert(adapter::SharedCullHandoffMask(color, grid) == 0);
	color.originCellX++;
	assert(adapter::SharedCullHandoffMask(grid, color) == 0);
	color.originCellX--;
	color.gridLength--;
	assert(adapter::SharedCullHandoffMask(grid, color) == 0);
	color.gridLength++;
	color.valid = false;
	assert(adapter::SharedCullHandoffMask(grid, color) == 0);
	for (std::uint32_t len = 1; len <= 8; ++len) {
		grid.gridLength = len;
		for (std::uint32_t bit = 0; bit < len * len; ++bit) {
			const auto mask = (1ull << bit) | (1ull << (len * len - 1));
			adapter::MarkHandoffVariants(grid, mask, cells, ids, fading);
			std::array<std::uint8_t, 5> expected{};
			for (const auto& cell : cells) {
				const auto x = static_cast<std::uint32_t>(cell.cellX - grid.originCellX);
				const auto y = static_cast<std::uint32_t>(cell.cellY - grid.originCellY);
				if (x < len && y < len && (mask & (1ull << (x + y * len))))
					for (unsigned n = 0; n < cell.variantCount; ++n)
						expected[ids[cell.firstVariant + n]] = 1;
			}
			assert(fading == expected);
		}
	}
	adapter::MarkHandoffVariants(grid, 0, cells, ids, fading);
	for (auto value : fading)
		assert(!value);
	grid.valid = false;
	adapter::MarkHandoffVariants(grid, 1, cells, ids, fading);
	for (auto value : fading)
		assert(value);
}

int main()
{
	CheckSeasonCatalog();
	CheckTreeVariants();
	CheckCellFades();
	std::vector<IndexedBaseModel> models(8);
	const char* editors[] = { "WarmPine", "SnowPine", "SNOWPINE", "OldShrub", "WinterShrub", "Broken", "Sign", "Small" };
	for (std::uint32_t n = 0; n != models.size(); ++n) {
		models[n].baseFormId = 0x120u + n;
		models[n].editorId = editors[n];
	}
	// Every suffix and collision must agree with the original literal scans.
	static constexpr std::string_view rules[]{ "meshes\\effects\\", "_lod", "cobweb", "portal", "fxfire", "aab", "baC" };
	static constexpr detail::PathPatterns index(rules);
	static constexpr std::string_view shortRules[]{ "ab", "portal" };
	static constexpr detail::PathPatterns fallback(shortRules);
	for (auto rule : rules) {
		for (std::size_t len = 0; len <= rule.size(); ++len) {
			for (std::size_t offset = 0; offset <= len; ++offset) {
				const auto partial = std::string(rule.substr(offset, len - offset));
				for (const auto& path : { partial, "x" + partial, partial + "x", "foo" + partial + ".nif" }) {
					bool match = false;
					for (auto item : rules)
						match |= path.find(item) != std::string::npos;
					assert(index.Contains(path) == match);
					assert(fallback.Contains(path) == (path.find("ab") != std::string::npos || path.find("portal") != std::string::npos));
				}
			}
		}
	}
	assert(!index.Contains("bb2"));
	BosSwapCatalog swaps;
	swaps.ParseIniDocument("[Forms]\nWarmPine|SnowPine\n[References]\n0x13ff|NONE\n"
	                       "[Transforms]\n0x124|posR(1,2,3)\n0x3000|posR(4,5,6)\n", {});
	const auto eval = swaps.BuildWorldspaceEvaluator(60, "Tamriel", { { "warmpine", 0x120 }, { "snowpine", 0x121 } }, models);
	BosApplyStats stats{};
	const auto apply = [&](FormId base, FormId ref, BosPlacementOutcome outcome) {
		WorldPlacement placement{};
		placement.refFormId = ref;
		assert(eval.Apply(placement, base, &stats) == outcome);
		return placement;
	};
	assert(apply(0x120, 1, BosPlacementOutcome::Modified).modelIndex == 1);
	apply(0x120, 0x13ff, BosPlacementOutcome::Removed);
	assert(apply(0x124, 0x3000, BosPlacementOutcome::Modified).position.x == 5.f);
	assert(apply(0x125, 0x3000, BosPlacementOutcome::Modified).position.y == 5.f);
	apply(0x1120, 0x23ff, BosPlacementOutcome::Unchanged);  // Colliding filter bits.
	apply(0x126, 1, BosPlacementOutcome::Unchanged);
	assert(stats.swappedModelCount == 1 && stats.removedCount == 1 && stats.transformedCount == 2);

	SeasonSwapCatalog catalog;
	catalog.ParseIni("[Winter]\nWarmPine|sNowPiNe\nOldShrub|0x124\nBroken|NothingHere\nSign|NONE\n"
	                 "Small|0x9999\n[Summer]\nSign|WinterShrub\n");
	assert(catalog.RuleCount() == 6);
	adapter::SeasonalModels winter(models, &catalog, Season::Winter, "Tamriel");
	adapter::SeasonalModels summer(models, &catalog, Season::Summer, "Tamriel");
	adapter::SeasonalModels disabled(models, nullptr, Season::Winter, "Tamriel");
	adapter::SeasonalModels neutral(models, &catalog, Season::Default, "Tamriel");
	for (unsigned repeat = 0; repeat != 5; ++repeat) {
		assert(winter.Resolve(0) == 1);  // Case-insensitive first match.
		assert(winter.Resolve(1) == 1);
		assert(winter.Resolve(3) == 4);
		assert(winter.Resolve(5) == 5);
		assert(!winter.Resolve(6));
		assert(winter.Resolve(7) == 7);
		assert(winter.Resolve(9999) == 9999);
		assert(summer.Resolve(0) == 0);
		assert(summer.Resolve(6) == 4);
		assert(disabled.Resolve(6) == 6);
		assert(neutral.Resolve(6) == 6);
	}

	// Model metadata is read after seasonal swaps. Classify the target
	// independently and keep world-specific rule decisions live.
	std::vector<StaticModelExtra> extras(2);
	extras[0].hasDistantLodFlag = true;
	extras[1].isDirectionalSnow = true;
	models[0].kind = BaseFormKind::Static;
	models[0].modelPath = "meshes\\architecture\\castle.nif";
	models[0].localBounds.min = { -300, 0, -200 };
	models[0].localBounds.max = { 0, 400, 200 };
	models[1].kind = BaseFormKind::Door;
	models[1].modelPath = "meshes\\dungeons\\SNOWTower.nif";
	models[1].localBounds.min = { -4, -4, -4 };
	models[1].localBounds.max = { 4, 4, 4 };
	models[2].kind = BaseFormKind::MovableStatic;
	models[2].modelPath = "meshes\\dungeons\\Brazier.nif";
	models[3].modelPath = "meshes\\fx\\CampfireBurning.nif";
	models[4].modelPath = "meshes\\fx\\BrazierUnlit.nif";
	models[5].modelPath = "meshes\\fx\\BrazierLit.nif";
	models[6].modelPath = "meshes\\fx\\GiantFlameOff.nif";
	models[7].modelPath = "meshes\\fx\\GiantFlame.nif";
	const auto classified = adapter::ClassifyStaticModels(models, extras);
	assert(classified.size() == models.size());
	assert(!classified[2].hybridFire && classified[3].hybridFire);
	assert(!classified[4].hybridFire && classified[5].hybridFire);
	assert(!classified[6].hybridFire && classified[7].hybridFire);
	const auto& original = classified[0];
	const auto& swapped = classified[*winter.Resolve(0)];
	assert(original.building && !original.door && !original.excludeWinterSnow);
	assert(original.radius == Length(models[0].localBounds.Extents()));
	assert(original.cornerReach == std::sqrt(290000.0f));
	assert((original.flags & static_cast<std::uint32_t>(InstanceFlags::HasDistantLod)) != 0);
	assert(swapped.building && swapped.door && swapped.excludeWinterSnow);
	assert(swapped.radius == 32.0f && swapped.cornerReach == 32.0f);
	assert((swapped.flags & static_cast<std::uint32_t>(InstanceFlags::DirectionalSnow)) != 0);
	assert(!classified[2].building && classified[2].radius == 128.0f && classified[2].excludeWinterSnow);

	ResolvedRule exclude{}, include{};
	exclude.exclude = true;
	include.forceInclude = true;
	for (std::size_t i = 0; i < extras.size(); ++i) {
		for (float limit : { 0.0f, 128.0f, 1024.0f }) {
			for (const ResolvedRule* rule : { static_cast<ResolvedRule*>(nullptr), &exclude, &include }) {
				assert(classified[i].Qualifies(models[i], extras[i], limit, rule) ==
				       IsQualifyingStaticModel(models[i], extras[i], limit, rule));
			}
		}
	}

	StaticModelExtra extra{};
	for (const auto path : { "meshes\\rocks\\cliff.nif", "meshes\\architecture\\castle.nif",
			 "meshes\\clutter\\statues\\statue.nif", "meshes\\plants\\fern.nif", "" }) {
		const bool byModel = IsLandmarkStaticModel(path, extra, 0);
		for (float radius : { 0.f, 4.f, 649.99f, 650.f, 1000.f, 16384.f }) {
			assert(IsLandmarkStaticModel(path, extra, radius) == (byModel || IsLandmarkRadius(radius)));
			assert(IsLandmarkStaticModel(path, extra, radius, true));
		}
	}
	std::cout << "Seasonal resolution and landmark classification passed.\n";
}
