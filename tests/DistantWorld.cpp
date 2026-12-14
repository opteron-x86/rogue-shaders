// Host-side coverage for world activation. Link the Dynamic LOD core
// SeasonSwapCatalog, BosSwapCatalog and StaticObjectTypes, discarding unused sections.
#include "Features/StreamLOD/SeasonalModels.h"
#include "streamlod/BosSwapCatalog.h"
#include "streamlod/PathPatterns.h"

#include <cassert>
#include <cmath>
#include <iostream>

using namespace streamlod;

int main()
{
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
