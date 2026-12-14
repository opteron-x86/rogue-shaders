// Host-side coverage for world activation. Link the Dynamic LOD core
// SeasonSwapCatalog and StaticObjectTypes, with unused sections discarded.
#include "Features/StreamLOD/SeasonalModels.h"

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
