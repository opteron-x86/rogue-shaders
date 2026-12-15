#include "StreamLOD.h"
#include "StreamLOD/SeasonalModels.h"
#include "FrameTrace.h"
#include "StreamLOD/ShaderPrograms.h"

#include "Features/RemoteControl/DevFlags.h"
#include "Menu.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#include <algorithm>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <future>
#include <imgui_stdlib.h>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#define I18N_KEY_PREFIX "feature.stream_lod."

// Explicit JSON serialization for StreamLOD::Settings (avoids nlohmann's 64-arg macro limit
// while preserving 100% flat backwards-compatible StreamLOD.json schema with defaults).
inline void to_json(nlohmann::json& j, const StreamLOD::Settings& s)
{
	j = nlohmann::json{
		{ "Enabled", s.Enabled },
		{ "QualityPreset", s.QualityPreset },
		{ "EnableTreeImpostors", s.EnableTreeImpostors },
		{ "SuppressVanillaTreeLOD", s.SuppressVanillaTreeLOD },
		{ "EnableBosSwaps", s.EnableBosSwaps },
		{ "EnableDepthPrepass", s.EnableDepthPrepass },
		{ "DepthPrepassMode", s.DepthPrepassMode },
		{ "ImpostorQualityPreset", s.ImpostorQualityPreset },
		{ "MaxImpostorSlices", s.MaxImpostorSlices },
		{ "MaxBakesPerFrame", s.MaxBakesPerFrame },
		{ "PrewarmCurrentWorldspace", s.PrewarmCurrentWorldspace },
		{ "MinTreeSpan", s.MinTreeSpan },
		{ "ImpostorAlphaCutoff", s.ImpostorAlphaCutoff },
		{ "ImpostorParallaxStrength", s.ImpostorParallaxStrength },
		{ "ImpostorFadeInSeconds", s.ImpostorFadeInSeconds },
		{ "ActiveCellFadeSeconds", s.ActiveCellFadeSeconds },
		{ "TreeBrightness", s.TreeBrightness },
		{ "TreeGamma", s.TreeGamma },
		{ "ApplyTreeBrightnessTo3D", s.ApplyTreeBrightnessTo3D },
		{ "EnableTree3DMeshes", s.EnableTree3DMeshes },
		{ "Tree3DMaxDistance", s.Tree3DMaxDistance },
		{ "Tree3DFadeWidth", s.Tree3DFadeWidth },
		{ "Tree3DTriangleRatio", s.Tree3DTriangleRatio },
		{ "MaxTree3DModels", s.MaxTree3DModels },
		{ "RenderTree3DInReflections", s.RenderTree3DInReflections },
		{ "ReflectionTreeDistanceScale", s.ReflectionTreeDistanceScale },
		{ "TreeFarLodMode", s.TreeFarLodMode },
		{ "SurfelBudgetPerTree", s.SurfelBudgetPerTree },
		{ "SurfelScale", s.SurfelScale },
		{ "SurfelAlphaBoost", s.SurfelAlphaBoost },
		{ "SurfelTemporalJitter", s.SurfelTemporalJitter },
		{ "EnableWorldSceneProxy", s.EnableWorldSceneProxy },
		{ "WorldSceneProxyRadius", s.WorldSceneProxyRadius },
		{ "EnableTerrainLOD", s.EnableTerrainLOD },
		{ "SuppressVanillaTerrainLOD", s.SuppressVanillaTerrainLOD },
		{ "EnableTerrainRvt", s.EnableTerrainRvt },
		{ "EnableNearTerrainRvt", s.EnableNearTerrainRvt },
		{ "EnableDistantWater", s.EnableDistantWater },
		{ "TerrainClipmapGridSize", s.TerrainClipmapGridSize },
		{ "TerrainMacroAtlasMode", s.TerrainMacroAtlasMode },
		{ "TerrainRvtBakesPerFrame", s.TerrainRvtBakesPerFrame },
		{ "TerrainRvtPageCount", s.TerrainRvtPageCount },
		{ "TerrainNearRvtResolution", s.TerrainNearRvtResolution },
		{ "TerrainNearRvtPageCount", s.TerrainNearRvtPageCount },
		{ "TerrainMicroDetailStrength", s.TerrainMicroDetailStrength },
		{ "EnableStaticObjectLOD", s.EnableStaticObjectLOD },
		{ "SuppressVanillaObjectLOD", s.SuppressVanillaObjectLOD },
		{ "MaxStaticModels", s.MaxStaticModels },
		{ "StaticTriangleRatio", s.StaticTriangleRatio },
		{ "StaticFarLodDistance", s.StaticFarLodDistance },
		{ "StaticFarLodRatio", s.StaticFarLodRatio },
		{ "StaticUltraFarLodDistance", s.StaticUltraFarLodDistance },
		{ "StaticUltraFarLodRatio", s.StaticUltraFarLodRatio },
		{ "StaticOccluderMinRadius", s.StaticOccluderMinRadius },
		{ "StaticMaxDistance", s.StaticMaxDistance },
		{ "StaticMinPixelSize", s.StaticMinPixelSize },
		{ "PreferAuthoredStaticLod", s.PreferAuthoredStaticLod },
		{ "RenderStaticsInReflections", s.RenderStaticsInReflections },
		{ "EnableRulesEngine", s.EnableRulesEngine },
		{ "EnableDistantLights", s.EnableDistantLights },
		{ "DistantLightsMaxDistance", s.DistantLightsMaxDistance },
		{ "DistantLightsIntensity", s.DistantLightsIntensity },
		{ "DistantLightsSize", s.DistantLightsSize },
		{ "EnableDistantVfx", s.EnableDistantVfx },
		{ "DistantVfxMaxDistance", s.DistantVfxMaxDistance },
		{ "DistantVfxAlpha", s.DistantVfxAlpha },
		{ "EnableChildWorldspaceParentLOD", s.EnableChildWorldspaceParentLOD },
		{ "EnableCoverageAwareVanillaSuppression", s.EnableCoverageAwareVanillaSuppression },
		{ "EnableLiveTerrainShadowsFeed", s.EnableLiveTerrainShadowsFeed },
		{ "PreferLiveTerrainShadowsOverDisk", s.PreferLiveTerrainShadowsOverDisk },
		{ "EnableSeasonsOfSkyrim", s.EnableSeasonsOfSkyrim },
		{ "SeasonOverride", s.SeasonOverride },
		{ "EnableWorldMapLOD", s.EnableWorldMapLOD },
		{ "EnableDistantGrassLOD", s.EnableDistantGrassLOD },
		{ "PreferGrassCacheCgid", s.PreferGrassCacheCgid },
		{ "AutoGenerateGrassCache", s.AutoGenerateGrassCache },
		{ "DistantGrassMaxDistance", s.DistantGrassMaxDistance },
		{ "DistantGrassMinDistanceOverride", s.DistantGrassMinDistanceOverride },
		{ "DistantGrassDensity", s.DistantGrassDensity },
		{ "DistantGrassHeightScale", s.DistantGrassHeightScale },
		{ "DistantGrassBrightness", s.DistantGrassBrightness },
		{ "DistantGrassSaturation", s.DistantGrassSaturation },
		{ "DistantGrassTerrainBlend", s.DistantGrassTerrainBlend },
		{ "DistantGrassSubsurfaceScale", s.DistantGrassSubsurfaceScale },
		{ "DistantGrassRootAO", s.DistantGrassRootAO },
		{ "DistantGrassWidthScale", s.DistantGrassWidthScale },
		{ "DistantGrassCardResolution", s.DistantGrassCardResolution },
		{ "DistantGrassWindStrength", s.DistantGrassWindStrength },
		{ "EnableTestScene", s.EnableTestScene },
		{ "TestInstanceCount", s.TestInstanceCount },
		{ "AnchorTestSceneToWhiterun", s.AnchorTestSceneToWhiterun },
		{ "IncludeCellBeacons", s.IncludeCellBeacons },
		{ "DebugColorByCell", s.DebugColorByCell },
		{ "EnableFrustumCulling", s.EnableFrustumCulling },
		{ "EnableActiveCellCulling", s.EnableActiveCellCulling },
		{ "EnableHiZCulling", s.EnableHiZCulling },
		{ "MaxRenderDistance", s.MaxRenderDistance },
		{ "MinPixelSize", s.MinPixelSize },
		{ "OcclusionBias", s.OcclusionBias },
		{ "EnableOpaqueDepthCompaction", s.EnableOpaqueDepthCompaction },
		{ "EnableZeroInstanceDrawSkip", s.EnableZeroInstanceDrawSkip },
		{ "EnableMaterialArrayBatching", s.EnableMaterialArrayBatching },
		{ "EnableReflectionsPass", s.EnableReflectionsPass },
		{ "EnableAdaptiveLOD", s.EnableAdaptiveLOD },
		{ "AdaptiveLodMode", s.AdaptiveLodMode },
		{ "AdaptiveTargetFps", s.AdaptiveTargetFps },
		{ "AdaptiveTargetGpuMs", s.AdaptiveTargetGpuMs },
		{ "AdaptiveLodAggressive", s.AdaptiveLodAggressive },
		{ "CacheDirectoryOverride", s.CacheDirectoryOverride },
		{ "CacheMaxSizeGB", s.CacheMaxSizeGB }
	};
}

inline void from_json(const nlohmann::json& j, StreamLOD::Settings& s)
{
	const StreamLOD::Settings def{};
	auto read = [&](const char* key, auto& dst, const auto& fallback) {
		if (auto it = j.find(key); it != j.end() && !it->is_null()) {
			try {
				it->get_to(dst);
				return;
			} catch (...) {
			}
		}
		dst = fallback;
	};
	read("Enabled", s.Enabled, def.Enabled);
	const bool hasExplicitPreset = j.is_object() && j.contains("QualityPreset") && !j["QualityPreset"].is_null();
	const bool hasLegacyTuning = j.is_object() &&
	                             (j.contains("TerrainClipmapGridSize") || j.contains("MaxStaticModels") || j.contains("Tree3DMaxDistance"));
	if (hasExplicitPreset) {
		read("QualityPreset", s.QualityPreset, def.QualityPreset);
	} else {
		s.QualityPreset = hasLegacyTuning ? static_cast<uint32_t>(streamlod::QualityPreset::Custom) : def.QualityPreset;
	}
	read("EnableTreeImpostors", s.EnableTreeImpostors, def.EnableTreeImpostors);
	read("SuppressVanillaTreeLOD", s.SuppressVanillaTreeLOD, def.SuppressVanillaTreeLOD);
	read("EnableBosSwaps", s.EnableBosSwaps, def.EnableBosSwaps);
	read("EnableDepthPrepass", s.EnableDepthPrepass, def.EnableDepthPrepass);
	read("DepthPrepassMode", s.DepthPrepassMode, def.DepthPrepassMode);
	read("ImpostorQualityPreset", s.ImpostorQualityPreset, def.ImpostorQualityPreset);
	read("MaxImpostorSlices", s.MaxImpostorSlices, def.MaxImpostorSlices);
	read("MaxBakesPerFrame", s.MaxBakesPerFrame, def.MaxBakesPerFrame);
	read("PrewarmCurrentWorldspace", s.PrewarmCurrentWorldspace, def.PrewarmCurrentWorldspace);
	read("MinTreeSpan", s.MinTreeSpan, def.MinTreeSpan);
	read("ImpostorAlphaCutoff", s.ImpostorAlphaCutoff, def.ImpostorAlphaCutoff);
	read("ImpostorParallaxStrength", s.ImpostorParallaxStrength, def.ImpostorParallaxStrength);
	read("ImpostorFadeInSeconds", s.ImpostorFadeInSeconds, def.ImpostorFadeInSeconds);
	read("ActiveCellFadeSeconds", s.ActiveCellFadeSeconds, def.ActiveCellFadeSeconds);
	read("TreeBrightness", s.TreeBrightness, def.TreeBrightness);
	read("TreeGamma", s.TreeGamma, def.TreeGamma);
	read("ApplyTreeBrightnessTo3D", s.ApplyTreeBrightnessTo3D, def.ApplyTreeBrightnessTo3D);
	read("EnableTree3DMeshes", s.EnableTree3DMeshes, def.EnableTree3DMeshes);
	read("Tree3DMaxDistance", s.Tree3DMaxDistance, def.Tree3DMaxDistance);
	read("Tree3DFadeWidth", s.Tree3DFadeWidth, def.Tree3DFadeWidth);
	read("Tree3DTriangleRatio", s.Tree3DTriangleRatio, def.Tree3DTriangleRatio);
	read("MaxTree3DModels", s.MaxTree3DModels, def.MaxTree3DModels);
	read("RenderTree3DInReflections", s.RenderTree3DInReflections, def.RenderTree3DInReflections);
	read("ReflectionTreeDistanceScale", s.ReflectionTreeDistanceScale, def.ReflectionTreeDistanceScale);
	read("TreeFarLodMode", s.TreeFarLodMode, def.TreeFarLodMode);
	read("SurfelBudgetPerTree", s.SurfelBudgetPerTree, def.SurfelBudgetPerTree);
	read("SurfelScale", s.SurfelScale, def.SurfelScale);
	read("SurfelAlphaBoost", s.SurfelAlphaBoost, def.SurfelAlphaBoost);
	read("SurfelTemporalJitter", s.SurfelTemporalJitter, def.SurfelTemporalJitter);
	read("EnableWorldSceneProxy", s.EnableWorldSceneProxy, def.EnableWorldSceneProxy);
	read("WorldSceneProxyRadius", s.WorldSceneProxyRadius, def.WorldSceneProxyRadius);
	read("EnableTerrainLOD", s.EnableTerrainLOD, def.EnableTerrainLOD);
	read("SuppressVanillaTerrainLOD", s.SuppressVanillaTerrainLOD, def.SuppressVanillaTerrainLOD);
	read("EnableTerrainRvt", s.EnableTerrainRvt, def.EnableTerrainRvt);
	read("EnableNearTerrainRvt", s.EnableNearTerrainRvt, def.EnableNearTerrainRvt);
	read("EnableDistantWater", s.EnableDistantWater, def.EnableDistantWater);
	read("TerrainClipmapGridSize", s.TerrainClipmapGridSize, def.TerrainClipmapGridSize);
	read("TerrainMacroAtlasMode", s.TerrainMacroAtlasMode, def.TerrainMacroAtlasMode);
	read("TerrainRvtBakesPerFrame", s.TerrainRvtBakesPerFrame, def.TerrainRvtBakesPerFrame);
	read("TerrainRvtPageCount", s.TerrainRvtPageCount, def.TerrainRvtPageCount);
	read("TerrainNearRvtResolution", s.TerrainNearRvtResolution, def.TerrainNearRvtResolution);
	read("TerrainNearRvtPageCount", s.TerrainNearRvtPageCount, def.TerrainNearRvtPageCount);
	read("TerrainMicroDetailStrength", s.TerrainMicroDetailStrength, def.TerrainMicroDetailStrength);
	read("EnableStaticObjectLOD", s.EnableStaticObjectLOD, def.EnableStaticObjectLOD);
	read("SuppressVanillaObjectLOD", s.SuppressVanillaObjectLOD, def.SuppressVanillaObjectLOD);
	read("MaxStaticModels", s.MaxStaticModels, def.MaxStaticModels);
	read("StaticTriangleRatio", s.StaticTriangleRatio, def.StaticTriangleRatio);
	read("StaticFarLodDistance", s.StaticFarLodDistance, def.StaticFarLodDistance);
	read("StaticFarLodRatio", s.StaticFarLodRatio, def.StaticFarLodRatio);
	read("StaticUltraFarLodDistance", s.StaticUltraFarLodDistance, def.StaticUltraFarLodDistance);
	read("StaticUltraFarLodRatio", s.StaticUltraFarLodRatio, def.StaticUltraFarLodRatio);
	read("StaticOccluderMinRadius", s.StaticOccluderMinRadius, def.StaticOccluderMinRadius);
	read("StaticMaxDistance", s.StaticMaxDistance, def.StaticMaxDistance);
	read("StaticMinPixelSize", s.StaticMinPixelSize, def.StaticMinPixelSize);
	read("PreferAuthoredStaticLod", s.PreferAuthoredStaticLod, def.PreferAuthoredStaticLod);
	read("RenderStaticsInReflections", s.RenderStaticsInReflections, def.RenderStaticsInReflections);
	read("EnableRulesEngine", s.EnableRulesEngine, def.EnableRulesEngine);
	read("EnableDistantLights", s.EnableDistantLights, def.EnableDistantLights);
	read("DistantLightsMaxDistance", s.DistantLightsMaxDistance, def.DistantLightsMaxDistance);
	read("DistantLightsIntensity", s.DistantLightsIntensity, def.DistantLightsIntensity);
	read("DistantLightsSize", s.DistantLightsSize, def.DistantLightsSize);
	read("EnableDistantVfx", s.EnableDistantVfx, def.EnableDistantVfx);
	read("DistantVfxMaxDistance", s.DistantVfxMaxDistance, def.DistantVfxMaxDistance);
	read("DistantVfxAlpha", s.DistantVfxAlpha, def.DistantVfxAlpha);
	read("EnableChildWorldspaceParentLOD", s.EnableChildWorldspaceParentLOD, def.EnableChildWorldspaceParentLOD);
	read("EnableCoverageAwareVanillaSuppression", s.EnableCoverageAwareVanillaSuppression, def.EnableCoverageAwareVanillaSuppression);
	read("EnableLiveTerrainShadowsFeed", s.EnableLiveTerrainShadowsFeed, def.EnableLiveTerrainShadowsFeed);
	read("PreferLiveTerrainShadowsOverDisk", s.PreferLiveTerrainShadowsOverDisk, def.PreferLiveTerrainShadowsOverDisk);
	read("EnableSeasonsOfSkyrim", s.EnableSeasonsOfSkyrim, def.EnableSeasonsOfSkyrim);
	read("SeasonOverride", s.SeasonOverride, def.SeasonOverride);
	read("EnableWorldMapLOD", s.EnableWorldMapLOD, def.EnableWorldMapLOD);
	read("EnableDistantGrassLOD", s.EnableDistantGrassLOD, def.EnableDistantGrassLOD);
	read("PreferGrassCacheCgid", s.PreferGrassCacheCgid, def.PreferGrassCacheCgid);
	read("AutoGenerateGrassCache", s.AutoGenerateGrassCache, def.AutoGenerateGrassCache);
	read("DistantGrassMaxDistance", s.DistantGrassMaxDistance, def.DistantGrassMaxDistance);
	read("DistantGrassMinDistanceOverride", s.DistantGrassMinDistanceOverride, def.DistantGrassMinDistanceOverride);
	read("DistantGrassDensity", s.DistantGrassDensity, def.DistantGrassDensity);
	read("DistantGrassHeightScale", s.DistantGrassHeightScale, def.DistantGrassHeightScale);
	read("DistantGrassBrightness", s.DistantGrassBrightness, def.DistantGrassBrightness);
	read("DistantGrassSaturation", s.DistantGrassSaturation, def.DistantGrassSaturation);
	read("DistantGrassTerrainBlend", s.DistantGrassTerrainBlend, def.DistantGrassTerrainBlend);
	read("DistantGrassSubsurfaceScale", s.DistantGrassSubsurfaceScale, def.DistantGrassSubsurfaceScale);
	read("DistantGrassRootAO", s.DistantGrassRootAO, def.DistantGrassRootAO);
	read("DistantGrassWidthScale", s.DistantGrassWidthScale, def.DistantGrassWidthScale);
	read("DistantGrassCardResolution", s.DistantGrassCardResolution, def.DistantGrassCardResolution);
	read("DistantGrassWindStrength", s.DistantGrassWindStrength, def.DistantGrassWindStrength);
	read("EnableTestScene", s.EnableTestScene, def.EnableTestScene);
	read("TestInstanceCount", s.TestInstanceCount, def.TestInstanceCount);
	read("AnchorTestSceneToWhiterun", s.AnchorTestSceneToWhiterun, def.AnchorTestSceneToWhiterun);
	read("IncludeCellBeacons", s.IncludeCellBeacons, def.IncludeCellBeacons);
	read("DebugColorByCell", s.DebugColorByCell, def.DebugColorByCell);
	read("EnableFrustumCulling", s.EnableFrustumCulling, def.EnableFrustumCulling);
	read("EnableActiveCellCulling", s.EnableActiveCellCulling, def.EnableActiveCellCulling);
	read("EnableHiZCulling", s.EnableHiZCulling, def.EnableHiZCulling);
	read("MaxRenderDistance", s.MaxRenderDistance, def.MaxRenderDistance);
	read("MinPixelSize", s.MinPixelSize, def.MinPixelSize);
	read("OcclusionBias", s.OcclusionBias, def.OcclusionBias);
	read("EnableOpaqueDepthCompaction", s.EnableOpaqueDepthCompaction, def.EnableOpaqueDepthCompaction);
	read("EnableZeroInstanceDrawSkip", s.EnableZeroInstanceDrawSkip, def.EnableZeroInstanceDrawSkip);
	read("EnableMaterialArrayBatching", s.EnableMaterialArrayBatching, def.EnableMaterialArrayBatching);
	read("EnableReflectionsPass", s.EnableReflectionsPass, def.EnableReflectionsPass);
	read("EnableAdaptiveLOD", s.EnableAdaptiveLOD, def.EnableAdaptiveLOD);
	read("AdaptiveLodMode", s.AdaptiveLodMode, def.AdaptiveLodMode);
	read("AdaptiveTargetFps", s.AdaptiveTargetFps, def.AdaptiveTargetFps);
	read("AdaptiveTargetGpuMs", s.AdaptiveTargetGpuMs, def.AdaptiveTargetGpuMs);
	read("AdaptiveLodAggressive", s.AdaptiveLodAggressive, def.AdaptiveLodAggressive);
	read("CacheDirectoryOverride", s.CacheDirectoryOverride, def.CacheDirectoryOverride);
	read("CacheMaxSizeGB", s.CacheMaxSizeGB, def.CacheMaxSizeGB);
}

namespace
{
	constexpr uint32_t kRenderFlagReverseZ = 1u << 0;
	constexpr uint32_t kRenderFlagInReflection = 1u << 1;
	constexpr uint32_t kRenderFlagTree3DBrightnessGamma = 1u << 3;
	constexpr uint32_t kEnableParentPollIntervalFrames = 15u;
	constexpr uint32_t kAutotestPollIntervalFrames = 15u;

	void ClampStreamLODSettings(StreamLOD::Settings& s)
	{
		s.QualityPreset = std::min(s.QualityPreset, static_cast<uint32_t>(streamlod::QualityPreset::Custom));
		s.TestInstanceCount = std::clamp(s.TestInstanceCount, 100u, 250000u);
		// 0 = Unlimited on MaxImpostorSlices, Tree3DMaxDistance, MaxTree3DModels, MaxStaticModels, and StaticMaxDistance.
		if (s.MaxImpostorSlices != 0u) {
			s.MaxImpostorSlices = std::clamp(s.MaxImpostorSlices, 64u, 2048u);
		}
		s.MaxBakesPerFrame = std::clamp(s.MaxBakesPerFrame, 1u, 8u);
		s.DepthPrepassMode = std::min(s.DepthPrepassMode, 3u);
		s.ImpostorQualityPreset = std::min(s.ImpostorQualityPreset, 2u);
		s.ActiveCellFadeSeconds = std::clamp(s.ActiveCellFadeSeconds, 0.0f, 1.5f);
		s.TreeBrightness = std::isfinite(s.TreeBrightness) ? std::clamp(s.TreeBrightness, 0.10f, 3.00f) : StreamLOD::Settings{}.TreeBrightness;
		s.TreeGamma = std::isfinite(s.TreeGamma) ? std::clamp(s.TreeGamma, 0.10f, 3.00f) : StreamLOD::Settings{}.TreeGamma;
		if (s.Tree3DMaxDistance > 0.0f) {
			s.Tree3DMaxDistance = std::clamp(s.Tree3DMaxDistance, 8192.0f, 80000.0f);
		} else {
			s.Tree3DMaxDistance = 0.0f;
		}
		s.Tree3DFadeWidth = std::clamp(s.Tree3DFadeWidth, 512.0f, 16384.0f);
		s.Tree3DTriangleRatio = std::clamp(s.Tree3DTriangleRatio, 0.15f, 1.0f);
		if (s.MaxTree3DModels != 0u) {
			s.MaxTree3DModels = std::clamp(s.MaxTree3DModels, 16u, 512u);
		}
		s.ReflectionTreeDistanceScale = std::isfinite(s.ReflectionTreeDistanceScale) ? std::clamp(s.ReflectionTreeDistanceScale, 0.0f, 1.0f) : StreamLOD::Settings{}.ReflectionTreeDistanceScale;
		s.TreeFarLodMode = std::min(s.TreeFarLodMode, static_cast<uint32_t>(StreamLOD::TreeLodVisualMode::HybridMeshPlusSurfels));
		s.SurfelBudgetPerTree = std::clamp(s.SurfelBudgetPerTree, 64u, 512u);
		s.SurfelScale = std::clamp(s.SurfelScale, 0.5f, 2.0f);
		s.SurfelAlphaBoost = std::clamp(s.SurfelAlphaBoost, 0.6f, 2.0f);
		s.WorldSceneProxyRadius = std::clamp(s.WorldSceneProxyRadius, 16384.0f, 160000.0f);
		s.TerrainClipmapGridSize = (s.TerrainClipmapGridSize >= 384u) ? 512u : ((s.TerrainClipmapGridSize >= 192u) ? 256u : 128u);
		s.TerrainMacroAtlasMode = std::min(s.TerrainMacroAtlasMode, 3u);
		s.TerrainRvtBakesPerFrame = std::clamp(s.TerrainRvtBakesPerFrame, 1u, 16u);
		s.TerrainRvtPageCount = std::clamp(s.TerrainRvtPageCount, 32u, 512u);
		s.TerrainNearRvtResolution = (s.TerrainNearRvtResolution >= 384u) ? 512u : 256u;
		s.TerrainNearRvtPageCount = std::clamp(s.TerrainNearRvtPageCount, 32u, 256u);
		s.TerrainMicroDetailStrength = std::clamp(s.TerrainMicroDetailStrength, 0.0f, 1.5f);
		if (s.MaxStaticModels != 0u) {
			s.MaxStaticModels = std::clamp(s.MaxStaticModels, 32u, 4096u);
		}
		s.StaticTriangleRatio = std::clamp(s.StaticTriangleRatio, 0.10f, 1.0f);
		if (s.StaticFarLodDistance > 0.0f) {
			s.StaticFarLodDistance = std::clamp(s.StaticFarLodDistance, 8192.0f, 160000.0f);
		} else {
			s.StaticFarLodDistance = 0.0f;
		}
		s.StaticFarLodRatio = std::clamp(s.StaticFarLodRatio, 0.10f, 1.0f);
		if (s.StaticUltraFarLodDistance > 0.0f) {
			s.StaticUltraFarLodDistance = std::clamp(s.StaticUltraFarLodDistance, 16384.0f, 262144.0f);
		} else {
			s.StaticUltraFarLodDistance = 0.0f;
		}
		s.StaticUltraFarLodRatio = std::clamp(s.StaticUltraFarLodRatio, 0.05f, 0.60f);
		s.StaticOccluderMinRadius = std::clamp(s.StaticOccluderMinRadius, 64.0f, 4096.0f);
		if (s.StaticMaxDistance > 0.0f) {
			s.StaticMaxDistance = std::clamp(s.StaticMaxDistance, 8192.0f, 524288.0f);
		} else {
			s.StaticMaxDistance = 0.0f;
		}
		s.StaticMinPixelSize = std::clamp(s.StaticMinPixelSize, 0.0f, 16.0f);
		s.DistantLightsMaxDistance = std::clamp(s.DistantLightsMaxDistance, 8192.0f, 524288.0f);
		s.DistantLightsIntensity = std::clamp(s.DistantLightsIntensity, 0.0f, 4.0f);
		s.DistantLightsSize = std::clamp(s.DistantLightsSize, 0.25f, 3.0f);
		s.DistantVfxMaxDistance = std::clamp(s.DistantVfxMaxDistance, 8192.0f, 524288.0f);
		s.DistantVfxAlpha = std::clamp(s.DistantVfxAlpha, 0.0f, 2.0f);
		s.SeasonOverride = std::min(s.SeasonOverride, 4u);
		s.DistantGrassMaxDistance = std::clamp(s.DistantGrassMaxDistance, 8192.0f, 64000.0f);
		if (s.DistantGrassMinDistanceOverride > 0.0f) {
			s.DistantGrassMinDistanceOverride = std::clamp(s.DistantGrassMinDistanceOverride, 2048.0f, 24000.0f);
		} else {
			s.DistantGrassMinDistanceOverride = 0.0f;
		}
		s.DistantGrassDensity = std::clamp(s.DistantGrassDensity, 0.25f, 2.0f);
		s.DistantGrassHeightScale = std::clamp(s.DistantGrassHeightScale, 0.5f, 2.0f);
		streamlod::adapter::ClampGrassAppearance(s);
		s.DistantGrassWindStrength = std::clamp(s.DistantGrassWindStrength, 0.0f, 2.0f);
		s.MaxRenderDistance = std::clamp(s.MaxRenderDistance, 8192.0f, 524288.0f);
		s.AdaptiveLodMode = std::min(s.AdaptiveLodMode, 1u);
		s.AdaptiveTargetFps = std::clamp(s.AdaptiveTargetFps, 30.0f, 240.0f);
		s.AdaptiveTargetGpuMs = std::clamp(s.AdaptiveTargetGpuMs, 0.5f, 12.0f);
		s.CacheMaxSizeGB = std::min(s.CacheMaxSizeGB, 64u);
	}

	std::string ToLowerAsciiStr(std::string_view sv)
	{
		std::string out(sv);
		for (char& c : out) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return out;
	}

	std::string StripEssSuffix(std::string name)
	{
		if (name.size() >= 4u && ToLowerAsciiStr(std::string_view(name).substr(name.size() - 4u)) == ".ess") {
			name.resize(name.size() - 4u);
		}
		return name;
	}

	std::string SanitizeFilenameToken(std::string_view sv)
	{
		std::string out;
		out.reserve(sv.size());
		for (unsigned char c : sv) {
			if (std::isalnum(c) || c == '_' || c == '-') {
				out.push_back(static_cast<char>(c));
			} else {
				out.push_back('_');
			}
		}
		if (out.empty()) {
			out = "step";
		}
		return out;
	}

	bool WriteJsonFileAtomic(const std::filesystem::path& path, const json& doc)
	{
		std::error_code ec;
		if (path.has_parent_path()) {
			std::filesystem::create_directories(path.parent_path(), ec);
		}
		std::filesystem::path tmp = path;
		tmp += ".tmp";
		{
			std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
			if (!ofs.is_open()) {
				return false;
			}
			const std::string text = doc.dump(2);
			ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
			ofs.flush();
			if (!ofs.good()) {
				return false;
			}
		}
		std::filesystem::rename(tmp, path, ec);
		if (ec) {
			ec.clear();
			std::filesystem::remove(path, ec);
			ec.clear();
			std::filesystem::rename(tmp, path, ec);
			if (ec) {
				std::filesystem::remove(tmp, ec);
				return false;
			}
		}
		return true;
	}

	// Finds the call to BSBatchRenderer::RenderPassImmediately inside AE's inlined
	// BSShaderAccumulator::RenderPersistentPassList (same verified scan as LightLimitFix).
	std::uintptr_t FindPersistentPassListDrawCall()
	{
		constexpr std::size_t scanBytes = 0x200;
		constexpr std::size_t callSize = 5;
		const auto function = REL::RelocationID(100840, 107630).address();
		const auto target = REL::RelocationID(100854, 107644).address();

		std::uintptr_t found = 0;
		for (auto site = function; site + callSize <= function + scanBytes; ++site) {
			if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8)
				continue;
			if (site + callSize + *reinterpret_cast<const std::int32_t*>(site + 1) != target)
				continue;
			if (found)
				return 0;
			found = site;
		}
		return found;
	}

	template <class T>
	bool TryDetourRenderPass(REL::RelocationID a_relId)
	{
		if constexpr (requires { stl::detour_thunk<T>(a_relId); }) {
			stl::detour_thunk<T>(a_relId);
			return T::func.address() != 0;
		} else {
			(void)a_relId;
			return false;
		}
	}
}  // namespace

void StreamLOD::Hooks::Install()
{
	// 1. Hook Main_RenderDepth via Detours (0 trampoline bytes) so StreamLOD renders its
	//    alpha-tested 3D/impostor depth prepass into kMAIN right before TerrainBlending::BlendPrepassDepths()
	//    and PrepassPasses() (VolumetricLighting / ViewAtmosphere / PhysicalSky / SSGI).
	if (TryDetourRenderPass<Main_RenderDepth>(REL::RelocationID(100421, 107139))) {
		logger::info("[StreamLOD] Installed depth prepass detour on Main_RenderDepth");
	} else if (SKSE::GetTrampoline().free_size() >= 14) {
#if STREAMLOD_HOST_HAS_VERSIONED_RELOCATION
		const auto depthCallOffset = Util::VersionedRelocation::Select<std::ptrdiff_t>(0x395, 0x395, 0x3B3);
#else
		const std::ptrdiff_t depthCallOffset =
			(REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) ? 0x3B3 : 0x395;
#endif
		stl::write_thunk_call<Main_RenderDepth>(
			REL::RelocationID(35560, 36559).address() + depthCallOffset);
		logger::info("[StreamLOD] Installed depth prepass call-site hook on Main_RenderDepth (+0x{:X})", depthCallOffset);
	} else {
		logger::warn("[StreamLOD] Could not install Main_RenderDepth hook; depth prepass disabled");
	}

	if (streamlod::host::InstallToggleLodCommandHook()) {
		logger::info("[StreamLOD] Installed console ToggleLODLand (tll) hook");
	}

	// 2. Prefer a single Detours prologue hook on BSBatchRenderer::RenderPassImmediately itself
	//    (REL::RelocationID(100854, 107644)): intercepts 100% of all callers (DistantTreeDepth
	//    prepass, DistantTreeDistantTreeBlock color pass, persistent lists, reflections, shadows)
	//    while consuming 0 bytes of the SKSE trampoline.
	if (TryDetourRenderPass<RenderPassDirect>(REL::RelocationID(100854, 107644))) {
		logger::info("[StreamLOD] Installed native .btt tree LOD suppression detour on BSBatchRenderer::RenderPassImmediately");
		return;
	}

	// Fallback for hosts without Detours: hook all four verified BSBatchRenderer::RenderPassImmediately
	// call sites (matching LightLimitFix across SE & AE) so both DistantTreeDepth and color passes are suppressed.
	uint32_t installed = 0u;
	const auto tryInstallSite = [&installed]<class HookT>(std::uintptr_t addr) {
		if (addr != 0 && SKSE::GetTrampoline().free_size() >= 14) {
			stl::write_thunk_call<HookT>(addr);
			++installed;
		}
	};
	tryInstallSite.template operator()<RenderPass1>(
		REL::RelocationID(100877, 107673).address() + REL::Relocate(0x1E5, 0x1EE));
	tryInstallSite.template operator()<RenderPass2>(
		REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
	tryInstallSite.template operator()<RenderPass3>(
		REL::RelocationID(100871, 107667).address() + REL::Relocate(0xEE, 0xED));
	if (REL::Module::IsAE()) {
		tryInstallSite.template operator()<RenderPass4>(FindPersistentPassListDrawCall());
	}
	logger::info("[StreamLOD] Installed {} native .btt tree LOD suppression call-site hooks", installed);
}

void StreamLOD::Hooks::Main_RenderDepth::thunk(bool a1, bool a2)
{
	func(a1, a2);

	auto& self = globals::features::streamLOD;
	if (self.loaded && self.settings.Enabled && self.GetEffectiveDepthPrepassMode() > 0u) {
		FrameTrace::Section("ToLODDepth");
		self.RenderDepthPrepass(a1, a2);
		FrameTrace::Section("LODDepth");
	}
}

template <int N>
void StreamLOD::Hooks::BSBatchRenderer__RenderPassImmediately<N>::thunk(
	RE::BSRenderPass* a_pass,
	uint32_t a_technique,
	bool a_alphaTest,
	uint32_t a_renderFlags)
{
	auto& self = globals::features::streamLOD;
	// NOTE: Do NOT gate on `globals::state->inWorld` here — Deferred::Hooks::Main_RenderWorld
	// only sets `inWorld = true` AFTER `Main_RenderDepth` (where LOD depth passes run!) and
	// outside water reflections. Gating on `!isMapMenuOpen && !Util::IsInterior()` + active
	// exterior worldspace suppresses BOTH depth prepass and color/reflection passes cleanly!
	if (self.loaded &&
		self.settings.Enabled &&
		!self.settings.EnableTestScene &&
		globals::shaderCache &&
		globals::shaderCache->IsEnabled() &&
		globals::state &&
		a_pass &&
		a_pass->shader &&
		self.activeWorldspaceId_ != streamlod::kInvalidFormId) {
		const auto shaderType = a_pass->shader->shaderType.get();
		constexpr uint32_t kLightingTechniqueBase = 0x4800002Du;
		constexpr uint32_t kLightingFlagWorldMap = 1u << 18;
		constexpr uint32_t kUtilityTechniqueBase = 0x2Bu;
		constexpr uint32_t kUtilityFlagLodLandscape = 1u << 8;
		constexpr uint32_t kUtilityFlagLodObject = 1u << 27;
		constexpr uint32_t kUtilityFlagShadowAny =
			(1u << 14) |  // RenderShadowmap
			(1u << 15) |  // RenderShadowmapClamped
			(1u << 16) |  // RenderShadowmapPb
			(1u << 21) |  // RenderShadowmask
			(1u << 22) |  // RenderShadowmaskSpot
			(1u << 23) |  // RenderShadowmaskPb
			(1u << 24);   // RenderShadowmaskDpb
		const bool isUtilityPass = (shaderType == RE::BSShader::Type::Utility) && (a_technique >= kUtilityTechniqueBase);
		const uint32_t utilFlags = isUtilityPass ? (a_technique - kUtilityTechniqueBase) : 0u;
		const bool isUtilityShadowPass = isUtilityPass && ((utilFlags & kUtilityFlagShadowAny) != 0u);

		// M6 Coverage-aware suppression check: on partial-LAND modded worldspaces (e.g., Beyond Skyrim: Bruma
		// BSHeartland.esm where Y < 34 has no LAND records and 46 power-of-two .btr tiles start at Y = 32),
		// query the chunk's exact LAND footprint coverage fraction in [0..1].
		// Use 0.69 * radius (~0.976 * halfSide for flat NxN .btr tiles) so height variation doesn't spill
		// the bounding-sphere query into adjacent rows outside the tile's true cell range.
		const auto getChunkLandCoverage = [&]() noexcept -> float {
			if (!self.settings.EnableCoverageAwareVanillaSuppression || !self.terrainManager_.IsAtlasReady()) {
				return 1.0f;
			}
			const auto* geom = a_pass->geometry;
			if (!geom) {
				return 1.0f;
			}
			const auto& wb = geom->worldBound;
			if (!std::isfinite(wb.center.x) || !std::isfinite(wb.center.y) || wb.radius <= 1.0f) {
				return 1.0f;
			}
			const float halfSpan = std::max(wb.radius * 0.69f, 2048.0f);
			return self.terrainManager_.GetLandCoverageFraction(
				wb.center.x - halfSpan,
				wb.center.y - halfSpan,
				wb.center.x + halfSpan,
				wb.center.y + halfSpan);
		};

		// M6 3D World Map (opt-in): suppress vanilla map terrain .btr inside StreamLOD's LAND coverage when active.
		if (globals::state->isMapMenuOpen) {
			if (!isUtilityShadowPass &&
				self.settings.EnableWorldMapLOD &&
				self.settings.EnableTerrainLOD &&
				self.terrainManager_.IsAtlasReady() &&
				streamlod::host::IsWorldMapPerspectiveActive(RE::Main::WorldRootCamera())) {
				const bool isTerrainLodProp = a_pass->shaderProperty &&
				                              a_pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kLODLandscape);
				bool isMapTerrainLighting = false;
				if (shaderType == RE::BSShader::Type::Lighting && a_technique >= kLightingTechniqueBase) {
					const uint32_t rawTech = a_technique - kLightingTechniqueBase;
					const uint32_t lightingTech = (rawTech >> 24) & 0x3Fu;
					isMapTerrainLighting =
						lightingTech == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::LODLand) ||
						lightingTech == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::LODLandNoise);
				}
				if ((isTerrainLodProp || isMapTerrainLighting) && getChunkLandCoverage() >= 0.999f) {
					return;
				}
			}
			func(a_pass, a_technique, a_alphaTest, a_renderFlags);
			return;
		}

		if (!Util::IsInterior()) {
			// 1. Milestone 1a/1b — Native `.btt` distant tree billboard suppression (coverage-aware)
			if (shaderType == RE::BSShader::Type::DistantTree &&
				(self.settings.EnableTreeImpostors || self.settings.EnableTree3DMeshes) &&
				self.settings.SuppressVanillaTreeLOD &&
				self.treeCullPipeline_.GetInstanceCount() > 0u &&
				(self.impostorBaker_.GetResidentSliceCount() > 0u ||
					self.surfelBaker_.GetResidentModelCount() > 0u ||
					self.tree3DManager_.GetResidentModelCount() > 0u) &&
				getChunkLandCoverage() >= 0.35f) {
				return;
			}

			// 2. Milestone 2 — Native `.btr` distant terrain LOD suppression (coverage-aware; preserves borderlands, World Map, water & shadowmask)
			//    - cov >= 0.999: 100% covered by StreamLOD M2 LAND (all of Tamriel/Solstheim/inner Bruma) -> suppress completely.
			//    - 0.001 < cov < 0.999: straddling border tile (e.g., Bruma's 46 Y=32 tiles spanning uncovered Y=32..33 + covered Y>=34)
			//      -> keep alive so Y=32..33 borderlands stay seamless with ZERO gap, pushed slightly behind M2 via depth bias
			//         so M2 wins cleanly over the covered Y>=34 overlap without Z-fighting.
			//    - cov <= 0.001: pure borderland tile outside LAND -> render untouched.
			if (!isUtilityShadowPass &&
				self.settings.EnableTerrainLOD &&
				self.settings.SuppressVanillaTerrainLOD &&
				self.terrainManager_.IsAtlasReady()) {
				const bool isTerrainLodProp = a_pass->shaderProperty &&
				                              a_pass->shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kLODLandscape);
				bool isTerrainLodLighting = false;
				if (shaderType == RE::BSShader::Type::Lighting && a_technique >= kLightingTechniqueBase) {
					const uint32_t rawTech = a_technique - kLightingTechniqueBase;
					const bool isWorldMap = (rawTech & kLightingFlagWorldMap) != 0u;
					const uint32_t lightingTech = (rawTech >> 24) & 0x3Fu;
					isTerrainLodLighting = !isWorldMap &&
					                       (lightingTech == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::LODLand) ||
											   lightingTech == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::LODLandNoise));
				}
				const bool isTerrainLodUtil = isUtilityPass && ((utilFlags & kUtilityFlagLodLandscape) != 0u);
				if (isTerrainLodProp || isTerrainLodLighting || isTerrainLodUtil) {
					const float cov = getChunkLandCoverage();
					if (cov >= 0.999f) {
						return;
					}
					if (cov > 0.001f && globals::d3d::context) {
						ID3D11RasterizerState* straddleRS = streamlod::host::IsReverseZActive() ? self.rsBtrStraddleRevZ_.get() : self.rsBtrStraddleStdZ_.get();
						if (straddleRS) {
							ID3D11RasterizerState* prevRS = nullptr;
							globals::d3d::context->RSGetState(&prevRS);
							globals::d3d::context->RSSetState(straddleRS);
							func(a_pass, a_technique, a_alphaTest, a_renderFlags);
							globals::d3d::context->RSSetState(prevRS);
							if (prevRS) {
								prevRS->Release();
							}
							return;
						}
					}
				}
			}

			// 3. Milestone 3 — Native `.bto` static object LOD suppression (coverage-aware; preserves Imperial City / borderland .bto, Skylighting & shadows)
			if (!isUtilityShadowPass &&
				self.settings.EnableStaticObjectLOD &&
				self.settings.SuppressVanillaObjectLOD &&
				self.staticLodSuppressionReady_ &&
				!streamlod::host::IsInSkylightingOcclusionPass()) {
				const bool isObjLodProp = a_pass->shaderProperty &&
				                          a_pass->shaderProperty->flags.any(
											  RE::BSShaderProperty::EShaderPropertyFlag::kLODObjects,
											  RE::BSShaderProperty::EShaderPropertyFlag::kHDLODObjects);
				bool isObjLodLighting = false;
				if (shaderType == RE::BSShader::Type::Lighting && a_technique >= kLightingTechniqueBase) {
					const uint32_t rawTech = a_technique - kLightingTechniqueBase;
					const bool isWorldMap = (rawTech & kLightingFlagWorldMap) != 0u;
					const uint32_t lightingTech = (rawTech >> 24) & 0x3Fu;
					isObjLodLighting = !isWorldMap &&
					                   (lightingTech == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::LODObjects) ||
										   lightingTech == static_cast<uint32_t>(SIE::ShaderCache::LightingShaderTechniques::LODObjectHD));
				}
				const bool isObjLodUtil = isUtilityPass && ((utilFlags & kUtilityFlagLodObject) != 0u);
				if ((isObjLodProp || isObjLodLighting || isObjLodUtil) && getChunkLandCoverage() >= 0.65f) {
					return;
				}
			}
		}
	}

	func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

// Compare only the inputs used to build each pool. Draw-time values (including
// grass wind, distances, height, surfel scale and opacity) take effect in place.
// PollWorldDataAndActivateWorldspace resolves season changes against the actual
// swap catalog, including calendar changes that do not edit settings.
void StreamLOD::InvalidateBuildInputs(const Settings& prev)
{
	const auto& cur = settings;
	const bool prewarm = cur.PrewarmCurrentWorldspace != prev.PrewarmCurrentWorldspace;
	const bool trees = prewarm || cur.MinTreeSpan != prev.MinTreeSpan;
	const bool farTrees = trees || cur.MaxImpostorSlices != prev.MaxImpostorSlices ||
	                      cur.TreeFarLodMode != prev.TreeFarLodMode || cur.EnableTreeImpostors != prev.EnableTreeImpostors;
	worldspaceDirty_ |= cur.EnableBosSwaps != prev.EnableBosSwaps ||
	                    cur.EnableChildWorldspaceParentLOD != prev.EnableChildWorldspaceParentLOD;
	testSceneDirty_ |= cur.EnableTestScene != prev.EnableTestScene || cur.TestInstanceCount != prev.TestInstanceCount ||
	                   cur.AnchorTestSceneToWhiterun != prev.AnchorTestSceneToWhiterun || cur.IncludeCellBeacons != prev.IncludeCellBeacons;
	bakerConfigDirty_ |= farTrees || cur.ImpostorQualityPreset != prev.ImpostorQualityPreset ||
	                     cur.MaxBakesPerFrame != prev.MaxBakesPerFrame;
	surfelConfigDirty_ |= farTrees || cur.SurfelBudgetPerTree != prev.SurfelBudgetPerTree;
	tree3DConfigDirty_ |= trees || cur.EnableTree3DMeshes != prev.EnableTree3DMeshes ||
	                      cur.Tree3DTriangleRatio != prev.Tree3DTriangleRatio || cur.MaxTree3DModels != prev.MaxTree3DModels;
	terrainConfigDirty_ |= prewarm || cur.EnableTerrainLOD != prev.EnableTerrainLOD ||
	                       cur.TerrainClipmapGridSize != prev.TerrainClipmapGridSize || cur.TerrainMacroAtlasMode != prev.TerrainMacroAtlasMode ||
	                       cur.TerrainRvtPageCount != prev.TerrainRvtPageCount || cur.EnableNearTerrainRvt != prev.EnableNearTerrainRvt ||
	                       cur.TerrainNearRvtResolution != prev.TerrainNearRvtResolution || cur.TerrainNearRvtPageCount != prev.TerrainNearRvtPageCount ||
	                       cur.TerrainMicroDetailStrength != prev.TerrainMicroDetailStrength || cur.TerrainRvtBakesPerFrame != prev.TerrainRvtBakesPerFrame;
	staticConfigDirty_ |= prewarm || cur.EnableStaticObjectLOD != prev.EnableStaticObjectLOD ||
	                      cur.EnableRulesEngine != prev.EnableRulesEngine || cur.MaxStaticModels != prev.MaxStaticModels ||
	                      cur.StaticTriangleRatio != prev.StaticTriangleRatio || cur.StaticFarLodRatio != prev.StaticFarLodRatio ||
	                      cur.StaticUltraFarLodRatio != prev.StaticUltraFarLodRatio || cur.StaticFarLodDistance != prev.StaticFarLodDistance ||
	                      cur.StaticUltraFarLodDistance != prev.StaticUltraFarLodDistance || cur.StaticOccluderMinRadius != prev.StaticOccluderMinRadius ||
	                      cur.PreferAuthoredStaticLod != prev.PreferAuthoredStaticLod;
	if (cur.DistantGrassCardResolution != prev.DistantGrassCardResolution) {
		grassInitializedAtlasGen_ = 0u;
		grassConfigDirty_ = true;
	}
	grassConfigDirty_ |= cur.EnableDistantGrassLOD != prev.EnableDistantGrassLOD ||
	                     cur.PreferGrassCacheCgid != prev.PreferGrassCacheCgid || cur.AutoGenerateGrassCache != prev.AutoGenerateGrassCache ||
	                     cur.DistantGrassDensity != prev.DistantGrassDensity;
	if (cur.EnableLiveTerrainShadowsFeed != prev.EnableLiveTerrainShadowsFeed ||
		cur.PreferLiveTerrainShadowsOverDisk != prev.PreferLiveTerrainShadowsOverDisk)
		terrainShadowsFedAtlasGen_ = 0u;
}

void StreamLOD::LoadSettings(json& o_json)
{
	const Settings previous = settings;
	settings = o_json;
	// Keep legacy EnableDepthPrepass and 4-mode DepthPrepassMode in sync across old/new configs.
	if (o_json.is_object()) {
		if (o_json.contains("DepthPrepassMode")) {
			settings.DepthPrepassMode = std::min(settings.DepthPrepassMode, 3u);
			settings.EnableDepthPrepass = (settings.DepthPrepassMode > 0u);
		} else if (o_json.contains("EnableDepthPrepass")) {
			settings.DepthPrepassMode = settings.EnableDepthPrepass ? 2u : 0u;
		}
	}
	ClampStreamLODSettings(settings);
	autoPresetApplied_ = false;
	if (settings.QualityPreset == static_cast<uint32_t>(streamlod::QualityPreset::Auto)) {
		ApplyQualityPreset(streamlod::QualityPreset::Auto, false);
	}
	SyncCacheDirectory();
	InvalidateBuildInputs(previous);
}

void StreamLOD::SaveSettings(json& o_json)
{
	o_json = settings;
}

void StreamLOD::RestoreDefaultSettings()
{
	settings = {};
	cacheDirectoryInput_.clear();
	SyncCacheDirectory();
	useCustomAnchor_ = false;
	autoPresetApplied_ = false;
	if (settings.QualityPreset == static_cast<uint32_t>(streamlod::QualityPreset::Auto)) {
		ApplyQualityPreset(streamlod::QualityPreset::Auto);
	}
	testSceneDirty_ = true;
	worldspaceDirty_ = true;
	bakerConfigDirty_ = true;
	surfelConfigDirty_ = true;
	tree3DConfigDirty_ = true;
	terrainConfigDirty_ = true;
	staticConfigDirty_ = true;
	grassInitializedAtlasGen_ = 0u;
	grassConfigDirty_ = true;
}

streamlod::QualityPresetValues StreamLOD::ExtractCurrentPresetValues() const noexcept
{
	streamlod::QualityPresetValues v{};
	v.depthPrepassMode = GetEffectiveDepthPrepassMode();
	v.impostorQualityPreset = settings.ImpostorQualityPreset;
	v.maxImpostorSlices = settings.MaxImpostorSlices;
	v.enableTree3DMeshes = settings.EnableTree3DMeshes;
	v.tree3DMaxDistance = settings.Tree3DMaxDistance;
	v.tree3DTriangleRatio = settings.Tree3DTriangleRatio;
	v.maxTree3DModels = settings.MaxTree3DModels;
	v.terrainClipmapGridSize = settings.TerrainClipmapGridSize;
	v.terrainMacroAtlasMode = settings.TerrainMacroAtlasMode;
	v.enableNearTerrainRvt = settings.EnableNearTerrainRvt;
	v.terrainNearRvtResolution = settings.TerrainNearRvtResolution;
	v.terrainNearRvtPageCount = settings.TerrainNearRvtPageCount;
	v.terrainRvtPageCount = settings.TerrainRvtPageCount;
	v.maxStaticModels = settings.MaxStaticModels;
	v.staticTriangleRatio = settings.StaticTriangleRatio;
	v.staticFarLodDistance = settings.StaticFarLodDistance;
	v.staticFarLodRatio = settings.StaticFarLodRatio;
	v.staticUltraFarLodDistance = settings.StaticUltraFarLodDistance;
	v.staticUltraFarLodRatio = settings.StaticUltraFarLodRatio;
	v.staticMinPixelSize = settings.StaticMinPixelSize;
	v.maxRenderDistance = settings.MaxRenderDistance;
	return v;
}

void StreamLOD::ApplyQualityPreset(streamlod::QualityPreset preset, bool invalidate)
{
	settings.QualityPreset = static_cast<uint32_t>(preset);
	if (preset == streamlod::QualityPreset::Custom) {
		return;
	}

	const uint64_t vramBytes = gpuVramInfo_.valid ? gpuVramInfo_.dedicatedVramBytes : 0u;
	const streamlod::QualityPreset resolved = streamlod::ResolveConcretePreset(preset, vramBytes);
	const streamlod::QualityPresetValues pv = streamlod::GetQualityPresetValues(preset, vramBytes);

	settings.DepthPrepassMode = pv.depthPrepassMode;
	settings.EnableDepthPrepass = (pv.depthPrepassMode > 0u);
	settings.ImpostorQualityPreset = pv.impostorQualityPreset;
	settings.MaxImpostorSlices = pv.maxImpostorSlices;
	settings.EnableTree3DMeshes = pv.enableTree3DMeshes;
	settings.Tree3DMaxDistance = pv.tree3DMaxDistance;
	settings.Tree3DTriangleRatio = pv.tree3DTriangleRatio;
	settings.MaxTree3DModels = pv.maxTree3DModels;
	settings.TerrainClipmapGridSize = pv.terrainClipmapGridSize;
	settings.TerrainMacroAtlasMode = pv.terrainMacroAtlasMode;
	settings.EnableNearTerrainRvt = pv.enableNearTerrainRvt;
	settings.TerrainNearRvtResolution = pv.terrainNearRvtResolution;
	settings.TerrainNearRvtPageCount = pv.terrainNearRvtPageCount;
	settings.TerrainRvtPageCount = pv.terrainRvtPageCount;
	settings.MaxStaticModels = pv.maxStaticModels;
	settings.StaticTriangleRatio = pv.staticTriangleRatio;
	settings.StaticFarLodDistance = pv.staticFarLodDistance;
	settings.StaticFarLodRatio = pv.staticFarLodRatio;
	settings.StaticUltraFarLodDistance = pv.staticUltraFarLodDistance;
	settings.StaticUltraFarLodRatio = pv.staticUltraFarLodRatio;
	settings.StaticMinPixelSize = pv.staticMinPixelSize;
	settings.MaxRenderDistance = pv.maxRenderDistance;

	ClampStreamLODSettings(settings);
	if (invalidate) {
		bakerConfigDirty_ = true;
		surfelConfigDirty_ = true;
		tree3DConfigDirty_ = true;
		terrainConfigDirty_ = true;
		staticConfigDirty_ = true;
	}
	if (preset == streamlod::QualityPreset::Auto && gpuVramInfo_.valid) {
		autoPresetApplied_ = true;
	}

	logger::info(
		"[StreamLOD] Applied quality preset '{}' (resolved='{}', VRAM={})",
		streamlod::QualityPresetDisplayName(preset),
		streamlod::QualityPresetDisplayName(resolved),
		gpuVramInfo_.valid ? streamlod::FormatByteSize(gpuVramInfo_.dedicatedVramBytes) : "unknown");
}

void StreamLOD::MarkPresetCustomIfDiverged() noexcept
{
	const auto curPreset = static_cast<streamlod::QualityPreset>(
		std::min(settings.QualityPreset, static_cast<uint32_t>(streamlod::QualityPreset::Custom)));
	if (curPreset == streamlod::QualityPreset::Custom) {
		return;
	}
	const uint64_t vramBytes = gpuVramInfo_.valid ? gpuVramInfo_.dedicatedVramBytes : 0u;
	const auto expected = streamlod::GetQualityPresetValues(curPreset, vramBytes);
	if (!streamlod::MatchesQualityPresetValues(ExtractCurrentPresetValues(), expected)) {
		settings.QualityPreset = static_cast<uint32_t>(streamlod::QualityPreset::Custom);
	}
}

void StreamLOD::RefreshGpuVramInfo(bool force)
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}
	const auto now = std::chrono::steady_clock::now();
	if (!force && gpuVramInfo_.valid &&
		std::chrono::duration_cast<std::chrono::milliseconds>(now - lastVramPollTime_).count() < 500) {
		return;
	}
	lastVramPollTime_ = now;
	gpuVramInfo_ = streamlod::host::QueryGpuVramInfo(device);
}

// Settings can also change through preset loads while the cache UI is closed.
// Defer a live switch until workers with captured inventory/index paths have published their results.
void StreamLOD::SyncCacheDirectory()
{
	const auto requested = streamlod::host::NormalizeCacheDirectory(streamlod::PathFromBytes(settings.CacheDirectoryOverride));
	pendingCacheDirectoryChange_ = false;
	if (requested == streamlod::host::GetStreamLODCacheDirOverride())
		return;
	if (!resourcesReady_ && !autotest_.dataLoaded) {
		streamlod::host::SetStreamLODCacheDirOverride(requested);
		settings.CacheDirectoryOverride = streamlod::PathToUtf8(requested);
		cacheDirectoryInput_ = settings.CacheDirectoryOverride;
		return;
	}
	if (cacheScanInProgress_.load() || cacheClearInProgress_.load() || scanInProgress_.load()) {
		pendingCacheDirectoryChange_ = true;
		return;
	}
	cacheDirectoryInput_ = settings.CacheDirectoryOverride;
	ApplyCacheDirectoryOverride(cacheDirectoryInput_);
}

void StreamLOD::ApplyCacheDirectoryOverride(const std::string& newPathUtf8)
{
	const auto requested = streamlod::host::NormalizeCacheDirectory(streamlod::PathFromBytes(newPathUtf8));
	const auto previous = streamlod::host::GetStreamLODCacheDir();
	std::string error;
	if (!requested.empty() && !streamlod::host::ValidateWritableCacheDir(requested, error)) {
		settings.CacheDirectoryOverride = streamlod::PathToUtf8(streamlod::host::GetStreamLODCacheDirOverride());
		std::scoped_lock lock(cacheInventoryMutex_);
		cacheActionStatus_ = std::move(error);
		return;
	}
	const auto publish = [&] {
		streamlod::host::SetStreamLODCacheDirOverride(requested, true);
		settings.CacheDirectoryOverride = streamlod::PathToUtf8(requested);
		cacheDirectoryInput_ = settings.CacheDirectoryOverride;
	};
	const auto destination = requested.empty() ? streamlod::host::GetDefaultStreamLODCacheDir() : requested;
	if (previous == destination) {
		publish();
		std::scoped_lock lock(cacheInventoryMutex_);
		cacheActionStatus_ = T(TKEY("cache_path_unchanged"), "This cache folder is already active.");
		return;
	}

	// Workers own immutable paths. Retire the old generation before any manager
	// can receive a new configuration, without clearing or moving the old files.
	RetireGrassBatch();
	grassAccess_->retired.store(true);
	grassAccess_ = std::make_shared<GrassCacheAccess>();
	distantGrassManager_.EndWorldspace();  // Also detaches the cell loader.
	grassInitializedAtlasGen_ = 0u;
	grassContext_.reset();
	grassSource_.reset();
	impostorBaker_.PauseForCacheClear();
	surfelBaker_.PauseForCacheClear();
	tree3DManager_.PauseForCacheClear();
	terrainManager_.PauseForCacheClear();
	staticObjectManager_.PauseForCacheClear();
	publish();

	worldspaceDirty_ = true;
	bakerConfigDirty_ = true;
	surfelConfigDirty_ = true;
	tree3DConfigDirty_ = true;
	terrainConfigDirty_ = true;
	staticConfigDirty_ = true;
	grassConfigDirty_ = true;
	terrainShadowsFedAtlasGen_ = 0u;
	confirmClearAllCache_ = false;
	cacheInventoryValid_.store(false);
	{
		std::scoped_lock lock(cacheInventoryMutex_);
		cacheInventory_ = {};
		cacheActionStatus_ = T(TKEY("cache_path_updated"), "Cache location updated. Existing files in the previous folder were kept.");
	}
	StartAsyncCacheInventoryScan();
	if (autotest_.dataLoaded) {
		// Prevent reactivation with rules or a prepared scene from the previous folder.
		{
			std::scoped_lock lock(worldDataMutex_);
			worldData_.reset();
			worldDataChanged_ = false;
		}
		StartAsyncWorldDiscovery(false);
	}
}

void StreamLOD::DrawCacheDirectoryControls()
{
	const auto active = streamlod::host::GetStreamLODCacheDir();
	ImGui::TextWrapped(T(TKEY("cache_location"), "Location: %s"), streamlod::PathToUtf8(active).c_str());
	const auto configured = streamlod::host::GetStreamLODCacheDirOverride();
	if (!configured.empty() && configured != active)
		ImGui::TextWrapped("%s", T(TKEY("cache_path_fallback"), "The configured folder is unavailable. Dynamic LOD is using the default cache folder."));

	const auto reportPickerError = [this] {
		std::scoped_lock lock(cacheInventoryMutex_);
		cacheActionStatus_ = T(TKEY("cache_picker_failed"), "Cannot open the folder picker. Enter the full path in Cache Folder.");
	};
	if (cacheFolderPicker_.valid() && cacheFolderPicker_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
		try {
			const auto folder = cacheFolderPicker_.get();
			if (!folder.empty())
				cacheDirectoryInput_ = streamlod::PathToUtf8(folder);
		} catch (const std::exception&) {
			reportPickerError();
		}
	}

	const bool busy = cacheFolderPicker_.valid() || cacheScanInProgress_.load() || cacheClearInProgress_.load() ||
	                  scanInProgress_.load() || (grassBatch_ && grassBatch_->running.load()) || pendingCacheDirectoryChange_;
	Util::DisableGuard disabled(busy);
	ImGui::InputText(T(TKEY("cache_folder"), "Cache Folder"), &cacheDirectoryInput_);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("cache_folder_tooltip"), "Choose a dedicated, writable folder for the world index and generated files. Leave blank to use the default location."));
	if (Util::Button(T(TKEY("cache_browse"), "Browse..."))) {
		try {
			cacheFolderPicker_ = std::async(std::launch::async, streamlod::host::BrowseForCacheFolder, active);
		} catch (const std::exception&) {
			reportPickerError();
		}
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("cache_apply"), "Apply")))
		ApplyCacheDirectoryOverride(cacheDirectoryInput_);
	ImGui::SameLine();
	if (Util::Button(T(TKEY("cache_reset_path"), "Reset to Default")))
		ApplyCacheDirectoryOverride({});
}

void StreamLOD::StartAsyncCacheInventoryScan()
{
	if (cacheClearInProgress_.load(std::memory_order_acquire)) {
		// Active clear worker automatically refreshes inventory upon completion.
		return;
	}
	bool expected = false;
	if (!cacheScanInProgress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
		// Never drop a rescan request: signal the active scanner to run one more pass before exiting.
		cacheRescanQueued_.store(true, std::memory_order_release);
		return;
	}
	if (cacheScanThread_.joinable()) {
		cacheScanThread_.join();
	}
	const std::filesystem::path cacheDir = streamlod::host::GetStreamLODCacheDir();
	cacheScanThread_ = std::jthread([this, cacheDir](std::stop_token) {
		do {
			cacheRescanQueued_.store(false, std::memory_order_release);
			const auto inv = streamlod::ComputeStreamLodCacheInventory(cacheDir);
			{
				std::scoped_lock lk(cacheInventoryMutex_);
				cacheInventory_ = inv;
			}
			cacheInventoryValid_.store(true, std::memory_order_release);
		} while (cacheRescanQueued_.exchange(false, std::memory_order_acq_rel));
		cacheScanInProgress_.store(false, std::memory_order_release);
	});
}

void StreamLOD::ClearCacheBucket(std::string_view bucket)
{
	constexpr uint32_t kRebuildWorldIndex = 1u << 0;
	constexpr uint32_t kRebuildTrees = 1u << 1;
	constexpr uint32_t kRebuildTrees3D = 1u << 2;
	constexpr uint32_t kRebuildTerrain = 1u << 3;
	constexpr uint32_t kRebuildStatics = 1u << 4;
	constexpr uint32_t kRebuildSurfels = 1u << 5;

	const bool touchesIndex = (bucket == "world_index" || bucket == "all");
	if (touchesIndex && scanInProgress_.load(std::memory_order_acquire)) {
		std::scoped_lock lk(cacheInventoryMutex_);
		cacheActionStatus_ = "Wait for active load-order scan to finish before rebuilding World Index.";
		return;
	}

	bool expected = false;
	if (!cacheClearInProgress_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
		return;
	}

	// Pause ONLY the affected subsystems' background worker threads before launching async file deletion
	// so no worker writes/renames into DDC/<bucket> concurrently while files are being removed.
	uint32_t rebuildMask = 0u;
	if (bucket == "world_index") {
		rebuildMask = kRebuildWorldIndex;
	} else if (bucket == "trees") {
		impostorBaker_.PauseForCacheClear();
		surfelBaker_.PauseForCacheClear();
		rebuildMask = kRebuildTrees | kRebuildSurfels;
	} else if (bucket == "surfels") {
		surfelBaker_.PauseForCacheClear();
		rebuildMask = kRebuildSurfels;
	} else if (bucket == "trees3d") {
		tree3DManager_.PauseForCacheClear();
		rebuildMask = kRebuildTrees3D;
	} else if (bucket == "terrain") {
		terrainManager_.PauseForCacheClear();
		rebuildMask = kRebuildTerrain;
	} else if (bucket == "statics") {
		staticObjectManager_.PauseForCacheClear();
		rebuildMask = kRebuildStatics;
	} else if (bucket == "other" || bucket == "grass") {
		rebuildMask = 0u;
	} else if (bucket == "all") {
		impostorBaker_.PauseForCacheClear();
		surfelBaker_.PauseForCacheClear();
		tree3DManager_.PauseForCacheClear();
		terrainManager_.PauseForCacheClear();
		staticObjectManager_.PauseForCacheClear();
		rebuildMask = kRebuildWorldIndex | kRebuildTrees | kRebuildTrees3D | kRebuildTerrain | kRebuildStatics | kRebuildSurfels;
	} else {
		cacheClearInProgress_.store(false, std::memory_order_release);
		return;
	}

	std::shared_ptr<GrassCacheAccess> retiring;
	if (bucket == "grass" || bucket == "all") {
		RetireGrassBatch();
		retiring = std::exchange(grassAccess_, std::make_shared<GrassCacheAccess>());
		retiring->retired.store(true);
		distantGrassManager_.SetCellLoader({});
		grassConfigDirty_ = true;
	}

	confirmClearAllCache_ = false;
	{
		std::scoped_lock lk(cacheInventoryMutex_);
		cacheActionStatus_ = bucket == "grass" ? T(TKEY("grass_clearing"), "Clearing the built-in grass cache...") :
		                                         std::format("Clearing '{}' cache in background...", bucket);
	}

	if (cacheClearThread_.joinable()) {
		cacheClearThread_.join();
	}

	const std::filesystem::path cacheDir = streamlod::host::GetStreamLODCacheDir();
	const std::string bucketOwned(bucket);
	const std::string grassCleared = T(TKEY("grass_cache_cleared"), "Cleared the built-in grass cache.");
	cacheClearThread_ = std::jthread([this, cacheDir, bucketOwned, rebuildMask, retiring, grassCleared](std::stop_token) {
		// Drain in-flight writes off the render thread. Retired loaders cannot
		// enter the cache again, even if a cell was already dequeued.
		std::unique_lock<std::shared_mutex> drain;
		if (retiring)
			drain = std::unique_lock(retiring->disk);
		const streamlod::DiskCache ddc(cacheDir / "DDC", 0u);
		std::uint64_t removed = 0u;
		std::error_code ec;
		std::string statusMsg;

		if (bucketOwned == "world_index") {
			if (std::filesystem::remove(cacheDir / "world_index.bin", ec) && !ec) {
				removed = 1u;
			}
			statusMsg = "Cleared World Index; rescanning active load order...";
		} else if (bucketOwned == "trees") {
			removed = ddc.ClearCategory("trees") + ddc.ClearCategory("surfels");
			statusMsg = std::format("Cleared {} tree impostor & surfel cache files; rebaking on demand.", removed);
		} else if (bucketOwned == "surfels") {
			removed = ddc.ClearCategory("surfels");
			statusMsg = std::format("Cleared {} Gaussian surfel cache files; rebaking on demand.", removed);
		} else if (bucketOwned == "trees3d") {
			removed = ddc.ClearCategory("trees3d");
			statusMsg = std::format("Cleared {} 3D tree cache files; rebuilding on demand.", removed);
		} else if (bucketOwned == "terrain") {
			removed = ddc.ClearCategory("terrain");
			statusMsg = std::format("Cleared {} terrain cache files; rebuilding atlas.", removed);
		} else if (bucketOwned == "statics") {
			removed = ddc.ClearCategory("statics");
			statusMsg = std::format("Cleared {} static object cache files; rebuilding on demand.", removed);
		} else if (bucketOwned == "grass") {
			removed = ddc.ClearCategory("grass");
			statusMsg = grassCleared;
		} else if (bucketOwned == "other") {
			static constexpr std::string_view kKnownCats[] = { "trees", "trees3d", "terrain", "statics", "surfels", "grass" };
			removed = ddc.ClearOtherCategories(kKnownCats);
			statusMsg = std::format("Cleared {} other cached files.", removed);
		} else if (bucketOwned == "all") {
			if (std::filesystem::remove(cacheDir / "world_index.bin", ec) && !ec) {
				++removed;
			}
			removed += ddc.ClearCategory();
			statusMsg = std::format("Cleared {} cached files; starting fresh load-order scan.", removed);
		}

		// Compute fresh post-delete inventory immediately on this worker thread (never stale!).
		const auto inv = streamlod::ComputeStreamLodCacheInventory(cacheDir);
		{
			std::scoped_lock lk(cacheInventoryMutex_);
			cacheInventory_ = inv;
			cacheActionStatus_ = std::move(statusMsg);
		}
		cacheInventoryValid_.store(true, std::memory_order_release);

		logger::info("[StreamLOD] Async cache action '{}' removed {} files", bucketOwned, removed);
		if (rebuildMask != 0u) {
			pendingPostClearRebuildMask_.fetch_or(rebuildMask, std::memory_order_acq_rel);
		}
		cacheClearInProgress_.store(false, std::memory_order_release);
	});
}

void StreamLOD::StartAsyncCachePrune(uint64_t maxDdcBytes)
{
	if (maxDdcBytes == 0u) {
		return;
	}
	if (cacheClearInProgress_.exchange(true, std::memory_order_acq_rel)) {
		return;
	}

	const auto cacheDir = streamlod::host::GetStreamLODCacheDir();
	{
		std::scoped_lock lk(cacheInventoryMutex_);
		cacheActionStatus_ = std::format("Pruning oldest cache files to stay under {}...", streamlod::FormatByteSize(maxDdcBytes));
	}

	cacheClearThread_ = std::jthread([this, cacheDir, maxDdcBytes]() {
		const auto res = streamlod::PruneStreamLodDdcToMaxBytes(cacheDir, maxDdcBytes);
		const auto inv = streamlod::ComputeStreamLodCacheInventory(cacheDir);
		std::string statusMsg;
		if (res.filesRemoved > 0u) {
			statusMsg = std::format(
				"Auto-pruned {} old cache files ({} freed; {} remaining).",
				res.filesRemoved,
				streamlod::FormatByteSize(res.bytesFreed),
				streamlod::FormatByteSize(res.remainingBytes));
			logger::info("[StreamLOD] {}", statusMsg);
		} else {
			statusMsg = std::format(
				"Cache is within limit ({} / {}).",
				streamlod::FormatByteSize(inv.total.totalBytes),
				streamlod::FormatByteSize(maxDdcBytes));
		}
		{
			std::scoped_lock lk(cacheInventoryMutex_);
			cacheInventory_ = inv;
			cacheActionStatus_ = std::move(statusMsg);
		}
		cacheInventoryValid_.store(true, std::memory_order_release);
		cacheClearInProgress_.store(false, std::memory_order_release);
	});
}

void StreamLOD::UpdateAdaptiveLodForFrame(uint32_t currentFrame)
{
	if (lastAdaptiveFrame_ == currentFrame) {
		return;
	}
	lastAdaptiveFrame_ = currentFrame;

	if (!settings.EnableAdaptiveLOD) {
		adaptiveLodController_.Reset();
		adaptiveOut_ = {};
		hasLastAdaptiveTime_ = false;
		return;
	}

	// Keep CS profiler sampling active while Adaptive LOD runs so GPU ms telemetry stays live.
	if (globals::profiler) {
		globals::profiler->KeepActive();
	}

	// Hold current adaptive quality steady while paused in Skyrim menus / map / loading screen.
	if (auto* ui = RE::UI::GetSingleton()) {
		if (ui->GameIsPaused() || ui->IsMenuOpen(RE::MapMenu::MENU_NAME) || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
			hasLastAdaptiveTime_ = false;
			return;
		}
	}

	const auto now = std::chrono::steady_clock::now();
	if (!hasLastAdaptiveTime_) {
		lastAdaptiveTime_ = now;
		hasLastAdaptiveTime_ = true;
		return;
	}
	const float rawDt = std::chrono::duration<float>(now - lastAdaptiveTime_).count();
	lastAdaptiveTime_ = now;
	if (rawDt <= 0.0f || rawDt > 0.5f) {
		// Skip abnormal spikes (alt-tab, shader compile hitch, screenshot flush) so they don't dip LOD.
		return;
	}

	streamlod::AdaptiveLodConfig cfg{};
	cfg.enabled = true;
	cfg.mode = (settings.AdaptiveLodMode == 1u) ? streamlod::AdaptiveLodMode::TargetGpuBudgetMs : streamlod::AdaptiveLodMode::TargetFps;
	cfg.targetFps = settings.AdaptiveTargetFps;
	cfg.targetGpuBudgetMs = settings.AdaptiveTargetGpuMs;
	cfg.aggressive = settings.AdaptiveLodAggressive;

	const float dt = std::clamp(rawDt, 0.001f, 0.1f);
	const float totalFrameMs = dt * 1000.0f;
	const float lodGpuMs = GetLastFrameGpuTimeMs();
	const bool gpuValid = (lodGpuMs > 0.001f);

	adaptiveLodController_.Update(cfg, dt, totalFrameMs, lodGpuMs, gpuValid);
	adaptiveOut_ = adaptiveLodController_.CurrentOutput(cfg);
}

streamlod::adapter::ImpostorBakeConfig StreamLOD::BuildBakerConfig() const
{
	streamlod::adapter::ImpostorBakeConfig cfg{};
	switch (static_cast<ImpostorQuality>(settings.ImpostorQualityPreset)) {
	case ImpostorQuality::Performance:
		cfg.sheetResolution = 256u;
		cfg.gridDim = 6u;
		break;
	case ImpostorQuality::High:
		cfg.sheetResolution = 1024u;
		cfg.gridDim = 12u;
		break;
	case ImpostorQuality::Balanced:
	default:
		cfg.sheetResolution = 512u;
		cfg.gridDim = 8u;
		break;
	}
	cfg.maxSlices = (settings.MaxImpostorSlices == 0u) ? 0u : std::clamp(settings.MaxImpostorSlices, 64u, 2048u);
	cfg.maxBakesPerFrame = std::clamp(settings.MaxBakesPerFrame, 1u, 8u);
	cfg.maxUploadsPerFrame = settings.PrewarmCurrentWorldspace ? 16u : 8u;
	cfg.minTreeSpan = std::max(0.0f, settings.MinTreeSpan);
	cfg.ddcRoot = streamlod::host::GetStreamLODCacheDir() / "DDC";
	return cfg;
}

streamlod::adapter::SurfelBakeConfig StreamLOD::BuildSurfelConfig() const
{
	streamlod::adapter::SurfelBakeConfig cfg{};
	cfg.targetSurfelsPerTree = std::clamp(settings.SurfelBudgetPerTree, 64u, 512u);
	cfg.maxModels = (settings.MaxImpostorSlices == 0u) ? 1024u : std::clamp(settings.MaxImpostorSlices, 64u, 2048u);
	cfg.maxUploadsPerFrame = settings.PrewarmCurrentWorldspace ? 16u : 8u;
	cfg.minTreeSpan = std::max(0.0f, settings.MinTreeSpan);
	cfg.ddcRoot = streamlod::host::GetStreamLODCacheDir() / "DDC";
	return cfg;
}

streamlod::adapter::Tree3DConfig StreamLOD::BuildTree3DConfig() const
{
	streamlod::adapter::Tree3DConfig cfg{};
	cfg.maxModels = (settings.MaxTree3DModels == 0u) ? 0u : std::clamp(settings.MaxTree3DModels, 16u, 512u);
	cfg.maxUploadsPerFrame = settings.PrewarmCurrentWorldspace ? 8u : 4u;
	cfg.targetTriangleRatio = std::clamp(settings.Tree3DTriangleRatio, 0.15f, 1.0f);
	cfg.minTreeSpan = std::max(0.0f, settings.MinTreeSpan);
	cfg.ddcRoot = streamlod::host::GetStreamLODCacheDir() / "DDC";
	return cfg;
}

streamlod::adapter::TerrainConfig StreamLOD::BuildTerrainConfig() const
{
	streamlod::adapter::TerrainConfig cfg{};
	cfg.gridSize = (settings.TerrainClipmapGridSize >= 384u) ? 512u : ((settings.TerrainClipmapGridSize >= 192u) ? 256u : 128u);
	cfg.macroAtlasMode = std::min(settings.TerrainMacroAtlasMode, 3u);
	cfg.maxMacroChunksPerFrame = settings.PrewarmCurrentWorldspace ? 8u : 4u;
	cfg.enableNearRvt = settings.EnableNearTerrainRvt;
	cfg.nearRvtPageResolution = (settings.TerrainNearRvtResolution >= 384u) ? 512u : 256u;
	cfg.nearRvtPageCount = std::clamp(settings.TerrainNearRvtPageCount, 32u, 256u);
	cfg.rvtPageCount = std::clamp(settings.TerrainRvtPageCount, 32u, 512u);
	cfg.maxPagesBakedPerFrame = std::clamp(settings.TerrainRvtBakesPerFrame, 1u, 16u);
	cfg.maxTexUploadsPerFrame = settings.PrewarmCurrentWorldspace ? 16u : 8u;
	cfg.microDetailStrength = std::clamp(settings.TerrainMicroDetailStrength, 0.0f, 1.5f);
	cfg.ddcRoot = streamlod::host::GetStreamLODCacheDir() / "DDC";
	return cfg;
}

streamlod::adapter::StaticObjectConfig StreamLOD::BuildStaticObjectConfig() const
{
	streamlod::adapter::StaticObjectConfig cfg{};
	cfg.maxModels = (settings.MaxStaticModels == 0u) ? 0u : std::clamp(settings.MaxStaticModels, 32u, 4096u);
	cfg.maxUploadsPerFrame = settings.PrewarmCurrentWorldspace ? 8u : 4u;
	cfg.targetTriangleRatio = std::clamp(settings.StaticTriangleRatio, 0.10f, 1.0f);
	cfg.farLodDistance = (settings.StaticFarLodDistance > 0.0f) ? std::clamp(settings.StaticFarLodDistance, 8192.0f, 160000.0f) : 0.0f;
	cfg.farLodTriangleRatio = std::clamp(settings.StaticFarLodRatio, 0.10f, 1.0f);
	cfg.ultraFarLodDistance = (settings.StaticUltraFarLodDistance > 0.0f) ? std::clamp(settings.StaticUltraFarLodDistance, 16384.0f, 262144.0f) : 0.0f;
	cfg.ultraFarLodTriangleRatio = std::clamp(settings.StaticUltraFarLodRatio, 0.05f, 0.60f);
	cfg.occluderMinRadius = std::clamp(settings.StaticOccluderMinRadius, 64.0f, 4096.0f);
	cfg.preferAuthoredLodMesh = settings.PreferAuthoredStaticLod;
	cfg.ddcRoot = streamlod::host::GetStreamLODCacheDir() / "DDC";
	return cfg;
}

void StreamLOD::DrawSettings()
{
	RefreshGpuVramInfo(false);

	ImGui::Checkbox(T(TKEY("enabled"), "Enable Dynamic LOD"), &settings.Enabled);

	// Compact active-preset status badge beside the master toggle.
	{
		const auto preset = static_cast<streamlod::QualityPreset>(
			std::min(settings.QualityPreset, static_cast<uint32_t>(streamlod::QualityPreset::Custom)));
		const uint64_t vramBytes = gpuVramInfo_.valid ? gpuVramInfo_.dedicatedVramBytes : 0u;
		const auto resolved = streamlod::ResolveConcretePreset(preset, vramBytes);
		ImGui::SameLine();
		if (preset == streamlod::QualityPreset::Auto) {
			ImGui::TextDisabled(T(TKEY("quality_preset_status_auto"), "|  Preset: %.*s (Auto)"),
				static_cast<int>(streamlod::QualityPresetDisplayName(resolved).size()),
				streamlod::QualityPresetDisplayName(resolved).data());
		} else {
			ImGui::TextDisabled(T(TKEY("quality_preset_status"), "|  Preset: %.*s"),
				static_cast<int>(streamlod::QualityPresetDisplayName(preset).size()),
				streamlod::QualityPresetDisplayName(preset).data());
		}
	}

	ImGui::Spacing();

	if (ImGui::BeginTabBar("##StreamLODTabs", ImGuiTabBarFlags_None)) {
		if (ImGui::BeginTabItem(T(TKEY("tab_general"), "General"))) {
			ImGui::BeginDisabled(!settings.Enabled);
			DrawGeneralTab();
			ImGui::EndDisabled();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("tab_trees"), "Trees"))) {
			ImGui::BeginDisabled(!settings.Enabled);
			DrawTreesTab();
			ImGui::EndDisabled();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("tab_terrain"), "Terrain"))) {
			ImGui::BeginDisabled(!settings.Enabled);
			DrawTerrainTab();
			ImGui::EndDisabled();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("tab_objects"), "Objects"))) {
			ImGui::BeginDisabled(!settings.Enabled);
			DrawObjectsTab();
			ImGui::EndDisabled();
			ImGui::EndTabItem();
		}
		if (ImGui::BeginTabItem(T(TKEY("tab_world_effects"), "World & Effects"))) {
			ImGui::BeginDisabled(!settings.Enabled);
			DrawWorldAndEffectsTab();
			ImGui::EndDisabled();
			ImGui::EndTabItem();
		}
		// Keep Cache & Stats accessible even when Dynamic LOD is disabled so users can clear
		// or rebuild a corrupt cache and rescan load order without enabling rendering first.
		if (ImGui::BeginTabItem(T(TKEY("tab_cache_stats"), "Cache & Stats"))) {
			DrawCacheAndStatsTab();
			ImGui::EndTabItem();
		}
		ImGui::EndTabBar();
	}
}

void StreamLOD::DrawGeneralTab()
{
	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("quality_preset_section"), "Quality & VRAM Budget"));

	static constexpr const char* kPresetLabels[] = {
		"Auto (Detect GPU VRAM)",
		"Performance (8 GB VRAM)",
		"Balanced (12 GB VRAM)",
		"High (16 GB VRAM)",
		"Ultra (24 GB+ VRAM)",
		"Custom"
	};
	int presetIdx = static_cast<int>(
		std::min(settings.QualityPreset, static_cast<uint32_t>(streamlod::QualityPreset::Custom)));
	if (ImGui::Combo(T(TKEY("quality_preset"), "Quality Preset"), &presetIdx, kPresetLabels, 6)) {
		const auto chosen = static_cast<streamlod::QualityPreset>(std::clamp(presetIdx, 0, 5));
		ApplyQualityPreset(chosen);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("quality_preset_tooltip"),
							  "One-click tuning across trees, terrain, static objects, and render distance.\n"
							  "Auto detects your GPU's dedicated VRAM via DXGI and selects the best tier automatically.\n"
							  "Adjusting any preset-controlled option switches cleanly to Custom."));
	}

	if (gpuVramInfo_.valid) {
		const auto& theme = Menu::GetSingleton()->GetTheme();
		const auto rec = streamlod::RecommendPresetForVramBytes(gpuVramInfo_.dedicatedVramBytes);
		const double usedGiB = static_cast<double>(gpuVramInfo_.currentUsageBytes) / (1024.0 * 1024.0 * 1024.0);
		const double budgetGiB = static_cast<double>(std::max<uint64_t>(gpuVramInfo_.budgetBytes, 1u)) / (1024.0 * 1024.0 * 1024.0);
		const double totalGiB = static_cast<double>(gpuVramInfo_.dedicatedVramBytes) / (1024.0 * 1024.0 * 1024.0);
		const float frac = std::clamp(static_cast<float>(usedGiB / std::max(budgetGiB, 0.01)), 0.0f, 1.0f);

		if (!gpuVramInfo_.adapterName.empty()) {
			ImGui::TextDisabled(T(TKEY("quality_preset_gpu_recommendation"), "%s (%.1f GB VRAM | Recommended: %.*s)"),
				gpuVramInfo_.adapterName.c_str(),
				totalGiB,
				static_cast<int>(streamlod::QualityPresetDisplayName(rec).size()),
				streamlod::QualityPresetDisplayName(rec).data());
		}

		const ImVec4 barColor = (frac < 0.75f) ? theme.StatusPalette.SuccessColor : ((frac < 0.90f) ? theme.StatusPalette.Warning : theme.StatusPalette.Error);
		ImGui::PushStyleColor(ImGuiCol_PlotHistogram, barColor);
		char overlay[96]{};
		std::snprintf(overlay, sizeof(overlay), "VRAM: %.2f / %.2f GB (%.0f%%)", usedGiB, budgetGiB, frac * 100.0f);
		ImGui::ProgressBar(frac, ImVec2(-1.0f, 0.0f), overlay);
		ImGui::PopStyleColor();
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("adaptive_lod_section"), "Adaptive LOD (Auto Performance Scaling)"));

	if (ImGui::Checkbox(T(TKEY("enable_adaptive_lod"), "Enable Adaptive LOD"), &settings.EnableAdaptiveLOD)) {
		if (!settings.EnableAdaptiveLOD) {
			adaptiveLodController_.Reset();
			adaptiveOut_ = {};
		}
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_adaptive_lod_tooltip"),
							  "Automatically adjusts non-landmark object LOD distances, small-object culling, and 3D tree handoff distance each frame.\n"
							  "Major landmarks (Dragonsreach, Blue Palace, High Hrothgar, castles, towers, mountains) and terrain stay protected.\n"
							  "Runs purely on the GPU with no stutters, reloads, or cache rebuilds."));
	}

	if (settings.EnableAdaptiveLOD) {
		static constexpr const char* kAdaptiveModeLabels[] = {
			"Target Frame Rate (FPS)",
			"Target Dynamic LOD GPU Budget (ms)"
		};
		int modeIdx = static_cast<int>(std::min(settings.AdaptiveLodMode, 1u));
		if (ImGui::Combo(T(TKEY("adaptive_lod_mode"), "Scaling Mode"), &modeIdx, kAdaptiveModeLabels, 2)) {
			settings.AdaptiveLodMode = static_cast<uint32_t>(std::clamp(modeIdx, 0, 1));
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("adaptive_lod_mode_tooltip"),
								  "Target Frame Rate: scales LOD down whenever your total FPS dips below your target (ignores CPU-bound dips when Dynamic LOD itself is tiny).\n"
								  "Target GPU Budget: keeps Dynamic LOD's own GPU time under a fixed millisecond budget regardless of FPS caps or VSync."));
		}

		if (settings.AdaptiveLodMode == 0u) {
			ImGui::SliderFloat(T(TKEY("adaptive_target_fps"), "Target Frame Rate"), &settings.AdaptiveTargetFps, 30.0f, 240.0f, "%.0f FPS");
		} else {
			ImGui::SliderFloat(T(TKEY("adaptive_target_gpu_ms"), "Dynamic LOD GPU Budget"), &settings.AdaptiveTargetGpuMs, 0.5f, 10.0f, "%.1f ms");
		}

		ImGui::Checkbox(T(TKEY("adaptive_lod_aggressive"), "Aggressive Scaling (Allow Trimming Horizon Distance)"), &settings.AdaptiveLodAggressive);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("adaptive_lod_aggressive_tooltip"),
								  "Off (Recommended): scales down to a 40% floor by simplifying mid/far objects and handing near 3D trees to impostors sooner, while protecting your horizon and landmarks.\n"
								  "On: allows scaling down to 15% and pulling max draw distances closer under heavy GPU load."));
		}

		const auto& theme = Menu::GetSingleton()->GetTheme();
		const float pct = adaptiveOut_.qualityScale * 100.0f;
		const ImVec4 col = (pct >= 90.0f) ? theme.StatusPalette.SuccessColor : ((pct >= 55.0f) ? theme.StatusPalette.Warning : theme.StatusPalette.Error);
		if (adaptiveOut_.cpuBoundGuarded) {
			ImGui::TextColored(theme.StatusPalette.SuccessColor, T(TKEY("adaptive_scale_cpu_bound"), "Adaptive Scale: %.0f%% (CPU-bound guard active — LOD unchanged)"), pct);
		} else if (pct < 99.5f) {
			ImGui::TextColored(col, T(TKEY("adaptive_scale_reduced"), "Adaptive Scale: %.0f%% (Objects %.0f%% | 3D Trees %.0f%% | Clutter +%.1f px | Landmarks Protected)"),
				pct,
				adaptiveOut_.staticMidDistScale * 100.0f,
				adaptiveOut_.tree3DMaxDistScale * 100.0f,
				adaptiveOut_.staticMinPixelAdd);
		} else {
			ImGui::TextColored(col, T(TKEY("adaptive_scale_full"), "Adaptive Scale: 100%% (Full configured quality)"));
		}
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("active_systems"), "Active LOD Systems"));

	if (ImGui::BeginTable("##StreamLODQuickToggles", 2, ImGuiTableFlags_SizingStretchSame)) {
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Checkbox(T(TKEY("quick_trees"), "Distant Trees"), &settings.EnableTreeImpostors);
		ImGui::TableNextColumn();
		if (ImGui::Checkbox(T(TKEY("quick_trees_3d"), "Near 3D Trees"), &settings.EnableTree3DMeshes)) {
			MarkPresetCustomIfDiverged();
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Checkbox(T(TKEY("quick_terrain"), "Distant Terrain"), &settings.EnableTerrainLOD);
		ImGui::TableNextColumn();
		ImGui::Checkbox(T(TKEY("quick_objects"), "Static Objects"), &settings.EnableStaticObjectLOD);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::Checkbox(T(TKEY("quick_lights"), "Distant Night Lights"), &settings.EnableDistantLights);
		ImGui::TableNextColumn();
		ImGui::Checkbox(T(TKEY("quick_vfx"), "Distant Effects (Waterfalls & Fire)"), &settings.EnableDistantVfx);
		ImGui::EndTable();
	}

	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("advanced"), "Advanced"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		static constexpr const char* kDepthPrepassLabels[] = {
			"Off (Fastest)",
			"Terrain & Trees Only",
			"Terrain, Trees & Large Occluders (Recommended)",
			"Full (All Objects)"
		};
		int depthPrepassIdx = static_cast<int>(GetEffectiveDepthPrepassMode());
		if (ImGui::Combo(T(TKEY("depth_prepass_mode"), "Depth Prepass Mode"), &depthPrepassIdx, kDepthPrepassLabels, 4)) {
			settings.DepthPrepassMode = static_cast<uint32_t>(std::clamp(depthPrepassIdx, 0, 3));
			settings.EnableDepthPrepass = (settings.DepthPrepassMode > 0u);
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("depth_prepass_mode_tooltip"),
								  "Controls what Dynamic LOD writes during Skyrim's depth prepass before volumetric mist, godrays, clouds, and SSGI.\n"
								  "Large Occluders (Recommended) occludes volumetric effects behind distant mountains, forts, terrain, and forests with minimal GPU cost."));
		}

		if (ImGui::SliderFloat(T(TKEY("max_distance"), "Max Horizon Distance"), &settings.MaxRenderDistance, 8192.0f, 524288.0f, "%.0f units")) {
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("max_distance_tooltip"),
								  "Farthest distance at which Dynamic LOD trees and objects are drawn (1 Skyrim cell = 4,096 units; 320,000 units spans the whole map)."));
		}
		ImGui::SliderFloat(T(TKEY("min_pixel_size"), "Small-Tree Cull Size"), &settings.MinPixelSize, 0.0f, 16.0f, "%.1f px");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("min_pixel_size_tooltip"),
								  "Skips distant trees smaller than this many pixels on screen. Higher values save GPU time with minimal visual change."));
		}

		ImGui::Checkbox(T(TKEY("frustum_cull"), "Skip Off-Screen LOD (Frustum Culling)"), &settings.EnableFrustumCulling);
		ImGui::Checkbox(T(TKEY("active_cell_cull"), "Hide LOD Inside Loaded Cells"), &settings.EnableActiveCellCulling);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("active_cell_cull_tooltip"),
								  "Automatically hands off from Dynamic LOD to Skyrim's full-detail geometry inside the active 5x5 loaded cells around the player."));
		}
		ImGui::Checkbox(T(TKEY("hiz_cull"), "Hide LOD Behind Mountains (Hi-Z Occlusion)"), &settings.EnableHiZCulling);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("hiz_cull_tooltip"),
								  "Uses the GPU depth pyramid to skip drawing trees and buildings hidden behind mountains, ridges, or castles."));
		}
		ImGui::BeginDisabled(!settings.EnableHiZCulling);
		ImGui::SliderFloat(T(TKEY("occlusion_bias"), "Occlusion Safety Margin"), &settings.OcclusionBias, 0.0f, 0.02f, "%.4f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("occlusion_bias_tooltip"),
								  "Small depth tolerance for mountain occlusion culling. Raise slightly if objects near ridge lines ever flicker."));
		}
		ImGui::EndDisabled();

		ImGui::Checkbox(T(TKEY("enable_opaque_depth_compaction"), "Enable Opaque Depth Compaction"), &settings.EnableOpaqueDepthCompaction);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_opaque_depth_compaction_tooltip"),
								  "Compacts visible opaque Dynamic LOD static and 3D tree depth geometry on the GPU into 1 indirect draw per geometry slab."));
		}
		ImGui::Checkbox(T(TKEY("enable_zero_instance_draw_skip"), "Enable Zero-Instance Draw Skip"), &settings.EnableZeroInstanceDrawSkip);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_zero_instance_draw_skip_tooltip"),
								  "Uses a non-blocking triple-buffered GPU visibility readback with a 6-frame grace window to skip empty Dynamic LOD draws without stalling or pop-in."));
		}
		ImGui::Checkbox(T(TKEY("enable_material_array_batching"), "Enable Material Array Batching"), &settings.EnableMaterialArrayBatching);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_material_array_batching_tooltip"),
								  "Groups compatible opaque Dynamic LOD static textures into Texture2DArray buckets so submeshes sharing a geometry slab render in merged GPU-pulled draws."));
		}

		ImGui::Checkbox(T(TKEY("reflections"), "Render Distant LOD in Water Reflections"), &settings.EnableReflectionsPass);
		{
			auto reflectionGuard = Util::DisableGuard(!settings.EnableReflectionsPass);
			ImGui::SliderFloat(T(TKEY("reflection_tree_distance"), "Tree Distance in Water Reflections"), &settings.ReflectionTreeDistanceScale, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("reflection_tree_distance_tooltip"),
									  "Fraction of the tree draw distance drawn into water reflections. Reflections get no occlusion culling, "
									  "so distant trees cost the most there. 0 leaves tree LOD out of reflections."));
			}
		}
		if (ImGui::Checkbox(T(TKEY("enable_bos"), "Honor Base Object Swapper (*_SWAP.ini)"), &settings.EnableBosSwaps)) {
			worldspaceDirty_ = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_bos_tooltip"),
								  "Applies Base Object Swapper [References], [Forms], and [Transforms] rules directly to Dynamic LOD placements."));
		}
		if (ImGui::Checkbox(T(TKEY("enable_rules"), "Enable Dynamic LOD JSON Rules (StreamLOD/rules/*.json)"), &settings.EnableRulesEngine)) {
			staticConfigDirty_ = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_rules_tooltip"),
								  "Loads optional user or mod-author JSON overrides for force-including landmarks, adjusting glow, or spinning windmills."));
		}
		ImGui::TreePop();
	}
}

void StreamLOD::DrawTreesTab()
{
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_tree_impostors"), "Enable Distant Tree LOD"), &settings.EnableTreeImpostors);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tree_impostors_tooltip"),
							  "Renders distant forests via 360-degree octahedral tree impostors or stochastic 2D Gaussian surfels baked directly from your installed tree mods."));
	}

	const char* farLodModeLabels[] = {
		T(TKEY("tree_far_mode_impostors"), "Octahedral Impostors (Classic)"),
		T(TKEY("tree_far_mode_surfels"), "2D Gaussian Surfels (Stochastic Deferred)"),
		T(TKEY("tree_far_mode_hybrid"), "Hybrid 3D Trunks + 2D Gaussian Surfels")
	};
	ImGui::BeginDisabled(!settings.EnableTreeImpostors);
	int farModeIdx = static_cast<int>(std::min(settings.TreeFarLodMode, 2u));
	if (ImGui::Combo(T(TKEY("tree_far_lod_mode"), "Far Tree LOD Mode"), &farModeIdx, farLodModeLabels, 3)) {
		settings.TreeFarLodMode = static_cast<uint32_t>(farModeIdx);
		if (IsSurfelModeActive()) {
			surfelConfigDirty_ = true;
		} else if (impostorBaker_.GetResidentSliceCount() == 0u) {
			bakerConfigDirty_ = true;
		}
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("tree_far_lod_mode_tooltip"),
							  "Choose between classic 360-degree octahedral billboard sheets, volumetric stochastic 2D Gaussian surfels, or hybrid 3D woody trunks with 2D Gaussian surfel canopies."));
	}

	if (!IsSurfelModeActive()) {
		const char* qualityLabels[] = {
			T(TKEY("impostor_quality_perf"), "Performance (256px, 6x6 views)"),
			T(TKEY("impostor_quality_bal"), "Balanced (512px, 8x8 views)"),
			T(TKEY("impostor_quality_high"), "High (1024px, 12x12 views)")
		};
		int qualityIdx = static_cast<int>(std::min(settings.ImpostorQualityPreset, 2u));
		if (ImGui::Combo(T(TKEY("impostor_quality"), "Impostor Quality"), &qualityIdx, qualityLabels, 3)) {
			settings.ImpostorQualityPreset = static_cast<uint32_t>(qualityIdx);
			bakerConfigDirty_ = true;
			MarkPresetCustomIfDiverged();
		}
	} else {
		int surfelBudget = static_cast<int>(std::clamp(settings.SurfelBudgetPerTree, 64u, 512u));
		if (ImGui::SliderInt(T(TKEY("surfel_budget"), "Surfels Per Tree"), &surfelBudget, 64, 512)) {
			settings.SurfelBudgetPerTree = static_cast<uint32_t>(surfelBudget);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("surfel_budget_tooltip"),
								  "Number of oriented 2D Gaussian surfels analytically distilled per unique tree species (128 = fast, 256 = balanced, 512 = high detail)."));
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			surfelConfigDirty_ = true;
		}
		ImGui::SliderFloat(T(TKEY("surfel_scale"), "Surfel Radius Scale"), &settings.SurfelScale, 0.50f, 2.00f, "%.2fx");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("surfel_scale_tooltip"),
								  "Scales each 2D Gaussian surfel's elliptical footprint to tune distant canopy fullness vs. crispness."));
		}
		ImGui::SliderFloat(T(TKEY("surfel_alpha_boost"), "Surfel Opacity Boost"), &settings.SurfelAlphaBoost, 0.60f, 2.00f, "%.2fx");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("surfel_alpha_boost_tooltip"),
								  "Multiplies Gaussian alpha prior to stochastic blue-noise clipping to control foliage density."));
		}
		ImGui::Checkbox(T(TKEY("surfel_temporal_jitter"), "Surfel Temporal Blue-Noise Jitter"), &settings.SurfelTemporalJitter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("surfel_temporal_jitter_tooltip"),
								  "Animates the spatio-temporal blue-noise stipple per frame so TAA, DLSS, and FSR reconstruct smooth translucent edges. Disable if running without temporal AA."));
		}
	}
	ImGui::EndDisabled();

	ImGui::Spacing();
	if (ImGui::Checkbox(T(TKEY("enable_tree_3d"), "Enable Near 3D Tree Meshes"), &settings.EnableTree3DMeshes)) {
		MarkPresetCustomIfDiverged();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tree_3d_tooltip"),
							  "Renders simplified 3D tree meshes just outside loaded cells and cross-fades smoothly into distant tree impostors."));
	}

	ImGui::BeginDisabled(!settings.EnableTree3DMeshes);
	const char* distFmt = (settings.Tree3DMaxDistance <= 0.0f) ? "Unlimited (Full Distance)" : "%.0f units";
	float dist3D = settings.Tree3DMaxDistance;
	if (ImGui::SliderFloat(T(TKEY("tree_3d_dist"), "3D Tree Distance (0 = Unlimited)"), &dist3D, 0.0f, 64000.0f, distFmt)) {
		if (dist3D > 0.0f && dist3D < 8192.0f) {
			dist3D = (settings.Tree3DMaxDistance <= 0.0f) ? 8192.0f : 0.0f;
		}
		settings.Tree3DMaxDistance = dist3D;
		MarkPresetCustomIfDiverged();
	}
	ImGui::EndDisabled();

	ImGui::Spacing();
	ImGui::BeginDisabled(!settings.EnableTreeImpostors && !settings.EnableTree3DMeshes);
	ImGui::SliderFloat(T(TKEY("tree_brightness"), "Tree Brightness"), &settings.TreeBrightness, 0.10f, 3.00f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("tree_brightness_tooltip"),
							  "Adjusts brightness of Dynamic LOD distant tree impostors/surfels (and optionally near 3D trees) to match nearby loaded trees. 1.00 = neutral."));
	}
	ImGui::SliderFloat(T(TKEY("tree_gamma"), "Tree Gamma"), &settings.TreeGamma, 0.10f, 3.00f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("tree_gamma_tooltip"),
							  "Adjusts the gamma curve of Dynamic LOD distant tree impostors/surfels (and optionally near 3D trees). Lower values lift dark foliage; 1.00 = neutral."));
	}
	ImGui::EndDisabled();

	ImGui::BeginDisabled(!settings.EnableTree3DMeshes);
	ImGui::Checkbox(T(TKEY("apply_tree_brightness_to_3d"), "Apply to Near 3D Trees"), &settings.ApplyTreeBrightnessTo3D);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("apply_tree_brightness_to_3d_tooltip"),
							  "Also applies Tree Brightness and Tree Gamma to Dynamic LOD near 3D tree meshes. Off by default since near 3D trees use full textures and usually match active-cell trees."));
	}
	ImGui::EndDisabled();

	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("advanced"), "Advanced"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		ImGui::Checkbox(T(TKEY("suppress_btt"), "Suppress Native Tree LOD (.btt)"), &settings.SuppressVanillaTreeLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("suppress_btt_tooltip"),
								  "Hides Skyrim's offline .btt distant tree billboards while Dynamic LOD trees are active."));
		}

		ImGui::BeginDisabled(!settings.EnableTree3DMeshes);
		ImGui::SliderFloat(T(TKEY("tree_3d_fade"), "3D-to-Impostor Blend Width"), &settings.Tree3DFadeWidth, 512.0f, 12288.0f, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("tree_3d_fade_tooltip"),
								  "Distance span over which 3D trees smoothly cross-fade into distant tree impostors. Wider values hide the switch even better."));
		}
		float triPct = settings.Tree3DTriangleRatio * 100.0f;
		if (ImGui::SliderFloat(T(TKEY("tree_3d_ratio"), "3D Tree Detail Budget"), &triPct, 15.0f, 100.0f, "%.0f%%")) {
			settings.Tree3DTriangleRatio = std::clamp(triPct / 100.0f, 0.15f, 1.0f);
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("tree_3d_ratio_tooltip"),
								  "Percentage of original tree mesh triangles kept for near-ring 3D LOD trees. Lower values reduce GPU vertex load."));
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			tree3DConfigDirty_ = true;
		}
		int max3DModels = static_cast<int>(settings.MaxTree3DModels);
		const char* modelsFmt = (max3DModels == 0) ? "Unlimited (All Species)" : "%d";
		if (ImGui::SliderInt(T(TKEY("tree_3d_max_models"), "Max Loaded 3D Tree Species (0 = Unlimited)"), &max3DModels, 0, 512, modelsFmt)) {
			if (max3DModels > 0 && max3DModels < 16) {
				max3DModels = (settings.MaxTree3DModels == 0u) ? 16 : 0;
			}
			settings.MaxTree3DModels = static_cast<uint32_t>(max3DModels);
			MarkPresetCustomIfDiverged();
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			tree3DConfigDirty_ = true;
		}
		ImGui::Checkbox(T(TKEY("tree_3d_reflections"), "Render 3D Trees in Water Reflections"), &settings.RenderTree3DInReflections);
		ImGui::EndDisabled();

		ImGui::Separator();

		int maxSlicesInt = static_cast<int>(settings.MaxImpostorSlices);
		const char* slicesFmt = (maxSlicesInt == 0) ? "Unlimited (up to 2048)" : "%d";
		if (ImGui::SliderInt(T(TKEY("max_slices"), "Max Unique Tree Impostors (0 = Unlimited)"), &maxSlicesInt, 0, 1024, slicesFmt)) {
			if (maxSlicesInt > 0 && maxSlicesInt < 64) {
				maxSlicesInt = (settings.MaxImpostorSlices == 0u) ? 64 : 0;
			}
			settings.MaxImpostorSlices = static_cast<uint32_t>(maxSlicesInt);
			MarkPresetCustomIfDiverged();
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			bakerConfigDirty_ = true;
			surfelConfigDirty_ = true;
		}

		int bakesPerFrame = static_cast<int>(settings.MaxBakesPerFrame);
		if (ImGui::SliderInt(T(TKEY("bakes_per_frame"), "Tree Bakes Per Frame"), &bakesPerFrame, 1, 8)) {
			settings.MaxBakesPerFrame = static_cast<uint32_t>(bakesPerFrame);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("bakes_per_frame_tooltip"),
								  "How many new uncached tree species to bake on the GPU each frame during first-time warmup."));
		}
		ImGui::SliderFloat(T(TKEY("min_tree_span"), "Minimum Tree Size"), &settings.MinTreeSpan, 0.0f, 500.0f, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("min_tree_span_tooltip"),
								  "Skips tiny bushes, shrubs, and ferns smaller than this height so tree budgets focus on real trees."));
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			bakerConfigDirty_ = true;
			surfelConfigDirty_ = true;
			tree3DConfigDirty_ = true;
		}
		ImGui::SliderFloat(T(TKEY("alpha_cutoff"), "Leaf Edge Sharpness (Alpha Cutoff)"), &settings.ImpostorAlphaCutoff, 0.1f, 0.85f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("alpha_cutoff_tooltip"),
								  "Controls how full vs thin distant tree canopies look. Lower values look fuller; higher values look crisper."));
		}
		ImGui::SliderFloat(T(TKEY("parallax_strength"), "3D Depth Illusion (Impostor Parallax)"), &settings.ImpostorParallaxStrength, 0.0f, 1.5f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("parallax_strength_tooltip"),
								  "Depth parallax across distant tree impostor angles so canopies look three-dimensional as the camera moves."));
		}
		ImGui::SliderFloat(T(TKEY("fade_in_sec"), "New Asset Fade-In Speed"), &settings.ImpostorFadeInSeconds, 0.05f, 1.5f, "%.2f s");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("fade_in_sec_tooltip"),
								  "How smoothly newly streamed trees and objects fade in when loaded for the first time."));
		}
		const char* cellFadeFmt = (settings.ActiveCellFadeSeconds <= 0.005f) ? "Off (Instant Cut)" : "%.2f s";
		ImGui::SliderFloat(T(TKEY("active_cell_fade"), "Loaded-Cell Transition Smoothness"), &settings.ActiveCellFadeSeconds, 0.0f, 1.0f, cellFadeFmt);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("active_cell_fade_tooltip"),
								  "Overlap-and-dissolve duration at the active 5x5 cell border so Dynamic LOD blends seamlessly with Skyrim's close-up geometry when walking toward or away from cells."));
		}

		ImGui::TreePop();
	}
}

void StreamLOD::DrawTerrainTab()
{
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_terrain_lod"), "Enable Distant Terrain LOD"), &settings.EnableTerrainLOD);

	ImGui::BeginDisabled(!settings.EnableTerrainLOD);

	static constexpr const char* kClipmapGridLabels[] = {
		"Compact (128x128)",
		"Balanced (256x256)",
		"High (512x512)"
	};
	int clipmapIdx = (settings.TerrainClipmapGridSize >= 384u) ? 2 : ((settings.TerrainClipmapGridSize >= 192u) ? 1 : 0);
	if (ImGui::Combo(T(TKEY("terrain_clipmap_quality"), "Terrain Mesh Quality"), &clipmapIdx, kClipmapGridLabels, 3)) {
		settings.TerrainClipmapGridSize = (clipmapIdx == 2) ? 512u : ((clipmapIdx == 1) ? 256u : 128u);
		terrainConfigDirty_ = true;
		MarkPresetCustomIfDiverged();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("terrain_clipmap_quality_tooltip"),
							  "Controls distant terrain mesh density. High (512x512) preserves sharp mountain peaks and ridges across the horizon."));
	}

	static constexpr const char* kMacroAtlasLabels[] = {
		"Auto (4K Large / 2K Small)",
		"Balanced (2048x2048)",
		"High (4096x4096)",
		"Off"
	};
	int macroIdx = static_cast<int>(std::min(settings.TerrainMacroAtlasMode, 3u));
	if (ImGui::Combo(T(TKEY("terrain_macro_atlas"), "Horizon Texture Atlas"), &macroIdx, kMacroAtlasLabels, 4)) {
		settings.TerrainMacroAtlasMode = static_cast<uint32_t>(std::clamp(macroIdx, 0, 3));
		terrainConfigDirty_ = true;
		MarkPresetCustomIfDiverged();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("terrain_macro_atlas_tooltip"),
							  "Whole-worldspace baked landscape atlas covering distant terrain all the way to the horizon."));
	}

	if (ImGui::Checkbox(T(TKEY("enable_near_terrain_rvt"), "High-Res Near Terrain Textures"), &settings.EnableNearTerrainRvt)) {
		terrainConfigDirty_ = true;
		MarkPresetCustomIfDiverged();
	}
	if (ImGui::Checkbox(T(TKEY("live_terrain_shadows"), "Feed Live Heightmap to Terrain Shadows"), &settings.EnableLiveTerrainShadowsFeed)) {
		terrainShadowsFedAtlasGen_ = 0u;
		if (!settings.EnableLiveTerrainShadowsFeed) {
			streamlod::host::ClearTerrainShadowsLiveHeightmap();
			terrainShadowsLiveActive_ = false;
		}
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("live_terrain_shadows_tooltip"),
							  "Supplies Dynamic LOD's 16-bit world heightmap directly to Terrain Shadows on every worldspace with zero offline heightmap files."));
	}

	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("advanced"), "Advanced"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		ImGui::Checkbox(T(TKEY("suppress_btr"), "Suppress Native Terrain LOD (.btr)"), &settings.SuppressVanillaTerrainLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("suppress_btr_tooltip"),
								  "Hides Skyrim's offline .btr distant terrain once the live heightmap atlas is ready."));
		}

		ImGui::Checkbox(T(TKEY("enable_terrain_rvt"), "Stream High-Detail Terrain Tiles (Virtual Texturing)"), &settings.EnableTerrainRvt);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_terrain_rvt_tooltip"),
								  "Bakes crisp layered landscape textures with real normal maps and PBR materials around the player instead of relying only on the horizon atlas."));
		}

		ImGui::BeginDisabled(!settings.EnableNearTerrainRvt);
		static constexpr const char* kNearRvtResLabels[] = { "Balanced (256x256)", "High (512x512)" };
		int nearResIdx = (settings.TerrainNearRvtResolution >= 384u) ? 1 : 0;
		if (ImGui::Combo(T(TKEY("terrain_near_rvt_res"), "Near Terrain Tile Resolution"), &nearResIdx, kNearRvtResLabels, 2)) {
			settings.TerrainNearRvtResolution = (nearResIdx == 1) ? 512u : 256u;
			terrainConfigDirty_ = true;
			MarkPresetCustomIfDiverged();
		}
		ImGui::EndDisabled();

		ImGui::SliderFloat(T(TKEY("terrain_micro_detail"), "Steep-Slope & Snow Surface Detail"), &settings.TerrainMicroDetailStrength, 0.0f, 1.25f, "%.2f");
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			terrainConfigDirty_ = true;
		}

		int rvtPages = static_cast<int>(settings.TerrainRvtPageCount);
		if (ImGui::SliderInt(T(TKEY("terrain_rvt_pages"), "Terrain Tile Pool Size"), &rvtPages, 64, 512)) {
			settings.TerrainRvtPageCount = static_cast<uint32_t>(rvtPages);
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("terrain_rvt_pages_tooltip"),
								  "Number of distant terrain texture tiles kept in VRAM at once. Higher values keep more surrounding valleys sharp at higher VRAM cost."));
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			terrainConfigDirty_ = true;
		}

		int rvtBakes = static_cast<int>(settings.TerrainRvtBakesPerFrame);
		if (ImGui::SliderInt(T(TKEY("terrain_rvt_bakes"), "Terrain Tile Bakes / Frame"), &rvtBakes, 1, 16)) {
			settings.TerrainRvtBakesPerFrame = static_cast<uint32_t>(rvtBakes);
		}

		if (settings.EnableLiveTerrainShadowsFeed) {
			if (ImGui::Checkbox(T(TKEY("prefer_live_ts"), "Prefer Live Heightmap Over Disk .dds"), &settings.PreferLiveTerrainShadowsOverDisk)) {
				terrainShadowsFedAtlasGen_ = 0u;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("prefer_live_ts_tooltip"),
									  "Forces Terrain Shadows to use Dynamic LOD's live heightmap even when an older offline heightmap .dds mod is installed."));
			}
		}

		ImGui::Checkbox(T(TKEY("enable_distant_water"), "Render Fallback Ocean Plane"), &settings.EnableDistantWater);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_distant_water_tooltip"),
								  "Optional flat distant ocean plane for custom worldspaces that lack vanilla water LOD. Leave off normally."));
		}

		ImGui::TreePop();
	}

	ImGui::EndDisabled();
}

void StreamLOD::DrawObjectsTab()
{
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_static_lod"), "Enable Static Object LOD"), &settings.EnableStaticObjectLOD);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_static_lod_tooltip"),
							  "Renders distant mountains, cliffs, castles, towns, and architecture using GPU-instanced 3-tier LOD meshes."));
	}

	ImGui::BeginDisabled(!settings.EnableStaticObjectLOD);

	const char* staticDistFmt = (settings.StaticMaxDistance <= 0.0f) ? "Unlimited (Full Distance)" : "%.0f units";
	float staticDist = settings.StaticMaxDistance;
	if (ImGui::SliderFloat(T(TKEY("static_max_dist"), "Max Object Distance (0 = Unlimited)"), &staticDist, 0.0f, 524288.0f, staticDistFmt)) {
		if (staticDist > 0.0f && staticDist < 8192.0f) {
			staticDist = (settings.StaticMaxDistance <= 0.0f) ? 8192.0f : 0.0f;
		}
		settings.StaticMaxDistance = staticDist;
	}

	float staticTriPct = settings.StaticTriangleRatio * 100.0f;
	if (ImGui::SliderFloat(T(TKEY("static_tri_ratio"), "Near Object Detail"), &staticTriPct, 10.0f, 100.0f, "%.0f%%")) {
		settings.StaticTriangleRatio = std::clamp(staticTriPct / 100.0f, 0.10f, 1.0f);
		MarkPresetCustomIfDiverged();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("static_tri_ratio_tooltip"),
							  "Percentage of original mesh detail kept for close-to-mid distant buildings, rocks, and landmarks.\n"
							  "75-90%% looks nearly identical to 100%% while cutting GPU load and disk cache size significantly."));
	}
	if (ImGui::IsItemDeactivatedAfterEdit()) {
		staticConfigDirty_ = true;
	}

	const char* farLodDistFmt = (settings.StaticFarLodDistance <= 0.0f) ? "Off (Full Near Detail)" : "%.0f units";
	float farLodDist = settings.StaticFarLodDistance;
	if (ImGui::SliderFloat(T(TKEY("static_far_lod_dist"), "Mid-Range Switch Distance (0 = Off)"), &farLodDist, 0.0f, 160000.0f, farLodDistFmt)) {
		if (farLodDist > 0.0f && farLodDist < 8192.0f) {
			farLodDist = (settings.StaticFarLodDistance <= 0.0f) ? 8192.0f : 0.0f;
		}
		settings.StaticFarLodDistance = farLodDist;
		MarkPresetCustomIfDiverged();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("static_far_lod_dist_tooltip"),
							  "Distance where objects smoothly cross-fade from Near Detail to lighter Mid-Range meshes (~28,000 units = 7 cells)."));
	}

	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("advanced"), "Advanced"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		ImGui::Checkbox(T(TKEY("suppress_bto"), "Suppress Native Object LOD (.bto)"), &settings.SuppressVanillaObjectLOD);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("suppress_bto_tooltip"),
								  "Hides Skyrim's offline .bto object LOD once Dynamic LOD static models are loaded (preserves Skylighting occlusion)."));
		}

		int maxStaticModels = static_cast<int>(settings.MaxStaticModels);
		const char* staticModelsFmt = (maxStaticModels == 0) ? "Unlimited (up to 4096)" : "%d";
		if (ImGui::SliderInt(T(TKEY("static_max_models"), "Max Loaded Unique Models (0 = Unlimited)"), &maxStaticModels, 0, 4096, staticModelsFmt)) {
			if (maxStaticModels > 0 && maxStaticModels < 32) {
				maxStaticModels = (settings.MaxStaticModels == 0u) ? 32 : 0;
			}
			settings.MaxStaticModels = static_cast<uint32_t>(maxStaticModels);
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("static_max_models_tooltip"),
								  "Maximum unique architectural/rock meshes kept in VRAM around the player. Raising to Unlimited increases VRAM and draw-call load."));
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			staticConfigDirty_ = true;
		}

		float staticFarTriPct = settings.StaticFarLodRatio * 100.0f;
		if (ImGui::SliderFloat(T(TKEY("static_far_tri_ratio"), "Mid-Range Object Detail"), &staticFarTriPct, 10.0f, 100.0f, "%.0f%%")) {
			settings.StaticFarLodRatio = std::clamp(staticFarTriPct / 100.0f, 0.10f, 1.0f);
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("static_far_tri_ratio_tooltip"),
								  "Triangle detail used beyond Mid-Range Switch Distance (recommended 35-55%%; setting to 100%% disables Mid-Range simplification)."));
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			staticConfigDirty_ = true;
		}

		const char* ultraFarDistFmt = (settings.StaticUltraFarLodDistance <= 0.0f) ? "Off" : "%.0f units";
		float ultraFarDist = settings.StaticUltraFarLodDistance;
		if (ImGui::SliderFloat(T(TKEY("static_ultrafar_lod_dist"), "Far-Horizon Switch Distance (0 = Off)"), &ultraFarDist, 0.0f, 262144.0f, ultraFarDistFmt)) {
			if (ultraFarDist > 0.0f && ultraFarDist < 16384.0f) {
				ultraFarDist = (settings.StaticUltraFarLodDistance <= 0.0f) ? 16384.0f : 0.0f;
			}
			settings.StaticUltraFarLodDistance = ultraFarDist;
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("static_ultrafar_lod_dist_tooltip"),
								  "Distance where very far mountains, castles, and towers smoothly cross-fade into ultra-lightweight silhouettes."));
		}

		float staticUltraFarTriPct = settings.StaticUltraFarLodRatio * 100.0f;
		if (ImGui::SliderFloat(T(TKEY("static_ultrafar_tri_ratio"), "Far-Horizon Object Detail"), &staticUltraFarTriPct, 5.0f, 60.0f, "%.0f%%")) {
			settings.StaticUltraFarLodRatio = std::clamp(staticUltraFarTriPct / 100.0f, 0.05f, 0.60f);
			MarkPresetCustomIfDiverged();
		}
		if (ImGui::IsItemDeactivatedAfterEdit()) {
			staticConfigDirty_ = true;
		}

		if (ImGui::SliderFloat(T(TKEY("static_min_px"), "Small-Object Cull Size"), &settings.StaticMinPixelSize, 0.0f, 16.0f, "%.1f px")) {
			MarkPresetCustomIfDiverged();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("static_min_px_tooltip"),
								  "Objects smaller than this many pixels smoothly fade out and skip rendering. One of the biggest FPS levers (2.5-5.0 px recommended)."));
		}
		ImGui::SliderFloat(T(TKEY("static_occluder_min_rad"), "Large Occluder Min Size"), &settings.StaticOccluderMinRadius, 64.0f, 2048.0f, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("static_occluder_min_rad_tooltip"),
								  "Minimum object radius written to the depth prepass (mountains, cliffs, castles) so mist/clouds stop behind them without paying for tiny clutter."));
		}

		if (ImGui::Checkbox(T(TKEY("static_prefer_authored"), "Prefer Authored _lod_0.nif Meshes"), &settings.PreferAuthoredStaticLod)) {
			staticConfigDirty_ = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("static_prefer_authored_tooltip"),
								  "Uses pre-made LOD meshes instead of auto-simplifying full meshes: the one an object's record names, or else one found by DynDOLOD's naming (name_lod_0.nif in meshes\\lod or meshes\\dyndolod, such as DynDOLOD Resources). Leave off for higher detail and exact texture matching."));
		}
		ImGui::Checkbox(T(TKEY("static_reflections"), "Render Static Objects in Water Reflections"), &settings.RenderStaticsInReflections);

		ImGui::TreePop();
	}

	ImGui::EndDisabled();
}

void StreamLOD::DrawWorldAndEffectsTab()
{
	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("distant_lights_vfx"), "Distant Lights & Effects"));

	ImGui::Checkbox(T(TKEY("enable_distant_lights"), "Enable Distant Night Lights"), &settings.EnableDistantLights);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_distant_lights_tooltip"),
							  "Renders distant torches, braziers, city windows, and campfires across valleys and mountain passes at night."));
	}
	ImGui::BeginDisabled(!settings.EnableDistantLights);
	ImGui::SliderFloat(T(TKEY("distant_lights_int"), "Light Intensity"), &settings.DistantLightsIntensity, 0.0f, 3.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("distant_lights_size"), "Light Glow Size"), &settings.DistantLightsSize, 0.4f, 2.5f, "%.2f");
	ImGui::EndDisabled();

	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_distant_vfx"), "Enable Distant Effects (Waterfalls, Fire & Smoke)"), &settings.EnableDistantVfx);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_distant_vfx_tooltip"),
							  "Renders animated waterfalls, river rapids, glowing fires, and rising chimney smoke in the distance."));
	}
	ImGui::BeginDisabled(!settings.EnableDistantVfx);
	ImGui::SliderFloat(T(TKEY("distant_vfx_alpha"), "Effects Opacity"), &settings.DistantVfxAlpha, 0.0f, 1.5f, "%.2f");
	ImGui::EndDisabled();

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("worldspaces_seasons"), "Worldspaces & Seasons"));

	if (ImGui::Checkbox(T(TKEY("child_parent_lod"), "Exterior LOD Inside Walled Cities"), &settings.EnableChildWorldspaceParentLOD)) {
		worldspaceDirty_ = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("child_parent_lod_tooltip"),
							  "Composites the surrounding parent worldspace LOD when standing inside walled cities such as Solitude or Whiterun."));
	}

	ImGui::Checkbox(T(TKEY("coverage_aware_suppression"), "Preserve Borderland LOD Outside Playable Area"), &settings.EnableCoverageAwareVanillaSuppression);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("coverage_aware_suppression_tooltip"),
							  "Keeps authored borderland terrain and objects intact outside playable LAND cells (for example, Cyrodiil borderlands in Beyond Skyrim: Bruma)."));
	}

	ImGui::Checkbox(T(TKEY("enable_seasons"), "Seasons of Skyrim Support"), &settings.EnableSeasonsOfSkyrim);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_seasons_tooltip"),
							  "Automatically swaps seasonal trees, snowy ground, and props to match Seasons of Skyrim's active season."));
	}
	if (settings.EnableSeasonsOfSkyrim) {
		const char* seasonItems[] = { "Auto (Seasons of Skyrim / Calendar)", "Spring", "Summer", "Autumn", "Winter" };
		int seasonIdx = static_cast<int>(std::min(settings.SeasonOverride, 4u));
		if (ImGui::Combo(T(TKEY("season_override"), "Season Selection"), &seasonIdx, seasonItems, 5)) {
			settings.SeasonOverride = static_cast<uint32_t>(seasonIdx);
		}

		std::shared_ptr<WorldDataBundle> bundleSnap;
		{
			std::scoped_lock lk(worldDataMutex_);
			bundleSnap = worldData_;
		}
		if (bundleSnap) {
			static constexpr const char* kMonthNames[12] = {
				"Morning Star", "Sun's Dawn", "First Seed", "Rain's Hand",
				"Second Seed", "Mid Year", "Sun's Height", "Last Seed",
				"Hearthfire", "Frostfall", "Sun's Dusk", "Evening Star"
			};
			const int curMonth = streamlod::host::QuerySkyrimCalendarMonth();
			const streamlod::Season autoSeason = cachedSeasonConfig_.ResolveAutoSeason(curMonth);
			const char* monthLabel = (curMonth >= 0 && curMonth < 12) ? kMonthNames[curMonth] : "Unknown";

			if (bundleSnap->seasonRulesLoaded > 0u) {
				ImGui::TextDisabled(T(TKEY("season_active_swaps"),
										"Active LOD: %s | %u swaps from %u file(s) (%zu terrain, %zu objects, %zu trees)%s"),
					std::string(streamlod::SeasonDisplayName(activeSeason_)).c_str(),
					bundleSnap->seasonRulesLoaded,
					bundleSnap->seasonRuleFiles,
					bundleSnap->seasonStats.landTextureRules,
					bundleSnap->seasonStats.staticRules,
					bundleSnap->seasonStats.treeRules,
					bundleSnap->seasonHasSnowPlugin ? " + SnowOverSkyrim" : "");
			} else {
				ImGui::TextDisabled("%s", T(TKEY("season_no_swap_files"),
											  "No seasonal swap INIs found in Data\\Seasons\\ (launch once with Seasons of Skyrim SKSE to generate MainFormSwap_WIN.ini)."));
			}
			if (settings.SeasonOverride != 0u) {
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.85f, 0.35f, 1.0f));
				ImGui::TextWrapped(T(TKEY("season_manual_override_hint"),
									   "Manual override affects Dynamic LOD only. Active cells follow Skyrim's live season (%s, month: %s). "
									   "Switch Season Selection to Auto to match active cells, or change the in-game month / po3_SeasonsOfSkyrim.ini Season Type and re-enter the exterior."),
					std::string(streamlod::SeasonDisplayName(autoSeason)).c_str(),
					monthLabel);
				ImGui::PopStyleColor();
			} else if (bundleSnap->seasonConfigFound) {
				const char* modeDesc = "Calendar";
				switch (bundleSnap->seasonConfigType) {
				case 0:
					modeDesc = "Disabled";
					break;
				case 1:
					modeDesc = "Permanent Winter";
					break;
				case 2:
					modeDesc = "Permanent Spring";
					break;
				case 3:
					modeDesc = "Permanent Summer";
					break;
				case 4:
					modeDesc = "Permanent Autumn";
					break;
				default:
					modeDesc = "Calendar";
					break;
				}
				ImGui::TextDisabled(T(TKEY("season_calendar_status"),
										"Skyrim Calendar: %s -> %s | po3_SeasonsOfSkyrim.ini: Season Type = %d (%s)"),
					monthLabel,
					std::string(streamlod::SeasonDisplayName(autoSeason)).c_str(),
					bundleSnap->seasonConfigType,
					modeDesc);
			}
		}
	}

	ImGui::Spacing();
	if (ImGui::TreeNodeEx(T(TKEY("advanced"), "Advanced"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		ImGui::BeginDisabled(!settings.EnableDistantLights);
		ImGui::SliderFloat(T(TKEY("distant_lights_dist"), "Distant Lights Max Distance"), &settings.DistantLightsMaxDistance, 16384.0f, 320000.0f, "%.0f units");
		ImGui::EndDisabled();

		ImGui::BeginDisabled(!settings.EnableDistantVfx);
		ImGui::SliderFloat(T(TKEY("distant_vfx_dist"), "Distant Effects Max Distance"), &settings.DistantVfxMaxDistance, 16384.0f, 320000.0f, "%.0f units");
		ImGui::EndDisabled();

		if (ImGui::Checkbox(T(TKEY("enable_rules_world"), "Enable Dynamic LOD External JSON Rules (StreamLOD/rules/*.json)"), &settings.EnableRulesEngine)) {
			staticConfigDirty_ = true;
		}
		ImGui::Checkbox(T(TKEY("enable_world_scene_proxy"), "Enable Shared World Scene Proxy (GI / DXR)"), &settings.EnableWorldSceneProxy);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_world_scene_proxy_tooltip"),
								  "Exposes Dynamic LOD's resident terrain heightfield, RVT macro albedo, coarse mountain/architecture/canopy proxies, and Mega-VB/IB descriptors to Radiance Cascades GI and DXR."));
		}
		ImGui::BeginDisabled(!settings.EnableWorldSceneProxy);
		ImGui::SliderFloat(T(TKEY("world_scene_proxy_radius"), "World Scene Proxy Radius"), &settings.WorldSceneProxyRadius, 16384.0f, 160000.0f, "%.0f units");
		ImGui::EndDisabled();
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx(T(TKEY("grass_section"), "Distant Grass LOD"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
		grassConfigDirty_ |= ImGui::Checkbox(T(TKEY("enable_distant_grass"), "Enable Distant Grass LOD"), &settings.EnableDistantGrassLOD);
		ImGui::BeginDisabled(!settings.EnableDistantGrassLOD);
		grassConfigDirty_ |= ImGui::Checkbox(T(TKEY("prefer_cgid"), "Use NGIO .cgid Grass Cache When Installed"), &settings.PreferGrassCacheCgid);
		grassConfigDirty_ |= ImGui::Checkbox(T(TKEY("grass_auto_generate"), "Auto-Generate Grass Cache (Built-In)"), &settings.AutoGenerateGrassCache);
		ImGui::SliderFloat(T(TKEY("grass_max_dist"), "Grass Max Distance"), &settings.DistantGrassMaxDistance, 8192.0f, 64000.0f, T(TKEY("grass_units"), "%.0f units"));
		ImGui::SliderFloat(T(TKEY("grass_min_dist"), "Grass Start Distance (0 = Auto)"), &settings.DistantGrassMinDistanceOverride, 0.0f, 20000.0f,
			settings.DistantGrassMinDistanceOverride <= 0.0f ? T(TKEY("grass_auto_edge"), "Auto (Active Grass Edge)") : T(TKEY("grass_units"), "%.0f units"));
		ImGui::SliderFloat(T(TKEY("grass_density"), "Grass Density"), &settings.DistantGrassDensity, 0.25f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"));
		grassConfigDirty_ |= ImGui::IsItemDeactivatedAfterEdit();
		ImGui::SliderFloat(T(TKEY("grass_height"), "Grass Height Scale"), &settings.DistantGrassHeightScale, 0.5f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"));
		ImGui::SliderFloat(T(TKEY("grass_wind"), "Grass Wind Strength"), &settings.DistantGrassWindStrength, 0.0f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"));

		if (ImGui::TreeNodeEx(T(TKEY("grass_appearance"), "Lighting & Appearance"), ImGuiTreeNodeFlags_SpanAvailWidth)) {
			ImGui::SliderFloat(T(TKEY("grass_brightness"), "Brightness"), &settings.DistantGrassBrightness, 0.25f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"), ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_brightness_tooltip"), "Scale distant grass albedo after applying Grass Lighting."));
			ImGui::SliderFloat(T(TKEY("grass_saturation"), "Saturation"), &settings.DistantGrassSaturation, 0.0f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"), ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_saturation_tooltip"), "Use 0 for grayscale or 1 for natural color. Higher values also reduce fading of color with distance."));
			ImGui::SliderFloat(T(TKEY("grass_terrain_blend"), "Terrain Blend"), &settings.DistantGrassTerrainBlend, 0.0f, 1.0f, T(TKEY("grass_factor"), "%.2f"), ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_terrain_blend_tooltip"), "Blend more terrain color into distant roots as distance increases. At 0 the cards keep their grass color and vertex tint."));
			ImGui::SliderFloat(T(TKEY("grass_subsurface"), "Subsurface Scattering"), &settings.DistantGrassSubsurfaceScale, 0.0f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"), ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_subsurface_tooltip"), "Adjust how much sunlight passes through blades. Use 0 for opaque grass or 1 to follow Grass Lighting."));
			ImGui::SliderFloat(T(TKEY("grass_root_ao"), "Root Darkening"), &settings.DistantGrassRootAO, 0.0f, 1.0f, T(TKEY("grass_factor"), "%.2f"), ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_root_ao_tooltip"), "Darken grass near the ground while keeping blade tips bright. Grass Lighting canopy occlusion still applies."));
			ImGui::SliderFloat(T(TKEY("grass_width"), "Clump Width"), &settings.DistantGrassWidthScale, 0.5f, 2.0f, T(TKEY("grass_multiplier"), "%.2fx"), ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_width_tooltip"), "Scale the width of each clump without changing its height or the number of grass instances."));
			const char* resolutions[] = {
				T(TKEY("grass_resolution_standard"), "Standard (256)"),
				T(TKEY("grass_resolution_high"), "High (512)")
			};
			int resolution = settings.DistantGrassCardResolution == 512u ? 1 : 0;
			if (ImGui::Combo(T(TKEY("grass_resolution"), "Card Resolution"), &resolution, resolutions, IM_ARRAYSIZE(resolutions))) {
				settings.DistantGrassCardResolution = resolution == 1 ? 512u : 256u;
				grassInitializedAtlasGen_ = 0u;
				grassConfigDirty_ = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_resolution_tooltip"), "Rebake only the grass cards. High doubles each dimension and uses up to 224 MB of atlas memory compared with 56 MB for Standard."));
			ImGui::TreePop();
		}
		const bool busy = grassBatch_ && grassBatch_->running.load(std::memory_order_acquire);
		if (grassBatch_) {
			ImGui::Text(T(TKEY("grass_batch_progress"), "%zu / %zu cells, %zu errors"),
				grassBatch_->progress.done.load(), grassBatch_->total, grassBatch_->progress.failed.load());
		}
		if (busy) {
			if (Util::Button(T(TKEY("grass_cancel"), "Cancel")))
				grassBatchWorker_.request_stop();
		} else {
			Util::DisableGuard noWorld(!grassContext_ || grassContext_->cells.empty() || cacheClearInProgress_.load());
			if (Util::Button(T(TKEY("grass_pre_generate"), "Pre-Generate Worldspace Grass Cache")))
				StartGrassBatch(false);
			if (Util::Button(T(TKEY("grass_export"), "Export Grass Cache (.cgid)")))
				StartGrassBatch(true);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_export_tip"), "Write missing files to Data/Grass for the current season. Existing files are preserved."));
		}
		{
			Util::DisableGuard clearing(cacheClearInProgress_.load());
			if (Util::Button(T(TKEY("grass_clear"), "Clear Grass Cache")))
				ClearCacheBucket("grass");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("grass_clear_tip"), "Clear generated cells for all worlds and seasons. Files in Data/Grass are preserved."));
		}
		ImGui::EndDisabled();
		ImGui::TreePop();
	}
}

void StreamLOD::DrawCacheAndStatsTab()
{
	// Drain any completed async cache-clear rebuild flags even if Dynamic LOD is currently disabled.
	if (!cacheClearInProgress_.load(std::memory_order_acquire)) {
		const uint32_t mask = pendingPostClearRebuildMask_.exchange(0u, std::memory_order_acq_rel);
		if (mask != 0u) {
			if ((mask & (1u << 0)) != 0u) {
				StartAsyncWorldDiscovery(true);
			}
			if ((mask & (1u << 1)) != 0u) {
				bakerConfigDirty_ = true;
			}
			if ((mask & (1u << 2)) != 0u) {
				tree3DConfigDirty_ = true;
			}
			if ((mask & (1u << 3)) != 0u) {
				terrainConfigDirty_ = true;
				terrainShadowsFedAtlasGen_ = 0u;
			}
			if ((mask & (1u << 4)) != 0u) {
				staticConfigDirty_ = true;
			}
			if ((mask & (1u << 5)) != 0u) {
				surfelConfigDirty_ = true;
			}
		}
	}

	if (!cacheInventoryValid_.load(std::memory_order_acquire) &&
		!cacheScanInProgress_.load(std::memory_order_acquire) &&
		!cacheClearInProgress_.load(std::memory_order_acquire)) {
		StartAsyncCacheInventoryScan();
	}
	if (globals::profiler) {
		globals::profiler->KeepActive();
	}

	const auto tStats = terrainManager_.GetStats();
	const auto sStats = staticObjectManager_.GetStats();
	const auto m3Stats = tree3DManager_.GetStats();
	const auto bStats = impostorBaker_.GetStats();
	const auto lStats = distantLightManager_.GetStats();
	const auto vStats = distantVfxManager_.GetStats();

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("prewarm_section"), "Worldspace Streaming & Pre-Warm"));

	ImGui::BeginDisabled(!settings.Enabled);
	ImGui::Checkbox(T(TKEY("prewarm_worldspace"), "Pre-warm Current Worldspace Faster"), &settings.PrewarmCurrentWorldspace);
	ImGui::EndDisabled();
	ImGui::SameLine();
	const bool worldScanning = scanInProgress_.load(std::memory_order_acquire);
	const bool clearing = cacheClearInProgress_.load(std::memory_order_acquire);
	ImGui::BeginDisabled(worldScanning || clearing);
	if (Util::Button(T(TKEY("rescan_plugins"), "Rescan Load Order"))) {
		StartAsyncWorldDiscovery(true);
	}
	ImGui::EndDisabled();

	// Aggregate streaming / pre-warm progress across Horizon Atlas, Tree Impostors, 3D Trees, and Statics.
	const uint32_t totalUnits =
		(tStats.macroChunksTotal > 0u ? tStats.macroChunksTotal : 0u) +
		bStats.totalModelsQueued +
		m3Stats.totalModelsQueued +
		sStats.totalModelsQueued;
	const uint32_t readyUnits =
		std::min(tStats.macroChunksBaked, tStats.macroChunksTotal) +
		std::min(bStats.residentSlices, bStats.totalModelsQueued) +
		std::min(m3Stats.residentModels, m3Stats.totalModelsQueued) +
		std::min(sStats.residentModels, sStats.totalModelsQueued);
	if (totalUnits > 0u) {
		const float pct = std::clamp(static_cast<float>(readyUnits) / static_cast<float>(totalUnits), 0.0f, 1.0f);
		char progBuf[96]{};
		std::snprintf(progBuf, sizeof(progBuf), "Worldspace Resident: %u / %u (%.0f%%)", readyUnits, totalUnits, pct * 100.0f);
		ImGui::ProgressBar(pct, ImVec2(-1.0f, 0.0f), progBuf);
	} else {
		ImGui::TextDisabled("%s", T(TKEY("cache_enter_exterior"), "Enter an exterior worldspace to stream and pre-warm LOD assets."));
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("cache_manager"), "Disk Cache Manager"));

	DrawCacheDirectoryControls();

	int cacheMaxGb = static_cast<int>(std::min(settings.CacheMaxSizeGB, 32u));
	const char* cacheMaxFmt = (cacheMaxGb == 0) ? T(TKEY("cache_unlimited"), "Unlimited") : "%d GB";
	if (ImGui::SliderInt(T(TKEY("cache_max_gb"), "Auto Disk Cache Limit (0 = Unlimited)"), &cacheMaxGb, 0, 32, cacheMaxFmt)) {
		settings.CacheMaxSizeGB = static_cast<uint32_t>(std::clamp(cacheMaxGb, 0, 32));
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("cache_max_gb_tooltip"),
							  "Automatically removes oldest unused cache files on startup whenever the disk cache grows past this limit (never deletes your World Index or active load-order assets)."));
	}

	const bool scanning = cacheScanInProgress_.load(std::memory_order_acquire);
	const bool cacheBusy = scanning || clearing || cacheFolderPicker_.valid();
	ImGui::BeginDisabled(cacheBusy);
	if (Util::Button(clearing ? T(TKEY("cache_working"), "Working...") : (scanning ? T(TKEY("cache_scanning"), "Scanning...") : T(TKEY("cache_refresh"), "Refresh Cache Sizes")))) {
		StartAsyncCacheInventoryScan();
	}
	if (settings.CacheMaxSizeGB > 0u) {
		ImGui::SameLine();
		if (Util::Button(T(TKEY("prune_cache_now"), "Prune Old Files Now"))) {
			const uint64_t capBytes = static_cast<uint64_t>(settings.CacheMaxSizeGB) * 1024ull * 1024ull * 1024ull;
			StartAsyncCachePrune(capBytes);
		}
	}
	ImGui::EndDisabled();

	streamlod::StreamLodCacheInventory inv{};
	std::string statusSnapshot;
	const bool invReady = cacheInventoryValid_.load(std::memory_order_acquire);
	{
		std::scoped_lock lk(cacheInventoryMutex_);
		inv = cacheInventory_;
		statusSnapshot = cacheActionStatus_;
	}

	const float cellPad = ImGui::GetStyle().CellPadding.x * 2.0f + 10.0f;
	const float filesColW = std::max(ImGui::CalcTextSize("999999").x, ImGui::CalcTextSize("Files").x) + cellPad;
	const float sizeColW = std::max(ImGui::CalcTextSize("999.9 GB").x, ImGui::CalcTextSize("Disk Size").x) + cellPad;
	const float actionColW = std::max(ImGui::CalcTextSize("Confirm No").x + ImGui::GetStyle().FramePadding.x * 4.0f, ImGui::CalcTextSize("Clear All").x + ImGui::GetStyle().FramePadding.x * 2.0f) + cellPad;

	if (ImGui::BeginTable("##StreamLODCacheTable", 4,
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
		ImGui::TableSetupColumn(T(TKEY("cache_col_bucket"), "Cache Bucket"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableSetupColumn(T(TKEY("cache_col_files"), "Files"), ImGuiTableColumnFlags_WidthFixed, filesColW);
		ImGui::TableSetupColumn(T(TKEY("cache_col_disk_size"), "Disk Size"), ImGuiTableColumnFlags_WidthFixed, sizeColW);
		ImGui::TableSetupColumn(T(TKEY("cache_col_action"), "Action"), ImGuiTableColumnFlags_WidthFixed, actionColW);
		ImGui::TableHeadersRow();

		auto drawBucketRow = [&](const char* label, const streamlod::DiskCacheStats& st, const char* btnLabel, std::string_view key, bool extraDisable = false) {
			ImGui::PushID(label);
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(label);
			ImGui::TableNextColumn();
			if (invReady) {
				ImGui::Text("%llu", static_cast<unsigned long long>(st.entryCount));
			} else {
				ImGui::TextDisabled("...");
			}
			ImGui::TableNextColumn();
			if (invReady) {
				ImGui::TextUnformatted(streamlod::FormatByteSize(st.totalBytes).c_str());
			} else {
				ImGui::TextDisabled("...");
			}
			ImGui::TableNextColumn();
			ImGui::BeginDisabled(cacheBusy || extraDisable);
			if (ImGui::SmallButton(btnLabel)) {
				ClearCacheBucket(key);
			}
			ImGui::EndDisabled();
			ImGui::PopID();
		};

		drawBucketRow("World Index", inv.worldIndex, "Rebuild", "world_index", worldScanning);
		drawBucketRow("Tree Impostors", inv.treeImpostors, "Clear", "trees");
		drawBucketRow("3D Trees", inv.trees3d, "Clear", "trees3d");
		drawBucketRow("Terrain Atlases", inv.terrain, "Clear", "terrain");
		drawBucketRow("Static Objects", inv.statics, "Clear", "statics");
		if (invReady && inv.other.entryCount > 0u) {
			drawBucketRow("Other Cached Data", inv.other, "Clear", "other");
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("cache_total"), "Total Cache"));
		ImGui::TableNextColumn();
		if (invReady) {
			ImGui::Text("%llu", static_cast<unsigned long long>(inv.total.entryCount));
		} else {
			ImGui::TextDisabled("...");
		}
		ImGui::TableNextColumn();
		if (invReady) {
			ImGui::TextUnformatted(streamlod::FormatByteSize(inv.total.totalBytes).c_str());
		} else {
			ImGui::TextDisabled("...");
		}
		ImGui::TableNextColumn();
		ImGui::BeginDisabled(cacheBusy || worldScanning);
		if (!confirmClearAllCache_) {
			if (ImGui::SmallButton(T(TKEY("cache_clear_all"), "Clear All"))) {
				confirmClearAllCache_ = true;
			}
		} else {
			if (ImGui::SmallButton(T(TKEY("cache_confirm"), "Confirm"))) {
				ClearCacheBucket("all");
			}
			ImGui::SameLine();
			if (ImGui::SmallButton("No")) {
				confirmClearAllCache_ = false;
			}
		}
		ImGui::EndDisabled();

		ImGui::EndTable();
	}

	if (!statusSnapshot.empty()) {
		ImGui::TextWrapped("%s", statusSnapshot.c_str());
	}

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("performance_status"), "Live Performance & Status"));

	float terrainGpuMs = 0.0f;
	float staticGpuMs = 0.0f;
	float tree3DGpuMs = 0.0f;
	float impostorGpuMs = 0.0f;
	float dynamicGpuMs = 0.0f;
	float grassGpuMs = 0.0f;
	float totalGpuMs = 0.0f;
	bool anyGpuSample = false;
	if (globals::profiler) {
		for (const auto& r : globals::profiler->GetResults()) {
			if (!r.valid || !IsProfilerPassActive(r.name)) {
				continue;
			}
			anyGpuSample = true;
			totalGpuMs += r.gpuTimeMs;
			if (r.name == "StreamLOD::TerrainDepth" || r.name == "StreamLOD::TerrainDraw") {
				terrainGpuMs += r.gpuTimeMs;
			} else if (r.name == "StreamLOD::StaticCull" || r.name == "StreamLOD::StaticDepth" || r.name == "StreamLOD::StaticDraw") {
				staticGpuMs += r.gpuTimeMs;
			} else if (r.name == "StreamLOD::Tree3DDepth" || r.name == "StreamLOD::Tree3DDraw") {
				tree3DGpuMs += r.gpuTimeMs;
			} else if (r.name == "StreamLOD::DistantVfx" || r.name == "StreamLOD::DistantLights") {
				dynamicGpuMs += r.gpuTimeMs;
			} else if (r.name == "StreamLOD::DistantGrass") {
				grassGpuMs += r.gpuTimeMs;
			} else if (r.name == "StreamLOD::TreeCull" || r.name == "StreamLOD::TreeDepth" || r.name == "StreamLOD::TreeDraw") {
				impostorGpuMs += r.gpuTimeMs;
			}
		}
	}

	const auto drawTimeCell = [anyGpuSample](float ms) {
		if (!anyGpuSample) {
			ImGui::TextDisabled("-");
			return;
		}
		const auto& theme = Menu::GetSingleton()->GetTheme();
		const ImVec4 col = (ms <= 2.0f) ? theme.StatusPalette.SuccessColor : ((ms <= 5.0f) ? theme.StatusPalette.Warning : theme.StatusPalette.Error);
		ImGui::TextColored(col, "%.2f ms", ms);
	};

	const float subsysColW = ImGui::CalcTextSize("Total Dynamic LOD").x + cellPad;
	const float drawsColW = std::max(ImGui::CalcTextSize("99999").x, ImGui::CalcTextSize("Draws").x) + cellPad;
	const float gpuColW = std::max(ImGui::CalcTextSize("99.99 ms").x, ImGui::CalcTextSize("GPU Time").x) + cellPad;

	if (ImGui::BeginTable("##StreamLODPerfTable", 4,
			ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
		ImGui::TableSetupColumn(T(TKEY("diag_col_subsystem"), "Subsystem"), ImGuiTableColumnFlags_WidthFixed, subsysColW);
		ImGui::TableSetupColumn(T(TKEY("diag_col_draws"), "Draws"), ImGuiTableColumnFlags_WidthFixed, drawsColW);
		ImGui::TableSetupColumn(T(TKEY("diag_col_gpu"), "GPU Time"), ImGuiTableColumnFlags_WidthFixed, gpuColW);
		ImGui::TableSetupColumn(T(TKEY("diag_col_details"), "Resident / Visible"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableHeadersRow();

		// Terrain
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("tab_terrain"), "Terrain"));
		ImGui::TableNextColumn();
		ImGui::Text("%u", lastTerrainDraws_);
		ImGui::TableNextColumn();
		drawTimeCell(terrainGpuMs);
		ImGui::TableNextColumn();
		if (tStats.atlasReady) {
			ImGui::Text(T(TKEY("diag_terrain_details"), "%u^2 (%u/%u sec) | Near %u/%u | Far %u/%u | Macro %u/%u (%upx)"),
				tStats.clipmapGridSize,
				tStats.lastSectorsDrawn,
				tStats.lastSectorsDrawn + tStats.lastSectorsCulled,
				tStats.nearRvtPagesBaked, tStats.nearRvtPageCapacity,
				tStats.rvtPagesBaked, tStats.rvtPageCapacity,
				tStats.macroChunksBaked, tStats.macroChunksTotal,
				tStats.macroAtlasResolution);
		} else if (tStats.atlasBuilding) {
			ImGui::TextDisabled("%s", T(TKEY("diag_terrain_building_atlas"), "Building heightmap atlas..."));
		} else {
			ImGui::TextDisabled("%s", T(TKEY("debug_inactive"), "Inactive"));
		}

		// Static Objects
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("quick_objects"), "Static Objects"));
		ImGui::TableNextColumn();
		ImGui::Text("%u", lastStaticDraws_);
		ImGui::TableNextColumn();
		drawTimeCell(staticGpuMs);
		ImGui::TableNextColumn();
		const float staticMeshMb = static_cast<float>(sStats.megaVertBytesUsed + sStats.megaIdxBytesUsed) / (1024.0f * 1024.0f);
		ImGui::Text(T(TKEY("diag_static_details"), "%u/%u models (%u subs) | %u vis | %uk tris | %.1f MB"),
			sStats.residentModels,
			sStats.totalWorldspaceVariants,
			sStats.activeSubmeshes,
			sStats.visibleReadbackValid ? sStats.lastVisibleInstances : 0u,
			sStats.totalTriangles / 1000u,
			staticMeshMb);

		// 3D Trees
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("diag_trees_3d"), "3D Trees"));
		ImGui::TableNextColumn();
		ImGui::Text("%u", lastTree3DDraws_);
		ImGui::TableNextColumn();
		drawTimeCell(tree3DGpuMs);
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("diag_trees_3d_details"), "%u/%u models (%u tex) | %u vis | %uk tris"),
			m3Stats.residentModels,
			m3Stats.totalModelsQueued,
			m3Stats.uniqueTexturesResident,
			lastVisReadbackValid_ ? lastVisible3D_ : 0u,
			m3Stats.totalTriangles / 1000u);

		// Tree Impostors
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("diag_tree_impostors"), "Tree Impostors"));
		ImGui::TableNextColumn();
		ImGui::Text("%u", lastImpostorDraws_);
		ImGui::TableNextColumn();
		drawTimeCell(impostorGpuMs);
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("diag_impostor_details"), "%u/%u slices (%ux%u, %u cached) | %u vis"),
			bStats.residentSlices,
			bStats.totalModelsQueued,
			bStats.sheetResolution, bStats.sheetResolution,
			bStats.cacheHits,
			lastVisReadbackValid_ ? lastVisibleImpostors_ : 0u);

		// Lights & Effects
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("diag_lights_effects"), "Lights & Effects"));
		ImGui::TableNextColumn();
		ImGui::Text("%u", lastVfxDraws_ + lastLightDraws_);
		ImGui::TableNextColumn();
		drawTimeCell(dynamicGpuMs);
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("diag_lights_effects_details"), "%u lights | %u/%u effect models (%u inst)"),
			lStats.totalLights,
			vStats.residentModels,
			vStats.totalModels,
			vStats.totalInstances);

		// Distant grass
		if (settings.EnableDistantGrassLOD) {
			const auto gStats = distantGrassManager_.GetStats();
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(T(TKEY("diag_grass"), "Grass"));
			ImGui::TableNextColumn();
			ImGui::Text("%u", lastGrassDraws_);
			ImGui::TableNextColumn();
			drawTimeCell(grassGpuMs);
			ImGui::TableNextColumn();
			ImGui::Text(T(TKEY("diag_grass_details"), "%u blades | %u/%u species | %s"),
				gStats.lastEmittedBlades,
				gStats.speciesResident,
				gStats.speciesTotal,
				gStats.usedCachedMode ? T(TKEY("grass_hybrid"), "Hybrid .cgid") : T(TKEY("grass_procedural"), "Procedural"));
		}

		// Total
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("diag_total"), "Total Dynamic LOD"));
		ImGui::TableNextColumn();
		ImGui::Text("%u", lastFrameDrawCalls_);
		ImGui::TableNextColumn();
		drawTimeCell(totalGpuMs);
		ImGui::TableNextColumn();
		if (anyGpuSample && lastFrameDrawCalls_ > 0u) {
			const float usPerCall = (totalGpuMs / static_cast<float>(lastFrameDrawCalls_)) * 1000.0f;
			ImGui::Text(T(TKEY("diag_time_per_draw"), "%.1f us/draw"), usPerCall);
		} else {
			ImGui::TextDisabled("-");
		}

		ImGui::EndTable();
	}

	ImGui::Spacing();

	if (ImGui::BeginTable("##StreamLODStatusTable", 2,
			ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
		ImGui::TableSetupColumn(T(TKEY("diag_col_key"), "Key"), ImGuiTableColumnFlags_WidthFixed, 130.0f);
		ImGui::TableSetupColumn(T(TKEY("diag_col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextDisabled("%s", T(TKEY("diag_world_index"), "World Index"));
		ImGui::TableNextColumn();
		{
			std::scoped_lock lk(worldDataMutex_);
			if (worldData_) {
				ImGui::Text(T(TKEY("diag_world_index_details"), "%s — %u plugins, %u BSAs, %u PBR, %u BOS (%.0f ms, %s)"),
					scanStatus_.c_str(),
					worldData_->pluginsScanned,
					worldData_->bsasMounted,
					worldData_->pbrRulesLoaded,
					worldData_->bosRulesLoaded,
					worldData_->loadMilliseconds,
					worldData_->loadedFromCache ? "warm cache" : "fresh scan");
			} else {
				ImGui::TextUnformatted(scanStatus_.c_str());
			}
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextDisabled("%s", T(TKEY("diag_active_worldspace"), "Active Worldspace"));
		ImGui::TableNextColumn();
		if (activeWorldspaceId_ != streamlod::kInvalidFormId) {
			const auto lodVis = streamlod::host::QueryEngineLodVisibility();
			if (lastActiveGrid_.valid) {
				ImGui::Text(T(TKEY("diag_worldspace_grid_details"), "%s (0x%08X) | Grid (%d,%d) %ux%u (%u attached) | %u trees%s"),
					activeWorldspaceName_.empty() ? "<unnamed>" : activeWorldspaceName_.c_str(),
					activeWorldspaceId_,
					lastActiveGrid_.originCellX, lastActiveGrid_.originCellY,
					lastActiveGrid_.gridLength, lastActiveGrid_.gridLength,
					lastActiveGrid_.AttachedCount(),
					treeCullPipeline_.GetInstanceCount(),
					lodVis.AllHidden() ? " | HIDDEN (tll)" : "");
			} else {
				ImGui::Text(T(TKEY("diag_worldspace_details"), "%s (0x%08X) | %u trees%s"),
					activeWorldspaceName_.empty() ? "<unnamed>" : activeWorldspaceName_.c_str(),
					activeWorldspaceId_,
					treeCullPipeline_.GetInstanceCount(),
					lodVis.AllHidden() ? " | HIDDEN (tll)" : "");
			}
		} else {
			ImGui::TextDisabled("%s", T(TKEY("diag_worldspace_none"), "None (interior or menu)"));
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextDisabled("%s", T(TKEY("diag_pipeline_state"), "Pipeline State"));
		ImGui::TableNextColumn();
		const uint32_t prepassMode = GetEffectiveDepthPrepassMode();
		const char* prepassModeStr = (prepassMode == 0u) ? "Off" : (prepassMode == 1u ? "Terrain+Trees" : (prepassMode == 2u ? "Large Occluders" : "Full"));
		const char* prepassStateStr = lastDepthPrepassActive_ ? (lastPrepassUsedFallbackPerFrame_ ? "Active (fallback)" : "Active") : "Idle";
		ImGui::Text(T(TKEY("diag_pipeline_details"), "%s | Prepass: %s (%s) | Hi-Z: %s"),
			lastReverseZ_ ? "Reverse-Z" : "Standard-Z",
			prepassModeStr,
			prepassStateStr,
			lastHiZValid_ ? "Active" : "Inactive");

		const uint32_t treeBosOps = activeBosStats_.removedCount + activeBosStats_.swappedModelCount + activeBosStats_.transformedCount;
		const uint32_t staticBosOps = activeStaticBosStats_.removedCount + activeStaticBosStats_.swappedModelCount + activeStaticBosStats_.transformedCount;
		if (settings.EnableBosSwaps && (treeBosOps + staticBosOps) > 0u) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextDisabled("%s", T(TKEY("diag_bos_overrides"), "BOS Overrides"));
			ImGui::TableNextColumn();
			ImGui::Text(T(TKEY("diag_bos_details"), "Trees: %u rem / %u swap / %u xform | Statics: %u rem / %u swap / %u xform"),
				activeBosStats_.removedCount, activeBosStats_.swappedModelCount, activeBosStats_.transformedCount,
				activeStaticBosStats_.removedCount, activeStaticBosStats_.swappedModelCount, activeStaticBosStats_.transformedCount);
		}

		const uint32_t pendingImp = bStats.pendingPrepare + bStats.pendingGpuBake + bStats.pendingCompress + bStats.pendingUpload;
		const uint32_t pending3D = m3Stats.pendingPrepare + m3Stats.pendingUpload;
		const uint32_t pendingStat = sStats.pendingPrepare + sStats.pendingUpload;
		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextDisabled("%s", T(TKEY("diag_streaming_queues"), "Streaming Queues"));
		ImGui::TableNextColumn();
		if (pendingImp + pending3D + pendingStat > 0u) {
			ImGui::Text(T(TKEY("diag_queue_details"), "Impostors: %u | 3D Trees: %u | Statics: %u (evicted: %u)"),
				pendingImp, pending3D, pendingStat, sStats.evictedModels);
		} else {
			ImGui::TextDisabled(T(TKEY("diag_queue_idle"), "Idle (evicted statics: %u)"), sStats.evictedModels);
		}

		ImGui::EndTable();
	}
}

void StreamLOD::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section) {
		return;
	}

	section.Hint(T(TKEY("debug_section_hint"),
		"Live diagnostics for Shared World Scene Proxy, 2D Gaussian Surfel foliage baker, and test scene overlays."));

	const auto proxyStats = worldSceneProxy_.GetStats();
	const auto surfelStats = surfelBaker_.GetStats();
	const auto staticStats = staticObjectManager_.GetStats();
	const auto tree3DStats = tree3DManager_.GetStats();

	ImGui::SeparatorText(T(TKEY("debug_multidraw_header"), "Dynamic LOD Multi-Draw Consolidation"));
	const uint32_t totalResidentSlots = staticStats.totalResidentDrawSlots + tree3DStats.residentSubmeshes;
	const uint32_t totalOpaqueDepthDraws = staticStats.lastDepthOpaqueDraws + tree3DStats.lastDepthOpaqueDraws;
	const uint32_t totalDepthCompactedSlots = staticStats.lastDepthCompactedSlots + tree3DStats.lastDepthCompactedSlots;
	const uint32_t totalColorDraws = staticStats.lastColorDraws + tree3DStats.lastColorDraws;
	const uint32_t totalZeroSkipped = staticStats.lastEmptyDrawsSkipped + tree3DStats.lastEmptyDrawsSkipped;
	ImGui::Text(
		T(TKEY("debug_multidraw_slots"), "Total Resident Slots: %u (Statics: %u, 3D Trees: %u)"),
		totalResidentSlots,
		staticStats.totalResidentDrawSlots,
		tree3DStats.residentSubmeshes);
	ImGui::Text(
		T(TKEY("debug_multidraw_depth"), "Opaque Depth Draws: %u (%u slots compacted | Statics: %u, 3D Trees: %u)"),
		totalOpaqueDepthDraws,
		totalDepthCompactedSlots,
		staticStats.lastDepthOpaqueDraws,
		tree3DStats.lastDepthOpaqueDraws);
	ImGui::Text(
		T(TKEY("debug_multidraw_color"), "Color Draws Issued: %u (Statics: %u, 3D Trees: %u) | Zero-Instance Skipped: %u"),
		totalColorDraws,
		staticStats.lastColorDraws,
		tree3DStats.lastColorDraws,
		totalZeroSkipped);
	ImGui::Text(
		T(TKEY("debug_multidraw_mat_arrays"), "Material Array Batched Draws: %u (%u slots merged | %u arrays, %.1f MB VRAM)"),
		staticStats.lastColorBatchedDraws,
		staticStats.lastColorBatchedSlots,
		staticStats.materialArrayBuckets,
		static_cast<float>(staticStats.materialArrayVramBytes) / (1024.0f * 1024.0f));

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("debug_world_proxy_header"), "Shared World Scene Proxy"));
	ImGui::Text(
		T(TKEY("debug_world_proxy_status"), "Status: %s | Terrain Atlas: %s | Macro RVT Albedo: %s"),
		proxyStats.valid ? T(TKEY("debug_active"), "Active") : T(TKEY("debug_inactive"), "Inactive"),
		proxyStats.terrainReady ? T(TKEY("debug_ready"), "Ready") : T(TKEY("debug_pending"), "Pending"),
		proxyStats.macroAlbedoReady ? T(TKEY("debug_ready"), "Ready") : T(TKEY("debug_vclr_fallback"), "VCLR Fallback"));
	ImGui::Text(
		T(TKEY("debug_world_proxy_prims"), "Proxy Primitives: %u / %u (Statics: %u, Tree Canopies: %u | Indexed: %u / %u)"),
		proxyStats.proxyPrimitiveCount,
		proxyStats.proxyCapacity,
		proxyStats.staticPrimitiveCount,
		proxyStats.treeCanopyPrimitiveCount,
		proxyStats.totalIndexedStatics,
		proxyStats.totalIndexedTreeClusters);
	ImGui::Text(
		T(TKEY("debug_world_proxy_meshes"), "DXR Mesh Refs: %u | Revisions (T/P/M): %llu / %llu / %llu | GPU: %.1f KB"),
		proxyStats.meshRefCount,
		static_cast<unsigned long long>(proxyStats.terrainRevision),
		static_cast<unsigned long long>(proxyStats.proxyRevision),
		static_cast<unsigned long long>(proxyStats.meshRevision),
		static_cast<float>(proxyStats.gpuBytes) / 1024.0f);

	ImGui::Spacing();
	const auto grassStats = distantGrassManager_.GetStats();
	ImGui::SeparatorText(T(TKEY("debug_grass_header"), "Distant Grass LOD"));
	ImGui::Text(T(TKEY("debug_grass_cache"), "%u resident cells | %u DDC hits | %u generated | %u NGIO hits | %u write failures"),
		grassStats.cachedCellsResident, grassAccess_->ddcHits.load(), grassAccess_->generated.load(),
		grassAccess_->ngioHits.load(), grassAccess_->writeFailures.load());
	ImGui::Text(T(TKEY("debug_grass_blades"), "%u procedural blades | %u cached blades"),
		grassStats.proceduralBlades, grassStats.lastEmittedBlades >= grassStats.proceduralBlades ? grassStats.lastEmittedBlades - grassStats.proceduralBlades : 0u);

	ImGui::SeparatorText(T(TKEY("debug_surfel_header"), "2D Gaussian Surfel Foliage LOD"));
	const char* activeModeName = T(TKEY("debug_mode_impostors"), "Octahedral Impostors");
	if (settings.TreeFarLodMode == static_cast<uint32_t>(TreeLodVisualMode::GaussianSurfels)) {
		activeModeName = T(TKEY("debug_mode_surfels"), "2D Gaussian Surfels");
	} else if (settings.TreeFarLodMode == static_cast<uint32_t>(TreeLodVisualMode::HybridMeshPlusSurfels)) {
		activeModeName = T(TKEY("debug_mode_hybrid"), "Hybrid 3D Trunks + Surfels");
	}
	ImGui::Text(
		T(TKEY("debug_surfel_models"), "Mode: %s | Resident Species: %u / %u (DDC Hits: %u, CPU Baked: %u, Avg: %.1f ms)"),
		activeModeName,
		surfelStats.residentModels,
		surfelStats.totalModelsQueued,
		surfelStats.cacheHits,
		surfelStats.bakedOnCpu,
		surfelStats.avgBakeMs);
	ImGui::Text(
		T(TKEY("debug_surfel_counts"), "Surfels: %u / %u (Foliage: %u, Wood: %u) | Pending: %u prep / %u up | Draws: %u | VRAM: %.2f MB"),
		surfelStats.totalSurfelsResident,
		surfelStats.surfelPoolCapacity,
		surfelStats.totalFoliageSurfels,
		surfelStats.totalWoodSurfels,
		surfelStats.pendingPrepare,
		surfelStats.pendingUpload,
		lastSurfelDraws_,
		static_cast<float>(surfelStats.gpuBytes) / (1024.0f * 1024.0f));

	ImGui::Spacing();
	ImGui::SeparatorText(T(TKEY("debug_visual_tools_header"), "Visual Diagnostics"));
	ImGui::Checkbox(T(TKEY("debug_cell_color"), "Debug Color by Cell Coordinate"), &settings.DebugColorByCell);
	if (ImGui::Checkbox(T(TKEY("enable_test_scene"), "Enable Diagnostic Test Scene"), &settings.EnableTestScene)) {
		testSceneDirty_ = true;
	}
	if (settings.EnableTestScene) {
		int instCount = static_cast<int>(settings.TestInstanceCount);
		if (ImGui::SliderInt(T(TKEY("test_inst_count"), "Test Instance Count"), &instCount, 100, 100000)) {
			settings.TestInstanceCount = static_cast<uint32_t>(instCount);
			testSceneDirty_ = true;
		}
		if (ImGui::Checkbox(T(TKEY("test_whiterun"), "Anchor Test Scene to Whiterun"), &settings.AnchorTestSceneToWhiterun)) {
			testSceneDirty_ = true;
		}
		if (ImGui::Checkbox(T(TKEY("test_beacons"), "Include Cell Beacons"), &settings.IncludeCellBeacons)) {
			testSceneDirty_ = true;
		}
	}
}
bool StreamLOD::IsProfilerPassActive(std::string_view passName) const noexcept
{
	if (!settings.Enabled || !passName.starts_with("StreamLOD::")) {
		return false;
	}
	const uint32_t prepassMode = GetEffectiveDepthPrepassMode();
	if (passName == "StreamLOD::TerrainDepth") {
		return settings.EnableTerrainLOD && prepassMode >= 1u;
	}
	if (passName == "StreamLOD::TerrainDraw") {
		return settings.EnableTerrainLOD;
	}
	if (passName == "StreamLOD::StaticDepth") {
		return settings.EnableStaticObjectLOD && prepassMode >= 2u;
	}
	if (passName == "StreamLOD::StaticCull" || passName == "StreamLOD::StaticDraw") {
		return settings.EnableStaticObjectLOD;
	}
	if (passName == "StreamLOD::Tree3DDepth") {
		return settings.EnableTree3DMeshes && prepassMode >= 1u;
	}
	if (passName == "StreamLOD::Tree3DDraw") {
		return settings.EnableTree3DMeshes;
	}
	if (passName == "StreamLOD::TreeDepth") {
		return settings.EnableTreeImpostors && prepassMode >= 1u;
	}
	if (passName == "StreamLOD::TreeDraw") {
		return settings.EnableTreeImpostors;
	}
	if (passName == "StreamLOD::TreeCull") {
		return settings.EnableTreeImpostors || settings.EnableTree3DMeshes;
	}
	if (passName == "StreamLOD::DistantLights") {
		return settings.EnableDistantLights;
	}
	if (passName == "StreamLOD::DistantVfx") {
		return settings.EnableDistantVfx;
	}
	if (passName == "StreamLOD::DistantGrass") {
		return settings.EnableDistantGrassLOD;
	}
	return true;
}

float StreamLOD::GetLastFrameGpuTimeMs() const
{
	// NOTE: Do NOT gate on `globals::state->inWorld` here — `inWorld` is only true inside
	// Deferred::Hooks::Main_RenderWorld, so it is false both during DepthPrepass (when
	// UpdateAdaptiveLodForFrame samples GPU ms) and during Present (when PerformanceOverlay
	// reads the Dynamic LOD row).
	if (!loaded || !settings.Enabled || !globals::profiler || !globals::state ||
		globals::state->isMainMenuOpen || globals::state->isLoadingMenuOpen ||
		Util::IsInterior() || globals::state->isMapMenuOpen ||
		activeWorldspaceId_ == streamlod::kInvalidFormId) {
		return 0.0f;
	}
	float totalMs = 0.0f;
	for (const auto& r : globals::profiler->GetResults()) {
		if (r.valid && IsProfilerPassActive(r.name)) {
			totalMs += r.gpuTimeMs;
		}
	}
	return totalMs;
}

void StreamLOD::PrepareShaders()
{
	if (!settings.Enabled || !globals::d3d::device || globals::game::quitGame)
		return;

	// New passes can be enabled from the live menu, presets or remote tools.
	// Avoid any allocations or queue lookups in unchanged frames.
	const std::array<bool, 13> requested{
		settings.EnableTerrainLOD, settings.EnableTerrainRvt, settings.EnableStaticObjectLOD,
		settings.EnableTreeImpostors, IsSurfelModeActive(), settings.EnableTree3DMeshes,
		settings.EnableTestScene, settings.EnableDistantLights, settings.EnableDistantVfx,
		settings.EnableDistantGrassLOD, settings.EnableReflectionsPass,
		settings.RenderTree3DInReflections, settings.RenderStaticsInReflections
	};
	if (requested == preparedPasses_)
		return;
	preparedPasses_ = requested;

	// Request the variants before world discovery and streaming. The same
	// key includes the ordered host defines, depth mode and shader stage.
	using Defines = Util::ShaderWarmup::Defines;
	auto& programs = streamlod::host::ShaderPrograms();
	const bool reverseZ = streamlod::host::IsReverseZActive();
	const bool reflections = settings.EnableReflectionsPass;
	const auto host = [reverseZ](bool deferred, Defines defines = {}) {
		streamlod::host::AppendHostShaderDefines(defines, deferred, reverseZ);
		return defines;
	};
	Defines depth{ { "DEPTH_ONLY", "1" } };
	Defines cull;
	if (reverseZ) {
		depth.emplace_back("STREAMLOD_REVERSE_Z", "1");
		cull.emplace_back("STREAMLOD_REVERSE_Z", "1");
	}
	const auto surface = [&](const wchar_t* path, bool forward) {
		programs.Queue(path, host(true), "ps_5_0");
		if (forward && reflections)
			programs.Queue(path, host(false), "ps_5_0");
		programs.Queue(path, depth, "ps_5_0");
		programs.Queue(path, {}, "vs_5_0");
	};

	if (settings.EnableTerrainLOD) {
		surface(L"Data\\Shaders\\StreamLOD\\TerrainClipmap.hlsl", true);
		if (settings.EnableTerrainRvt) {
			programs.Queue(L"Data\\Shaders\\StreamLOD\\TerrainRvtBake.hlsl", {}, "vs_5_0");
			programs.Queue(L"Data\\Shaders\\StreamLOD\\TerrainRvtBake.hlsl", {}, "ps_5_0");
		}
	}
	if (settings.EnableStaticObjectLOD) {
		constexpr auto path = L"Data\\Shaders\\StreamLOD\\StaticObject3D.hlsl";
		for (bool deferred : { true, false }) {
			if (!deferred && !(reflections && settings.RenderStaticsInReflections))
				continue;
			Defines vs;
			if (deferred)
				vs.emplace_back("DEFERRED", "1");
			auto ps = host(deferred);
			programs.Queue(path, vs, "vs_5_0");
			programs.Queue(path, ps, "ps_5_0");
			ps.emplace_back("STATIC_NO_DISCARD", "1");
			programs.Queue(path, ps, "ps_5_0");
			ps.emplace_back("BATCHED_ARRAY", "1");
			vs.emplace_back("BATCHED_ARRAY", "1");
			vs.emplace_back("STATIC_NO_DISCARD", "1");
			programs.Queue(path, ps, "ps_5_0");
			programs.Queue(path, vs, "vs_5_0");
		}
		for (const char* macro : { "DEPTH_ONLY", "DEPTH_NULL_VS", "DEPTH_COMPACTED_VS" })
			programs.Queue(path, { { macro, "1" } }, "vs_5_0");
		programs.Queue(path, depth, "ps_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CullStatics.cs.hlsl", cull, "cs_5_0");
	}
	if (settings.EnableTreeImpostors) {
		surface(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", true);
		if (IsSurfelModeActive())
			surface(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", true);
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeImpostor.hlsl", {}, "vs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeImpostor.hlsl", {}, "ps_5_0");
	}
	if (settings.EnableTree3DMeshes) {
		constexpr auto path = L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl";
		surface(path, settings.RenderTree3DInReflections);
		Defines compact{ { "DEPTH_COMPACTED", "1" }, { "DEPTH_ONLY", "1" } };
		programs.Queue(path, compact, "vs_5_0");
		programs.Queue(path, compact, "ps_5_0");
		compact.back().first = "DEPTH_NULL_VS";
		programs.Queue(path, compact, "vs_5_0");
	}
	if (settings.EnableTreeImpostors || settings.EnableTree3DMeshes || settings.EnableTestScene)
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CullInstances.cs.hlsl", cull, "cs_5_0");
	if (settings.EnableTree3DMeshes || settings.EnableStaticObjectLOD) {
		programs.Queue(L"Data\\Shaders\\StreamLOD\\FinalizeMesh3DArgs.cs.hlsl", {}, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CompactMeshTasks.cs.hlsl", {}, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CompactMeshChunks.cs.hlsl", {}, "cs_5_0");
	}
	const auto billboard = [&](const wchar_t* path) {
		programs.Queue(path, host(false, { { "VSHADER", "" } }), "vs_5_0");
		programs.Queue(path, host(false, { { "PSHADER", "" } }), "ps_5_0");
	};
	if (settings.EnableDistantLights)
		billboard(L"Data\\Shaders\\StreamLOD\\DistantLights.hlsl");
	if (settings.EnableDistantVfx)
		billboard(L"Data\\Shaders\\StreamLOD\\DistantVfx.hlsl");
	if (settings.EnableDistantGrassLOD) {
		Defines vs;
		streamlod::host::AppendHostShaderDefines(vs, false, false);
		programs.Queue(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", vs, "vs_5_0");
		for (const bool deferred : { true, false }) {
			if (!deferred && !reflections)
				continue;
			Defines grass;
			streamlod::host::AppendGrassShaderDefines(grass, deferred, reverseZ);
			programs.Queue(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", grass, "ps_5_0");
		}
		programs.Queue(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", {}, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", { { "CULL_CACHED_BLADES", "1" } }, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", {}, "vs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", {}, "ps_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", { { "CSHADER", "1" } }, "cs_5_0");
	}
}

void StreamLOD::SetupResources()
{
	SyncCacheDirectory();
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	RefreshGpuVramInfo(true);
	if (settings.QualityPreset == static_cast<uint32_t>(streamlod::QualityPreset::Auto) && !autoPresetApplied_) {
		ApplyQualityPreset(streamlod::QualityPreset::Auto);
	}

	PrepareShaders();
	renderParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<RenderParamsCB>(),
		"StreamLOD::RenderParamsCB");
	cellFadeCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<CellFadeCB>(),
		"StreamLOD::CellFadeCB");
	terrainCellFadeCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<CellFadeCB>(),
		"StreamLOD::TerrainCellFadeCB");
	tree3DDrawParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<streamlod::adapter::Tree3DDrawParamsCB>(),
		"StreamLOD::Tree3DDrawParamsCB");
	prepassPerFrameCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<streamlod::host::FallbackPerFrameCB>(),
		"StreamLOD::PrepassPerFrameCB");
	postDeferredPerFrameCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<streamlod::host::FallbackPerFrameCB>(),
		"StreamLOD::PostDeferredPerFrameCB");
	postDeferredRenderParamsCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<RenderParamsCB>(),
		"StreamLOD::PostDeferredRenderParamsCB");
	postDeferredCellFadeCB_ = std::make_unique<ConstantBuffer>(
		ConstantBufferDesc<CellFadeCB>(),
		"StreamLOD::PostDeferredCellFadeCB");

	treeCullPipeline_.SetupResources();
	testCullPipeline_.SetupResources();
	impostorBaker_.SetupResources(BuildBakerConfig());
	surfelBaker_.SetupResources(BuildSurfelConfig());
	tree3DManager_.SetupResources(BuildTree3DConfig());
	terrainManager_.SetupResources(BuildTerrainConfig());
	staticObjectManager_.SetupResources(BuildStaticObjectConfig());
	distantLightManager_.SetupResources();
	distantVfxManager_.SetupResources();
	distantGrassManager_.SetupResources();
	worldSceneProxy_.SetupResources();
	localHiZ_.SetupResources();

	const bool meshOk = CreateQuadAndTestMeshResources(device);
	const bool statesOk = CreatePipelineStates(device);
	(void)CreateVisibilityReadbackResources(device);
	resourcesReady_ = meshOk && statesOk;
	testSceneDirty_ = true;

	// Run one-time background LRU cache pruning on startup if a disk limit is configured.
	if (!startupCachePruneDone_ && settings.CacheMaxSizeGB > 0u) {
		startupCachePruneDone_ = true;
		const uint64_t capBytes = static_cast<uint64_t>(settings.CacheMaxSizeGB) * 1024ull * 1024ull * 1024ull;
		StartAsyncCachePrune(capBytes);
	}

	logger::info("[StreamLOD] SetupResources complete (ready={})", resourcesReady_);
}

void StreamLOD::Reset()
{
	if (pendingCacheDirectoryChange_)
		SyncCacheDirectory();

#if STREAMLOD_HOST_HAS_LINEAR_LIGHTING
	const bool curLinearLighting = streamlod::host::IsHostLinearLightingActive(globals::features::linearLighting);
	if (lastLinearLightingState_ >= 0 && (lastLinearLightingState_ != 0) != curLinearLighting) {
		logger::info("[StreamLOD] Linear Lighting active state changed ({} -> {}); clearing StreamLOD shader cache",
			lastLinearLightingState_ != 0, curLinearLighting);
		ClearShaderCache();
	}
	lastLinearLightingState_ = curLinearLighting ? 1 : 0;
#endif

	if (resourcesReady_)
		PrepareShaders();

	// HiZPyramid resizes automatically on resolution change.
	prepassCullValid_ = false;
	prepassStaticCullValid_ = false;
	prepassHasStatics_ = false;
	prepassDrawSurfels_ = false;
	postDeferredValidFrame_ = UINT32_MAX;
	postDeferredPerFrameValid_ = false;

	const bool prepassEnabled = (GetEffectiveDepthPrepassMode() > 0u);
	if (prepassEnabled && !prepassToggleWasEnabled_) {
		prepassDiagLogged_ = false;
		prepassGuardSkipLogged_ = false;
		prepassVisReadbackLogged_ = false;
	}
	prepassToggleWasEnabled_ = prepassEnabled;
	if (!prepassEnabled) {
		lastDepthPrepassActive_ = false;
		lastPrepassUsedFallbackPerFrame_ = false;
	}

	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0u;
	worldProxyExteriorActive_ =
		settings.Enabled && settings.EnableWorldSceneProxy && globals::state &&
		!globals::state->isMainMenuOpen && !globals::state->isLoadingMenuOpen &&
		!globals::state->isMapMenuOpen && !Util::IsInterior();
	if (!settings.Enabled || !globals::state || !globals::state->inWorld ||
		Util::IsInterior() || globals::state->isMapMenuOpen ||
		(lastDrawCountFrame_ != UINT32_MAX && (currentFrame - lastDrawCountFrame_) > 2u)) {
		lastFrameDrawCalls_ = 0u;
		lastTerrainDraws_ = 0u;
		lastStaticDraws_ = 0u;
		lastTree3DDraws_ = 0u;
		lastImpostorDraws_ = 0u;
		lastSurfelDraws_ = 0u;
		lastVfxDraws_ = 0u;
		lastLightDraws_ = 0u;
		lastGrassDraws_ = 0u;
	}

	TickAutotest();
}

void StreamLOD::ClearShaderCache()
{
	treeCullPipeline_.ClearShaderCache();
	testCullPipeline_.ClearShaderCache();
	impostorBaker_.ClearShaderCache();
	surfelBaker_.ClearShaderCache();
	tree3DManager_.ClearShaderCache();
	terrainManager_.ClearShaderCache();
	staticObjectManager_.ClearShaderCache();
	distantLightManager_.ClearShaderCache();
	distantVfxManager_.ClearShaderCache();
	distantGrassManager_.ClearShaderCache();
	localHiZ_.ClearShaderCache();

	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(testVS_);
	releasePtr(testPSDeferred_);
	releasePtr(testPSForward_);
	releasePtr(treeVS_);
	releasePtr(treePSDeferred_);
	releasePtr(treePSForward_);
	releasePtr(treePSDepth_);
	releasePtr(tree3DVS_);
	releasePtr(tree3DPSDeferred_);
	releasePtr(tree3DPSForward_);
	releasePtr(tree3DPSDepth_);
	releasePtr(surfelVS_);
	releasePtr(surfelPSDeferred_);
	releasePtr(surfelPSForward_);
	releasePtr(surfelPSDepth_);
	streamlod::host::ShaderPrograms().Clear();
	preparedPasses_ = {};
	if (resourcesReady_)
		PrepareShaders();
}

void StreamLOD::PostPostLoad()
{
	Hooks::Install();
}

void StreamLOD::DataLoaded()
{
	if (!loaded) {
		return;
	}
	SyncCacheDirectory();
	autotest_.dataLoaded = true;
	autotest_.dataLoadedTime = std::chrono::steady_clock::now();
	StartAsyncWorldDiscovery(false);
}

void StreamLOD::ReflectionsPrepass()
{
	// Reflections execute in RenderReflections() while reflection cubemap targets are bound.
}

void StreamLOD::StartAsyncWorldDiscovery(bool forceRescan)
{
	if (scanInProgress_.exchange(true)) {
		return;
	}

	// Capture exact active plugin list from Skyrim's live TESDataHandler on the main thread.
	const std::filesystem::path dataDir = "Data";
	const std::filesystem::path cacheDir = streamlod::host::GetStreamLODCacheDir();
	const std::filesystem::path rulesDir = cacheDir / "rules";
	const std::filesystem::path indexPath = cacheDir / "world_index.bin";
	std::vector<streamlod::PluginSlot> liveSlots = streamlod::host::ReadLiveLoadOrder(dataDir);

	{
		std::scoped_lock lk(worldDataMutex_);
		scanStatus_ = std::format("Scanning {} active plugins in background...", liveSlots.size());
	}

	if (scanThread_.joinable()) {
		scanThread_.join();
	}

	scanThread_ = std::jthread([this, dataDir, rulesDir, indexPath, slots = std::move(liveSlots), forceRescan](std::stop_token) {
		const auto t0 = std::chrono::steady_clock::now();
		auto bundle = std::make_shared<WorldDataBundle>();

		try {
			// Load built-in defaults + optional user/mod JSON rule overrides (`StreamLOD/rules/*.json`).
			auto ruleCatalog = std::make_shared<streamlod::RuleCatalog>();
			ruleCatalog->AddBuiltInDefaults();
			const streamlod::RuleLoadStats ruleStats = ruleCatalog->LoadDirectory(rulesDir);
			const streamlod::ContentHash rulesHash = ruleCatalog->ComputeFingerprint();

			const auto stamps = streamlod::PluginScanner::CollectPluginStamps(slots);
			const streamlod::ContentHash loadOrderHash = streamlod::ComputeLoadOrderFingerprint(stamps);
			streamlod::ContentHasher combinedHasher;
			combinedHasher.Update(std::span<const std::uint8_t>(loadOrderHash.bytes));
			combinedHasher.Update(std::span<const std::uint8_t>(rulesHash.bytes));
			const streamlod::ContentHash liveFingerprint = combinedHasher.Finalize();

			bool loadedFromCache = false;
			if (!forceRescan) {
				if (auto cached = streamlod::WorldIndex::LoadFromFile(indexPath)) {
					if (cached->loadOrderFingerprint == liveFingerprint) {
						bundle->index = std::move(*cached);
						loadedFromCache = true;
					}
				}
			}

			if (!loadedFromCache) {
				streamlod::PluginScanner scanner;
				streamlod::PluginScanOptions opts{};
				opts.scanTrees = true;
				opts.scanStatics = true;
				opts.scanDoors = true;
				opts.scanLights = true;
				opts.scanVfx = true;
				opts.scanLandscape = true;
				opts.scanGrass = true;
				opts.rules = ruleCatalog.get();
				auto scan = scanner.ScanLoadOrder(dataDir, slots, opts);
				if (scan.ok) {
					bundle->index = std::move(scan.index);
					bundle->index.loadOrderFingerprint = liveFingerprint;
					(void)bundle->index.SaveToFile(indexPath);
				}
			}

			std::vector<std::string> pluginNames;
			pluginNames.reserve(slots.size());
			for (const auto& s : slots) {
				pluginNames.push_back(s.name);
			}

			auto vfs = std::make_shared<streamlod::VirtualFileSystem>();
			const std::uint32_t bsasMounted = vfs->AutoMountDataDirectory(dataDir, pluginNames);
			auto pbrCatalog = std::make_shared<streamlod::TruePbrCatalog>(
				streamlod::TruePbrCatalog::LoadFromVfs(*vfs));
			auto bosCatalog = std::make_shared<streamlod::BosSwapCatalog>(
				streamlod::BosSwapCatalog::LoadFromVfs(*vfs, slots));
			auto seasonCatalog = std::make_shared<streamlod::SeasonSwapCatalog>(
				streamlod::SeasonSwapCatalog::LoadFromVfs(*vfs, slots));
			bundle->staticModels = streamlod::adapter::ClassifyStaticModels(bundle->index.models, bundle->index.staticExtras);

			const auto t1 = std::chrono::steady_clock::now();
			bundle->vfs = std::move(vfs);
			bundle->pbrCatalog = std::move(pbrCatalog);
			bundle->bosCatalog = std::move(bosCatalog);
			bundle->ruleCatalog = std::move(ruleCatalog);
			bundle->seasonCatalog = std::move(seasonCatalog);
			bundle->loadedFromCache = loadedFromCache;
			bundle->pluginsScanned = static_cast<uint32_t>(slots.size());
			bundle->bsasMounted = bsasMounted;
			bundle->pbrRulesLoaded = static_cast<uint32_t>(bundle->pbrCatalog->RuleCount());
			bundle->bosFilesParsed = static_cast<uint32_t>(bundle->bosCatalog->FilesParsed());
			bundle->bosRulesLoaded = static_cast<uint32_t>(bundle->bosCatalog->RuleCount());
			bundle->customRuleFiles = ruleStats.filesLoaded;
			bundle->customRulesLoaded = ruleStats.rulesLoaded;
			bundle->seasonRuleFiles = static_cast<uint32_t>(bundle->seasonCatalog->FilesParsed());
			bundle->seasonRulesLoaded = static_cast<uint32_t>(bundle->seasonCatalog->RuleCount());
			bundle->seasonStats = bundle->seasonCatalog->ComputeStats();
			bundle->seasonConfigFound = bundle->seasonCatalog->Config().configFound;
			bundle->seasonConfigType = bundle->seasonCatalog->Config().seasonType;
			bundle->seasonHasSnowPlugin = bundle->seasonCatalog->HasSnowOverSkyrimPlugin();
			bundle->loadMilliseconds = std::chrono::duration<double, std::milli>(t1 - t0).count();

			// Release the old index outside the render thread's snapshot lock.
			std::shared_ptr<WorldDataBundle> previous;
			{
				std::scoped_lock lk(worldDataMutex_);
				previous = std::move(worldData_);
				worldData_ = bundle;
				worldDataChanged_ = true;
				scanStatus_ = std::format("Ready ({} worldspaces, {} models, {} GRAS)",
					bundle->index.worldspaces.size(),
					bundle->index.models.size(),
					bundle->index.grassForms.size());
			}
			previous.reset();

			logger::info(
				"[StreamLOD] World discovery complete ({}, {:.1f} ms): {} plugins, {} BSAs, {} PBR rules, {} BOS files ({} rules), {} JSON rules, {} Season files ({} rules), {} worldspaces, {} models, {} GRAS",
				loadedFromCache ? "warm world_index.bin hit" : "fresh TES4 scan",
				bundle->loadMilliseconds,
				bundle->pluginsScanned,
				bundle->bsasMounted,
				bundle->pbrRulesLoaded,
				bundle->bosFilesParsed,
				bundle->bosRulesLoaded,
				bundle->customRulesLoaded,
				bundle->seasonRuleFiles,
				bundle->seasonRulesLoaded,
				bundle->index.worldspaces.size(),
				bundle->index.models.size(),
				bundle->index.grassForms.size());
		} catch (const std::exception& ex) {
			std::scoped_lock lk(worldDataMutex_);
			scanStatus_ = std::string("Scan failed: ") + ex.what();
			logger::error("[StreamLOD] Background world discovery failed: {}", ex.what());
		}

		scanInProgress_.store(false, std::memory_order_release);
	});
}

streamlod::Season StreamLOD::ComputeDesiredSeason(const streamlod::SeasonConfig* seasonCfg) const noexcept
{
	if (!settings.EnableSeasonsOfSkyrim) {
		return streamlod::Season::Default;
	}
	if (settings.SeasonOverride >= 1u && settings.SeasonOverride <= 4u) {
		return static_cast<streamlod::Season>(settings.SeasonOverride);
	}
	const int month = streamlod::host::QuerySkyrimCalendarMonth();
	const streamlod::SeasonConfig& cfg = seasonCfg ? *seasonCfg : cachedSeasonConfig_;
	return cfg.ResolveAutoSeason(month);
}

void StreamLOD::SyncTerrainShadowsAndGrassAfterAtlasReady(ID3D11Device* device)
{
	if (!device || !terrainManager_.IsAtlasReady()) {
		return;
	}
	const uint64_t gen = terrainManager_.GetAtlasUploadGeneration();
	if (gen == 0u) {
		return;
	}

	// 1. Milestone 6 — Live M2 Heightmap -> TerrainShadows feed (zero offline heightmaps!)
	if (settings.EnableLiveTerrainShadowsFeed && gen != terrainShadowsFedAtlasGen_) {
		terrainShadowsFedAtlasGen_ = gen;
		if (ID3D11Texture2D* tsTex = terrainManager_.GetTerrainShadowsHeightmap()) {
			const auto& meta = terrainManager_.GetAtlasMeta();
			std::string landEdid = streamlod::host::GetLandWorldspaceEditorId();
			if (landEdid.empty()) {
				landEdid = !activeLandWorldspaceEdid_.empty() ? activeLandWorldspaceEdid_ : activeWorldspaceName_;
			}
			const float minX = meta.WorldOriginX();
			const float minY = meta.WorldOriginY();
			const float maxX = minX + meta.WorldExtentX();
			const float maxY = minY + meta.WorldExtentY();
			terrainShadowsLiveActive_ = streamlod::host::FeedTerrainShadowsLiveHeightmap(
				landEdid,
				tsTex,
				minX,
				minY,
				maxX,
				maxY,
				meta.minHeight,
				meta.maxHeight,
				settings.PreferLiveTerrainShadowsOverDisk);
		}
	}

	if (!settings.EnableDistantGrassLOD || !grassContext_ || !grassSource_ || !grassSource_->vfs ||
		cacheClearInProgress_.load(std::memory_order_acquire))
		return;

	if (gen != grassInitializedAtlasGen_ || activeSeason_ != grassInitializedSeason_) {
		grassInitializedAtlasGen_ = gen;
		grassInitializedSeason_ = activeSeason_;
		grassConfigDirty_ = true;
		const auto& meta = terrainManager_.GetAtlasMeta();
		streamlod::adapter::DistantGrassWorldInput gi{};
		gi.context = grassContext_.get();
		gi.cardResolution = settings.DistantGrassCardResolution;
		gi.pbrCatalog = grassSource_->pbrCatalog;
		gi.atlasMinX = meta.WorldOriginX();
		gi.atlasMinY = meta.WorldOriginY();
		gi.atlasExtentX = meta.WorldExtentX();
		gi.atlasExtentY = meta.WorldExtentY();
		gi.species.reserve(grassContext_->species.size());
		for (const auto& gf : grassContext_->species) {
			if (gi.species.size() >= 0xFFFFu)
				break;
			streamlod::adapter::GrassSpeciesDesc desc{};
			desc.formId = gf.formId;
			desc.modelPath = gf.modelPath;
			desc.density = static_cast<float>(gf.density);
			desc.minSlopeDeg = static_cast<float>(gf.minSlope);
			desc.maxSlopeDeg = static_cast<float>(gf.maxSlope);
			desc.uniformScaling = gf.UniformScaling();
			desc.fitToSlope = gf.FitToSlope();
			desc.underwater = gf.IsUnderwater();
			gi.species.push_back(std::move(desc));
		}

		gi.terrainLayers.resize(meta.materials.size());
		for (size_t mi = 0; mi < meta.materials.size(); ++mi) {
			const auto it = grassContext_->materials.find(meta.materials[mi].landTextureFormId);
			if (it == grassContext_->materials.end())
				continue;
			auto& link = gi.terrainLayers[mi];
			link.isRoadOrExclusion = it->second.excluded;
			size_t slot = 0;
			for (const auto idx : it->second.species) {
				if (slot == link.speciesIndices.size())
					break;
				if (idx >= gi.species.size() || gi.species[idx].underwater)
					continue;
				link.speciesIndices[slot] = static_cast<uint16_t>(idx);
				link.speciesWeights[slot++] = gi.species[idx].density;
			}
		}
		if (!distantGrassManager_.BeginWorldspace(device, grassSource_->vfs, activeWorldspaceId_, gi))
			return;
	}
	if (grassBatch_ && !grassBatch_->running.load(std::memory_order_acquire)) {
		if (grassBatch_->retired) {
			grassBatch_.reset();
		} else if (!grassBatch_->refreshed) {
			distantGrassManager_.RetryMissingCells();
			grassBatch_->refreshed = true;
		}
	}
	if (grassConfigDirty_ && distantGrassManager_.IsReady())
		ConfigureGrassLoader();
}

void StreamLOD::ConfigureGrassLoader()
{
	const auto context = grassContext_;
	const auto vfs = grassSource_->vfs;
	const streamlod::GrassGenOptions options{ settings.DistantGrassDensity };
	const auto directory = streamlod::GrassCacheGenerator::CacheDirectory(
		streamlod::host::GetStreamLODCacheDir() / "DDC", *context, options);
	std::shared_ptr<const streamlod::WorldspaceSection> child;
	streamlod::Vec3 parentOffset{};
	if (context->landEditorId != context->editorId &&
		grassSource_->index.ResolveParentWorldspace(activeWorldspaceId_, parentOffset)) {
		child = { grassSource_, grassSource_->index.FindWorldspace(activeWorldspaceId_) };
	}
	std::unordered_map<streamlod::FormId, uint16_t> forms;
	std::unordered_map<std::string, uint16_t> paths;
	for (size_t idx = 0; idx < context->species.size() && idx < 0xFFFFu; ++idx) {
		const auto& gf = context->species[idx];
		forms.emplace(gf.formId, static_cast<uint16_t>(idx));
		paths.emplace(streamlod::NormalizeVfsPath(gf.modelPath), static_cast<uint16_t>(idx));
	}

	// Only immutable, lifetime-owned data crosses to the cell worker. The
	// preference controls the external tier independently of built-in caching.
	distantGrassManager_.SetCellLoader([context, vfs, directory, options, child, parentOffset, access = grassAccess_,
										   prefer = settings.PreferGrassCacheCgid, generate = settings.AutoGenerateGrassCache,
										   forms = std::move(forms), paths = std::move(paths)](
										   int32_t cx, int32_t cy, std::vector<streamlod::adapter::CachedGrassBlade>& out) {
		std::shared_lock lock(access->disk);
		if (access->retired.load())
			return false;
		std::optional<streamlod::CachedCellGrass> data;
		streamlod::Vec3 offset{};
		if (prefer) {
			data = streamlod::GrassCacheReader::LoadCellFromVfs(*vfs, context->editorId, cx, cy, context->season);
			if (!data && child && !child->FindLandCell({ cx, cy })) {
				// Match BuildCompositedWorldspace's whole-cell LAND translation.
				const auto dx = static_cast<int32_t>(std::lround(parentOffset.x * streamlod::kInvCellSize));
				const auto dy = static_cast<int32_t>(std::lround(parentOffset.y * streamlod::kInvCellSize));
				data = streamlod::GrassCacheReader::LoadCellFromVfs(*vfs, context->landEditorId, cx + dx, cy + dy, context->season);
				if (data)
					offset = { static_cast<float>(dx) * streamlod::kCellSize, static_cast<float>(dy) * streamlod::kCellSize, parentOffset.z };
			}
			if (data)
				++access->ngioHits;
		}
		if (!data) {
			const auto path = directory / streamlod::GrassCacheReader::BuildCgidFilename(context->editorId, cx, cy, context->season);
			data = streamlod::GrassCacheReader::LoadCellFromFile(path);
			if (data) {
				++access->ddcHits;
			} else if (generate) {
				data = streamlod::GrassCacheGenerator::GenerateCell(*context, { cx, cy }, options);
				if (data) {
					++access->generated;
					if (!streamlod::GrassCacheGenerator::SaveAtomic(path, *data))
						++access->writeFailures;
				}
			}
		}
		if (!data)
			return false;
		out.reserve(data->TotalInstanceCount());
		for (const auto& shape : data->shapes) {
			const auto form = forms.find(shape.grassFormId);
			const auto path = paths.find(shape.nifPath);
			if (form == forms.end() && path == paths.end())
				continue;
			// A load-order change can remap FormIDs while the NIF path remains stable.
			const auto idx = form != forms.end() && (path == paths.end() || context->species[form->second].modelPath == shape.nifPath) ?
			                     form->second :
			                     path->second;
			for (const auto& group : shape.groups) {
				for (const auto& inst : group.instances) {
					const auto pos = inst.position - offset;
					out.push_back({ pos.x, pos.y, pos.z, inst.scale, inst.yawRad,
						inst.brightness, inst.normal.x, inst.normal.y, inst.normal.z, idx, 0u });
				}
			}
		}
		// Empty generated cells are authoritative. Unknown external species
		// instead leave procedural scatter enabled.
		return !out.empty() || data->TotalInstanceCount() == 0;
	});
	grassConfigDirty_ = false;
}

void StreamLOD::RetireGrassBatch()
{
	// Keep the busy state until the old worker finishes its current cell.
	// Assigning a new jthread during that interval would join on the UI thread.
	grassBatchWorker_.request_stop();
	if (grassBatch_)
		grassBatch_->retired = true;
}

void StreamLOD::StartGrassBatch(bool exportFiles)
{
	if (!grassContext_ || cacheClearInProgress_.load() || (grassBatch_ && grassBatch_->running.load()))
		return;
	const streamlod::GrassGenOptions options{ settings.DistantGrassDensity };
	const auto directory = streamlod::GrassCacheGenerator::CacheDirectory(
		streamlod::host::GetStreamLODCacheDir() / "DDC", *grassContext_, options);
	const auto destination = exportFiles ? std::filesystem::path("Data") / "Grass" : std::filesystem::path{};
	grassBatch_ = std::make_shared<GrassBatch>();
	grassBatch_->total = grassContext_->cells.size();
	grassBatchWorker_ = std::jthread([context = grassContext_, access = grassAccess_, batch = grassBatch_,
										 options, directory, destination](std::stop_token stop) {
		try {
			std::shared_lock lock(access->disk);
			if (!access->retired.load())
				streamlod::GrassCacheGenerator::GenerateWorldspace(*context, options, directory, destination, batch->progress, stop);
		} catch (const std::exception& ex) {
			++batch->progress.failed;
			logger::warn("[StreamLOD] Grass cache generation interrupted: {}", ex.what());
		}
		batch->running.store(false, std::memory_order_release);
	});
}

StreamLOD::TreePlacements StreamLOD::PrepareTrees(const streamlod::WorldIndex& index,
	const streamlod::WorldspaceSection& world, const streamlod::BosWorldspaceEvaluator& bosEval,
	streamlod::adapter::SeasonalModels& seasonalModels)
{
	TreePlacements result;
	auto& instances = result.instances;
	auto& modelPlacementCounts = result.counts;
	auto& activeModelIndices = result.indices;
	if (!world.placements.empty()) {
		instances.reserve(world.placements.size());
		for (const streamlod::WorldPlacement& rawPl : world.placements) {
			streamlod::WorldPlacement pl = rawPl;
			if ((pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::Deleted)) != 0u) {
				continue;
			}
			if (streamlod::IsParkedOutOfWorldPlacement(world, pl.position)) {
				continue;
			}
			if (!bosEval.Empty() && pl.modelIndex < index.models.size()) {
				const streamlod::FormId origBaseId = index.models[pl.modelIndex].baseFormId;
				if (bosEval.Apply(pl, origBaseId, &result.bos) == streamlod::BosPlacementOutcome::Removed) {
					continue;
				}
			}
			const auto target = seasonalModels.Resolve(pl.modelIndex);
			if (!target) {
				++result.removed;
				continue;
			}
			if (*target != pl.modelIndex) {
				pl.modelIndex = *target;
				++result.swapped;
			}
			if ((pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::Deleted)) != 0u) {
				continue;
			}
			const bool initDisabled =
				(pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::InitiallyDisabled)) != 0u;
			const bool isPersistent =
				(pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::Persistent)) != 0u;
			if (initDisabled && pl.enableParentFormId == streamlod::kInvalidFormId && !isPersistent) {
				continue;
			}

			const uint32_t instIdx = static_cast<uint32_t>(instances.size());

			streamlod::GpuInstanceData gpu{};
			gpu.posX = pl.position.x;
			gpu.posY = pl.position.y;
			gpu.posZ = pl.position.z;
			gpu.scale = pl.scale;
			// Skyrim's NiMatrix3::SetEulerAnglesXYZ applies clockwise Z rotation; negate for standard CCW RotateZ.
			gpu.rotZ = -pl.rotation.z;
			gpu.boundRadius = 256.0f;
			gpu.modelIndex = pl.modelIndex;
			gpu.flags = streamlod::InstanceFlags::Active | streamlod::InstanceFlags::IsTreeImpostor;
			if (pl.enableParentFormId != streamlod::kInvalidFormId || (isPersistent && initDisabled)) {
				gpu.flags |= streamlod::InstanceFlags::HasEnableParent;
				EnableParentLink link{};
				link.instanceIndex = instIdx;
				link.refFormId = pl.refFormId;
				link.enableParentFormId = pl.enableParentFormId;
				link.opposite =
					(pl.flags & static_cast<uint16_t>(streamlod::PlacementFlags::EnableParentOpposite)) != 0u;
				link.initiallyDisabled = initDisabled;
				result.links.push_back(link);
			}
			gpu.colorR = 1.0f;
			gpu.colorG = 1.0f;
			gpu.colorB = 1.0f;
			gpu.fadeParam = 1.0f;
			instances.push_back(gpu);

			auto [countIt, inserted] = modelPlacementCounts.emplace(pl.modelIndex, 1u);
			if (inserted) {
				activeModelIndices.push_back(pl.modelIndex);
			} else {
				++countIt->second;
			}
		}
	}

	if (!instances.empty()) {
		// Prioritize the most common trees in the worldspace so major forests stream in first
		// and can never be starved if a heavily modded worldspace exceeds MaxImpostorSlices.
		std::sort(activeModelIndices.begin(), activeModelIndices.end(), [&](uint32_t a, uint32_t b) {
			const uint32_t ca = modelPlacementCounts.at(a);
			const uint32_t cb = modelPlacementCounts.at(b);
			if (ca != cb)
				return ca > cb;
			return a < b;
		});
	}
	return result;
}

streamlod::BosWorldspaceEvaluator StreamLOD::BuildBosEvaluator(
	const WorldDataBundle& bundle, streamlod::WorldspaceId id, std::string_view land)
{
	if (!settings.EnableBosSwaps || !bundle.bosCatalog || !bundle.bosCatalog->RuleCount())
		return {};
	// Resolving EditorIDs touches game forms. Only the evaluator and
	// immutable index can cross to the preparation worker.
	if (resolvedBosSource_ != bundle.bosCatalog.get()) {
		const auto edids = bundle.bosCatalog->CollectReferencedEditorIds();
		resolvedBosEditorIds_ = streamlod::host::ResolveBosEditorIds(edids);
		resolvedBosSource_ = bundle.bosCatalog.get();
	}
	return bundle.bosCatalog->BuildWorldspaceEvaluator(id, land, resolvedBosEditorIds_, bundle.index.models);
}

bool StreamLOD::PrepareScene(const std::shared_ptr<WorldDataBundle>& bundle,
	streamlod::WorldspaceId id, streamlod::Season season, std::shared_ptr<PreparedScene>& ready)
{
	// Keep drawing the existing scene while preparing its replacement.
	// Never defer switching to a different world, or hold a pointer to a
	// temporary parent-composited section. Both use direct activation.
	const auto* ws = bundle->index.FindWorldspace(id);
	constexpr std::size_t minPlacementsForWorker = 8192;
	const bool stage = id == activeWorldspaceId_ && bundle->vfs && ws &&
	                   ws->staticPlacements.size() >= minPlacementsForWorker &&
	                   !(settings.EnableChildWorldspaceParentLOD && bundle->index.NeedsParentCompositing(id));
	const auto config = BuildStaticObjectConfig();
	const SceneBuildKey key{ bundle, id, season, config.minStaticSpan, config.preferAuthoredLodMesh,
		settings.EnableBosSwaps, settings.EnableRulesEngine, settings.EnableSeasonsOfSkyrim };

	try {
		if (sceneBuild_) {
			if (sceneBuild_->result.wait_for(std::chrono::seconds(0)) != std::future_status::ready)
				return !stage;
			// Move out first. Neither an exception nor a rescan can leave
			// an invalid future or let outdated data replace the live scene.
			auto completed = std::move(*sceneBuild_);
			sceneBuild_.reset();
			auto world = completed.result.get();
			if (stage && completed.key == key) {
				ready = std::move(world);
				return true;
			}
		}
		if (!stage)
			return true;

		auto bos = BuildBosEvaluator(*bundle, id, ws->editorId);
		auto named = staticObjectManager_.NamedLodsFor(*bundle->vfs, config);
		auto result = std::async(std::launch::async, [key, config, ws, bos = std::move(bos), named = std::move(named)] {
			const auto& source = *key.bundle;
			streamlod::adapter::SeasonalModels models(source.index.models,
				key.seasons ? source.seasonCatalog.get() : nullptr, key.season, ws->editorId);
			auto scene = std::make_shared<PreparedScene>();
			scene->trees = PrepareTrees(source.index, *ws, bos, models);
			scene->statics = streamlod::adapter::GpuStaticObjectManager::PrepareWorldspace(
				source.index, *ws, source.staticModels, config, models,
				bos.Empty() ? nullptr : &bos, key.rules ? source.ruleCatalog.get() : nullptr, named);
			scene->grass = std::make_shared<streamlod::GrassCacheWorldContext>(streamlod::GrassCacheGenerator::BuildContext(
				source.index, std::shared_ptr<const streamlod::WorldspaceSection>(key.bundle, ws),
				key.season, key.seasons ? source.seasonCatalog.get() : nullptr));
			scene->proxy = streamlod::adapter::WorldSceneProxy::BuildIndex(source.index, *ws, scene->trees.instances);
			return scene;
		});
		sceneBuild_.emplace(SceneBuild{ key, std::move(result) });
		return false;
	} catch (const std::exception& ex) {
		logger::warn("[StreamLOD] Preparing scene on the render thread after worker failure: {}", ex.what());
		return true;
	}
}

void StreamLOD::PollWorldDataAndActivateWorldspace(ID3D11Device* device, ID3D11DeviceContext* ctx)
{
	const streamlod::WorldspaceId currentWs = streamlod::host::GetActiveWorldspaceId();
	// Traveling away during a rebuild can leave a finished scene with no
	// consumer. Retire it only when destruction cannot wait on a worker.
	if (sceneBuild_ && currentWs != sceneBuild_->key.id &&
		sceneBuild_->result.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
		sceneBuild_.reset();
	if (currentWs == streamlod::kInvalidFormId) {
		return;
	}
	std::shared_ptr<WorldDataBundle> bundle;
	{
		std::scoped_lock lk(worldDataMutex_);
		bundle = worldData_;
		// Only the render thread owns the active world. Keep this snapshot
		// through activation, even when a rescan completes in the meantime.
		if (worldDataChanged_) {
			cachedSeasonConfigSource_ = nullptr;
			resolvedBosSource_ = nullptr;
			worldspaceDirty_ = true;
			worldDataChanged_ = false;
		}
	}
	if (bundle && bundle->seasonCatalog &&
		cachedSeasonConfigSource_ != bundle->seasonCatalog.get()) {
		cachedSeasonConfig_ = bundle->seasonCatalog->Config();
		cachedSeasonConfigSource_ = bundle->seasonCatalog.get();
	}

	if (!settings.EnableDistantGrassLOD && (grassInitializedAtlasGen_ || distantGrassManager_.IsReady())) {
		RetireGrassBatch();
		distantGrassManager_.EndWorldspace();
		grassInitializedAtlasGen_ = 0;
	}
	const streamlod::Season desiredSeason = ComputeDesiredSeason();
	if (currentWs == activeWorldspaceId_ && desiredSeason != activeSeason_) {
		const bool hasSeasonEffect =
			bundle && bundle->seasonCatalog &&
			(bundle->seasonCatalog->RuleCount() > 0u ||
				bundle->seasonCatalog->HasSnowOverSkyrimPlugin());
		if (hasSeasonEffect) {
			worldspaceDirty_ = true;
		} else {
			activeSeason_ = desiredSeason;
			// NGIO seasonal filenames change even without any form swaps.
			if (grassContext_ && grassSource_) {
				RetireGrassBatch();
				grassContext_ = std::make_shared<streamlod::GrassCacheWorldContext>(streamlod::GrassCacheGenerator::BuildContext(
					grassSource_->index, grassContext_->world, activeSeason_, nullptr, activeLandWorldspaceEdid_));
			}
		}
	}
	if (cacheClearInProgress_.load(std::memory_order_acquire)) {
		// Hold subsystem restarts while async disk cache deletion is running so no worker races on DDC files.
		return;
	}
	if (const uint32_t mask = pendingPostClearRebuildMask_.exchange(0u, std::memory_order_acq_rel); mask != 0u) {
		if ((mask & (1u << 0)) != 0u) {
			StartAsyncWorldDiscovery(true);
		}
		if ((mask & (1u << 1)) != 0u) {
			bakerConfigDirty_ = true;
		}
		if ((mask & (1u << 2)) != 0u) {
			tree3DConfigDirty_ = true;
		}
		if ((mask & (1u << 3)) != 0u) {
			terrainConfigDirty_ = true;
			terrainShadowsFedAtlasGen_ = 0u;
		}
		if ((mask & (1u << 4)) != 0u) {
			staticConfigDirty_ = true;
		}
		if ((mask & (1u << 5)) != 0u) {
			surfelConfigDirty_ = true;
		}
	}

	if (currentWs == activeWorldspaceId_ &&
		!worldspaceDirty_ &&
		!bakerConfigDirty_ &&
		!surfelConfigDirty_ &&
		!tree3DConfigDirty_ &&
		!terrainConfigDirty_ &&
		!staticConfigDirty_) {
		return;
	}

	if (!bundle) {
		return;
	}

	// Fast paths: if only individual subsystem configs changed in the same worldspace, restart
	// only those subsystems without reallocating or reloading unaffected GPU pools.
	if (currentWs == activeWorldspaceId_ && !worldspaceDirty_) {
		if (bakerConfigDirty_) {
			bakerConfigDirty_ = false;
			if (!activeModelIndices_.empty() && !IsSurfelModeActive()) {
				(void)impostorBaker_.BeginWorldspaceModels(
					device,
					bundle->vfs,
					bundle->pbrCatalog,
					bundle->index.models,
					activeModelIndices_,
					BuildBakerConfig());
			}
		}
		if (surfelConfigDirty_) {
			surfelConfigDirty_ = false;
			if (!activeModelIndices_.empty() && IsSurfelModeActive()) {
				(void)surfelBaker_.BeginWorldspaceModels(
					device,
					bundle->vfs,
					bundle->pbrCatalog,
					bundle->index.models,
					activeModelIndices_,
					BuildSurfelConfig());
			}
		}
		if (tree3DConfigDirty_) {
			tree3DConfigDirty_ = false;
			if (!activeModelIndices_.empty()) {
				(void)tree3DManager_.BeginWorldspaceModels(
					device,
					bundle->vfs,
					bundle->pbrCatalog,
					bundle->index.models,
					activeModelIndices_,
					activeModelPlacementCounts_,
					BuildTree3DConfig(),
					activeTreeInstances_);
			}
		}
		if (terrainConfigDirty_) {
			terrainConfigDirty_ = false;
			terrainShadowsFedAtlasGen_ = 0u;
			grassInitializedAtlasGen_ = 0u;
			auto indexRef = std::shared_ptr<const streamlod::WorldIndex>(bundle, &bundle->index);
			(void)terrainManager_.BeginWorldspace(
				device,
				indexRef,
				activeWorldspaceId_,
				bundle->vfs,
				bundle->pbrCatalog,
				BuildTerrainConfig(),
				settings.EnableChildWorldspaceParentLOD,
				settings.EnableSeasonsOfSkyrim ? bundle->seasonCatalog : nullptr,
				activeSeason_,
				activeLandWorldspaceEdid_);
		}
		if (staticConfigDirty_) {
			staticConfigDirty_ = false;
			staticLodSuppressionReady_ = false;
			activeStaticBosStats_ = {};
			std::optional<streamlod::WorldspaceSection> compOpt;
			const streamlod::WorldspaceSection* wsPtr = bundle->index.FindWorldspace(activeWorldspaceId_);
			if (settings.EnableChildWorldspaceParentLOD && bundle->index.NeedsParentCompositing(activeWorldspaceId_)) {
				compOpt = bundle->index.BuildCompositedWorldspace(activeWorldspaceId_);
				if (compOpt)
					wsPtr = &*compOpt;
			}
			const auto bosEval = BuildBosEvaluator(*bundle, activeWorldspaceId_, activeLandWorldspaceEdid_);
			const std::string_view seasonWs = activeLandWorldspaceEdid_.empty() && wsPtr ?
			                                      std::string_view(wsPtr->editorId) :
			                                      std::string_view(activeLandWorldspaceEdid_);
			streamlod::adapter::SeasonalModels seasonalModels(bundle->index.models,
				settings.EnableSeasonsOfSkyrim ? bundle->seasonCatalog.get() : nullptr, activeSeason_, seasonWs);
			(void)staticObjectManager_.BeginWorldspace(
				device,
				bundle->vfs,
				bundle->pbrCatalog,
				bundle->index,
				bundle->staticModels,
				activeWorldspaceId_,
				BuildStaticObjectConfig(),
				seasonalModels,
				bosEval.Empty() ? nullptr : &bosEval,
				&activeStaticBosStats_,
				settings.EnableRulesEngine ? bundle->ruleCatalog : nullptr,
				wsPtr);
		}
		return;
	}

	std::shared_ptr<PreparedScene> prepared;
	if (!PrepareScene(bundle, currentWs, desiredSeason, prepared))
		return;

	worldspaceDirty_ = false;
	bakerConfigDirty_ = false;
	surfelConfigDirty_ = false;
	tree3DConfigDirty_ = false;
	terrainConfigDirty_ = false;
	staticConfigDirty_ = false;
	ActivateWorldspace(device, ctx, currentWs, bundle, desiredSeason, std::move(prepared));
}

void StreamLOD::ActivateWorldspace(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	streamlod::WorldspaceId worldspaceId,
	const std::shared_ptr<WorldDataBundle>& bundle,
	streamlod::Season season,
	std::shared_ptr<PreparedScene> prepared)
{
	FrameTrace::CpuStages timings;
	if (!bundle || !device || !ctx) {
		return;
	}

	RetireGrassBatch();
	grassContext_.reset();
	grassSource_.reset();
	distantGrassManager_.EndWorldspace();
	grassInitializedAtlasGen_ = 0;
	activeWorldspaceId_ = worldspaceId;
	activeWorldspaceName_.clear();
	activeModelIndices_.clear();
	activeModelPlacementCounts_.clear();
	activeTreeInstances_.clear();
	enableParentLinks_.clear();
	visibilityBitsCPU_.clear();
	visibilityBitsBuf_.reset();
	activeBosStats_ = {};
	activeStaticBosStats_ = {};
	staticLodSuppressionReady_ = false;
	cellAttachStates_.clear();
	cellDetachTimes_.clear();
	cellAttachInitialized_ = false;
	prepassAttemptedFrame_ = UINT32_MAX;
	prepassDepthFrame_ = UINT32_MAX;
	prepassCullFrame_ = UINT32_MAX;
	prepassCullValid_ = false;
	prepassStaticCullValid_ = false;
	prepassHasStatics_ = false;
	prepassDrawSurfels_ = false;
	worldSceneProxy_.ResetWorldspace();
	lastDepthPrepassActive_ = false;
	lastPrepassUsedFallbackPerFrame_ = false;
	lastVisReadbackValid_ = false;
	lastVisible3D_ = 0u;
	lastVisibleImpostors_ = 0u;
	for (auto& slot : visReadbackSlots_) {
		slot.pending = false;
	}

	const streamlod::WorldspaceSection* rawWs = bundle->index.FindWorldspace(worldspaceId);
	if (!rawWs) {
		logger::info("[StreamLOD] Worldspace 0x{:08X} not found in WorldIndex", worldspaceId);
		return;
	}

	// M6: Child-worldspace parent-LOD compositing (inside Solitude, Whiterun, Windhelm, Riften, modded walled cities!)
	activeWorldspaceCompositedParent_ = false;
	activeLandWorldspaceEdid_ = rawWs->editorId;
	std::shared_ptr<const streamlod::WorldspaceSection> grassWorld(bundle, rawWs);
	const streamlod::WorldspaceSection* ws = rawWs;
	if (settings.EnableChildWorldspaceParentLOD && bundle->index.NeedsParentCompositing(worldspaceId)) {
		if (auto composite = bundle->index.BuildCompositedWorldspace(worldspaceId)) {
			grassWorld = std::make_shared<const streamlod::WorldspaceSection>(std::move(*composite));
			ws = grassWorld.get();
			activeWorldspaceCompositedParent_ = true;
			streamlod::Vec3 parentOff{};
			if (const auto* parentWs = bundle->index.ResolveParentWorldspace(worldspaceId, parentOff)) {
				activeLandWorldspaceEdid_ = parentWs->editorId;
			}
		}
	}

	activeWorldspaceName_ = rawWs->editorId;
	if (bundle->seasonCatalog) {
		cachedSeasonConfig_ = bundle->seasonCatalog->Config();
		cachedSeasonConfigSource_ = bundle->seasonCatalog.get();
	}
	activeSeason_ = season;
	terrainShadowsFedAtlasGen_ = 0u;
	grassInitializedAtlasGen_ = 0u;
	terrainShadowsLiveActive_ = false;
	streamlod::host::ClearTerrainShadowsLiveHeightmap();

	const auto bosEval = BuildBosEvaluator(*bundle, worldspaceId, activeLandWorldspaceEdid_);

	// Direct activation shares this resolver across all placement types.
	// A prepared scene has already resolved trees and statics together.
	streamlod::adapter::SeasonalModels seasonalModels(bundle->index.models,
		settings.EnableSeasonsOfSkyrim ? bundle->seasonCatalog.get() : nullptr, activeSeason_, activeLandWorldspaceEdid_);

	timings.Mark("World.Setup");
	// 1. Milestone 1a / 1b — Trees (Impostors + Near-Ring 3D Meshes)
	auto trees = prepared ? std::move(prepared->trees) : PrepareTrees(bundle->index, *ws, bosEval, seasonalModels);
	activeBosStats_ = trees.bos;
	enableParentLinks_ = std::move(trees.links);
	const auto treeCount = trees.instances.size();
	if (treeCount) {
		if (treeCullPipeline_.UploadInstances(device, trees.instances, 6u)) {
			// Allocate dynamic GPU visibility bitset (1 bit per tree instance, default all 1 = visible).
			const uint32_t wordCount = (static_cast<uint32_t>(treeCount) + 31u) / 32u;
			visibilityBitsCPU_.assign(wordCount, 0xFFFFFFFFu);
			{
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = wordCount * static_cast<UINT>(sizeof(uint32_t));
				bd.Usage = D3D11_USAGE_DYNAMIC;
				bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				bd.StructureByteStride = sizeof(uint32_t);
				try {
					visibilityBitsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::EnableVisibilityBits");
					D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
					sd.Format = DXGI_FORMAT_UNKNOWN;
					sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
					sd.Buffer.NumElements = wordCount;
					visibilityBitsBuf_->CreateSRV(sd);
				} catch (...) {
					visibilityBitsBuf_.reset();
				}
			}

			UpdateEnableParentBitset(ctx, true);

			activeModelIndices_ = std::move(trees.indices);
			activeModelPlacementCounts_ = std::move(trees.counts);
			activeTreeInstances_ = std::move(trees.instances);

			if (!IsSurfelModeActive()) {
				(void)impostorBaker_.BeginWorldspaceModels(
					device,
					bundle->vfs,
					bundle->pbrCatalog,
					bundle->index.models,
					activeModelIndices_,
					BuildBakerConfig());
			} else {
				(void)surfelBaker_.BeginWorldspaceModels(
					device,
					bundle->vfs,
					bundle->pbrCatalog,
					bundle->index.models,
					activeModelIndices_,
					BuildSurfelConfig());
			}
			(void)tree3DManager_.BeginWorldspaceModels(
				device,
				bundle->vfs,
				bundle->pbrCatalog,
				bundle->index.models,
				activeModelIndices_,
				activeModelPlacementCounts_,
				BuildTree3DConfig(),
				activeTreeInstances_);
		}
	}

	timings.Mark("World.Trees");

	// Overlap the CPU proxy index with static object setup in large spaces.
	// Only read immutable inputs. The future joins before the optional
	// composited section or the tree span can go out of scope.
	const bool largeWorld = ws->staticPlacements.size() + activeTreeInstances_.size() >= 32768u;
	const bool usePreparedProxy = prepared && activeTreeInstances_.size() == treeCount;
	std::future<streamlod::adapter::WorldSceneProxy::SpatialIndex> proxyIndex;
	if (!usePreparedProxy) {
		const auto policy = largeWorld ? (std::launch::async | std::launch::deferred) : std::launch::deferred;
		auto activeTrees = std::span<const streamlod::GpuInstanceData>(activeTreeInstances_);
		proxyIndex = std::async(policy, [bundle, ws, activeTrees] {
			return streamlod::adapter::WorldSceneProxy::BuildIndex(bundle->index, *ws, activeTrees);
		});
	}

	// 2. Milestone 2/6 — Async WorldTerrainAtlas DDC load / stitch (w/ parent-child compositing + Seasons)
	{
		auto indexRef = std::shared_ptr<const streamlod::WorldIndex>(bundle, &bundle->index);
		(void)terrainManager_.BeginWorldspace(
			device,
			indexRef,
			worldspaceId,
			bundle->vfs,
			bundle->pbrCatalog,
			BuildTerrainConfig(),
			settings.EnableChildWorldspaceParentLOD,
			settings.EnableSeasonsOfSkyrim ? bundle->seasonCatalog : nullptr,
			activeSeason_,
			activeLandWorldspaceEdid_);
	}

	timings.Mark("World.Terrain");
	// 3. Milestone 3/5A/6 — Async GPU-Instanced Static Object LOD streaming (+ animated windmills/waterwheels, doors, rules, parent compositing & Seasons)
	const std::shared_ptr<const streamlod::RuleCatalog> activeRules =
		settings.EnableRulesEngine ? bundle->ruleCatalog : nullptr;
	std::vector<streamlod::WorldPlacement> hybridFires;
	(void)staticObjectManager_.BeginWorldspace(
		device,
		bundle->vfs,
		bundle->pbrCatalog,
		bundle->index,
		bundle->staticModels,
		worldspaceId,
		BuildStaticObjectConfig(),
		seasonalModels,
		bosEval.Empty() ? nullptr : &bosEval,
		&activeStaticBosStats_,
		activeRules,
		ws,
		&hybridFires,
		prepared ? std::move(prepared->statics) : nullptr);

	grassSource_ = bundle;
	grassContext_ = prepared ? std::move(prepared->grass) :
	                           std::make_shared<streamlod::GrassCacheWorldContext>(streamlod::GrassCacheGenerator::BuildContext(
								   bundle->index, std::move(grassWorld), activeSeason_,
								   settings.EnableSeasonsOfSkyrim ? bundle->seasonCatalog.get() : nullptr, activeLandWorldspaceEdid_));

	timings.Mark("World.Statics");
	// 4. Milestone 5A — Distant Point-Light Glow Sprites ("Fake Lights", parent-composited inside walled cities)
	(void)distantLightManager_.BeginWorldspace(device, bundle->index, worldspaceId, ws);

	timings.Mark("World.Lights");
	// 5. Milestone 5B — Distant VFX Streaming (Waterfalls, Rapids, Campfires, Smoke Plumes, parent-composited)
	(void)distantVfxManager_.BeginWorldspace(
		device,
		bundle->vfs,
		bundle->index,
		worldspaceId,
		seasonalModels,
		hybridFires,
		activeRules,
		ws,
		bosEval.Empty() ? nullptr : &bosEval);

	timings.Mark("World.Effects");
	// 6. Phase 2A — Shared World Scene Proxy spatial index (mountains, static architecture, tree canopies)
	worldSceneProxy_.BeginWorldspace(worldspaceId, usePreparedProxy ? std::move(prepared->proxy) : proxyIndex.get());

	logger::info(
		"[StreamLOD] Activated worldspace '{}' (0x{:08X}, parentComp={}, landWs='{}', season={}): "
		"{} trees ({} models, {} EnableParent, seasonSwap={}, seasonRem={}), {} LAND cells, {} static instances ({} queued models, {} bldg masks), "
		"{} distant lights, {} distant VFX ({} models) | BOS trees(rem={}, swap={}, xform={}) statics(rem={}, swap={}, xform={})",
		activeWorldspaceName_,
		worldspaceId,
		activeWorldspaceCompositedParent_,
		activeLandWorldspaceEdid_,
		streamlod::SeasonDisplayName(activeSeason_),
		treeCount,
		activeModelIndices_.size(),
		enableParentLinks_.size(),
		trees.swapped,
		trees.removed,
		ws->landCells.size(),
		staticObjectManager_.GetInstanceCount(),
		staticObjectManager_.GetStats().totalModelsQueued,
		grassContext_->footprints.size(),
		distantLightManager_.GetLightCount(),
		distantVfxManager_.GetTotalInstances(),
		distantVfxManager_.GetStats().totalModels,
		activeBosStats_.removedCount,
		activeBosStats_.swappedModelCount,
		activeBosStats_.transformedCount,
		activeStaticBosStats_.removedCount,
		activeStaticBosStats_.swappedModelCount,
		activeStaticBosStats_.transformedCount);
	timings.Mark("World.Proxy");
}

void StreamLOD::BuildActiveCellFadeState(
	const streamlod::ActiveCellGrid& liveGrid,
	float nowTimer,
	ActiveCellFadeState& outState)
{
	outState = {};
	for (float& f : outState.terrainFadeCB.cellFade) f = 1.0f;
	for (float& f : outState.depthObjectFadeCB.cellFade) f = 1.0f;
	for (float& f : outState.colorObjectFadeCB.cellFade) f = 1.0f;
	outState.terrainCullGrid = liveGrid;
	outState.terrainCullGrid.attachedMask = 0u;
	outState.depthObjectCullGrid = outState.terrainCullGrid;
	outState.colorObjectCullGrid = outState.terrainCullGrid;
	outState.anyObjectInAttachHandoff = false;

	if (!settings.EnableActiveCellCulling || !liveGrid.valid || liveGrid.gridLength == 0u) {
		return;
	}

	const float fadeDuration = settings.ActiveCellFadeSeconds;
	if (fadeDuration <= 0.005f) {
		outState.terrainCullGrid = liveGrid;
		outState.depthObjectCullGrid = liveGrid;
		outState.colorObjectCullGrid = liveGrid;
		cellAttachStates_.clear();
		cellDetachTimes_.clear();
		cellAttachInitialized_ = false;
		return;
	}

	const bool bigJump = !cellAttachInitialized_ ||
	                     std::abs(liveGrid.originCellX - lastGridOriginX_) > 2 ||
	                     std::abs(liveGrid.originCellY - lastGridOriginY_) > 2;
	if (bigJump) {
		cellAttachStates_.clear();
		cellDetachTimes_.clear();
	}

	const auto packCellKey = [](int32_t cx, int32_t cy) -> int64_t {
		return (static_cast<int64_t>(cx) << 32) | static_cast<int64_t>(static_cast<uint32_t>(cy));
	};
	const auto smoothStep01 = [](float t) noexcept -> float {
		const float c = std::clamp(t, 0.0f, 1.0f);
		return c * c * (3.0f - 2.0f * c);
	};

	// Move cells that just detached from `liveGrid` into `cellDetachTimes_` so walking away
	// fades Dynamic LOD smoothly back in (0 -> 1) instead of snapping in 1 frame.
	for (auto it = cellAttachStates_.begin(); it != cellAttachStates_.end();) {
		const int32_t cx = static_cast<int32_t>(it->first >> 32);
		const int32_t cy = static_cast<int32_t>(static_cast<uint32_t>(it->first & 0xFFFFFFFFll));
		if (!liveGrid.IsCellAttached(cx, cy)) {
			if (!bigJump) {
				cellDetachTimes_.try_emplace(it->first, nowTimer);
			}
			it = cellAttachStates_.erase(it);
		} else {
			++it;
		}
	}

	// Pad the fade/cull grid by 1 cell on all sides (e.g. 5x5 -> 7x7 = 49 slots <= 64)
	// so cells that just detached on the outer ring still have live CellFade slots!
	const int32_t pad = (liveGrid.gridLength <= (streamlod::ActiveCellGrid::kMaxGridLength - 2u)) ? 1 : 0;
	const uint32_t padLen = std::min<uint32_t>(
		liveGrid.gridLength + static_cast<uint32_t>(pad * 2),
		streamlod::ActiveCellGrid::kMaxGridLength);
	const auto initPaddedGrid = [&](streamlod::ActiveCellGrid& g) {
		g.originCellX = liveGrid.originCellX - pad;
		g.originCellY = liveGrid.originCellY - pad;
		g.gridLength = padLen;
		g.attachedMask = 0u;
		g.valid = true;
	};
	initPaddedGrid(outState.terrainCullGrid);
	initPaddedGrid(outState.depthObjectCullGrid);
	initPaddedGrid(outState.colorObjectCullGrid);

	// Terrain (TESObjectLAND) appears solid the moment cellState == kAttached (7), so dissolve
	// terrain LOD swiftly (~0.22s) to prevent ground Z-fighting.
	// Trees & Static Objects stream 3D asynchronously and ramp BSFadeNode::currentFade 0 -> 1, so:
	//   1. Hold Dynamic LOD solid (1.0) in DeferredColor until live 3D finishes fading in (capped at 1.6s).
	//   2. Exclude that border cell from Dynamic LOD DepthPrepass during handoff so Skyrim's live
	//      fading-in BSFadeNode meshes render unoccluded in Main_RenderWorld, while Dynamic LOD
	//      fills seamlessly behind them in DeferredColor with zero disappear-then-fade-in gap!
	//   3. Once live models reach >= 88% fade, smoothly dissolve Dynamic LOD 1 -> 0 underneath them.
	const float terrainFadeDuration = std::min(fadeDuration, 0.22f);
	const float detachDuration = std::max(fadeDuration * 0.70f, 0.06f);
	constexpr float kMaxLiveFadeHoldSec = 1.60f;
	constexpr float kMinUnfadedHoldSec = 0.45f;
	constexpr float kEmptyCellHoldSec = 0.25f;

	const uint32_t liveLen = std::min<uint32_t>(liveGrid.gridLength, streamlod::ActiveCellGrid::kMaxGridLength);
	for (uint32_t ly = 0u; ly < liveLen; ++ly) {
		for (uint32_t lx = 0u; lx < liveLen; ++lx) {
			const int32_t cx = liveGrid.originCellX + static_cast<int32_t>(lx);
			const int32_t cy = liveGrid.originCellY + static_cast<int32_t>(ly);
			if (!liveGrid.IsCellAttached(cx, cy)) {
				continue;
			}
			const int64_t key = packCellKey(cx, cy);
			cellDetachTimes_.erase(key);

			CellAttachState initState{};
			initState.attachTime = bigJump ? (nowTimer - 10.0f) : nowTimer;
			initState.readyTime = bigJump ? (nowTimer - 10.0f) : -1.0f;
			auto [it, inserted] = cellAttachStates_.emplace(key, initState);
			CellAttachState& st = it->second;

			const float attachAge = std::max(0.0f, nowTimer - st.attachTime);
			const uint32_t px = lx + static_cast<uint32_t>(pad);
			const uint32_t py = ly + static_cast<uint32_t>(pad);
			const uint32_t slot = py * padLen + px;

			// 1. Terrain cutout (fast dissolve immediately upon kAttached)
			if (attachAge >= terrainFadeDuration) {
				outState.terrainCullGrid.SetLocalCellAttached(px, py, true);
				if (slot < 64u) {
					outState.terrainFadeCB.cellFade[slot] = 0.0f;
				}
			} else if (slot < 64u) {
				outState.terrainFadeCB.cellFade[slot] = 1.0f - smoothStep01(attachAge / terrainFadeDuration);
			}

			// 2. Check live BSFadeNode 3D readiness ONLY while waiting for initial fade-in
			if (st.readyTime < 0.0f) {
				bool liveReady = (attachAge >= kMaxLiveFadeHoldSec);
				if (!liveReady) {
					const auto r = streamlod::host::QueryCellLiveFadeReadiness(cx, cy);
					if (!r.attached) {
						liveReady = false;
					} else if (r.sampled == 0u) {
						liveReady = (attachAge >= kEmptyCellHoldSec);
					} else {
						const bool mostHave3D = (r.with3D * 4u >= r.sampled * 3u);  // >= 75% loaded
						const bool mostSolid = (r.with3D > 0u) && (r.solid3D * 100u >= r.with3D * 85u);
						if (mostHave3D && r.fadingIn == 0u && (mostSolid || attachAge >= kMinUnfadedHoldSec)) {
							liveReady = true;
						}
					}
				}
				if (liveReady) {
					st.readyTime = nowTimer;
				}
			}

			// 3. Object/Tree DepthPrepass vs DeferredColor handoff
			if (st.readyTime < 0.0f) {
				// Still waiting for Skyrim's live 3D models to finish loading & fading in:
				// exclude from DepthPrepass (so live models render unoccluded) and hold 1.0 in DeferredColor!
				outState.depthObjectCullGrid.SetLocalCellAttached(px, py, true);
				if (slot < 64u) {
					outState.depthObjectFadeCB.cellFade[slot] = 0.0f;
					outState.colorObjectFadeCB.cellFade[slot] = 1.0f;
				}
				outState.anyObjectInAttachHandoff = true;
			} else {
				const float readyAge = std::max(0.0f, nowTimer - st.readyTime);
				if (readyAge >= fadeDuration) {
					outState.depthObjectCullGrid.SetLocalCellAttached(px, py, true);
					outState.colorObjectCullGrid.SetLocalCellAttached(px, py, true);
					if (slot < 64u) {
						outState.depthObjectFadeCB.cellFade[slot] = 0.0f;
						outState.colorObjectFadeCB.cellFade[slot] = 0.0f;
					}
				} else {
					// Smoothly dissolve Dynamic LOD underneath the already-opaque live models.
					outState.depthObjectCullGrid.SetLocalCellAttached(px, py, true);
					if (slot < 64u) {
						outState.depthObjectFadeCB.cellFade[slot] = 0.0f;
						outState.colorObjectFadeCB.cellFade[slot] = 1.0f - smoothStep01(readyAge / fadeDuration);
					}
					outState.anyObjectInAttachHandoff = true;
				}
			}
		}
	}

	// Smoothly ramp newly detached cells from 0 -> 1 inside the padded outer ring, then prune once complete.
	for (auto it = cellDetachTimes_.begin(); it != cellDetachTimes_.end();) {
		const float age = std::max(0.0f, nowTimer - it->second);
		if (age >= detachDuration) {
			it = cellDetachTimes_.erase(it);
			continue;
		}
		const int32_t cx = static_cast<int32_t>(it->first >> 32);
		const int32_t cy = static_cast<int32_t>(static_cast<uint32_t>(it->first & 0xFFFFFFFFll));
		const int32_t px = cx - outState.colorObjectCullGrid.originCellX;
		const int32_t py = cy - outState.colorObjectCullGrid.originCellY;
		if (px >= 0 && py >= 0 &&
			static_cast<uint32_t>(px) < padLen &&
			static_cast<uint32_t>(py) < padLen) {
			const uint32_t slot = static_cast<uint32_t>(py) * padLen + static_cast<uint32_t>(px);
			if (slot < 64u) {
				const float detachFade = smoothStep01(age / detachDuration);
				outState.terrainFadeCB.cellFade[slot] = detachFade;
				outState.depthObjectFadeCB.cellFade[slot] = detachFade;
				outState.colorObjectFadeCB.cellFade[slot] = detachFade;
			}
		}
		++it;
	}

	lastGridOriginX_ = liveGrid.originCellX;
	lastGridOriginY_ = liveGrid.originCellY;
	cellAttachInitialized_ = true;
}

void StreamLOD::UpdateEnableParentBitset(ID3D11DeviceContext* ctx, bool forceUpdate)
{
	if (!ctx || !visibilityBitsBuf_ || visibilityBitsCPU_.empty()) {
		return;
	}

	const uint32_t frame = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
	if (!forceUpdate &&
		lastEnableParentPollFrame_ != UINT32_MAX &&
		(frame - lastEnableParentPollFrame_) < kEnableParentPollIntervalFrames) {
		return;
	}
	lastEnableParentPollFrame_ = frame;

	bool changed = forceUpdate;
	for (const EnableParentLink& link : enableParentLinks_) {
		bool visible = !link.initiallyDisabled;

		if (auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.refFormId)) {
			visible = !ref->IsDisabled() && !ref->IsDeleted();
		} else if (link.enableParentFormId != streamlod::kInvalidFormId) {
			if (auto* parentRef = RE::TESForm::LookupByID<RE::TESObjectREFR>(link.enableParentFormId)) {
				const bool parentEnabled = !parentRef->IsDisabled() && !parentRef->IsDeleted();
				visible = link.opposite ? !parentEnabled : parentEnabled;
			}
		}

		const uint32_t wordIdx = link.instanceIndex >> 5u;
		const uint32_t bitMask = 1u << (link.instanceIndex & 31u);
		const bool wasVisible = (visibilityBitsCPU_[wordIdx] & bitMask) != 0u;
		if (visible != wasVisible) {
			if (visible) {
				visibilityBitsCPU_[wordIdx] |= bitMask;
			} else {
				visibilityBitsCPU_[wordIdx] &= ~bitMask;
			}
			changed = true;
		}
	}

	if (changed) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(visibilityBitsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, visibilityBitsCPU_.data(), visibilityBitsCPU_.size() * sizeof(uint32_t));
			ctx->Unmap(visibilityBitsBuf_->resource.get(), 0u);
		}
	}
}

void StreamLOD::RebuildTestSceneAround(const streamlod::Vec3& anchor)
{
	customAnchor_ = anchor;
	useCustomAnchor_ = true;
	settings.AnchorTestSceneToWhiterun = false;
	testSceneDirty_ = true;
}

bool StreamLOD::CreateQuadAndTestMeshResources(ID3D11Device* device)
{
	// 1. Unit billboard quad 6-index buffer for Milestone 1a octahedral impostors.
	{
		static constexpr uint16_t kQuadIndices[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = sizeof(kQuadIndices);
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA init{ kQuadIndices, 0, 0 };
		if (FAILED(device->CreateBuffer(&ibd, &init, quadIndexBuf_.put())) || !quadIndexBuf_) {
			return false;
		}
		Util::SetResourceName(quadIndexBuf_.get(), "StreamLOD::ImpostorQuadIndices");
	}

	// 2. Milestone 0 stylized 3D pine test mesh buffers.
	const streamlod::TestMeshGeometry mesh = streamlod::GenerateStylizedPineTestMesh();
	if (mesh.vertices.empty() || mesh.indices.empty()) {
		return false;
	}

	testMeshVerticesBuf_.reset();
	testMeshIndexBuf_ = nullptr;
	testMeshIndexCount_ = 0u;

	{
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = static_cast<UINT>(mesh.vertices.size() * sizeof(streamlod::TestMeshVertex));
		bd.Usage = D3D11_USAGE_IMMUTABLE;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(streamlod::TestMeshVertex);

		D3D11_SUBRESOURCE_DATA init{ mesh.vertices.data(), 0, 0 };
		try {
			testMeshVerticesBuf_ = std::make_unique<Buffer>(bd, &init, "StreamLOD::TestMeshVertices");
			D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srv.Buffer.NumElements = static_cast<UINT>(mesh.vertices.size());
			testMeshVerticesBuf_->CreateSRV(srv);
		} catch (...) {
			return false;
		}
	}

	{
		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = static_cast<UINT>(mesh.indices.size() * sizeof(uint16_t));
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA init{ mesh.indices.data(), 0, 0 };
		if (FAILED(device->CreateBuffer(&ibd, &init, testMeshIndexBuf_.put())) || !testMeshIndexBuf_) {
			return false;
		}
		Util::SetResourceName(testMeshIndexBuf_.get(), "StreamLOD::TestMeshIndices");
	}

	testMeshIndexCount_ = static_cast<uint32_t>(mesh.indices.size());
	return true;
}

bool StreamLOD::CreatePipelineStates(ID3D11Device* device)
{
	{
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateStandardZ_.put())))
			return false;
		Util::SetResourceName(dsStateStandardZ_.get(), "StreamLOD::DS_StandardZ");

		ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateReverseZ_.put())))
			return false;
		Util::SetResourceName(dsStateReverseZ_.get(), "StreamLOD::DS_ReverseZ");

		D3D11_DEPTH_STENCIL_DESC dsEq{};
		dsEq.DepthEnable = TRUE;
		dsEq.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsEq.DepthFunc = D3D11_COMPARISON_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&dsEq, dsStateDepthEqual_.put())))
			return false;
		Util::SetResourceName(dsStateDepthEqual_.get(), "StreamLOD::DS_DepthEqual");
	}
	{
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_BACK;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateSolid_.put())))
			return false;

		rs.CullMode = D3D11_CULL_NONE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateDoubleSided_.put())))
			return false;

		// Straddling borderland .btr rasterizer states: push partially-covered .btr tiles
		// (e.g., Beyond Skyrim: Bruma's 46 Y=32 tiles) slightly farther behind StreamLOD M2
		// where M2 covers Y>=34 while keeping uncovered Y=32..33 borderlands 100% seamless.
		// NOTE: Bottled-Shaders' ReverseZ RSSetState hook automatically negates DepthBias,
		// SlopeScaledDepthBias & DepthBiasClamp when Reverse-Z (D32F) is active, so both
		// states specify POSITIVE (Standard-Z farther-away) bias magnitudes!
		D3D11_RASTERIZER_DESC btrRev{};
		btrRev.FillMode = D3D11_FILL_SOLID;
		btrRev.CullMode = D3D11_CULL_NONE;
		btrRev.FrontCounterClockwise = FALSE;
		btrRev.DepthBias = 8192;
		btrRev.DepthBiasClamp = 0.0002f;
		btrRev.SlopeScaledDepthBias = 2.0f;
		btrRev.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&btrRev, rsBtrStraddleRevZ_.put())))
			return false;
		Util::SetResourceName(rsBtrStraddleRevZ_.get(), "StreamLOD::RS_BtrStraddleRevZ");

		D3D11_RASTERIZER_DESC btrStd{};
		btrStd.FillMode = D3D11_FILL_SOLID;
		btrStd.CullMode = D3D11_CULL_NONE;
		btrStd.FrontCounterClockwise = FALSE;
		btrStd.DepthBias = 64;
		btrStd.DepthBiasClamp = 0.00008f;
		btrStd.SlopeScaledDepthBias = 2.0f;
		btrStd.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&btrStd, rsBtrStraddleStdZ_.put())))
			return false;
		Util::SetResourceName(rsBtrStraddleStdZ_.get(), "StreamLOD::RS_BtrStraddleStdZ");
	}
	{
		D3D11_BLEND_DESC bs{};
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, blendStateOpaque_.put())))
			return false;
	}
	{
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 1;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, linearSampler_.put())))
			return false;

		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MipLODBias = -0.25f;
		sd.MaxAnisotropy = 4u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		if (FAILED(device->CreateSamplerState(&sd, anisoWrapSampler_.put())))
			return false;
	}
	return true;
}

bool StreamLOD::CreateVisibilityReadbackResources(ID3D11Device* device)
{
	if (!device) {
		return false;
	}
	constexpr UINT kStagingBytes = ((1u + kMaxReadbackBuckets) * static_cast<UINT>(sizeof(uint32_t)) + 15u) & ~15u;
	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = kStagingBytes;
	bd.Usage = D3D11_USAGE_STAGING;
	bd.BindFlags = 0u;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	bd.MiscFlags = 0u;

	bool allOk = true;
	for (uint32_t i = 0u; i < kVisReadbackSlots; ++i) {
		visReadbackSlots_[i] = {};
		if (FAILED(device->CreateBuffer(&bd, nullptr, visReadbackSlots_[i].staging.put())) ||
			!visReadbackSlots_[i].staging) {
			allOk = false;
		} else {
			visReadbackSlots_[i].copied.Create(device);
			Util::SetResourceName(visReadbackSlots_[i].staging.get(), "StreamLOD::VisReadbackStaging%u", i);
		}
	}
	visReadbackWriteIdx_ = 0u;
	return allOk;
}

void StreamLOD::PollVisibilityReadbacks(ID3D11DeviceContext* ctx, uint32_t currentFrame)
{
	if (!ctx) {
		return;
	}

	// Build a reusable per-bucket capacity map lazily only when a readback actually maps.
	std::vector<uint32_t> bucketCaps;
	bool capsBuilt = false;

	for (auto& slot : visReadbackSlots_) {
		if (!slot.pending || !slot.staging) {
			continue;
		}
		// A two-frame gap alone does not guarantee that the copy is complete.
		if (currentFrame < slot.submitFrame || (currentFrame - slot.submitFrame) < 2u || !slot.copied.Ready(ctx)) {
			continue;
		}

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = ctx->Map(slot.staging.get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
			continue;
		}
		if (FAILED(hr) || !mapped.pData) {
			slot.pending = false;
			continue;
		}

		const auto* u32 = static_cast<const uint32_t*>(mapped.pData);
		const uint32_t impVis = slot.hasImpostors ? u32[0] : 0u;

		uint32_t mesh3DVis = 0u;
		const uint32_t bucketCount = std::min(slot.bucketCount, kMaxReadbackBuckets);
		if (bucketCount > 0u) {
			if (!capsBuilt) {
				bucketCaps.assign(kMaxReadbackBuckets, 0u);
				for (const auto& sub : tree3DManager_.GetResidentSubmeshes()) {
					if (sub.bucketIndex < kMaxReadbackBuckets) {
						bucketCaps[sub.bucketIndex] = std::max(bucketCaps[sub.bucketIndex], sub.instanceCapacity);
					}
				}
				capsBuilt = true;
			}
			for (uint32_t b = 0u; b < bucketCount; ++b) {
				const uint32_t cap = bucketCaps[b];
				if (cap > 0u) {
					mesh3DVis += std::min(u32[1u + b], cap);
				}
			}
		}

		ctx->Unmap(slot.staging.get(), 0u);
		slot.pending = false;

		if (!lastVisReadbackValid_ || slot.submitFrame >= lastVisReadbackFrame_) {
			lastVisibleImpostors_ = impVis;
			lastVisible3D_ = mesh3DVis;
			lastVisReadbackFrame_ = slot.submitFrame;
			lastVisReadbackFromPrepass_ = slot.fromPrepass;
			lastVisReadbackValid_ = true;
		}

		if (slot.fromPrepass && !prepassVisReadbackLogged_) {
			prepassVisReadbackLogged_ = true;
			logger::info(
				"[StreamLOD] DepthPrepass first completed GPU visibility readback (frame {}): mesh3D={}, impostors={}",
				slot.submitFrame,
				mesh3DVis,
				impVis);
		}
	}
}

void StreamLOD::SubmitVisibilityReadback(
	ID3D11DeviceContext* ctx,
	uint32_t currentFrame,
	bool has3DResident,
	bool drawImpostors,
	bool fromPrepass)
{
	if (!ctx) {
		return;
	}

	VisReadbackSlot* target = nullptr;
	for (uint32_t probe = 0u; probe < kVisReadbackSlots; ++probe) {
		auto& candidate = visReadbackSlots_[(visReadbackWriteIdx_ + probe) % kVisReadbackSlots];
		if (candidate.staging && !candidate.pending) {
			target = &candidate;
			visReadbackWriteIdx_ = (visReadbackWriteIdx_ + probe + 1u) % kVisReadbackSlots;
			break;
		}
	}
	if (!target) {
		return;  // All slots still in flight; skip without stalling.
	}

	bool copiedAny = false;
	if (drawImpostors) {
		if (ID3D11Buffer* argsBuf = treeCullPipeline_.GetIndirectArgsBuffer()) {
			const D3D11_BOX srcBox{ 4u, 0u, 0u, 8u, 1u, 1u };
			ctx->CopySubresourceRegion(target->staging.get(), 0u, 0u, 0u, 0u, argsBuf, 0u, &srcBox);
			copiedAny = true;
		}
	}

	uint32_t copiedBuckets = 0u;
	if (has3DResident) {
		const uint32_t buckets = std::min(tree3DManager_.GetBucketCapacity(), kMaxReadbackBuckets);
		if (buckets > 0u) {
			if (ID3D11Buffer* countsBuf = tree3DManager_.GetModelCountsBuffer()) {
				const D3D11_BOX srcBox{ 0u, 0u, 0u, buckets * 4u, 1u, 1u };
				ctx->CopySubresourceRegion(target->staging.get(), 0u, 4u, 0u, 0u, countsBuf, 0u, &srcBox);
				copiedBuckets = buckets;
				copiedAny = true;
			}
		}
	}

	if (!copiedAny) {
		return;
	}

	target->copied.Signal(ctx);
	target->submitFrame = currentFrame;
	target->bucketCount = copiedBuckets;
	target->hasImpostors = drawImpostors;
	target->fromPrepass = fromPrepass;
	target->pending = true;
}

bool StreamLOD::EnsureTestSceneUploaded(ID3D11Device* device)
{
	if (!testSceneDirty_ && testCullPipeline_.GetInstanceCount() > 0u) {
		return true;
	}
	if (!device || testMeshIndexCount_ == 0u) {
		return false;
	}

	streamlod::TestSceneConfig cfg{};
	cfg.instanceCount = std::clamp(settings.TestInstanceCount, 100u, 250000u);
	cfg.includeCellGridBeacons = settings.IncludeCellBeacons;

	if (useCustomAnchor_) {
		cfg.anchorPos = customAnchor_;
	} else if (!settings.AnchorTestSceneToWhiterun) {
		if (auto* cam = RE::Main::WorldRootCamera()) {
			cfg.anchorPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z - 120.0f };
		}
	}

	const auto instances = streamlod::GenerateTestSceneInstances(cfg);
	if (!testCullPipeline_.UploadInstances(device, instances, testMeshIndexCount_)) {
		return false;
	}
	testSceneDirty_ = false;
	return true;
}

void StreamLOD::ClearPixelShaderCache()
{
	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(testPSDeferred_);
	releasePtr(testPSForward_);
	releasePtr(treePSDeferred_);
	releasePtr(treePSForward_);
	releasePtr(treePSDepth_);
	releasePtr(tree3DPSDeferred_);
	releasePtr(tree3DPSForward_);
	releasePtr(tree3DPSDepth_);
	releasePtr(surfelPSDeferred_);
	releasePtr(surfelPSForward_);
	releasePtr(surfelPSDepth_);
}

ID3D11VertexShader* StreamLOD::GetTestVS()
{
	if (!testVS_) {
		testVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\StreamLODTest.hlsl", {}, "vs_5_0"));
	}
	return testVS_;
}

ID3D11PixelShader* StreamLOD::GetTestPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? testPSDeferred_ : testPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\StreamLODTest.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11VertexShader* StreamLOD::GetTreeImpostorVS()
{
	if (!treeVS_) {
		treeVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", {}, "vs_5_0"));
	}
	return treeVS_;
}

ID3D11PixelShader* StreamLOD::GetTreeImpostorPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? treePSDeferred_ : treePSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11PixelShader* StreamLOD::GetTreeImpostorDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!treePSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		treePSDepth_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", defines, "ps_5_0"));
	}
	return treePSDepth_;
}

ID3D11VertexShader* StreamLOD::GetTree3DVS()
{
	if (!tree3DVS_) {
		tree3DVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl", {}, "vs_5_0"));
	}
	return tree3DVS_;
}

ID3D11PixelShader* StreamLOD::GetTree3DPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? tree3DPSDeferred_ : tree3DPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11PixelShader* StreamLOD::GetTree3DDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!tree3DPSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		tree3DPSDepth_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl", defines, "ps_5_0"));
	}
	return tree3DPSDepth_;
}

ID3D11VertexShader* StreamLOD::GetGaussianSurfelVS()
{
	if (!surfelVS_) {
		surfelVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", {}, "vs_5_0"));
	}
	return surfelVS_;
}

ID3D11PixelShader* StreamLOD::GetGaussianSurfelPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? surfelPSDeferred_ : surfelPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11PixelShader* StreamLOD::GetGaussianSurfelDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!surfelPSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		surfelPSDepth_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", defines, "ps_5_0"));
	}
	return surfelPSDepth_;
}

void StreamLOD::RenderDepthPrepass(bool a1, bool a2)
{
	if (!loaded || !resourcesReady_ || !settings.Enabled || GetEffectiveDepthPrepassMode() == 0u || settings.EnableTestScene) {
		return;
	}
	if (!settings.EnableTreeImpostors && !settings.EnableTree3DMeshes &&
		!settings.EnableTerrainLOD && !settings.EnableStaticObjectLOD) {
		return;
	}
	const bool shaderCacheEnabled = globals::shaderCache && globals::shaderCache->IsEnabled();
	const bool inReflection = streamlod::host::IsInReflectionPass();
	const bool isInterior = Util::IsInterior();
	const bool isMapMenu = globals::state && globals::state->isMapMenuOpen;
	const bool isFullScreenMenu = streamlod::host::IsFullScreenOrLoadingMenuOpen();
	const bool tbInMainDepth = streamlod::host::IsTerrainBlendingInMainDepthPass();

	if (!shaderCacheEnabled || !globals::state || inReflection || isInterior || isMapMenu || isFullScreenMenu || !tbInMainDepth) {
		if (!prepassGuardSkipLogged_ && activeWorldspaceId_ != streamlod::kInvalidFormId) {
			prepassGuardSkipLogged_ = true;
			logger::info(
				"[StreamLOD] DepthPrepass guard skip: a1={}, a2={}, shaderCache={}, inRefl={}, activeRefl={}, "
				"tbRenderDepth={}, interior={}, mapMenu={}, fullScreenMenu={}, frame={}, attemptedFrame={}",
				a1,
				a2,
				shaderCacheEnabled,
				inReflection,
				globals::state ? globals::state->activeReflections : false,
				streamlod::host::GetTerrainBlendingRenderDepthState(),
				isInterior,
				isMapMenu,
				isFullScreenMenu,
				globals::state ? globals::state->frameCount : 0u,
				prepassAttemptedFrame_);
		}
		return;
	}

	const uint32_t currentFrame = globals::state->frameCount;
	if (prepassAttemptedFrame_ == currentFrame) {
		return;
	}
	prepassAttemptedFrame_ = currentFrame;

	if (prepassCullFrame_ != currentFrame) {
		prepassCullValid_ = false;
		prepassStaticCullValid_ = false;
		prepassHasStatics_ = false;
	}
	lastDepthPrepassActive_ = false;
	lastPrepassUsedFallbackPerFrame_ = false;

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const bool reverseZ = streamlod::host::IsReverseZActive();
	lastReverseZ_ = reverseZ;

	const auto pfCheck = streamlod::host::ValidatePerFrameCamera(*cam, reverseZ);
	const bool livePerFramePtrValid = (globals::game::perFrame.get() && *globals::game::perFrame.get());
	const bool shadowCamReady = streamlod::host::IsShadowStateCameraReady(*cam, reverseZ);

	ID3D11Buffer* perFrameOverride = nullptr;
	bool usedFallback = false;

	if (!pfCheck.valid || !livePerFramePtrValid) {
		if (!prepassPerFrameCB_) {
			return;
		}
		streamlod::host::FallbackPerFrameCB fallbackCB{};
		if (!streamlod::host::BuildFallbackPerFrameBuffer(cam, reverseZ, fallbackCB)) {
			if (!prepassDiagLogged_) {
				prepassDiagLogged_ = true;
				logger::warn(
					"[StreamLOD] DepthPrepass skipped (fallback perFrame build failed): a1={}, a2={}, tbRenderDepth={}, "
					"pfCached={}, pfValid={}, eyeDist={:.2f}, persp={}, rev={}, shadowCamReady={}, shadowDS={}, reverseZ={}",
					a1,
					a2,
					streamlod::host::GetTerrainBlendingRenderDepthState(),
					pfCheck.hasCachedFrameBuffer,
					pfCheck.valid,
					pfCheck.eyeDist,
					pfCheck.perspective,
					pfCheck.reversed,
					shadowCamReady,
					pfCheck.shadowDepthStencil,
					reverseZ);
			}
			return;
		}
		prepassPerFrameCB_->Update(fallbackCB);
		perFrameOverride = prepassPerFrameCB_->CB();
		usedFallback = true;
	} else if (!shadowCamReady && globals::game::graphicsState) {
		// Ensure shadowState and ReverseZ::g_projectionReversed are synced to WorldRootCamera
		// before binding depth-stencil states so auto-flip LESS_EQUAL -> GREATER_EQUAL is active.
		globals::game::graphicsState->SetCameraData(cam, 1);
	}

	lastPrepassUsedFallbackPerFrame_ = usedFallback;

	PollWorldDataAndActivateWorldspace(device, ctx);

	bool drewDepth = false;
	bool has3D = false;
	bool drawImp = false;
	RenderWorldPass(
		device,
		ctx,
		cam,
		TreePassKind::DepthPrepass,
		reverseZ,
		perFrameOverride,
		&drewDepth,
		&has3D,
		&drawImp);

	if (!prepassDiagLogged_ &&
		(drewDepth || treeCullPipeline_.GetInstanceCount() > 0u || terrainManager_.IsAtlasReady() || staticObjectManager_.IsReady())) {
		prepassDiagLogged_ = true;
		logger::info(
			"[StreamLOD] DepthPrepass diag (frame {}): a1={}, a2={}, tbRenderDepth={}, "
			"pfCached={}, pfValid={}, eyeDist={:.2f}, persp={}, rev={}, shadowCamReady={}, usedFallback={}, "
			"shadowDS={}, hiZValid={}, has3D={}, drawImp={}, terrain={}, statics={}, targetsBound={}, reverseZ={}",
			currentFrame,
			a1,
			a2,
			streamlod::host::GetTerrainBlendingRenderDepthState(),
			pfCheck.hasCachedFrameBuffer,
			pfCheck.valid,
			pfCheck.eyeDist,
			pfCheck.perspective,
			pfCheck.reversed,
			shadowCamReady,
			usedFallback,
			pfCheck.shadowDepthStencil,
			lastHiZValid_,
			has3D,
			drawImp,
			terrainManager_.IsAtlasReady(),
			staticObjectManager_.GetResidentModelCount(),
			drewDepth,
			reverseZ);
	}
}

void StreamLOD::RenderWorldMapPass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	bool reverseZ)
{
	if (!device || !ctx || !cam || !terrainManager_.IsAtlasReady()) {
		return;
	}
	const auto& p = cam->world.translate;
	const auto mapFrustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 512.0f);
	terrainManager_.Tick(device, ctx, { p.x, p.y, p.z }, settings.TerrainRvtBakesPerFrame, &mapFrustum);

	RenderParamsCB rcb{};
	const auto fog = streamlod::host::ReadWeatherFogParams();
	rcb.fogNearColor[0] = fog.nearColor[0];
	rcb.fogNearColor[1] = fog.nearColor[1];
	rcb.fogNearColor[2] = fog.nearColor[2];
	rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
	rcb.fogFarColor[0] = fog.farColor[0];
	rcb.fogFarColor[1] = fog.farColor[1];
	rcb.fogFarColor[2] = fog.farColor[2];
	rcb.fogFarColor[3] = 0.0f;
	rcb.fogParam[0] = fog.fogParam[0];
	rcb.fogParam[1] = fog.fogParam[1];
	rcb.fogParam[2] = fog.fogParam[2];
	rcb.fogParam[3] = fog.fogParam[3];
	rcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) |
	            (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
	rcb.crossFadeParams[3] = settings.TreeBrightness;
	rcb.currentTimer = globals::state ? globals::state->timer : 0.0f;
	rcb.ditherFrameCount = globals::state ? globals::state->frameCount : 0u;
	rcb.previousTimer = previousTimer_;
	rcb.treeGamma = settings.TreeGamma;
	renderParamsCB_->Update(rcb);

	CellFadeCB fadeCB{};
	for (float& f : fadeCB.cellFade) f = 1.0f;
	cellFadeCB_->Update(fadeCB);

	streamlod::adapter::TerrainRenderInput ti{};
	ti.passKind = streamlod::adapter::TerrainPassKind::DeferredColor;
	ti.reverseZ = reverseZ;
	ti.enableRvt = settings.EnableTerrainRvt;
	ti.enableNearRvt = false;  // Macro Atlas + Far RVT cover the entire overhead 3D World Map cleanly
	ti.enableDistantWater = settings.EnableDistantWater;
	ti.enableActiveCellCutout = false;  // No 5x5 cutout hole on 3D World Map!
	ti.bindTargets = true;
	ti.hasFrustum = settings.EnableFrustumCulling;
	ti.maxRenderDistance = 0.0f;  // Unlimited map span
	ti.cameraPos = { p.x, p.y, p.z };
	ti.frustum = mapFrustum;
	ti.renderParamsCB = renderParamsCB_->CB();
	ti.cellFadeCB = cellFadeCB_->CB();
	terrainManager_.Render(ctx, ti);
}

void StreamLOD::RenderDeferred()
{
	postDeferredValidFrame_ = UINT32_MAX;
	postDeferredPerFrameValid_ = false;

	if (!loaded || !resourcesReady_ || !settings.Enabled) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || !globals::state->inWorld) {
		return;
	}

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const bool reverseZ = streamlod::host::IsReverseZActive();
	lastReverseZ_ = reverseZ;

	// M6 3D World Map rendering (runs even when opened from an interior if worldspace atlas is active!).
	// Checked BEFORE IsFullScreenOrLoadingMenuOpen() because upstream CS's IsFullScreenMenuOpen()
	// includes `isMapMenuOpen`, whereas 3D perspective World Map LOD is gated explicitly below.
	if (globals::state->isMapMenuOpen) {
		if (!settings.EnableTestScene && settings.EnableWorldMapLOD && settings.EnableTerrainLOD &&
			streamlod::host::IsWorldMapPerspectiveActive(cam)) {
			PollWorldDataAndActivateWorldspace(device, ctx);
			RenderWorldMapPass(device, ctx, cam, reverseZ);
		}
		return;
	}

	if (streamlod::host::IsFullScreenOrLoadingMenuOpen()) {
		return;
	}

	if (Util::IsInterior()) {
		return;
	}

	if (settings.EnableTestScene) {
		RenderTestScenePass(device, ctx, cam, true, reverseZ);
	} else if (settings.EnableTreeImpostors || settings.EnableTree3DMeshes ||
			   settings.EnableTerrainLOD || settings.EnableStaticObjectLOD ||
			   settings.EnableDistantLights || settings.EnableDistantVfx ||
			   settings.EnableDistantGrassLOD) {
		const auto pfCheck = streamlod::host::ValidatePerFrameCamera(*cam, reverseZ);
		const bool livePerFramePtrValid = (globals::game::perFrame.get() && *globals::game::perFrame.get());
		const bool shadowCamReady = streamlod::host::IsShadowStateCameraReady(*cam, reverseZ);

		ID3D11Buffer* deferredPerFrameOverride = nullptr;
		if (!pfCheck.valid || !livePerFramePtrValid) {
			if (!prepassPerFrameCB_) {
				return;
			}
			streamlod::host::FallbackPerFrameCB fallbackCB{};
			if (!streamlod::host::BuildFallbackPerFrameBuffer(cam, reverseZ, fallbackCB)) {
				if (!deferredFallbackLogged_) {
					deferredFallbackLogged_ = true;
					logger::warn(
						"[StreamLOD] RenderDeferred skipped (non-world b12 & fallback build failed): "
						"pfCached={}, eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, "
						"shadowCamReady={}, shadowDS={}, reverseZ={}",
						pfCheck.hasCachedFrameBuffer,
						pfCheck.eyeDist,
						pfCheck.orientMatch,
						pfCheck.fwdDot,
						pfCheck.upDot,
						pfCheck.fovMatch,
						pfCheck.perspective,
						pfCheck.reversed,
						shadowCamReady,
						pfCheck.shadowDepthStencil,
						reverseZ);
				}
				return;
			}
			prepassPerFrameCB_->Update(fallbackCB);
			deferredPerFrameOverride = prepassPerFrameCB_->CB();
			if (postDeferredPerFrameCB_) {
				postDeferredPerFrameCB_->Update(fallbackCB);
				postDeferredPerFrameValid_ = true;
			}
			if (!deferredFallbackLogged_) {
				deferredFallbackLogged_ = true;
				logger::info(
					"[StreamLOD] RenderDeferred used verified WorldRootCamera fallback b12: "
					"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, shadowCamReady={}, reverseZ={}",
					pfCheck.eyeDist,
					pfCheck.orientMatch,
					pfCheck.fwdDot,
					pfCheck.upDot,
					pfCheck.fovMatch,
					pfCheck.perspective,
					pfCheck.reversed,
					shadowCamReady,
					reverseZ);
			}
		} else {
			if (postDeferredPerFrameCB_) {
				streamlod::host::FallbackPerFrameCB snapshotCB{};
				if (streamlod::host::SnapshotCachedFrameBuffer(snapshotCB)) {
					postDeferredPerFrameCB_->Update(snapshotCB);
					postDeferredPerFrameValid_ = true;
				}
			}
			if (!shadowCamReady && globals::game::graphicsState) {
				// Keep shadowState and ReverseZ::g_projectionReversed synced to WorldRootCamera
				// before binding depth-stencil states so auto-flip matches kMAIN depth.
				globals::game::graphicsState->SetCameraData(cam, 1);
			}
		}

		PollWorldDataAndActivateWorldspace(device, ctx);
		RenderWorldPass(device, ctx, cam, TreePassKind::DeferredColor, reverseZ, deferredPerFrameOverride);
	}
}

void StreamLOD::RenderPostDeferred()
{
	if (!loaded || !resourcesReady_ || !settings.Enabled || settings.EnableTestScene) {
		return;
	}
	if (!settings.EnableDistantVfx && !settings.EnableDistantLights) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || !globals::state->inWorld ||
		Util::IsInterior() || globals::state->isMapMenuOpen ||
		streamlod::host::IsFullScreenOrLoadingMenuOpen()) {
		postDeferredValidFrame_ = UINT32_MAX;
		postDeferredPerFrameValid_ = false;
		return;
	}
	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0u;
	if (postDeferredValidFrame_ != currentFrame) {
		return;
	}
	// Consume single-shot snapshot immediately so repeated invocations or paused-frame
	// retries can never double-draw stale post-deferred overlays.
	postDeferredValidFrame_ = UINT32_MAX;
	const bool hasSnapshotPerFrame = postDeferredPerFrameValid_ && (postDeferredPerFrameCB_ != nullptr);
	postDeferredPerFrameValid_ = false;

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam || !postDeferredRenderParamsCB_ || !postDeferredCellFadeCB_) {
		return;
	}

	const auto lodVis = streamlod::host::QueryEngineLodVisibility();
	if (lodVis.AllHidden()) {
		return;
	}

	const bool wantVfx = settings.EnableDistantVfx && distantVfxManager_.IsReady();
	const bool wantLights = settings.EnableDistantLights && distantLightManager_.IsReady();
	if (!wantVfx && !wantLights) {
		if (globals::profiler) {
			globals::profiler->MarkPassSkipped("StreamLOD::DistantVfx");
			globals::profiler->MarkPassSkipped("StreamLOD::DistantLights");
		}
		return;
	}

	// By the time Main_RenderWorld returns, later passes (water reflections/cubemaps,
	// displacement, shadow/skylighting, first-person, or paused Console/Menu paths) can leave
	// a non-world camera in `*globals::game::perFrame` (`b12`) or turn off Reverse-Z projection
	// reversal. Validate live `b12` against `WorldRootCamera` (eye + orientation + FOV + Reverse-Z)
	// and prefer the verified `WorldRootCamera` snapshot captured during RenderDeferred().
	const auto pfCheck = streamlod::host::ValidatePerFrameCamera(*cam, postDeferredReverseZ_);
	const bool livePerFramePtrValid = (globals::game::perFrame.get() && *globals::game::perFrame.get());
	const bool liveValid = pfCheck.valid && livePerFramePtrValid;

	ID3D11Buffer* postPerFrameOverride = nullptr;
	if (hasSnapshotPerFrame) {
		postPerFrameOverride = postDeferredPerFrameCB_->CB();
		if (!liveValid && !postDeferredFallbackLogged_) {
			postDeferredFallbackLogged_ = true;
			logger::info(
				"[StreamLOD] RenderPostDeferred overrode non-world live b12 with verified Deferred snapshot (frame {}): "
				"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, shadowProjRev={}, reverseZ={}",
				currentFrame,
				pfCheck.eyeDist,
				pfCheck.orientMatch,
				pfCheck.fwdDot,
				pfCheck.upDot,
				pfCheck.fovMatch,
				pfCheck.perspective,
				pfCheck.reversed,
				streamlod::host::IsShadowStateProjectionReversed(),
				postDeferredReverseZ_);
		}
	} else if (!liveValid) {
		if (!postDeferredPerFrameCB_) {
			return;
		}
		streamlod::host::FallbackPerFrameCB fallbackCB{};
		if (!streamlod::host::BuildFallbackPerFrameBuffer(cam, postDeferredReverseZ_, fallbackCB)) {
			if (!postDeferredFallbackLogged_) {
				postDeferredFallbackLogged_ = true;
				logger::warn(
					"[StreamLOD] RenderPostDeferred skipped (non-world b12 & fallback build failed, frame {}): "
					"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, shadowProjRev={}, reverseZ={}",
					currentFrame,
					pfCheck.eyeDist,
					pfCheck.orientMatch,
					pfCheck.fwdDot,
					pfCheck.upDot,
					pfCheck.fovMatch,
					pfCheck.perspective,
					pfCheck.reversed,
					streamlod::host::IsShadowStateProjectionReversed(),
					postDeferredReverseZ_);
			}
			return;
		}
		postDeferredPerFrameCB_->Update(fallbackCB);
		postPerFrameOverride = postDeferredPerFrameCB_->CB();
		if (!postDeferredFallbackLogged_) {
			postDeferredFallbackLogged_ = true;
			logger::info(
				"[StreamLOD] RenderPostDeferred rebuilt fallback b12 (frame {}): "
				"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, reverseZ={}",
				currentFrame,
				pfCheck.eyeDist,
				pfCheck.orientMatch,
				pfCheck.fwdDot,
				pfCheck.upDot,
				pfCheck.fovMatch,
				pfCheck.perspective,
				pfCheck.reversed,
				postDeferredReverseZ_);
		}
	}

	// Compute manual Reverse-Z depth-stencil override AFTER any fallback SetCameraData call:
	// if ReverseZ's `g_projectionReversed` is currently false because a non-world pass ran
	// after RenderDeferred(), ReverseZ will not auto-flip `LESS_EQUAL -> GREATER_EQUAL`, so
	// DistantVfx & DistantLights bind `GREATER_EQUAL` directly against kMAIN depth.
	const bool forceManualReverseDS = postDeferredReverseZ_ &&
	                                  (!streamlod::host::HostAutoFlipsDepthStencilState() || !streamlod::host::IsShadowStateProjectionReversed());

	{
		// Full D3D11 pipeline state guard (RTV/DSV/OM/RS/VP/IA/VS/PS/CB/SRV/Sampler) so Skyrim's
		// post-world Sky/Water/Bloom/Upscaling passes see zero leaked bindings from DistantVfx/DistantLights.
		streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

		if (streamlod::host::BindMainColorAndReadOnlyDepthTarget(ctx)) {
			const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);

			if (wantVfx) {
				(void)distantVfxManager_.Tick(device, ctx, postDeferredTimer_, 4u);
				if (globals::profiler)
					globals::profiler->BeginPass("StreamLOD::DistantVfx");
				streamlod::adapter::DistantVfxRenderInput vi{};
				vi.renderParamsCB = postDeferredRenderParamsCB_->CB();
				vi.cellFadeCB = postDeferredCellFadeCB_->CB();
				vi.perFrameCBOverride = postPerFrameOverride;
				vi.activeCells = postDeferredCullGrid_;
				vi.frustum = postDeferredFrustum_;
				vi.enableFrustumCull = settings.EnableFrustumCulling;
				vi.enableActiveCellCull = settings.EnableActiveCellCulling;
				vi.reverseZ = postDeferredReverseZ_;
				vi.forceManualReverseDS = forceManualReverseDS;
				vi.maxDistance = std::min(settings.DistantVfxMaxDistance, settings.MaxRenderDistance);
				vi.minDistance = 2048.0f;  // WaterSurface river rapids enforce >= 8192u + per-pixel cell cutout in DistantVfx.hlsl
				vi.globalAlphaScale = settings.DistantVfxAlpha;
				(void)distantVfxManager_.Render(ctx, vi);
				if (globals::profiler)
					globals::profiler->EndPass();
				const uint32_t vDraws = distantVfxManager_.GetStats().lastSubmittedDraws;
				lastVfxDraws_ = vDraws;
				lastFrameDrawCalls_ += vDraws;
			} else if (globals::profiler) {
				globals::profiler->MarkPassSkipped("StreamLOD::DistantVfx");
			}

			if (wantLights) {
				if (globals::profiler)
					globals::profiler->BeginPass("StreamLOD::DistantLights");
				streamlod::adapter::DistantLightRenderInput li{};
				li.renderParamsCB = postDeferredRenderParamsCB_->CB();
				li.cellFadeCB = postDeferredCellFadeCB_->CB();
				li.perFrameCBOverride = postPerFrameOverride;
				li.activeCells = postDeferredCullGrid_;
				li.enableActiveCellCull = settings.EnableActiveCellCulling;
				li.reverseZ = postDeferredReverseZ_;
				li.forceManualReverseDS = forceManualReverseDS;
				li.maxDistance = std::min(settings.DistantLightsMaxDistance, settings.MaxRenderDistance);
				li.minDistance = 3072.0f;
				li.nightFactor = streamlod::host::ComputeSkyrimNightFactor();
				li.intensityScale = settings.DistantLightsIntensity;
				li.sizeScale = settings.DistantLightsSize;
				const bool drewLights = distantLightManager_.Render(ctx, li);
				if (globals::profiler)
					globals::profiler->EndPass();
				if (drewLights) {
					lastLightDraws_ = 1u;
					lastFrameDrawCalls_ += 1u;
				}
			} else if (globals::profiler) {
				globals::profiler->MarkPassSkipped("StreamLOD::DistantLights");
			}
		}
	}

	if (globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}
}

void StreamLOD::RenderReflections(RE::NiCamera* reflectionCamera)
{
	if (!loaded || !resourcesReady_ || !settings.Enabled || !settings.EnableReflectionsPass) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || Util::IsInterior() || globals::state->isMapMenuOpen ||
		streamlod::host::IsFullScreenOrLoadingMenuOpen()) {
		return;
	}

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = reflectionCamera ? reflectionCamera : RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	if (frame != reflectionCallFrame_) {
		if (reflectionCallFrame_ != UINT32_MAX) {
			reflectionCallsMax_ = std::max(reflectionCallsMax_, reflectionCallsThisFrame_);
			if (++reflectionFramesSampled_ == 600u) {
				const auto& a = reflectionCamSample_[0];
				const auto& b = reflectionCamSample_[1];
				logger::info(
					"[StreamLOD] Water reflections over 600 frames: up to {} renders per frame, {} of {} renders after the depth prepass; "
					"last frame render 1 at ({:.0f}, {:.0f}, {:.0f}) axis ({:.3f}, {:.3f}, {:.3f}), render 2 at ({:.0f}, {:.0f}, {:.0f}) axis ({:.3f}, {:.3f}, {:.3f})",
					reflectionCallsMax_, reflectionCallsAfterPrepass_, reflectionCallsTotal_,
					a[0], a[1], a[2], a[3], a[4], a[5], b[0], b[1], b[2], b[3], b[4], b[5]);
			}
		}
		reflectionCallFrame_ = frame;
		reflectionCallsThisFrame_ = 0u;
	}
	++reflectionCallsThisFrame_;
	++reflectionCallsTotal_;
	if (reflectionCallsThisFrame_ <= reflectionCamSample_.size()) {
		const auto& w = cam->world;
		reflectionCamSample_[reflectionCallsThisFrame_ - 1u] = { w.translate.x, w.translate.y, w.translate.z,
			w.rotate.entry[0][0], w.rotate.entry[1][0], w.rotate.entry[2][0] };
	}
	if (prepassDepthFrame_ == frame)
		++reflectionCallsAfterPrepass_;

	// Candidate trim: draw distant LOD into the first reflection render of a frame only.
	if (DEV_FLAG("streamlod.refl.oncePerFrame") && reflectionRenderedFrame_ == frame)
		return;
	reflectionRenderedFrame_ = frame;

	const bool reverseZ = streamlod::host::IsReverseZActive();
	if (settings.EnableTestScene) {
		RenderTestScenePass(device, ctx, cam, false, reverseZ);
	} else if (settings.EnableTreeImpostors ||
			   (settings.EnableTree3DMeshes && settings.RenderTree3DInReflections) ||
			   settings.EnableTerrainLOD ||
			   (settings.EnableStaticObjectLOD && settings.RenderStaticsInReflections)) {
		// Every profiler pass inside RenderWorldPass is primary-view only, so this one does not nest.
		if (globals::profiler)
			globals::profiler->BeginPass("StreamLOD::Reflections");
		RenderWorldPass(device, ctx, cam, TreePassKind::Reflections, reverseZ);
		if (globals::profiler)
			globals::profiler->EndPass();
	}
}

void StreamLOD::RenderWorldPass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	TreePassKind passKind,
	bool reverseZ,
	ID3D11Buffer* perFrameOverride,
	bool* outDrewDepth,
	bool* outHas3D,
	bool* outDrawImpostors)
{
	FrameTrace::CpuStages timings;
	if (!cellFadeCB_ || !terrainCellFadeCB_ || !renderParamsCB_) {
		return;
	}

	const bool isDepthPrepass = (passKind == TreePassKind::DepthPrepass);
	const bool isDeferredColor = (passKind == TreePassKind::DeferredColor);
	const bool isPrimaryView = isDepthPrepass || isDeferredColor;
	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0u;

	// Water reflections get no Hi-Z occlusion or adaptive scaling, so ReflectionTreeDistanceScale bounds
	// their tree range; at 0 they draw no tree LOD and leave the depth-prepass tree cull intact.
	const bool isReflections = (passKind == TreePassKind::Reflections);
	const float reflTreeDistScale = isReflections ? settings.ReflectionTreeDistanceScale : 1.0f;
	const bool reflNoTrees = isReflections && reflTreeDistScale <= 0.0f;

	if (isReflections) {
		// Reflections dispatches on shared GPU cull pipelines, invalidating cached DepthPrepass
		// cull outputs (while keeping `prepassDepthFrame_` intact so DeferredColor still reuses
		// exact timer/dither/fade parameters for bit-identical Early-Z parity).
		if (!reflNoTrees && (settings.EnableTreeImpostors || (settings.EnableTree3DMeshes && settings.RenderTree3DInReflections))) {
			prepassCullValid_ = false;
		}
		if (settings.EnableStaticObjectLOD && settings.RenderStaticsInReflections) {
			prepassStaticCullValid_ = false;
		}
	}

	if (isPrimaryView) {
		if (lastDrawCountFrame_ != currentFrame) {
			lastDrawCountFrame_ = currentFrame;
			lastFrameDrawCalls_ = 0u;
			lastTerrainDraws_ = 0u;
			lastStaticDraws_ = 0u;
			lastTree3DDraws_ = 0u;
			lastImpostorDraws_ = 0u;
			lastSurfelDraws_ = 0u;
			lastVfxDraws_ = 0u;
			lastLightDraws_ = 0u;
			lastGrassDraws_ = 0u;
		}
		PollVisibilityReadbacks(ctx, currentFrame);
		timings.Mark("LOD.Readback");
	}

	const uint32_t depthPrepassMode = GetEffectiveDepthPrepassMode();
	const bool hasPrepassDepthThisFrame =
		isDeferredColor &&
		(depthPrepassMode > 0u) &&
		(prepassDepthFrame_ == currentFrame);

	if (isDeferredColor) {
		lastDepthPrepassActive_ = hasPrepassDepthThisFrame;
		if (!hasPrepassDepthThisFrame) {
			lastPrepassUsedFallbackPerFrame_ = false;
			if (globals::profiler) {
				globals::profiler->MarkPassSkipped("StreamLOD::TerrainDepth");
				globals::profiler->MarkPassSkipped("StreamLOD::StaticDepth");
				globals::profiler->MarkPassSkipped("StreamLOD::Tree3DDepth");
				globals::profiler->MarkPassSkipped("StreamLOD::TreeDepth");
			}
		} else if (!prepassHasStatics_ && globals::profiler) {
			globals::profiler->MarkPassSkipped("StreamLOD::StaticDepth");
		}
	}

	// Tick GPU streaming, RVT page baking, static/3D mesh uploads & EnableParent polling once
	// per primary frame (inside DepthPrepass when active, or DeferredColor otherwise).
	if (isPrimaryView && !hasPrepassDepthThisFrame) {
		if ((settings.EnableTerrainLOD || settings.EnableDistantGrassLOD || autotest_.phase == AutotestPhase::WaitResident) && terrainManager_.IsInitialized()) {
			const auto& p = cam->world.translate;
			const auto tickFrustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 256.0f);
			terrainManager_.Tick(device, ctx, { p.x, p.y, p.z }, settings.TerrainRvtBakesPerFrame, &tickFrustum);
			SyncTerrainShadowsAndGrassAfterAtlasReady(device);
			timings.Mark("LOD.Terrain");
		}
		if (settings.EnableDistantGrassLOD && distantGrassManager_.IsReady()) {
			distantGrassManager_.Tick(device, ctx, 4u);
			timings.Mark("LOD.Grass");
		}
		if ((settings.EnableStaticObjectLOD || autotest_.phase == AutotestPhase::WaitResident) && staticObjectManager_.IsReady()) {
			const uint32_t staticUploadsBudget = settings.PrewarmCurrentWorldspace ? 8u : 4u;
			const auto& p = cam->world.translate;
			const float staticDist = (settings.StaticMaxDistance <= 0.0f) ? settings.MaxRenderDistance : std::min(settings.StaticMaxDistance, settings.MaxRenderDistance);
			(void)staticObjectManager_.Tick(device, ctx, { p.x, p.y, p.z }, staticDist, globals::state->timer, staticUploadsBudget);
			timings.Mark("LOD.Statics");
		}
		{
			const auto sStats = staticObjectManager_.GetStats();
#ifdef ENABLE_LOOPBACK_SERVER
			FrameTrace::StaticResidency(sStats);
#endif
			const uint32_t targetCount = (sStats.inRangeVariants > 0u) ? sStats.inRangeVariants : sStats.totalModelsQueued;
			const uint32_t minModelsForSuppress = std::min(16u, targetCount);
			staticLodSuppressionReady_ =
				sStats.totalInstances > 0u &&
				((minModelsForSuppress > 0u && sStats.residentModels >= minModelsForSuppress) ||
					(sStats.residentModels > 0u && sStats.pendingPrepare == 0u && sStats.pendingUpload == 0u));
		}
		if (impostorBaker_.IsReady() && !IsSurfelModeActive()) {
			const uint32_t bakesBudget = settings.PrewarmCurrentWorldspace ? std::max(4u, settings.MaxBakesPerFrame) : std::clamp(settings.MaxBakesPerFrame, 1u, 8u);
			const uint32_t uploadsBudget = settings.PrewarmCurrentWorldspace ? 16u : 8u;
			impostorBaker_.Tick(device, ctx, globals::state->timer, bakesBudget, uploadsBudget);
			timings.Mark("LOD.Impostors");
		}
		if (IsSurfelModeActive() && surfelBaker_.IsReady()) {
			const uint32_t surfelUploadsBudget = settings.PrewarmCurrentWorldspace ? 16u : 8u;
			surfelBaker_.Tick(device, ctx, globals::state->timer, surfelUploadsBudget);
			timings.Mark("LOD.Surfels");
		}
		if (settings.EnableTree3DMeshes && tree3DManager_.IsReady()) {
			const uint32_t meshUploadsBudget = settings.PrewarmCurrentWorldspace ? 8u : 4u;
			tree3DManager_.Tick(device, ctx, globals::state->timer, meshUploadsBudget);
			timings.Mark("LOD.Trees");
		}
		UpdateEnableParentBitset(ctx, false);
		timings.Mark("LOD.Parents");

		const auto& camP = cam->world.translate;
		worldProxyExteriorActive_ = settings.Enabled && settings.EnableWorldSceneProxy;
		worldSceneProxy_.Update(
			device,
			ctx,
			{ camP.x, camP.y, camP.z },
			settings.WorldSceneProxyRadius,
			currentFrame,
			settings.EnableWorldSceneProxy,
			terrainManager_,
			staticObjectManager_,
			treeCullPipeline_,
			surfelBaker_.GetModelMeanAlbedos(),
			surfelBaker_.GetAlbedoRevision());
		timings.Mark("LOD.Proxy");
	}

	const auto lodVis = streamlod::host::QueryEngineLodVisibility();
	if (lodVis.AllHidden()) {
		return;
	}

	const bool drawGrass = isDeferredColor &&
	                       !lodVis.terrainHidden &&
	                       settings.EnableDistantGrassLOD &&
	                       distantGrassManager_.IsReady() &&
	                       terrainManager_.IsAtlasReady();
	const bool drawTerrain =
		!lodVis.terrainHidden &&
		settings.EnableTerrainLOD &&
		terrainManager_.IsAtlasReady();
	const bool drawStatics =
		!lodVis.objectsHidden &&
		settings.EnableStaticObjectLOD &&
		staticObjectManager_.IsReady() &&
		!staticObjectManager_.GetResidentSubmeshes().empty() &&
		(!isDepthPrepass || depthPrepassMode >= 2u) &&
		(isPrimaryView || settings.RenderStaticsInReflections);

	const auto treeLodMode = static_cast<TreeLodVisualMode>(std::min(settings.TreeFarLodMode, 2u));
	const bool wantSurfels =
		treeLodMode == TreeLodVisualMode::GaussianSurfels ||
		treeLodMode == TreeLodVisualMode::HybridMeshPlusSurfels;
	const bool isHybridSurfelMode = treeLodMode == TreeLodVisualMode::HybridMeshPlusSurfels;

	const bool hasTreeInstances = !lodVis.treesHidden && (treeCullPipeline_.GetInstanceCount() > 0u);
	const bool useSurfels =
		hasTreeInstances &&
		settings.EnableTreeImpostors &&
		wantSurfels &&
		surfelBaker_.IsReady() &&
		surfelBaker_.GetModelMetaSRV() != nullptr &&
		surfelBaker_.GetSurfelPoolSRV() != nullptr;
	const bool useImpostors =
		hasTreeInstances &&
		settings.EnableTreeImpostors &&
		!wantSurfels &&
		impostorBaker_.IsReady() &&
		quadIndexBuf_ &&
		impostorBaker_.GetModelMetaSRV() != nullptr;
	const bool use3DMeshes =
		hasTreeInstances &&
		settings.EnableTree3DMeshes &&
		tree3DManager_.IsReady() &&
		(isPrimaryView || settings.RenderTree3DInReflections);

	ID3D11VertexShader* impVS = useImpostors ? GetTreeImpostorVS() : nullptr;
	ID3D11PixelShader* impPS = useImpostors ? (isDepthPrepass ? GetTreeImpostorDepthPS(reverseZ) : GetTreeImpostorPS(isDeferredColor, reverseZ)) : nullptr;
	ID3D11VertexShader* surfelVS = useSurfels ? GetGaussianSurfelVS() : nullptr;
	ID3D11PixelShader* surfelPS = useSurfels ? (isDepthPrepass ? GetGaussianSurfelDepthPS(reverseZ) : GetGaussianSurfelPS(isDeferredColor, reverseZ)) : nullptr;
	ID3D11VertexShader* mesh3DVS = use3DMeshes ? GetTree3DVS() : nullptr;
	ID3D11PixelShader* mesh3DPS = use3DMeshes ? (isDepthPrepass ? GetTree3DDepthPS(reverseZ) : GetTree3DPS(isDeferredColor, reverseZ)) : nullptr;

	bool drawImpostors = useImpostors && impVS && impPS && !reflNoTrees;
	bool drawSurfels = useSurfels && surfelVS && surfelPS && !reflNoTrees;
	bool draw3DMeshes = use3DMeshes && mesh3DVS && mesh3DPS && !reflNoTrees;
	if (!drawGrass && !drawTerrain && !drawStatics && !drawImpostors && !drawSurfels && !draw3DMeshes) {
		return;
	}

	ZoneScoped;
	const char* zoneName = isDepthPrepass ? "StreamLOD::WorldDepthPrepass" : (isDeferredColor ? "StreamLOD::WorldDeferred" : "StreamLOD::WorldReflections");
	TracyD3D11Zone(globals::state->tracyCtx, zoneName);
	if (isPrimaryView && globals::state->frameAnnotations) {
		globals::state->BeginPerfEvent(zoneName);
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
	streamlod::ActiveCellGrid liveGrid{};
	ActiveCellFadeState fadeState{};
	for (float& f : fadeState.terrainFadeCB.cellFade) f = 1.0f;
	for (float& f : fadeState.depthObjectFadeCB.cellFade) f = 1.0f;
	for (float& f : fadeState.colorObjectFadeCB.cellFade) f = 1.0f;

	float passTimer = globals::state->timer;
	uint32_t passDitherFrame = currentFrame;

	if (hasPrepassDepthThisFrame) {
		// Keep bit-identical cell handoff grid, dither seed, and timer between DepthPrepass and DeferredColor!
		liveGrid = prepassActiveGrid_;
		fadeState = prepassFadeState_;
		passTimer = prepassTimer_;
		passDitherFrame = prepassDitherFrame_;
	} else {
		liveGrid = streamlod::host::ReadActiveCellGrid();
		fadeState.terrainCullGrid = liveGrid;
		fadeState.depthObjectCullGrid = liveGrid;
		fadeState.colorObjectCullGrid = liveGrid;
		if (isPrimaryView) {
			BuildActiveCellFadeState(liveGrid, passTimer, fadeState);
			lastActiveGrid_ = liveGrid;
		}
	}

	const streamlod::ActiveCellGrid& cullGrid = isDepthPrepass ? fadeState.depthObjectCullGrid : fadeState.colorObjectCullGrid;
	const CellFadeCB& fadeCB = isDepthPrepass ? fadeState.depthObjectFadeCB : fadeState.colorObjectFadeCB;
	const streamlod::ActiveCellGrid& terrainCullGrid = fadeState.terrainCullGrid;
	const CellFadeCB& terrainFadeCB = fadeState.terrainFadeCB;

	// Live objects need time to appear. Color keeps their distant stand-ins
	// while depth must leave the cell open. In occluder-only mode we can
	// cull once against the color grid and omit models in those cells from
	// depth. Trees and full static depth still use separate masks.
	const bool trackPrimaryCull = isPrimaryView && !(isDepthPrepass && fadeState.anyObjectInAttachHandoff);
	const auto handoffCells = isDepthPrepass && depthPrepassMode == 2u && fadeState.anyObjectInAttachHandoff ?
		streamlod::adapter::SharedCullHandoffMask(fadeState.depthObjectCullGrid, fadeState.colorObjectCullGrid) :
		0ull;
	const auto& staticGrid = handoffCells ? fadeState.colorObjectCullGrid : cullGrid;
	const bool trackStaticCull = trackPrimaryCull || handoffCells != 0u;
	const bool reuseTreePrepassCull =
		hasPrepassDepthThisFrame &&
		prepassCullValid_ &&
		(prepassCullFrame_ == currentFrame) &&
		!fadeState.anyObjectInAttachHandoff;
	const bool reuseStaticPrepassCull =
		hasPrepassDepthThisFrame &&
		prepassStaticCullValid_ &&
		(prepassCullFrame_ == currentFrame) &&
		prepassHasStatics_;

	const bool needTreeCull = (drawImpostors || drawSurfels || draw3DMeshes) && !reuseTreePrepassCull;
	const bool needStaticCull = drawStatics && !reuseStaticPrepassCull;

	// Build shared frustum & Hi-Z once whenever either Trees or Statics need a GPU cull pass,
	// or reuse exact DepthPrepass frustum for CPU AABB culling during DeferredColor.
	// Note: When DepthPrepass ran in Mode 1 (Terrain & Trees Only), statics were NOT written into
	// kMAIN yet, so StaticCull in DeferredColor can safely use Hi-Z against active cells + terrain
	// with zero self-occlusion, while any Deferred re-cull after StaticDepth or TreeDepth skips Hi-Z.
	streamlod::FrustumPlanes frustum{};
	streamlod::host::HiZSnapshot hiZ{};
	const auto& vf = cam->GetRuntimeData2().viewFrustum;
	const float projScale = isPrimaryView ? (static_cast<float>(screenH) / (2.0f * std::max(0.01f, std::abs(vf.fTop)))) : 256.0f;
	const bool allowHiZForStatics = isPrimaryView && settings.EnableHiZCulling &&
	                                (!hasPrepassDepthThisFrame || (!prepassHasStatics_ && !fadeState.anyObjectInAttachHandoff));
	const bool allowHiZForTrees = isPrimaryView && settings.EnableHiZCulling && !hasPrepassDepthThisFrame;
	const bool needHiZ = (needStaticCull && allowHiZForStatics) || (needTreeCull && allowHiZForTrees);
	if (isPrimaryView && !settings.EnableHiZCulling) {
		lastHiZValid_ = false;
	}

	if (hasPrepassDepthThisFrame && !needTreeCull && !needStaticCull) {
		frustum = prepassFrustum_;
	} else if (needTreeCull || needStaticCull || drawGrass || drawTerrain || drawStatics || draw3DMeshes) {
		frustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 256.0f);
	}

	ID3D11Buffer* activePerFrame = perFrameOverride ? perFrameOverride : (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);

	if (isPrimaryView) {
		UpdateAdaptiveLodForFrame(currentFrame);
	}

	// Hoist TerrainDepth BEFORE Hi-Z pyramid construction during DepthPrepass (~0.06 ms) so BOTH
	// StaticCull and TreeCull immediately gain free Hi-Z occlusion against distant mountain ridges
	// (including in DepthPrepassMode 2/3 where DeferredColor reuses DepthPrepass's StaticCull!).
	bool drewTerrainInPrepass = false;
	if (isDepthPrepass && drawTerrain && activePerFrame != nullptr) {
		RenderParamsCB terrainRcb{};
		terrainRcb.activeGridOriginX = terrainCullGrid.originCellX;
		terrainRcb.activeGridOriginY = terrainCullGrid.originCellY;
		terrainRcb.activeGridLength = terrainCullGrid.gridLength;
		terrainRcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) |
		                   (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
		terrainRcb.crossFadeParams[3] = settings.TreeBrightness;
		terrainRcb.currentTimer = passTimer;
		terrainRcb.ditherFrameCount = passDitherFrame;
		terrainRcb.previousTimer = previousTimer_;
		terrainRcb.treeGamma = settings.TreeGamma;
		renderParamsCB_->Update(terrainRcb);
		terrainCellFadeCB_->Update(terrainFadeCB);

		if (streamlod::host::BindMainDepthOnlyTarget(ctx)) {
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);
			const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			const bool manualReverseDS = reverseZ && !streamlod::host::HostAutoFlipsDepthStencilState();
			ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
			ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
			ctx->IASetInputLayout(nullptr);
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

			if (isPrimaryView)
				globals::profiler->BeginPass("StreamLOD::TerrainDepth");
			streamlod::adapter::TerrainRenderInput ti{};
			ti.passKind = streamlod::adapter::TerrainPassKind::DepthPrepass;
			ti.reverseZ = reverseZ;
			ti.enableRvt = settings.EnableTerrainRvt;
			ti.enableNearRvt = settings.EnableNearTerrainRvt;
			ti.enableDistantWater = settings.EnableDistantWater;
			ti.enableActiveCellCutout = settings.EnableActiveCellCulling;
			ti.bindTargets = false;
			ti.maxRenderDistance = 0.0f;
			ti.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
			ti.hasFrustum = isPrimaryView && settings.EnableFrustumCulling;
			ti.frustum = frustum;
			ti.activeCells = terrainCullGrid;
			ti.renderParamsCB = renderParamsCB_->CB();
			ti.cellFadeCB = terrainCellFadeCB_->CB();
			ti.perFrameCB = activePerFrame;
			terrainManager_.Render(ctx, ti);
			if (isPrimaryView) {
				globals::profiler->EndPass();
				const uint32_t tDraws = terrainManager_.GetStats().lastDrawCalls;
				lastTerrainDraws_ += tDraws;
				lastFrameDrawCalls_ += tDraws;
			}
			drewTerrainInPrepass = true;
			prepassDepthFrame_ = currentFrame;
			lastDepthPrepassActive_ = true;
		}
	}

	if (needTreeCull || needStaticCull) {
		// Unbind RT/DSV before building local Hi-Z so reading kMAIN live depth SRV has zero D3D11 hazard.
		if (isPrimaryView && (isDepthPrepass || needHiZ)) {
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
		}

		hiZ = needHiZ ? streamlod::host::AcquireHiZPyramid(localHiZ_, device, ctx, true) : streamlod::host::HiZSnapshot{};
		if (needHiZ) {
			lastHiZValid_ = hiZ.valid;
		}
	}

	// Adaptive LOD strictly scales Trees and non-landmark Static Objects.
	// Major landmarks (Dragonsreach, Blue Palace, High Hrothgar, castles, towers, bridges, mountains)
	// always keep the un-scaled base MaxDistance, base Mid/Far switch distances, and gentle MinPixelSize.
	const auto& adapt = isPrimaryView ? adaptiveOut_ : streamlod::AdaptiveLodOutput{};
	const float effectiveTreeMaxDist = std::max(8192.0f, settings.MaxRenderDistance * adapt.treeMaxDistScale * reflTreeDistScale);
	const float baseStaticMaxDist = (settings.StaticMaxDistance <= 0.0f) ? settings.MaxRenderDistance : std::min(settings.StaticMaxDistance, settings.MaxRenderDistance);
	float staticMaxDist = baseStaticMaxDist;
	if (adapt.staticMaxDistScale < 0.999f) {
		const float baseStaticCap = (settings.StaticMaxDistance <= 0.0f) ? std::min(settings.MaxRenderDistance, 160000.0f) : settings.StaticMaxDistance;
		staticMaxDist = std::max(12288.0f, std::min(staticMaxDist, baseStaticCap * adapt.staticMaxDistScale));
	}
	const float baseStaticFarLodDist = std::max(0.0f, settings.StaticFarLodDistance);
	const float baseStaticUltraFarLodDist = std::max(0.0f, settings.StaticUltraFarLodDistance);
	const float effectiveStaticFarLodDist = (baseStaticFarLodDist > 0.0f) ? std::max(8192.0f, baseStaticFarLodDist * adapt.staticMidDistScale) : ((adapt.staticMidDistScale < 0.999f) ? std::max(8192.0f, 36000.0f * adapt.staticMidDistScale) : 0.0f);
	const float effectiveStaticUltraFarLodDist = (baseStaticUltraFarLodDist > 0.0f) ? std::max(16384.0f, baseStaticUltraFarLodDist * adapt.staticFarDistScale) : ((adapt.staticFarDistScale < 0.999f) ? std::max(16384.0f, 80000.0f * adapt.staticFarDistScale) : 0.0f);
	const float staticMinPixelSize = isPrimaryView ? std::clamp(settings.StaticMinPixelSize + adapt.staticMinPixelAdd, 0.0f, 24.0f) : std::max(3.0f, settings.StaticMinPixelSize);
	const float landmarkMinPixelSize = isPrimaryView ? std::min(settings.StaticMinPixelSize, 2.0f) : std::max(2.0f, std::min(settings.StaticMinPixelSize, 3.0f));

	// 1. Static Object GPU Culling (Milestone 3/4)
	bool staticsCulled = false;
	if (drawStatics) {
		if (reuseStaticPrepassCull) {
			staticsCulled = true;
		} else {
			streamlod::adapter::StaticCullDispatchInput sc{};
			sc.frustum = frustum;
			sc.activeCells = staticGrid;
			sc.hiZ = allowHiZForStatics ? hiZ : streamlod::host::HiZSnapshot{};
			sc.perFrameCBOverride = perFrameOverride;
			sc.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
			sc.maxRenderDistance = staticMaxDist;
			sc.minRenderDistance = 0.0f;
			sc.farLodDistance = effectiveStaticFarLodDist;
			sc.ultraFarLodDistance = effectiveStaticUltraFarLodDist;
			sc.landmarkMaxRenderDistance = baseStaticMaxDist;
			sc.landmarkMinPixelSize = landmarkMinPixelSize;
			if (isPrimaryView && settings.EnableAdaptiveLOD && settings.EnableZeroInstanceDrawSkip) {
				sc.fullDetailPixels = std::clamp(settings.StaticMinPixelSize, 0.0f, 24.0f);
				// The depth prepass override is built from this camera. Live
				// buffers may lag when switching views or entering a cell.
				const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
				const float x = eye.x - sc.cameraPos.x;
				const float y = eye.y - sc.cameraPos.y;
				const float z = eye.z - sc.cameraPos.z;
				sc.boundedCullEye = perFrameOverride || (x * x + y * y + z * z <= 64.0f * 64.0f);
			}
			sc.landmarkFarLodDistance = baseStaticFarLodDist;
			sc.landmarkUltraFarLodDistance = baseStaticUltraFarLodDist;
			sc.forceFarLod = !isPrimaryView;
			sc.projScale = projScale;
			sc.minPixelSize = staticMinPixelSize;
			sc.occlusionBias = settings.OcclusionBias;
			sc.enableFrustumCull = settings.EnableFrustumCulling;
			sc.enableActiveCellCull = settings.EnableActiveCellCulling;
			sc.reverseZ = reverseZ;
			sc.updateReadback = trackStaticCull;

			if (isPrimaryView)
				globals::profiler->BeginPass("StreamLOD::StaticCull");
			staticsCulled = staticObjectManager_.DispatchCullAndFinalize(ctx, sc);
			if (isPrimaryView)
				globals::profiler->EndPass();

			if (isDepthPrepass && staticsCulled) {
				prepassStaticCullValid_ = trackStaticCull;
				prepassHasStatics_ = true;
			}
		}
	}

	// 2. Tree GPU Culling (Milestone 1a + 1b)
	bool has3DResident = false;
	bool treesCulled = false;
	float crossFadeStart = 0.0f;
	float crossFadeInvWidth = 0.0f;
	float crossFadeEnd = 0.0f;

	if (drawImpostors || drawSurfels || draw3DMeshes) {
		if (reuseTreePrepassCull) {
			treesCulled = true;
			has3DResident = draw3DMeshes && prepassHas3D_;
			drawImpostors = drawImpostors && prepassDrawImpostors_;
			drawSurfels = drawSurfels && prepassDrawSurfels_;
			crossFadeStart = prepassCrossFadeStart_;
			crossFadeInvWidth = prepassCrossFadeInvWidth_;
			crossFadeEnd = prepassCrossFadeEnd_;
		} else {
			float mesh3DMaxDist = 0.0f;
			float mesh3DFadeWidth = 0.0f;
			if (hasPrepassDepthThisFrame) {
				has3DResident = draw3DMeshes && prepassHas3D_;
				drawImpostors = drawImpostors && prepassDrawImpostors_;
				drawSurfels = drawSurfels && prepassDrawSurfels_;
				crossFadeStart = prepassCrossFadeStart_;
				crossFadeInvWidth = prepassCrossFadeInvWidth_;
				crossFadeEnd = prepassCrossFadeEnd_;
				mesh3DMaxDist = crossFadeEnd;
				mesh3DFadeWidth = (crossFadeInvWidth > 0.0f) ? (1.0f / crossFadeInvWidth) : 0.0f;
			} else {
				has3DResident = draw3DMeshes && tree3DManager_.GetResidentModelCount() > 0u;
				const bool adaptCaps3D = (adapt.tree3DMaxDistScale < 0.999f);
				const bool unlimited3DDist = (settings.Tree3DMaxDistance <= 0.0f) && !adaptCaps3D;
				const float base3DDist = (settings.Tree3DMaxDistance <= 0.0f) ? 48000.0f : std::clamp(settings.Tree3DMaxDistance, 8192.0f, 80000.0f);
				mesh3DMaxDist = unlimited3DDist ? (effectiveTreeMaxDist + 1024.0f) : std::clamp(base3DDist * adapt.tree3DMaxDistScale, 8192.0f, 80000.0f);
				mesh3DFadeWidth = unlimited3DDist ? 0.0f : std::clamp(settings.Tree3DFadeWidth, 512.0f, mesh3DMaxDist * 0.5f);
				const float mesh3DFadeStart = unlimited3DDist ? mesh3DMaxDist : std::max(0.0f, mesh3DMaxDist - mesh3DFadeWidth);
				const bool hasFarTreePass = drawImpostors || drawSurfels;
				const bool crossFadeActive = !unlimited3DDist && has3DResident && hasFarTreePass && mesh3DFadeWidth >= 1.0f;

				crossFadeStart = mesh3DFadeStart;
				crossFadeInvWidth = crossFadeActive ? (1.0f / mesh3DFadeWidth) : 0.0f;
				crossFadeEnd = mesh3DMaxDist;
			}

			const bool hasFarTreePass = drawImpostors || drawSurfels;
			// In HybridMeshPlusSurfels mode, near-ring trees render opaque 3D trunks via Tree3D AND
			// volumetric foliage canopies via GaussianSurfels, so emit both tiers from distance 0.
			const float cullMesh3DFadeWidth = (isHybridSurfelMode && drawSurfels && has3DResident) ? mesh3DMaxDist : mesh3DFadeWidth;

			streamlod::adapter::CullDispatchInput cullInput{};
			cullInput.frustum = frustum;
			cullInput.activeCells = cullGrid;
			cullInput.hiZ = allowHiZForTrees ? hiZ : streamlod::host::HiZSnapshot{};
			cullInput.modelMetaSRV = drawSurfels ? surfelBaker_.GetModelMetaSRV() : (drawImpostors ? impostorBaker_.GetModelMetaSRV() : nullptr);
			cullInput.enableVisibilitySRV = visibilityBitsBuf_ ? visibilityBitsBuf_->srv.get() : nullptr;
			cullInput.tree3DBucketsSRV = has3DResident ? tree3DManager_.GetBucketsSRV() : nullptr;
			cullInput.mesh3DVisibleIndicesUAV = has3DResident ? tree3DManager_.GetVisibleIndicesUAV() : nullptr;
			cullInput.mesh3DModelCountsUAV = has3DResident ? tree3DManager_.GetModelCountsUAV() : nullptr;
			cullInput.perFrameOverride = perFrameOverride;
			cullInput.mesh3DBucketCount = has3DResident ? tree3DManager_.GetBucketCapacity() : 0u;
			cullInput.mesh3DMaxDist = has3DResident ? mesh3DMaxDist : 0.0f;
			cullInput.mesh3DFadeWidth = cullMesh3DFadeWidth;
			cullInput.enableImpostors = hasFarTreePass;
			cullInput.enableMesh3D = has3DResident;
			cullInput.maxRenderDistance = effectiveTreeMaxDist;
			cullInput.minRenderDistance = 0.0f;
			cullInput.projScale = projScale;
			cullInput.minPixelSize = isPrimaryView ? settings.MinPixelSize : std::max(2.0f, settings.MinPixelSize);
			cullInput.occlusionBias = settings.OcclusionBias;
			cullInput.enableFrustumCull = settings.EnableFrustumCulling;
			cullInput.enableActiveCellCull = settings.EnableActiveCellCulling;
			cullInput.reverseZ = reverseZ;

			{
				if (isPrimaryView)
					globals::profiler->BeginPass("StreamLOD::TreeCull");
				treesCulled = treeCullPipeline_.DispatchCull(ctx, cullInput);
				if (treesCulled && has3DResident) {
					(void)tree3DManager_.FinalizeIndirectArgs(ctx);
					if (trackPrimaryCull) {
						streamlod::adapter::Tree3DReadbackContext rbCtx{};
						rbCtx.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
						rbCtx.frustum = frustum;
						rbCtx.activeCells = cullGrid;
						rbCtx.max3DDistance = mesh3DMaxDist;
						rbCtx.enableFrustumCull = settings.EnableFrustumCulling;
						rbCtx.enableActiveCellCull = settings.EnableActiveCellCulling;
						rbCtx.hiZValid = allowHiZForTrees && hiZ.valid;
						rbCtx.reverseZ = reverseZ;
						tree3DManager_.UpdateVisibilityReadback(ctx, rbCtx);
					}
				}
				if (isPrimaryView)
					globals::profiler->EndPass();
			}

			if (treesCulled && trackPrimaryCull) {
				SubmitVisibilityReadback(ctx, currentFrame, has3DResident, hasFarTreePass, isDepthPrepass);
			}

			if (isDepthPrepass && treesCulled) {
				prepassCullValid_ = trackPrimaryCull;
				prepassHas3D_ = has3DResident;
				prepassDrawImpostors_ = drawImpostors;
				prepassDrawSurfels_ = drawSurfels;
				prepassCrossFadeStart_ = crossFadeStart;
				prepassCrossFadeInvWidth_ = crossFadeInvWidth;
				prepassCrossFadeEnd_ = crossFadeEnd;
			}
		}
	}

	if (isDepthPrepass) {
		prepassCullFrame_ = currentFrame;
		prepassTimer_ = passTimer;
		prepassDitherFrame_ = passDitherFrame;
		prepassActiveGrid_ = liveGrid;
		prepassFadeState_ = fadeState;
		prepassFrustum_ = frustum;
	}

	if (isPrimaryView && lastTimerFrame_ != currentFrame) {
		previousTimer_ = (lastTimerFrame_ == UINT32_MAX) ? passTimer : currentFrameTimer_;
		currentFrameTimer_ = passTimer;
		lastTimerFrame_ = currentFrame;
	}

	const bool wantPostDeferred = isDeferredColor &&
	                              ((settings.EnableDistantLights && distantLightManager_.IsReady()) ||
									  (settings.EnableDistantVfx && distantVfxManager_.IsReady()));
	const bool anythingToDraw = (drawTerrain && !drewTerrainInPrepass) || (staticsCulled && drawStatics) || (treesCulled && (has3DResident || drawImpostors || drawSurfels)) || drawGrass;
	bool drewSuccessfully = drewTerrainInPrepass;
	if (anythingToDraw || wantPostDeferred) {
		const streamlod::host::WeatherFogSnapshot fog = isDepthPrepass ? streamlod::host::WeatherFogSnapshot{} : streamlod::host::ReadWeatherFogParams();
		const auto bakerStats = impostorBaker_.GetStats();

		RenderParamsCB rcb{};
		rcb.fogNearColor[0] = fog.nearColor[0];
		rcb.fogNearColor[1] = fog.nearColor[1];
		rcb.fogNearColor[2] = fog.nearColor[2];
		rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
		rcb.fogFarColor[0] = fog.farColor[0];
		rcb.fogFarColor[1] = fog.farColor[1];
		rcb.fogFarColor[2] = fog.farColor[2];
		rcb.fogFarColor[3] = settings.DebugColorByCell ? 1.0f : 0.0f;
		for (int i = 0; i < 4; ++i) rcb.fogParam[i] = fog.fogParam[i];
		const auto& rcbGrid = isPrimaryView ? cullGrid : liveGrid;
		rcb.activeGridOriginX = rcbGrid.originCellX;
		rcb.activeGridOriginY = rcbGrid.originCellY;
		rcb.activeGridLength = rcbGrid.gridLength;
		rcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) |
		            ((passKind == TreePassKind::Reflections) ? kRenderFlagInReflection : 0u) |
		            (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
		rcb.impostorTuning[0] = settings.ImpostorAlphaCutoff;
		rcb.impostorTuning[1] = settings.ImpostorParallaxStrength;
		rcb.impostorTuning[2] = settings.ImpostorFadeInSeconds;
		rcb.impostorTuning[3] = static_cast<float>(std::max(64u, bakerStats.sheetResolution));
		rcb.crossFadeParams[0] = crossFadeStart;
		rcb.crossFadeParams[1] = crossFadeInvWidth;
		rcb.crossFadeParams[2] = crossFadeEnd;
		rcb.crossFadeParams[3] = settings.TreeBrightness;
		rcb.currentTimer = passTimer;
		rcb.ditherFrameCount = passDitherFrame;
		rcb.previousTimer = previousTimer_;
		rcb.treeGamma = settings.TreeGamma;
		renderParamsCB_->Update(rcb);
		cellFadeCB_->Update(fadeCB);
		terrainCellFadeCB_->Update(terrainFadeCB);

		if (isDeferredColor) {
			postDeferredValidFrame_ = currentFrame;
			postDeferredCullGrid_ = cullGrid;
			postDeferredFrustum_ = frustum;
			postDeferredTimer_ = passTimer;
			postDeferredReverseZ_ = reverseZ;
			if (postDeferredRenderParamsCB_) {
				postDeferredRenderParamsCB_->Update(rcb);
			}
			if (postDeferredCellFadeCB_) {
				postDeferredCellFadeCB_->Update(fadeCB);
			}
		}

		bool targetsBound = anythingToDraw && (activePerFrame != nullptr);
		if (targetsBound && isDepthPrepass) {
			targetsBound = streamlod::host::BindMainDepthOnlyTarget(ctx);
			if (targetsBound) {
				const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
				D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
				ctx->RSSetViewports(1, &vp);
				prepassDepthFrame_ = currentFrame;
				lastDepthPrepassActive_ = true;
			} else {
				prepassCullValid_ = false;
				prepassStaticCullValid_ = false;
			}
		} else if (targetsBound && isDeferredColor) {
			streamlod::host::BindDeferredGBufferTargets(ctx);
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);
		}

		if (targetsBound) {
			drewSuccessfully = true;
			const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
			const bool manualReverseDS = reverseZ &&
			                             (!streamlod::host::HostAutoFlipsDepthStencilState() ||
											 (isPrimaryView && !streamlod::host::IsShadowStateProjectionReversed()));
			ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
			ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
			ctx->IASetInputLayout(nullptr);
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

			// Pass 0 (Milestone 2): GPU Terrain Clipmap (+ RVT + optional water) drawn FIRST for maximum Early-Z!
			// (Skipped here if TerrainDepth already ran before Hi-Z pyramid construction in DepthPrepass.)
			if (drawTerrain && !drewTerrainInPrepass) {
				if (isPrimaryView)
					globals::profiler->BeginPass(isDepthPrepass ? "StreamLOD::TerrainDepth" : "StreamLOD::TerrainDraw");
				streamlod::adapter::TerrainRenderInput ti{};
				ti.passKind = isDepthPrepass ? streamlod::adapter::TerrainPassKind::DepthPrepass : (isDeferredColor ? streamlod::adapter::TerrainPassKind::DeferredColor : streamlod::adapter::TerrainPassKind::Reflections);
				ti.reverseZ = reverseZ;
				ti.enableRvt = settings.EnableTerrainRvt;
				ti.enableNearRvt = settings.EnableNearTerrainRvt;
				ti.enableDistantWater = settings.EnableDistantWater;
				ti.enableActiveCellCutout = settings.EnableActiveCellCulling;
				ti.bindTargets = false;
				// Terrain clipmap spans the full stitched worldspace horizon (7 rings <= 524,288u, ~0.04 ms)
				// bounded naturally by `inAtlas`, so distant horizon peaks like Red Mountain (cell(93,-3),
				// ~285k from Winterhold) never clip out beneath native animated plumes while
				// `MaxRenderDistance` continues to control trees & static objects.
				ti.maxRenderDistance = 0.0f;
				ti.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
				ti.hasFrustum = isPrimaryView && settings.EnableFrustumCulling;
				ti.frustum = frustum;
				ti.activeCells = isPrimaryView ? terrainCullGrid : liveGrid;
				ti.renderParamsCB = renderParamsCB_->CB();
				ti.cellFadeCB = terrainCellFadeCB_->CB();
				ti.perFrameCB = activePerFrame;
				terrainManager_.Render(ctx, ti);
				if (isPrimaryView) {
					globals::profiler->EndPass();
					const uint32_t tDraws = terrainManager_.GetStats().lastDrawCalls;
					lastTerrainDraws_ += tDraws;
					lastFrameDrawCalls_ += tDraws;
				}
			}

			bool anyCellFading = false;
			for (float f : fadeCB.cellFade) {
				if (f > 0.005f && f < 0.995f) {
					anyCellFading = true;
					break;
				}
			}

			// Pass 1 (Milestone 3): GPU-Instanced Static Object 3D LOD (mountains, rocks, forts, architecture).
			if (staticsCulled && drawStatics) {
				if (isPrimaryView)
					globals::profiler->BeginPass(isDepthPrepass ? "StreamLOD::StaticDepth" : "StreamLOD::StaticDraw");
				streamlod::adapter::StaticRenderInput sr{};
				sr.passKind = isDepthPrepass ? streamlod::adapter::StaticPassKind::DepthPrepass : (isDeferredColor ? streamlod::adapter::StaticPassKind::DeferredColor : streamlod::adapter::StaticPassKind::Reflections);
				sr.reverseZ = reverseZ;
				sr.renderParamsCB = renderParamsCB_->CB();
				sr.cellFadeCB = cellFadeCB_->CB();
				sr.perFrameCBOverride = activePerFrame;
				sr.anisoWrapSampler = anisoWrapSampler_.get();
				sr.linearSampler = linearSampler_.get();
				sr.rsSolid = rsStateSolid_.get();
				sr.rsDoubleSided = rsStateDoubleSided_.get();
				sr.currentTimer = passTimer;
				sr.fadeInSeconds = settings.ImpostorFadeInSeconds;
				sr.anyActiveCellFading = anyCellFading;
				sr.handoffCells = handoffCells;
				sr.frustum = frustum;
				sr.enableFrustumCull = settings.EnableFrustumCulling;
				sr.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
				sr.maxRenderDistance = staticMaxDist;
				sr.projScale = projScale;
				sr.minPixelSize = staticMinPixelSize;
				sr.farLodDistance = effectiveStaticFarLodDist;
				sr.ultraFarLodDistance = effectiveStaticUltraFarLodDist;
				sr.landmarkMaxRenderDistance = baseStaticMaxDist;
				sr.landmarkMinPixelSize = landmarkMinPixelSize;
				sr.landmarkFarLodDistance = baseStaticFarLodDist;
				sr.landmarkUltraFarLodDistance = baseStaticUltraFarLodDist;
				sr.forceFarLod = !isPrimaryView;
				sr.depthOccluderOnly = isDepthPrepass && (depthPrepassMode == 2u);
				sr.occluderMinRadius = settings.StaticOccluderMinRadius;
				sr.prepassFullStaticDepth =
					isDeferredColor &&
					reuseStaticPrepassCull &&
					!lastPrepassUsedFallbackPerFrame_ &&
					(perFrameOverride == nullptr) &&
					(depthPrepassMode >= 3u);
				sr.dsDepthEqual = dsStateDepthEqual_.get();
				sr.dsRestore = manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get();
				sr.activeCells = isPrimaryView ? staticGrid : liveGrid;
				sr.enableActiveCellCull = settings.EnableActiveCellCulling;
				sr.enableOpaqueDepthCompaction = settings.EnableOpaqueDepthCompaction;
				sr.enableZeroInstanceSkip = settings.EnableZeroInstanceDrawSkip && trackStaticCull;
				sr.enableMaterialArrayBatching = settings.EnableMaterialArrayBatching;
				const bool staticRendered = staticObjectManager_.Render(ctx, sr);
				if (isDepthPrepass && !staticRendered) {
					prepassHasStatics_ = false;
					prepassStaticCullValid_ = false;
				}
				if (isPrimaryView) {
					globals::profiler->EndPass();
					const uint32_t sDraws = staticObjectManager_.GetStats().lastSubmittedDraws;
					lastStaticDraws_ += sDraws;
					lastFrameDrawCalls_ += sDraws;
				}
			}

			ID3D11Buffer* renderCB[1]{ renderParamsCB_->CB() };
			ID3D11Buffer* cellFadeBuf[1]{ cellFadeCB_->CB() };
			ID3D11Buffer* sharedCB[1]{ globals::state->sharedDataCB->CB() };
			ID3D11Buffer* perFrameCB[1]{ activePerFrame };
			ID3D11Buffer* hostPSCBs[3]{
				globals::state->permutationCB->CB(),
				globals::state->sharedDataCB->CB(),
				globals::state->featureDataCB->CB()
			};

			// Pass 2 (Milestone 1b): Tier-0 near-ring 3D tree meshes (batched CB1 offsets, NullPS trunks, CPU frustum/dist cull).
			if (treesCulled && has3DResident && tree3DManager_.GetIndirectArgsBuffer()) {
				if (isPrimaryView)
					globals::profiler->BeginPass(isDepthPrepass ? "StreamLOD::Tree3DDepth" : "StreamLOD::Tree3DDraw");
				streamlod::adapter::Tree3DRenderInput tr{};
				tr.isDepthPrepass = isDepthPrepass;
				tr.isPrimaryView = isPrimaryView;
				tr.vs = mesh3DVS;
				tr.ps = mesh3DPS;
				tr.renderParamsCB = renderParamsCB_->CB();
				tr.cellFadeCB = cellFadeCB_->CB();
				tr.perFrameCB = activePerFrame;
				tr.instancesSRV = treeCullPipeline_.GetInstancesSRV();
				tr.impostorMetaSRV = drawSurfels ? surfelBaker_.GetModelMetaSRV() : (drawImpostors ? impostorBaker_.GetModelMetaSRV() : nullptr);
				tr.anisoWrapSampler = anisoWrapSampler_.get();
				tr.linearSampler = linearSampler_.get();
				tr.rsSolid = rsStateSolid_.get();
				tr.rsDoubleSided = rsStateDoubleSided_.get();
				tr.currentTimer = passTimer;
				tr.fadeInSeconds = settings.ImpostorFadeInSeconds;
				tr.anyActiveCellFading = anyCellFading;
				tr.crossFadeActive = (crossFadeInvWidth > 0.0f);
				tr.frustum = frustum;
				tr.enableFrustumCull = settings.EnableFrustumCulling;
				tr.activeCells = isPrimaryView ? cullGrid : liveGrid;
				tr.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
				tr.max3DDistance = (crossFadeEnd > 1.0f) ? crossFadeEnd : settings.MaxRenderDistance;
				tr.skipFoliageSubmeshes = isHybridSurfelMode && drawSurfels;
				tr.enableOpaqueDepthCompaction = settings.EnableOpaqueDepthCompaction;
				tr.enableZeroInstanceSkip = settings.EnableZeroInstanceDrawSkip && trackPrimaryCull;
				(void)tree3DManager_.Render(ctx, tr);
				if (isPrimaryView) {
					globals::profiler->EndPass();
					const uint32_t m3Draws = tree3DManager_.GetStats().lastSubmittedDraws;
					lastTree3DDraws_ += m3Draws;
					lastFrameDrawCalls_ += m3Draws;
				}
			}

			// Pass 3a (Phase 2A): Stochastic Deferred 2D Gaussian Surfel Tree LOD (1 DrawInstancedIndirect call).
			if (treesCulled && drawSurfels) {
				streamlod::adapter::SurfelDrawParamsCB scb{};
				scb.surfelScale = std::clamp(settings.SurfelScale, 0.5f, 2.0f);
				scb.alphaBoost = std::clamp(settings.SurfelAlphaBoost, 0.6f, 2.0f);
				scb.lodThinStartDist = 28000.0f;
				scb.lodThinEndDist = std::max(64000.0f, effectiveTreeMaxDist * 0.65f);
				scb.maxSurfelsPerTree = std::clamp(settings.SurfelBudgetPerTree, 64u, 512u);
				scb.minFarSurfels = std::min(24u, scb.maxSurfelsPerTree);
				scb.drawFlags =
					((isHybridSurfelMode && has3DResident) ? 1u : 0u) |
					(settings.SurfelTemporalJitter ? 2u : 0u);
				scb.grazingTiltStrength = 0.45f;
				scb.minScreenRadiusPx = isPrimaryView ? 0.85f : 1.5f;
				scb.projScale = projScale;
				surfelBaker_.UpdateDrawParams(scb);

				if (surfelBaker_.GetDrawParamsCB() &&
					surfelBaker_.GetIndirectArgsBuffer() &&
					surfelBaker_.PrepareIndirectDrawArgs(
						ctx,
						treeCullPipeline_.GetIndirectArgsBuffer(),
						scb.maxSurfelsPerTree)) {
					ctx->RSSetState(rsStateDoubleSided_.get());
					ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0u);

					ID3D11Buffer* surfelCB[1]{ surfelBaker_.GetDrawParamsCB() };
					ID3D11ShaderResourceView* vsSRVs[5]{
						treeCullPipeline_.GetInstancesSRV(),
						treeCullPipeline_.GetVisibleIndicesSRV(),
						surfelBaker_.GetModelMetaSRV(),
						surfelBaker_.GetSurfelPoolSRV(),
						has3DResident ? tree3DManager_.GetBucketsSRV() : nullptr
					};
					ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

					ctx->VSSetShader(surfelVS, nullptr, 0);
					ctx->VSSetConstantBuffers(0, 1, renderCB);
					ctx->VSSetConstantBuffers(1, 1, surfelCB);
					ctx->VSSetConstantBuffers(2, 1, cellFadeBuf);
					ctx->VSSetConstantBuffers(5, 1, sharedCB);
					ctx->VSSetConstantBuffers(12, 1, perFrameCB);
					ctx->VSSetShaderResources(0, 5, vsSRVs);

					ctx->PSSetShader(surfelPS, nullptr, 0);
					ctx->PSSetConstantBuffers(0, 1, renderCB);
					ctx->PSSetConstantBuffers(1, 1, surfelCB);
					ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
					ctx->PSSetConstantBuffers(12, 1, perFrameCB);
					ctx->PSSetSamplers(0, 1, psSamplers);

					{
						if (isPrimaryView && globals::profiler)
							globals::profiler->BeginPass(isDepthPrepass ? "StreamLOD::TreeDepth" : "StreamLOD::TreeDraw");
						ctx->DrawInstancedIndirect(surfelBaker_.GetIndirectArgsBuffer(), 0u);
						if (isPrimaryView) {
							if (globals::profiler)
								globals::profiler->EndPass();
							lastSurfelDraws_ += 1u;
							lastFrameDrawCalls_ += 1u;
						}
					}

					ID3D11ShaderResourceView* nullSRVs[5]{ nullptr, nullptr, nullptr, nullptr, nullptr };
					ID3D11Buffer* nullCB[1]{ nullptr };
					ctx->VSSetShaderResources(0, 5, nullSRVs);
					ctx->VSSetConstantBuffers(1, 1, nullCB);
					ctx->PSSetConstantBuffers(1, 1, nullCB);
				}
			}

			// Pass 3b (Milestone 1a): Far octahedral tree impostors (1 single indirect draw call for all distant forests!).
			if (treesCulled && drawImpostors) {
				ctx->RSSetState(rsStateDoubleSided_.get());
				ctx->IASetIndexBuffer(quadIndexBuf_.get(), DXGI_FORMAT_R16_UINT, 0u);

				ID3D11ShaderResourceView* vsSRVs[4]{
					treeCullPipeline_.GetInstancesSRV(),
					treeCullPipeline_.GetVisibleIndicesSRV(),
					impostorBaker_.GetModelMetaSRV(),
					has3DResident ? tree3DManager_.GetBucketsSRV() : nullptr
				};
				ID3D11ShaderResourceView* psSRVs[3]{
					impostorBaker_.GetAlbedoArraySRV(),
					isDepthPrepass ? nullptr : impostorBaker_.GetNormalRoughArraySRV(),
					impostorBaker_.GetDepthArraySRV()
				};
				ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

				ctx->VSSetShader(impVS, nullptr, 0);
				ctx->VSSetConstantBuffers(0, 1, renderCB);
				ctx->VSSetConstantBuffers(2, 1, cellFadeBuf);
				ctx->VSSetConstantBuffers(5, 1, sharedCB);
				ctx->VSSetConstantBuffers(12, 1, perFrameCB);
				ctx->VSSetShaderResources(0, 4, vsSRVs);

				ctx->PSSetShader(impPS, nullptr, 0);
				ctx->PSSetConstantBuffers(0, 1, renderCB);
				ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
				ctx->PSSetConstantBuffers(12, 1, perFrameCB);
				ctx->PSSetShaderResources(0, 3, psSRVs);
				ctx->PSSetSamplers(0, 1, psSamplers);

				{
					if (isPrimaryView)
						globals::profiler->BeginPass(isDepthPrepass ? "StreamLOD::TreeDepth" : "StreamLOD::TreeDraw");
					ctx->DrawIndexedInstancedIndirect(treeCullPipeline_.GetIndirectArgsBuffer(), 0u);
					if (isPrimaryView) {
						globals::profiler->EndPass();
						lastImpostorDraws_ += 1u;
						lastFrameDrawCalls_ += 1u;
					}
				}

				ID3D11ShaderResourceView* nullSRVs[4]{ nullptr, nullptr, nullptr, nullptr };
				ctx->VSSetShaderResources(0, 4, nullSRVs);
				ctx->PSSetShaderResources(0, 3, nullSRVs);
			}

			// Pass 4 (Milestone 7): Hybrid Distant Grass LOD (GPU Procedural + optional NGIO .cgid, 1 indirect draw)
			if (drawGrass) {
				const auto& meta = terrainManager_.GetAtlasMeta();
				streamlod::adapter::DistantGrassRenderInput gi{};
				gi.renderParamsCB = renderParamsCB_->CB();
				gi.cellFadeCB = terrainCellFadeCB_->CB();
				gi.perFrameCBOverride = activePerFrame;
				gi.srvHeightmap = terrainManager_.GetHeightmapSRV();
				gi.srvWorldNormal = terrainManager_.GetWorldNormalSRV();
				gi.srvVertexColor = terrainManager_.GetVertexColorSRV();
				gi.srvQuadPalettes = terrainManager_.GetQuadPalettesSRV();
				gi.srvSplatWeights = terrainManager_.GetSplatWeightsSRV();
				gi.srvMacroAlbedo = terrainManager_.GetMacroAlbedoSRV();
				gi.atlasMinX = meta.WorldOriginX();
				gi.atlasMinY = meta.WorldOriginY();
				gi.atlasExtentX = meta.WorldExtentX();
				gi.atlasExtentY = meta.WorldExtentY();
				gi.atlasWidth = meta.width;
				gi.atlasHeight = meta.height;
				gi.quadsX = meta.quadsX;
				gi.quadsY = meta.quadsY;
				gi.splatWidth = meta.splatWidth;
				gi.splatHeight = meta.splatHeight;
				gi.minHeight = meta.minHeight;
				gi.maxHeight = meta.maxHeight;
				gi.defaultWaterHeight = meta.defaultWaterHeight;
				gi.cameraPos = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
				gi.cameraForward = { cam->world.rotate.entry[0][0], cam->world.rotate.entry[1][0], cam->world.rotate.entry[2][0] };
				gi.frustum = frustum;
				gi.activeCells = terrainCullGrid;
				gi.enableFrustumCull = settings.EnableFrustumCulling;
				gi.reverseZ = reverseZ;
				gi.deferredPass = isDeferredColor;

				// Align M7 Distant Grass near handoff with the TRUE active-cell grass extent:
				// When GrassOptimizations.RenderDistanceOverride is huge (e.g. 100000 = unlimited within uGrids),
				// native grass still stops at the 5x5 attached active-cell border (~10240u). Using active-cell
				// culling + CellFade seamlessly starts distant grass immediately outside attached cells with
				// zero bare gap and zero double-grass overlap!
				// The padded handoff grid includes a detached ring. Only the live
				// grid describes the native grass edge.
				const float activeGridHalfSpan = (liveGrid.valid && liveGrid.gridLength > 0u) ?
				                                     static_cast<float>(liveGrid.gridLength) * 0.5f * streamlod::kCellSize :
				                                     10240.0f;
				const float autoGrassDist = streamlod::host::QueryActiveGrassFadeDistance();
				if (settings.DistantGrassMinDistanceOverride > 0.0f) {
					gi.enableActiveCellCull = false;
					gi.minDistance = settings.DistantGrassMinDistanceOverride;
				} else if (autoGrassDist >= activeGridHalfSpan - 1024.0f) {
					gi.enableActiveCellCull = settings.EnableActiveCellCulling;
					gi.minDistance = std::max(2048.0f, activeGridHalfSpan - 3072.0f);
				} else {
					gi.enableActiveCellCull = false;
					gi.minDistance = std::max(2048.0f, autoGrassDist - 1024.0f);
				}
				gi.maxDistance = std::max(gi.minDistance + 4096.0f, std::min(settings.DistantGrassMaxDistance, settings.MaxRenderDistance));
				gi.densityScale = settings.DistantGrassDensity;
				gi.bladeHeightScale = settings.DistantGrassHeightScale;
				gi.brightness = settings.DistantGrassBrightness;
				gi.saturation = settings.DistantGrassSaturation;
				gi.terrainBlend = settings.DistantGrassTerrainBlend;
				gi.subsurfaceScale = settings.DistantGrassSubsurfaceScale;
				gi.rootAO = settings.DistantGrassRootAO;
				gi.widthScale = settings.DistantGrassWidthScale;
				gi.windStrength = settings.DistantGrassWindStrength;
				gi.fadeWidth = 2048.0f;

				if (globals::profiler)
					globals::profiler->BeginPass("StreamLOD::DistantGrass");
				const bool drewGrass = distantGrassManager_.GenerateAndRender(ctx, gi);
				if (globals::profiler)
					globals::profiler->EndPass();
				const uint32_t gDraws = drewGrass ? distantGrassManager_.GetStats().lastDrawCalls : 0u;
				lastGrassDraws_ = gDraws;
				lastFrameDrawCalls_ += gDraws;
			} else if (isDeferredColor && globals::profiler) {
				lastGrassDraws_ = 0u;
				globals::profiler->MarkPassSkipped("StreamLOD::DistantGrass");
			}

			if (isDeferredColor) {
				lastFrameRendered_ = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
			}
		}
	}

	if (outDrewDepth) {
		*outDrewDepth = drewSuccessfully;
	}
	if (outHas3D) {
		*outHas3D = has3DResident;
	}
	if (outDrawImpostors) {
		*outDrawImpostors = drawImpostors || drawSurfels;
	}

	if (isPrimaryView && globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (isPrimaryView && globals::state->frameAnnotations) {
		globals::state->EndPerfEvent();
	}
}

void StreamLOD::RenderTestScenePass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	bool deferredPass,
	bool reverseZ)
{
	if (!testMeshVerticesBuf_ || !testMeshIndexBuf_ || !EnsureTestSceneUploaded(device)) {
		return;
	}

	ID3D11VertexShader* vs = GetTestVS();
	ID3D11PixelShader* ps = GetTestPS(deferredPass, reverseZ);
	if (!vs || !ps) {
		return;
	}

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, deferredPass ? "StreamLOD::TestDeferred" : "StreamLOD::TestReflections");
	if (deferredPass && globals::state->frameAnnotations) {
		globals::state->BeginPerfEvent("StreamLOD::TestDeferred");
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

	const streamlod::ActiveCellGrid activeCells = streamlod::host::ReadActiveCellGrid();
	const streamlod::FrustumPlanes frustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 128.0f);
	const auto& vf = cam->GetRuntimeData2().viewFrustum;
	const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
	const float projScale = deferredPass ? (static_cast<float>(screenH) / (2.0f * std::max(0.01f, std::abs(vf.fTop)))) : 256.0f;

	const streamlod::host::HiZSnapshot hiZ = deferredPass ? streamlod::host::AcquireHiZPyramid(localHiZ_, device, ctx, settings.EnableHiZCulling) : streamlod::host::HiZSnapshot{};

	if (deferredPass) {
		lastActiveGrid_ = activeCells;
		lastHiZValid_ = hiZ.valid;
	}

	streamlod::adapter::CullDispatchInput cullInput{};
	cullInput.frustum = frustum;
	cullInput.activeCells = activeCells;
	cullInput.hiZ = hiZ;
	cullInput.maxRenderDistance = settings.MaxRenderDistance;
	cullInput.minRenderDistance = 0.0f;
	cullInput.projScale = projScale;
	cullInput.minPixelSize = deferredPass ? settings.MinPixelSize : std::max(2.0f, settings.MinPixelSize);
	cullInput.occlusionBias = settings.OcclusionBias;
	cullInput.enableFrustumCull = settings.EnableFrustumCulling;
	cullInput.enableActiveCellCull = settings.EnableActiveCellCulling;
	cullInput.reverseZ = reverseZ;

	bool culled = false;
	{
		if (deferredPass)
			globals::profiler->BeginPass("StreamLOD::Cull");
		culled = testCullPipeline_.DispatchCull(ctx, cullInput);
		if (deferredPass)
			globals::profiler->EndPass();
	}

	if (culled) {
		const streamlod::host::WeatherFogSnapshot fog = streamlod::host::ReadWeatherFogParams();
		RenderParamsCB rcb{};
		rcb.fogNearColor[0] = fog.nearColor[0];
		rcb.fogNearColor[1] = fog.nearColor[1];
		rcb.fogNearColor[2] = fog.nearColor[2];
		rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
		rcb.fogFarColor[0] = fog.farColor[0];
		rcb.fogFarColor[1] = fog.farColor[1];
		rcb.fogFarColor[2] = fog.farColor[2];
		rcb.fogFarColor[3] = settings.DebugColorByCell ? 1.0f : 0.0f;
		for (int i = 0; i < 4; ++i) rcb.fogParam[i] = fog.fogParam[i];
		rcb.activeGridOriginX = activeCells.originCellX;
		rcb.activeGridOriginY = activeCells.originCellY;
		rcb.activeGridLength = activeCells.gridLength;
		rcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) |
		            (deferredPass ? 0u : kRenderFlagInReflection) |
		            (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
		rcb.crossFadeParams[3] = settings.TreeBrightness;
		rcb.previousTimer = previousTimer_;
		rcb.treeGamma = settings.TreeGamma;
		renderParamsCB_->Update(rcb);

		if (deferredPass) {
			streamlod::host::BindDeferredGBufferTargets(ctx);
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);
		}

		const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		const bool manualReverseDS = reverseZ && !streamlod::host::HostAutoFlipsDepthStencilState();
		ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
		ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
		ctx->RSSetState(rsStateSolid_.get());

		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->IASetIndexBuffer(testMeshIndexBuf_.get(), DXGI_FORMAT_R16_UINT, 0u);

		ID3D11Buffer* renderCB[1]{ renderParamsCB_->CB() };
		ID3D11Buffer* perFrameCB[1]{ *globals::game::perFrame.get() };
		ID3D11Buffer* hostPSCBs[3]{
			globals::state->permutationCB->CB(),
			globals::state->sharedDataCB->CB(),
			globals::state->featureDataCB->CB()
		};
		ID3D11ShaderResourceView* vsSRVs[3]{
			testMeshVerticesBuf_->srv.get(),
			testCullPipeline_.GetInstancesSRV(),
			testCullPipeline_.GetVisibleIndicesSRV()
		};
		ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

		ctx->VSSetShader(vs, nullptr, 0);
		ctx->VSSetConstantBuffers(0, 1, renderCB);
		ctx->VSSetConstantBuffers(12, 1, perFrameCB);
		ctx->VSSetShaderResources(0, 3, vsSRVs);

		ctx->PSSetShader(ps, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, renderCB);
		ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
		ctx->PSSetConstantBuffers(12, 1, perFrameCB);
		ctx->PSSetSamplers(0, 1, psSamplers);

		{
			if (deferredPass)
				globals::profiler->BeginPass("StreamLOD::Draw");
			ctx->DrawIndexedInstancedIndirect(testCullPipeline_.GetIndirectArgsBuffer(), 0u);
			if (deferredPass)
				globals::profiler->EndPass();
		}

		ID3D11ShaderResourceView* nullVSSRVs[3]{ nullptr, nullptr, nullptr };
		ctx->VSSetShaderResources(0, 3, nullVSSRVs);
		if (deferredPass) {
			lastFrameRendered_ = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
		}
	}

	if (deferredPass && globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (deferredPass && globals::state->frameAnnotations) {
		globals::state->EndPerfEvent();
	}
}

void StreamLOD::ApplyAutotestSettings(const json& mergedJson)
{
	const Settings prev = settings;
	Settings next = prev;
	try {
		next = mergedJson.get<Settings>();
	} catch (const std::exception& ex) {
		logger::warn("[StreamLOD][Autotest] Failed to apply partial settings JSON (keeping previous): {}", ex.what());
		return;
	}
	if (mergedJson.is_object()) {
		if (mergedJson.contains("DepthPrepassMode")) {
			next.DepthPrepassMode = std::min(next.DepthPrepassMode, 3u);
			next.EnableDepthPrepass = (next.DepthPrepassMode > 0u);
		} else if (mergedJson.contains("EnableDepthPrepass")) {
			next.DepthPrepassMode = next.EnableDepthPrepass ? 1u : 0u;
		}
	}
	ClampStreamLODSettings(next);
	settings = next;
	SyncCacheDirectory();

	InvalidateBuildInputs(prev);
	if (settings.EnableDepthPrepass && !prev.EnableDepthPrepass) {
		prepassDiagLogged_ = false;
		prepassGuardSkipLogged_ = false;
		prepassVisReadbackLogged_ = false;
	}
	if (!settings.EnableDepthPrepass) {
		prepassCullValid_ = false;
		prepassStaticCullValid_ = false;
		lastDepthPrepassActive_ = false;
		lastPrepassUsedFallbackPerFrame_ = false;
	}
	prepassToggleWasEnabled_ = settings.EnableDepthPrepass;
}

void StreamLOD::FinishAutotest(const std::string& status, const std::string& error)
{
	if (autotest_.restoreSettingsOnFinish) {
		const json savedJson = autotest_.savedSettings;
		ApplyAutotestSettings(savedJson);
	}

	const streamlod::WorldspaceId wsId = (activeWorldspaceId_ != streamlod::kInvalidFormId) ? activeWorldspaceId_ : streamlod::host::GetActiveWorldspaceId();
	float camX = 0.0f;
	float camY = 0.0f;
	float camZ = 0.0f;
	if (auto* cam = RE::Main::WorldRootCamera()) {
		camX = cam->world.translate.x;
		camY = cam->world.translate.y;
		camZ = cam->world.translate.z;
	}

	const json result{
		{ "runId", autotest_.runId },
		{ "status", status },
		{ "error", error },
		{ "worldspace", activeWorldspaceName_ },
		{ "worldspaceFormId", std::format("0x{:08X}", wsId) },
		{ "cameraPos", json::array({ camX, camY, camZ }) },
		{ "reverseZ", streamlod::host::IsReverseZActive() },
		{ "steps", autotest_.stepResults }
	};

	const std::filesystem::path cacheResultPath = streamlod::host::GetStreamLODCacheDir() / "autotest_result.json";
	if (!autotest_.outputDirAbs.empty()) {
		const std::filesystem::path outResultPath = autotest_.outputDirAbs / "autotest_result.json";
		if (!WriteJsonFileAtomic(outResultPath, result)) {
			logger::warn("[StreamLOD][Autotest] Failed to write '{}'", streamlod::PathToUtf8(outResultPath));
		}
	}
	if (!WriteJsonFileAtomic(cacheResultPath, result)) {
		logger::warn("[StreamLOD][Autotest] Failed to write '{}'", streamlod::PathToUtf8(cacheResultPath));
	}
	if (!autotest_.configPath.empty()) {
		const std::filesystem::path cfgResultPath = autotest_.configPath.parent_path() / "autotest_result.json";
		if (cfgResultPath != cacheResultPath) {
			(void)WriteJsonFileAtomic(cfgResultPath, result);
		}
	}

	if (!autotest_.configPath.empty()) {
		std::error_code ec;
		std::filesystem::remove(autotest_.configPath, ec);
	}

	logger::info(
		"[StreamLOD][Autotest] Completed run '{}' (status='{}', error='{}', steps={}, quitWhenDone={})",
		autotest_.runId,
		status,
		error,
		autotest_.stepResults.size(),
		autotest_.quitWhenDone);

	const bool shouldQuit = autotest_.quitWhenDone;
	autotest_.phase = AutotestPhase::Completed;

	if (shouldQuit) {
		const auto requestQuit = []() {
			if (auto* main = RE::Main::GetSingleton()) {
				main->GetRuntimeData().quitGame = true;
			}
		};
		if (auto* tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask(requestQuit);
		} else {
			requestQuit();
		}
	}
}

void StreamLOD::TickAutotest()
{
	if (!loaded || !autotest_.dataLoaded || !globals::state) {
		return;
	}
	if (autotest_.phase == AutotestPhase::Completed) {
		return;
	}

	const auto now = std::chrono::steady_clock::now();
	const auto elapsedSec = [now](std::chrono::steady_clock::time_point start) -> double {
		return std::chrono::duration<double>(now - start).count();
	};

	if (autotest_.phase == AutotestPhase::Idle) {
		if ((autotest_.pollCounter++ % kAutotestPollIntervalFrames) != 0u) {
			return;
		}
		std::filesystem::path cfgPath = streamlod::host::GetStreamLODCacheDir() / "autotest.json";
		std::error_code ec;
		if (!std::filesystem::is_regular_file(cfgPath, ec)) {
			cfgPath = streamlod::host::GetLegacyStreamLODDataDir() / "autotest.json";
			ec.clear();
			if (!std::filesystem::is_regular_file(cfgPath, ec)) {
				return;
			}
		}

		json doc;
		try {
			std::ifstream ifs(cfgPath, std::ios::binary);
			if (!ifs.is_open()) {
				return;
			}
			doc = json::parse(ifs);
		} catch (const std::exception& ex) {
			logger::error("[StreamLOD][Autotest] Failed to parse autotest.json: {}", ex.what());
			autotest_.configPath = cfgPath;
			autotest_.runId = "parse_error";
			autotest_.quitWhenDone = false;
			autotest_.restoreSettingsOnFinish = false;
			FinishAutotest("error", std::string("JSON parse error: ") + ex.what());
			return;
		}

		if (!doc.is_object()) {
			autotest_.configPath = cfgPath;
			autotest_.runId = "invalid_config";
			autotest_.quitWhenDone = false;
			autotest_.restoreSettingsOnFinish = false;
			FinishAutotest("error", "autotest.json root must be a JSON object");
			return;
		}

		autotest_.configPath = cfgPath;
		autotest_.runId = doc.value("runId", std::string("autotest"));
		autotest_.loadSave = StripEssSuffix(doc.value("loadSave", std::string()));
		const std::string defaultOutDir = autotest_.runId.empty() ? std::string("StreamLOD_Autotest") : (std::string("StreamLOD_Autotest/") + SanitizeFilenameToken(autotest_.runId));
		const std::string outDirStr = doc.value("outputDir", defaultOutDir);
		autotest_.outputDirAbs = streamlod::host::ResolveGameRootPath(streamlod::PathFromBytes(outDirStr));
		std::filesystem::create_directories(autotest_.outputDirAbs, ec);

		autotest_.mainMenuDelaySeconds = std::clamp(doc.value("mainMenuDelaySeconds", 2.5), 0.25, 30.0);
		autotest_.waitWorldTimeoutSeconds = std::clamp(doc.value("waitWorldTimeoutSeconds", 90.0), 5.0, 600.0);
		if (doc.contains("waitResidentMinModels") && doc["waitResidentMinModels"].is_number_integer()) {
			autotest_.waitResidentMinModels = static_cast<uint32_t>(std::max(0, doc["waitResidentMinModels"].get<int>()));
		} else if (doc.contains("waitResidentModels") && doc["waitResidentModels"].is_number_integer()) {
			autotest_.waitResidentMinModels = static_cast<uint32_t>(std::max(0, doc["waitResidentModels"].get<int>()));
		} else {
			autotest_.waitResidentMinModels = 1u;
		}
		autotest_.waitResidentTimeoutSeconds = std::clamp(doc.value("waitResidentTimeoutSeconds", 30.0), 1.0, 300.0);
		autotest_.waitTerrainAtlas = doc.value("waitTerrainAtlas", false);
		autotest_.waitStaticMinModels = static_cast<uint32_t>(std::max(0, doc.value("waitStaticMinModels", 0)));
		autotest_.restoreSettingsOnFinish = doc.value("restoreSettingsOnFinish", true);
		autotest_.quitWhenDone = doc.value("quitWhenDone", true);

		autotest_.steps.clear();
		autotest_.stepResults = json::array();
		bool anyStepUsesTerrain = false;
		bool anyStepUsesStatics = false;
		if (doc.contains("steps") && doc["steps"].is_array()) {
			std::size_t idx = 0u;
			for (const auto& stepJson : doc["steps"]) {
				if (!stepJson.is_object()) {
					continue;
				}
				AutotestStepConfig sc{};
				sc.name = stepJson.value("name", std::format("step_{:02}", idx));
				sc.loadSave = StripEssSuffix(stepJson.value("loadSave", std::string()));
				sc.waitWorldspace = stepJson.value("waitWorldspace", std::string());
				if (stepJson.contains("consoleCommands") && stepJson["consoleCommands"].is_array()) {
					for (const auto& cmdVal : stepJson["consoleCommands"]) {
						if (cmdVal.is_string() && !cmdVal.get<std::string>().empty()) {
							sc.consoleCommands.push_back(cmdVal.get<std::string>());
						}
					}
				} else if (stepJson.contains("consoleCommand") && stepJson["consoleCommand"].is_string()) {
					const std::string c = stepJson["consoleCommand"].get<std::string>();
					if (!c.empty()) {
						sc.consoleCommands.push_back(c);
					}
				}
				if (stepJson.contains("settings") && stepJson["settings"].is_object()) {
					sc.settingsPatch = stepJson["settings"];
					if (sc.settingsPatch.value("EnableTerrainLOD", false)) {
						anyStepUsesTerrain = true;
					}
					if (sc.settingsPatch.value("EnableStaticObjectLOD", false)) {
						anyStepUsesStatics = true;
					}
				}
				sc.settleFrames = std::clamp(stepJson.value("settleFrames", 45u), 1u, 1200u);
				sc.screenshot = stepJson.value("screenshot", true);
				autotest_.steps.push_back(std::move(sc));
				++idx;
			}
		}
		if (!doc.contains("waitTerrainAtlas") && anyStepUsesTerrain) {
			autotest_.waitTerrainAtlas = true;
		}
		if (!doc.contains("waitStaticMinModels") && anyStepUsesStatics) {
			autotest_.waitStaticMinModels = 16u;
		}

		autotest_.savedSettings = settings;

		if (autotest_.steps.empty()) {
			FinishAutotest("error", "autotest.json has no valid steps");
			return;
		}

		// If top-level loadSave is empty, inherit Step 0's loadSave so we load straight from Main Menu.
		if (autotest_.loadSave.empty() && !autotest_.steps.front().loadSave.empty()) {
			autotest_.loadSave = autotest_.steps.front().loadSave;
		}
		autotest_.activeLoadedSave = autotest_.loadSave;

		autotest_.mainMenuSeen = false;
		autotest_.saveLoadRequested = false;
		autotest_.stepLoadSawLoadingMenu = false;
		autotest_.stepLoadReadyFrames = 0u;
		autotest_.worldReadyFrames = 0u;
		autotest_.currentStepIndex = 0u;
		autotest_.phaseStartTime = now;

		logger::info(
			"[StreamLOD][Autotest] Loaded config '{}': runId='{}', steps={}, loadSave='{}', outputDir='{}'",
			streamlod::PathToUtf8(cfgPath),
			autotest_.runId,
			autotest_.steps.size(),
			autotest_.loadSave,
			streamlod::PathToUtf8(autotest_.outputDirAbs));

		autotest_.phase = autotest_.loadSave.empty() ? AutotestPhase::WaitWorldReady : AutotestPhase::WaitMainMenuAndLoadSave;
		return;
	}

	if (autotest_.phase == AutotestPhase::WaitMainMenuAndLoadSave) {
		const bool alreadyInWorld =
			!globals::state->isMainMenuOpen &&
			!globals::state->isLoadingMenuOpen &&
			!Util::IsInterior() &&
			streamlod::host::GetActiveWorldspaceId() != streamlod::kInvalidFormId;
		if (alreadyInWorld) {
			logger::info("[StreamLOD][Autotest] Already in exterior worldspace; skipping save load");
			autotest_.phaseStartTime = now;
			autotest_.phase = AutotestPhase::WaitWorldReady;
			return;
		}

		if (globals::state->isMainMenuOpen && !globals::state->isLoadingMenuOpen) {
			if (!autotest_.mainMenuSeen) {
				autotest_.mainMenuSeen = true;
				autotest_.mainMenuSeenTime = now;
			}
			if (!autotest_.saveLoadRequested &&
				elapsedSec(autotest_.mainMenuSeenTime) >= autotest_.mainMenuDelaySeconds &&
				elapsedSec(autotest_.dataLoadedTime) >= autotest_.mainMenuDelaySeconds) {
				autotest_.saveLoadRequested = true;
				const std::string targetSave = autotest_.loadSave;
				const auto doLoad = [targetSave]() {
					if (auto* mgr = RE::BGSSaveLoadManager::GetSingleton()) {
						if (ToLowerAsciiStr(targetSave) == "latest") {
							mgr->PopulateSaveList();
							mgr->LoadMostRecentSaveGame();
						} else {
							mgr->Load(targetSave.c_str(), false);
						}
					}
				};
				if (auto* tasks = SKSE::GetTaskInterface()) {
					tasks->AddTask(doLoad);
				} else {
					doLoad();
				}
				logger::info("[StreamLOD][Autotest] Requested save load '{}' (checkForMods=false)", targetSave);
				autotest_.phaseStartTime = now;
				autotest_.phase = AutotestPhase::WaitWorldReady;
				return;
			}
		}

		if (elapsedSec(autotest_.phaseStartTime) > autotest_.waitWorldTimeoutSeconds) {
			FinishAutotest("timeout", "Timed out waiting on Main Menu before save load");
		}
		return;
	}

	if (autotest_.phase == AutotestPhase::WaitWorldReady) {
		const bool inExterior =
			!globals::state->isMainMenuOpen &&
			!globals::state->isLoadingMenuOpen &&
			!globals::state->isMapMenuOpen &&
			!Util::IsInterior() &&
			streamlod::host::GetActiveWorldspaceId() != streamlod::kInvalidFormId;
		const bool worldActivated = !settings.Enabled ||
		                            (activeWorldspaceId_ != streamlod::kInvalidFormId &&
										treeCullPipeline_.GetInstanceCount() > 0u &&
										lastFrameRendered_ != UINT32_MAX);

		if (inExterior && worldActivated) {
			if (++autotest_.worldReadyFrames >= 10u) {
				logger::info(
					"[StreamLOD][Autotest] Worldspace '{}' (0x{:08X}) ready ({} tree instances)",
					activeWorldspaceName_,
					activeWorldspaceId_,
					treeCullPipeline_.GetInstanceCount());
				autotest_.phaseStartTime = now;
				autotest_.phase = AutotestPhase::WaitResident;
			}
			return;
		}

		if (elapsedSec(autotest_.phaseStartTime) > autotest_.waitWorldTimeoutSeconds) {
			FinishAutotest("timeout", "Timed out waiting for exterior worldspace to become active");
		}
		return;
	}

	if (autotest_.phase == AutotestPhase::WaitResident) {
		if (globals::profiler) {
			globals::profiler->KeepActive(10u);
		}
		const uint32_t residentTotal =
			impostorBaker_.GetResidentSliceCount() + tree3DManager_.GetResidentModelCount();
		const bool treesOk = (autotest_.waitResidentMinModels == 0u || residentTotal >= autotest_.waitResidentMinModels);
		const bool terrainOk = (!autotest_.waitTerrainAtlas || terrainManager_.IsAtlasReady());
		const bool staticsOk = (autotest_.waitStaticMinModels == 0u ||
								staticObjectManager_.GetInstanceCount() == 0u ||
								staticObjectManager_.GetResidentModelCount() >= autotest_.waitStaticMinModels);
		if (treesOk && terrainOk && staticsOk) {
			logger::info(
				"[StreamLOD][Autotest] Resident assets ready (3D={}, impostors={}, terrainAtlas={}, statics={}); beginning steps",
				tree3DManager_.GetResidentModelCount(),
				impostorBaker_.GetResidentSliceCount(),
				terrainManager_.IsAtlasReady(),
				staticObjectManager_.GetResidentModelCount());
			autotest_.currentStepIndex = 0u;
			autotest_.phase = AutotestPhase::StartStep;
			return;
		}
		if (elapsedSec(autotest_.phaseStartTime) > autotest_.waitResidentTimeoutSeconds) {
			logger::warn(
				"[StreamLOD][Autotest] Timed out waiting for resident assets (3D={}, impostors={}, terrainAtlas={}, statics={}); proceeding",
				tree3DManager_.GetResidentModelCount(),
				impostorBaker_.GetResidentSliceCount(),
				terrainManager_.IsAtlasReady(),
				staticObjectManager_.GetResidentModelCount());
			autotest_.currentStepIndex = 0u;
			autotest_.phase = AutotestPhase::StartStep;
		}
		return;
	}

	if (autotest_.phase == AutotestPhase::StartStep) {
		if (autotest_.currentStepIndex >= autotest_.steps.size()) {
			FinishAutotest("ok", "");
			return;
		}

		const auto& step = autotest_.steps[autotest_.currentStepIndex];

		// Optional per-step save transition (enables multi-biome verification in a single Skyrim boot).
		if (!step.loadSave.empty() &&
			ToLowerAsciiStr(step.loadSave) != ToLowerAsciiStr(autotest_.activeLoadedSave)) {
			const std::string targetSave = step.loadSave;
			autotest_.activeLoadedSave = targetSave;
			autotest_.stepLoadSawLoadingMenu = false;
			autotest_.stepLoadReadyFrames = 0u;
			autotest_.stepLoadStartCam = {};
			if (auto* cam = RE::Main::WorldRootCamera()) {
				autotest_.stepLoadStartCam = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
			}
			const auto doLoad = [targetSave]() {
				if (auto* mgr = RE::BGSSaveLoadManager::GetSingleton()) {
					mgr->Load(targetSave.c_str(), false);
				}
			};
			if (auto* tasks = SKSE::GetTaskInterface()) {
				tasks->AddTask(doLoad);
			} else {
				doLoad();
			}
			logger::info(
				"[StreamLOD][Autotest] Step {}/{} '{}' requesting save transition -> '{}'",
				autotest_.currentStepIndex + 1u,
				autotest_.steps.size(),
				step.name,
				targetSave);
			autotest_.phaseStartTime = now;
			autotest_.phase = AutotestPhase::WaitStepSaveLoad;
			return;
		}

		// Optional per-step console commands (e.g. `coc SolitudeOrigin`, `coc CYRSummershadeOverlook`)
		// enabling live multi-worldspace verification (walled cities, Bruma) from any clean save!
		if (!step.consoleCommands.empty() && !autotest_.stepConsoleSent) {
			autotest_.stepConsoleSent = true;
			autotest_.stepLoadSawLoadingMenu = false;
			autotest_.stepLoadReadyFrames = 0u;
			autotest_.stepLoadStartCam = {};
			if (auto* cam = RE::Main::WorldRootCamera()) {
				autotest_.stepLoadStartCam = { cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
			}
			const std::vector<std::string> cmds = step.consoleCommands;
			const auto doCmds = [cmds]() {
				const auto factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
				auto* player = RE::PlayerCharacter::GetSingleton();
				for (const std::string& cmd : cmds) {
					if (auto* script = factory ? static_cast<RE::Script*>(factory->Create()) : nullptr) {
						script->SetCommand(cmd);
						script->CompileAndRun(player);
						delete script;
					}
				}
			};
			if (auto* tasks = SKSE::GetTaskInterface()) {
				tasks->AddTask(doCmds);
			} else {
				doCmds();
			}
			logger::info(
				"[StreamLOD][Autotest] Step {}/{} '{}' executing {} console command(s) (first='{}', waitWs='{}')",
				autotest_.currentStepIndex + 1u,
				autotest_.steps.size(),
				step.name,
				cmds.size(),
				cmds.front(),
				step.waitWorldspace);
			autotest_.phaseStartTime = now;
			autotest_.phase = AutotestPhase::WaitStepSaveLoad;
			return;
		}

		json merged = autotest_.savedSettings;
		if (step.settingsPatch.is_object()) {
			for (auto it = step.settingsPatch.begin(); it != step.settingsPatch.end(); ++it) {
				merged[it.key()] = it.value();
			}
		}
		ApplyAutotestSettings(merged);

		// Clear cached per-step telemetry so a broken or disabled step never inherits stale numbers.
		lastVisReadbackValid_ = false;
		lastVisible3D_ = 0u;
		lastVisibleImpostors_ = 0u;
		lastDepthPrepassActive_ = false;
		lastPrepassUsedFallbackPerFrame_ = false;

		autotest_.stepSettleFrames = 0u;
		autotest_.stepGpuMsSum = 0.0;
		autotest_.stepGpuMsSamples = 0u;
		autotest_.stepPassGpuMsSum.clear();
		autotest_.stepPassGpuMsSamples.clear();

		if (globals::profiler) {
			globals::profiler->KeepActive(10u);
		}
		logger::info(
			"[StreamLOD][Autotest] Step {}/{} '{}': save='{}', settleFrames={}, screenshot={}, EnableDepthPrepass={}",
			autotest_.currentStepIndex + 1u,
			autotest_.steps.size(),
			step.name,
			autotest_.activeLoadedSave,
			step.settleFrames,
			step.screenshot,
			settings.EnableDepthPrepass);

		autotest_.phase = AutotestPhase::WaitSettle;
		return;
	}

	if (autotest_.phase == AutotestPhase::WaitStepSaveLoad) {
		if (globals::profiler) {
			globals::profiler->KeepActive(10u);
		}
		if (globals::state->isLoadingMenuOpen) {
			autotest_.stepLoadSawLoadingMenu = true;
			autotest_.stepLoadReadyFrames = 0u;
			return;
		}

		const auto& step = autotest_.steps[autotest_.currentStepIndex];
		const bool wsMatches = step.waitWorldspace.empty() ||
		                       ToLowerAsciiStr(activeWorldspaceName_) == ToLowerAsciiStr(step.waitWorldspace);
		const bool atlasReady = !settings.EnableTerrainLOD || terrainManager_.IsAtlasReady();
		const bool inExterior =
			!globals::state->isMainMenuOpen &&
			!globals::state->isLoadingMenuOpen &&
			!globals::state->isMapMenuOpen &&
			!Util::IsInterior() &&
			streamlod::host::GetActiveWorldspaceId() != streamlod::kInvalidFormId &&
			activeWorldspaceId_ != streamlod::kInvalidFormId &&
			wsMatches &&
			atlasReady;

		bool camMoved = false;
		if (auto* cam = RE::Main::WorldRootCamera()) {
			const float dx = cam->world.translate.x - autotest_.stepLoadStartCam.x;
			const float dy = cam->world.translate.y - autotest_.stepLoadStartCam.y;
			const float dz = cam->world.translate.z - autotest_.stepLoadStartCam.z;
			camMoved = (dx * dx + dy * dy + dz * dz) > (256.0f * 256.0f);
		}

		const double waited = elapsedSec(autotest_.phaseStartTime);
		if (inExterior && (autotest_.stepLoadSawLoadingMenu || (waited >= 2.0 && camMoved) || waited >= 12.0)) {
			if (++autotest_.stepLoadReadyFrames >= 15u) {
				logger::info(
					"[StreamLOD][Autotest] Save '{}' loaded in {:.1f}s (loadingMenuSeen={}, camMoved={})",
					autotest_.activeLoadedSave,
					waited,
					autotest_.stepLoadSawLoadingMenu,
					camMoved);
				autotest_.phase = AutotestPhase::StartStep;
			}
			return;
		}

		if (waited > autotest_.waitWorldTimeoutSeconds) {
			FinishAutotest("timeout", std::format("Timed out waiting for step save '{}' to load", autotest_.activeLoadedSave));
		}
		return;
	}

	if (autotest_.phase == AutotestPhase::WaitSettle) {
		if (globals::profiler) {
			globals::profiler->KeepActive(10u);
		}
		if (globals::state->isMainMenuOpen || globals::state->isLoadingMenuOpen) {
			return;
		}

		const auto& step = autotest_.steps[autotest_.currentStepIndex];
		++autotest_.stepSettleFrames;

		// Sample GPU timings over the final tail frames after the 6-frame profiler ring has flushed.
		const uint32_t sampleStartFrame = (step.settleFrames > 15u) ? (step.settleFrames - 15u) : 1u;
		if (globals::profiler && autotest_.stepSettleFrames >= sampleStartFrame) {
			double frameTotalMs = 0.0;
			bool anyPassValid = false;
			for (const auto& r : globals::profiler->GetResults()) {
				if (r.valid && IsProfilerPassActive(r.name)) {
					frameTotalMs += static_cast<double>(r.gpuTimeMs);
					autotest_.stepPassGpuMsSum[r.name] += static_cast<double>(r.gpuTimeMs);
					autotest_.stepPassGpuMsSamples[r.name] += 1u;
					anyPassValid = true;
				}
			}
			if (anyPassValid || !settings.Enabled) {
				autotest_.stepGpuMsSum += frameTotalMs;
				++autotest_.stepGpuMsSamples;
			}
		}

		if (autotest_.stepSettleFrames < step.settleFrames) {
			return;
		}

		const double avgGpuMs = (autotest_.stepGpuMsSamples > 0u) ? (autotest_.stepGpuMsSum / static_cast<double>(autotest_.stepGpuMsSamples)) : 0.0;
		json passGpuMsJson = json::object();
		for (const auto& [passName, sumMs] : autotest_.stepPassGpuMsSum) {
			const uint32_t count = autotest_.stepPassGpuMsSamples[passName];
			if (count > 0u) {
				const double avg = sumMs / static_cast<double>(count);
				passGpuMsJson[passName] = std::round(avg * 1000.0) / 1000.0;
			}
		}

		float stepCamX = 0.0f;
		float stepCamY = 0.0f;
		float stepCamZ = 0.0f;
		if (auto* cam = RE::Main::WorldRootCamera()) {
			stepCamX = cam->world.translate.x;
			stepCamY = cam->world.translate.y;
			stepCamZ = cam->world.translate.z;
		}

		const auto tStats = terrainManager_.GetStats();
		const auto sStats = staticObjectManager_.GetStats();
		const auto lStats = distantLightManager_.GetStats();
		const auto vStats = distantVfxManager_.GetStats();
		const auto gStats = distantGrassManager_.GetStats();
		json stepResult = json{
			{ "index", autotest_.currentStepIndex },
			{ "name", step.name },
			{ "saveName", autotest_.activeLoadedSave },
			{ "cameraPos", json::array({ stepCamX, stepCamY, stepCamZ }) },
			{ "prepassActive", lastDepthPrepassActive_ },
			{ "usedFallbackPerFrame", lastPrepassUsedFallbackPerFrame_ },
			{ "hiZValid", lastHiZValid_ },
			{ "reverseZ", lastReverseZ_ },
			{ "visible3D", lastVisReadbackValid_ ? lastVisible3D_ : 0u },
			{ "visibleImpostors", lastVisReadbackValid_ ? lastVisibleImpostors_ : 0u },
			{ "resident3D", tree3DManager_.GetResidentModelCount() },
			{ "residentImpostors", impostorBaker_.GetResidentSliceCount() },
			{ "totalTreeInstances", treeCullPipeline_.GetInstanceCount() },
			{ "terrainAtlasReady", tStats.atlasReady },
			{ "terrainAtlasFromCache", tStats.atlasFromCache },
			{ "terrainClipmapGridSize", tStats.clipmapGridSize },
			{ "terrainRingsDrawn", tStats.lastRingsDrawn },
			{ "terrainDrawCalls", tStats.lastDrawCalls },
			{ "terrainSectorsDrawn", tStats.lastSectorsDrawn },
			{ "terrainSectorsCulled", tStats.lastSectorsCulled },
			{ "terrainNearRvtPagesBaked", tStats.nearRvtPagesBaked },
			{ "terrainNearRvtPagesFullDetail", tStats.nearRvtPagesFullDetail },
			{ "terrainNearRvtPageCapacity", tStats.nearRvtPageCapacity },
			{ "terrainRvtPagesBaked", tStats.rvtPagesBaked },
			{ "terrainRvtPagesFullDetail", tStats.rvtPagesFullDetail },
			{ "terrainMacroAtlasResolution", tStats.macroAtlasResolution },
			{ "terrainMacroChunksBaked", tStats.macroChunksBaked },
			{ "terrainMacroChunksFullDetail", tStats.macroChunksFullDetail },
			{ "terrainMacroChunksTotal", tStats.macroChunksTotal },
			{ "terrainResidentMaterials", tStats.residentMaterials },
			{ "terrainMaterialCount", tStats.materialCount },
			{ "staticTotalInstances", sStats.totalInstances },
			{ "staticResidentModels", sStats.residentModels },
			{ "staticResidentSubmeshes", sStats.residentSubmeshes },
			{ "staticActiveSubmeshes", sStats.activeSubmeshes },
			{ "staticSubmittedDraws", sStats.lastSubmittedDraws },
			{ "staticEmptyDrawsSkipped", sStats.lastEmptyDrawsSkipped },
			{ "tree3DSubmittedDraws", tree3DManager_.GetStats().lastSubmittedDraws },
			{ "staticInRangeVariants", sStats.inRangeVariants },
			{ "staticEvictedModels", sStats.evictedModels },
			{ "staticMissingDiffuseTextures", sStats.missingDiffuseTextures },
			{ "staticVisible", sStats.visibleReadbackValid ? sStats.lastVisibleInstances : 0u },
			{ "staticAuthoredLodHits", sStats.authoredLodHits },
			{ "staticCacheHits", sStats.cacheHits },
			{ "staticTotalTriangles", sStats.totalTriangles },
			{ "staticMegaVertSlabs", sStats.megaVertSlabs },
			{ "staticMegaIdxSlabs", sStats.megaIdxSlabs },
			{ "staticMegaVertBytesUsed", sStats.megaVertBytesUsed },
			{ "staticMegaIdxBytesUsed", sStats.megaIdxBytesUsed },
			{ "distantLightCount", lStats.totalLights },
			{ "distantLightDraws", lastLightDraws_ },
			{ "distantVfxTotalInstances", vStats.totalInstances },
			{ "distantVfxTotalModels", vStats.totalModels },
			{ "distantVfxResidentModels", vStats.residentModels },
			{ "distantVfxSubmittedDraws", vStats.lastSubmittedDraws },
			{ "worldspace", activeWorldspaceName_ },
			{ "landWorldspace", activeLandWorldspaceEdid_ },
			{ "activeCompositedParent", activeWorldspaceCompositedParent_ },
			{ "terrainShadowsLiveActive", terrainShadowsLiveActive_ },
			{ "activeSeason", std::string(streamlod::SeasonDisplayName(activeSeason_)) },
			{ "distantGrassSpeciesTotal", gStats.speciesTotal },
			{ "distantGrassSpeciesResident", gStats.speciesResident },
			{ "distantGrassCachedCells", gStats.cachedCellsResident },
			{ "distantGrassCachedBlades", gStats.cachedBladesResident },
			{ "distantGrassBuildingMasks", gStats.buildingFootprintsRasterized },
			{ "distantGrassUsedCachedMode", gStats.usedCachedMode },
			{ "distantGrassDraws", gStats.lastDrawCalls },
			{ "distantGrassEmittedBlades", gStats.lastEmittedBlades },
			{ "adaptiveQualityScale", std::round(adaptiveOut_.qualityScale * 1000.0) / 1000.0 },
			{ "adaptiveStaticMidDistScale", std::round(adaptiveOut_.staticMidDistScale * 1000.0) / 1000.0 },
			{ "adaptiveTree3DMaxDistScale", std::round(adaptiveOut_.tree3DMaxDistScale * 1000.0) / 1000.0 },
			{ "adaptiveStaticMinPixelAdd", std::round(adaptiveOut_.staticMinPixelAdd * 100.0) / 100.0 },
			{ "adaptiveCpuBoundGuarded", adaptiveOut_.cpuBoundGuarded },
			{ "gpuMs", std::round(avgGpuMs * 1000.0) / 1000.0 },
			{ "passGpuMs", passGpuMsJson },
			{ "screenshotFile", "" },
			{ "screenshotCaptured", false }
		};

		if (step.screenshot) {
			const std::string targetName = std::format(
				"{:02}_{}.bmp",
				autotest_.currentStepIndex,
				SanitizeFilenameToken(step.name));
			const std::filesystem::path targetPath = autotest_.outputDirAbs / streamlod::PathFromBytes(targetName);
			const auto cap = streamlod::host::CaptureSceneTextureToBmp(targetPath);
			if (cap.ok) {
				stepResult["screenshotFile"] = targetName;
				stepResult["screenshotCaptured"] = true;
				stepResult["screenshotSource"] = cap.source;
				stepResult["screenshotWidth"] = cap.width;
				stepResult["screenshotHeight"] = cap.height;
				stepResult["screenshotFormat"] = cap.dxgiFormat;
				logger::info(
					"[StreamLOD][Autotest] Step {} '{}' captured '{}' ({}x{}, fmt={}, src='{}', {} bytes): "
					"prepass={}, fallback={}, vis3D={}, visImp={}, gpuMs={:.3f}",
					autotest_.currentStepIndex,
					step.name,
					targetName,
					cap.width,
					cap.height,
					cap.dxgiFormat,
					cap.source,
					cap.bytesWritten,
					lastDepthPrepassActive_,
					lastPrepassUsedFallbackPerFrame_,
					lastVisReadbackValid_ ? lastVisible3D_ : 0u,
					lastVisReadbackValid_ ? lastVisibleImpostors_ : 0u,
					avgGpuMs);
			} else {
				stepResult["screenshotError"] = cap.error;
				logger::warn(
					"[StreamLOD][Autotest] Step {} '{}' direct BMP capture failed (src='{}', fmt={}): {}",
					autotest_.currentStepIndex,
					step.name,
					cap.source,
					cap.dxgiFormat,
					cap.error);
			}
		} else {
			logger::info(
				"[StreamLOD][Autotest] Step {} '{}' done (no screenshot): prepass={}, fallback={}, vis3D={}, visImp={}, gpuMs={:.3f}",
				autotest_.currentStepIndex,
				step.name,
				lastDepthPrepassActive_,
				lastPrepassUsedFallbackPerFrame_,
				lastVisReadbackValid_ ? lastVisible3D_ : 0u,
				lastVisReadbackValid_ ? lastVisibleImpostors_ : 0u,
				avgGpuMs);
		}

		autotest_.stepResults.push_back(std::move(stepResult));
		++autotest_.currentStepIndex;
		autotest_.stepConsoleSent = false;
		autotest_.phase = AutotestPhase::StartStep;
		return;
	}
}
