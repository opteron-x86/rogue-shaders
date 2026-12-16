#include "FeatureBuffer.h"

#include <array>

#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/Effects11.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/ExtendedMaterials.h"
#include "Features/ExtendedTranslucency.h"
#include "Features/GrassLighting.h"
#include "Features/HairBacklighting.h"
#include "Features/HairSpecular.h"
#include "Features/HorizonFix.h"
#include "Features/IBL.h"
#include "Features/LODBlending.h"
#include "Features/LightLimitFix.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/ProceduralAurora.h"
#include "Features/ProceduralSun.h"
#include "Features/RainRefraction.h"
#include "Features/ScreenSpaceReflections.h"
#include "Features/Skin.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/SoftBody.h"
#include "Features/StreamLOD.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/VanillaFresnel.h"
#include "Features/ViewAtmosphere.h"
#include "Features/WetnessEffects.h"
#include "TruePBR.h"

template <class... Ts>
std::pair<unsigned char*, size_t> _GetFeatureBufferData(Ts... feat_datas)
{
	// The packed size is a compile-time constant, so reuse one aligned, thread-local buffer
	// instead of allocating/freeing every UpdateSharedData call. The returned pointer is
	// non-owning and must NOT be deleted by the caller.
	constexpr size_t totalSize = (... + sizeof(Ts));
	alignas(16) static thread_local std::array<unsigned char, totalSize> storage;
	size_t offset = 0;

	([&] {
		*reinterpret_cast<decltype(feat_datas)*>(storage.data() + offset) = feat_datas;
		offset += sizeof(decltype(feat_datas));
	}(),
		...);

	return std::make_pair(storage.data(), storage.size());
}

std::pair<unsigned char*, size_t> GetFeatureBufferData(bool a_inWorld)
{
	// Resolve weather and the overlay before any consumer, independent of argument evaluation order.
	const auto effectsData = globals::features::effects11.GetCommonBufferData();

	// Apply the preset before uploading the SSR toggle consumed by the composite.
	if (a_inWorld && globals::features::screenSpaceReflections.loaded)
		globals::features::screenSpaceReflections.RefreshExternalOverlay();

	auto lodBlendingData = globals::features::lodBlending.settings;
	lodBlendingData.SuppressActiveCellLodBlend =
		globals::features::streamLOD.IsSuppressingActiveTerrainLodBlend() ? 1u : 0u;

	return _GetFeatureBufferData(
		globals::features::grassLighting.settings,
		globals::features::extendedMaterials.settings,
		globals::features::dynamicCubemaps.GetCommonBufferData(),
		globals::features::terrainShadows.GetCommonBufferData(),
		globals::features::lightLimitFix.GetCommonBufferData(),
		globals::features::wetnessEffects.GetCommonBufferData(),
		globals::features::skylighting.GetCommonBufferData(a_inWorld),
		globals::features::cloudShadows.GetCommonBufferData(),
		lodBlendingData,
		globals::features::hairSpecular.settings,
		globals::features::terrainVariation.settings,
		globals::features::ibl.GetCommonBufferData(),
		globals::features::extendedTranslucency.GetCommonBufferData(),
		globals::features::linearLighting.GetCommonBufferData(),
		effectsData,
		globals::features::terrainBlending.settings,
		globals::features::exponentialHeightFog.GetCommonBufferData(a_inWorld),
		globals::features::truePBR.settings,
		globals::features::skin.GetCommonBufferData(),
		globals::features::horizonFix.GetCommonBufferData(),
		globals::features::physicalSky.cbData,
		globals::features::rainRefraction.GetCommonBufferData(),
		globals::features::viewAtmosphere.settings,
		globals::features::proceduralSun.GetCommonBufferData(),
		globals::features::proceduralAurora.GetCommonBufferData(),
		globals::features::hairBacklighting.settings,
		globals::features::vanillaFresnel.settings,
		globals::features::snowCover.GetCommonBufferData(),
		globals::features::screenSpaceReflections.GetCommonBufferData(),
		globals::features::softBody.GetCommonBufferData());
}
