#include "StreamLOD.h"

#include "Buffer.h"
#include "FrameTrace.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "State.h"
#include "StreamLOD/SeasonalModels.h"
#include "Utils/Game.h"
#include "Utils/SeasonsOfSkyrim.h"
#include "Utils/VersionedRelocation.h"
#include "streamlod/PathUtf8.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <future>
#include <span>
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
	constexpr uint32_t kEnableParentPollIntervalFrames = 15u;

	constexpr uint32_t kRebuildWorldIndex = 1u << 0;
	constexpr uint32_t kRebuildTrees = 1u << 1;
	constexpr uint32_t kRebuildTrees3D = 1u << 2;
	constexpr uint32_t kRebuildTerrain = 1u << 3;
	constexpr uint32_t kRebuildStatics = 1u << 4;
	constexpr uint32_t kRebuildSurfels = 1u << 5;

	void ClampStreamLODSettings(StreamLOD::Settings& s)
	{
		s.QualityPreset = std::min(s.QualityPreset, static_cast<uint32_t>(streamlod::QualityPreset::Custom));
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
		stl::detour_thunk<T>(a_relId);
		return T::func.address() != 0;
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
		const auto depthCallOffset = Util::VersionedRelocation::Select<std::ptrdiff_t>(0x395, 0x395, 0x3B3);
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

	// If the detour failed, hook all four verified BSBatchRenderer::RenderPassImmediately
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
	autoPresetApplied_ = false;
	if (settings.QualityPreset == static_cast<uint32_t>(streamlod::QualityPreset::Auto)) {
		ApplyQualityPreset(streamlod::QualityPreset::Auto);
	}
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
	if (!resourcesReady_ && !dataLoaded_) {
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
	ClearSharedTextures();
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
	if (settings.Enabled)
		StartAsyncCacheInventoryScan();
	if (dataLoaded_) {
		// Prevent reactivation with rules or a prepared scene from the previous folder.
		{
			std::scoped_lock lock(worldDataMutex_);
			worldData_.reset();
			worldDataChanged_ = false;
		}
		StartAsyncWorldDiscovery(false);
	}
}

void StreamLOD::StartAsyncCacheInventoryScan()
{
	if (cacheClearInProgress_.load(std::memory_order_acquire)) {
		// Active clear worker automatically refreshes inventory upon completion.
		return;
	}
	{
		// Serialize the final rescan check with accepting a new request.
		std::scoped_lock lock(cacheInventoryMutex_);
		if (cacheScanInProgress_.exchange(true, std::memory_order_acq_rel)) {
			cacheRescanQueued_ = true;
			return;
		}
	}
	if (cacheScanTask_.valid())
		cacheScanTask_.wait();
	const auto cacheDir = streamlod::host::GetStreamLODCacheDir();
	cacheScanTask_ = jobPool_.SubmitBackground([this, cacheDir] {
		std::unique_lock lock(cacheInventoryMutex_);
		const SKSE::stl::scope_exit finished([this]() noexcept { cacheScanInProgress_.store(false, std::memory_order_release); });
		do {
			lock.unlock();
			const auto inv = streamlod::ComputeStreamLodCacheInventory(cacheDir);
			lock.lock();
			cacheInventory_ = inv;
			cacheInventoryValid_.store(true, std::memory_order_release);
		} while (std::exchange(cacheRescanQueued_, false));
	});
}

void StreamLOD::ClearSharedTextures()
{
	// No prepared job may cross the VFS boundary, including jobs that saw a
	// resident hit and therefore carry no pixels. Live draws own their SRVs.
	tree3DManager_.PauseForCacheClear();
	terrainManager_.PauseForCacheClear();
	staticObjectManager_.PauseForCacheClear();
	distantVfxManager_.PauseForCacheClear();
	staticObjectManager_.ClearMaterialArrays();
	sharedTextureCache_.Clear();
}

void StreamLOD::ClearCacheBucket(std::string_view bucket)
{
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
		ClearSharedTextures();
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

	if (cacheClearTask_.valid()) {
		cacheClearTask_.wait();
	}

	const std::filesystem::path cacheDir = streamlod::host::GetStreamLODCacheDir();
	const std::string bucketOwned(bucket);
	const std::string grassCleared = T(TKEY("grass_cache_cleared"), "Cleared the built-in grass cache.");
	cacheClearTask_ = jobPool_.SubmitBackground([this, cacheDir, bucketOwned, rebuildMask, retiring, grassCleared] {
		const SKSE::stl::scope_exit finished([this]() noexcept { cacheClearInProgress_.store(false, std::memory_order_release); });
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
	});
}

// Both the cache tab and world activation can consume a completed clear.
// The exchange lets the first caller restart each affected subsystem once.
void StreamLOD::ApplyPendingCacheRebuilds()
{
	const uint32_t mask = pendingPostClearRebuildMask_.exchange(0u, std::memory_order_acq_rel);
	if (mask & kRebuildWorldIndex)
		StartAsyncWorldDiscovery(true);
	if (mask & kRebuildTrees)
		bakerConfigDirty_ = true;
	if (mask & kRebuildTrees3D)
		tree3DConfigDirty_ = true;
	if (mask & kRebuildTerrain) {
		terrainConfigDirty_ = true;
		terrainShadowsFedAtlasGen_ = 0u;
	}
	if (mask & kRebuildStatics)
		staticConfigDirty_ = true;
	if (mask & kRebuildSurfels)
		surfelConfigDirty_ = true;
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

	if (cacheClearTask_.valid())
		cacheClearTask_.wait();
	cacheClearTask_ = jobPool_.SubmitBackground([this, cacheDir, maxDdcBytes] {
		const SKSE::stl::scope_exit finished([this]() noexcept { cacheClearInProgress_.store(false, std::memory_order_release); });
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

StreamLOD::~StreamLOD()
{
	// Pool futures do not join on destruction. Cancel long jobs first, then
	// drain while the mutexes, status strings and world snapshots still exist.
	RetireGrassBatch();
	surfelBaker_.PauseForCacheClear();
	terrainManager_.PauseForCacheClear();
	for (auto* task : { &grassBatchTask_, &scanTask_, &cacheScanTask_, &cacheClearTask_ }) {
		if (task->valid())
			task->wait();
	}
	if (sceneBuild_)
		sceneBuild_->result.wait();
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

	tree3DManager_.SetSharedTextureCache(&sharedTextureCache_);
	terrainManager_.SetSharedTextureCache(&sharedTextureCache_);
	staticObjectManager_.SetSharedTextureCache(&sharedTextureCache_);
	distantVfxManager_.SetSharedTextureCache(&sharedTextureCache_);

	treeCullPipeline_.SetupResources();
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

	const bool quadOk = CreateQuadIndexBuffer(device);
	const bool statesOk = CreatePipelineStates(device);
	(void)CreateVisibilityReadbackResources(device);
	resourcesReady_ = quadOk && statesOk;

	logger::info("[StreamLOD] SetupResources complete (ready={})", resourcesReady_);
}

void StreamLOD::Reset()
{
	// Reset runs every frame. Retire the world only on return to the main
	// menu, so a subsequent load of the same world also reactivates it.
	if (globals::state && globals::state->isMainMenuOpen && activeWorldspaceId_ != streamlod::kInvalidFormId) {
		ClearSharedTextures();
		activeWorldspaceId_ = streamlod::kInvalidFormId;
		worldspaceDirty_ = true;
	}

	if (pendingCacheDirectoryChange_)
		SyncCacheDirectory();

	// Defer automatic work until the first enabled frame if disabled at startup.
	const bool startDiscovery = discoveryPending_.load(std::memory_order_acquire);
	if ((startDiscovery || !startupCachePruneDone_) && settings.Enabled && !cacheClearInProgress_.load(std::memory_order_acquire)) {
		if (startDiscovery)
			StartAsyncWorldDiscovery();
		if (resourcesReady_ && !startupCachePruneDone_) {
			startupCachePruneDone_ = true;
			StartAsyncCachePrune(static_cast<uint64_t>(settings.CacheMaxSizeGB) * 1024ull * 1024ull * 1024ull);
		}
	}

	const bool curLinearLighting = streamlod::host::IsHostLinearLightingActive();
	if (lastLinearLightingState_ >= 0 && (lastLinearLightingState_ != 0) != curLinearLighting) {
		logger::info("[StreamLOD] Linear Lighting active state changed ({} -> {}); clearing StreamLOD shader cache",
			lastLinearLightingState_ != 0, curLinearLighting);
		ClearShaderCache();
	}
	lastLinearLightingState_ = curLinearLighting ? 1 : 0;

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
	dataLoaded_ = true;
	StartAsyncWorldDiscovery(false);
}

void StreamLOD::WorldDataBundle::SetSeasonCatalog(std::shared_ptr<const streamlod::SeasonSwapCatalog> catalog)
{
	seasonCatalog = std::move(catalog);
	seasonRuleFiles = static_cast<uint32_t>(seasonCatalog->FilesParsed());
	seasonRulesLoaded = static_cast<uint32_t>(seasonCatalog->RuleCount());
	seasonStats = seasonCatalog->ComputeStats();
	seasonConfigFound = seasonCatalog->Config().configFound;
	seasonConfigType = seasonCatalog->Config().seasonType;
	seasonHasSnowPlugin = seasonCatalog->HasSnowOverSkyrimPlugin();
}

void StreamLOD::StartAsyncWorldDiscovery(bool forceRescan)
{
	if (!settings.Enabled && !forceRescan) {
		discoveryPending_.store(true, std::memory_order_release);
		return;
	}
	discoveryPending_.store(false, std::memory_order_release);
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

	if (scanTask_.valid()) {
		scanTask_.wait();
	}

	scanTask_ = jobPool_.SubmitBackground([this, dataDir, rulesDir, indexPath, slots = std::move(liveSlots), forceRescan]() mutable {
		const SKSE::stl::scope_exit finished([this]() noexcept { scanInProgress_.store(false, std::memory_order_release); });
		const auto t0 = std::chrono::steady_clock::now();
		auto worldScan = std::make_shared<WorldScan>();

		try {
			// Load built-in defaults + optional JSON overrides from the active cache folder.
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
						worldScan->index = std::move(*cached);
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
					worldScan->index = std::move(scan.index);
					worldScan->index.loadOrderFingerprint = liveFingerprint;
					(void)worldScan->index.SaveToFile(indexPath);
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
			worldScan->staticModels = streamlod::adapter::ClassifyStaticModels(worldScan->index.models, worldScan->index.staticExtras);

			const auto t1 = std::chrono::steady_clock::now();
			worldScan->pluginSlots = std::move(slots);
			auto bundle = std::make_shared<WorldDataBundle>(std::move(worldScan));
			bundle->vfs = std::move(vfs);
			bundle->pbrCatalog = std::move(pbrCatalog);
			bundle->bosCatalog = std::move(bosCatalog);
			bundle->ruleCatalog = std::move(ruleCatalog);
			bundle->SetSeasonCatalog(std::move(seasonCatalog));
			bundle->loadedFromCache = loadedFromCache;
			bundle->pluginsScanned = static_cast<uint32_t>(bundle->scan->pluginSlots.size());
			bundle->bsasMounted = bsasMounted;
			bundle->pbrRulesLoaded = static_cast<uint32_t>(bundle->pbrCatalog->RuleCount());
			bundle->bosFilesParsed = static_cast<uint32_t>(bundle->bosCatalog->FilesParsed());
			bundle->bosRulesLoaded = static_cast<uint32_t>(bundle->bosCatalog->RuleCount());
			bundle->customRuleFiles = ruleStats.filesLoaded;
			bundle->customRulesLoaded = ruleStats.rulesLoaded;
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
	});
}

std::uint32_t StreamLOD::GetForcedPo3SeasonForSnowCover() const noexcept
{
	if (loaded && settings.Enabled && settings.EnableSeasonsOfSkyrim &&
		settings.SeasonOverride >= 1u && settings.SeasonOverride <= 4u) {
		// Dynamic LOD orders spring through winter. po3 starts with winter.
		return settings.SeasonOverride == static_cast<uint32_t>(streamlod::Season::Winter) ? 1u : settings.SeasonOverride + 1u;
	}

	const auto live = Util::SeasonsOfSkyrim::QuerySeasonsOfSkyrimLive();
	if (live.pluginLoaded) {
		if (live.seasonOverride != 0u)
			return live.seasonOverride;
		if (cachedSeasonConfig_.configFound && cachedSeasonConfig_.seasonType >= 1 && cachedSeasonConfig_.seasonType <= 4)
			return static_cast<std::uint32_t>(cachedSeasonConfig_.seasonType);
	}
	// A live calendar season may come from a custom month table. It is not an override.
	return 0u;
}

streamlod::Season StreamLOD::ComputeDesiredSeason(const streamlod::SeasonConfig* seasonCfg) const noexcept
{
	if (!settings.EnableSeasonsOfSkyrim) {
		return streamlod::Season::Default;
	}
	if (settings.SeasonOverride >= 1u && settings.SeasonOverride <= 4u) {
		return static_cast<streamlod::Season>(settings.SeasonOverride);
	}
	const streamlod::SeasonConfig& cfg = seasonCfg ? *seasonCfg : cachedSeasonConfig_;
	const auto live = Util::SeasonsOfSkyrim::QuerySeasonsOfSkyrimLive();
	if (live.pluginLoaded) {
		if (live.seasonOverride != 0u)
			return streamlod::SeasonFromPo3Enum(static_cast<int>(live.seasonOverride));
		if (live.currentSeason != 0u)
			return streamlod::SeasonFromPo3Enum(static_cast<int>(live.currentSeason));
		if (cfg.configFound && cfg.seasonType == 0)
			return streamlod::Season::Default;
	}
	return cfg.ResolveAutoSeason(streamlod::host::QuerySkyrimCalendarMonth());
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
	grassBatchWorker_ = std::stop_source{};
	grassBatchTask_ = jobPool_.SubmitBackground([context = grassContext_, access = grassAccess_, batch = grassBatch_,
													options, directory, destination, stop = grassBatchWorker_.get_token()] {
		const SKSE::stl::scope_exit finished([&]() noexcept { batch->running.store(false, std::memory_order_release); });
		if (stop.stop_requested() || access->retired.load())
			return;
		try {
			std::shared_lock lock(access->disk);
			if (!stop.stop_requested() && !access->retired.load())
				streamlod::GrassCacheGenerator::GenerateWorldspace(*context, options, directory, destination, batch->progress, stop);
		} catch (const std::exception& ex) {
			++batch->progress.failed;
			logger::warn("[StreamLOD] Grass cache generation interrupted: {}", ex.what());
		}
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
		auto result = jobPool_.SubmitBackground([key, config, ws, bos = std::move(bos), named = std::move(named)] {
			const auto& source = *key.bundle;
			streamlod::adapter::SeasonalModels models(source.index.models,
				key.seasons ? source.seasonCatalog.get() : nullptr, key.season, ws->editorId);
			auto scene = std::make_shared<PreparedScene>();
			scene->trees = PrepareTrees(source.index, *ws, bos, models);
			scene->statics = streamlod::adapter::GpuStaticObjectManager::PrepareWorldspace(
				source.index, *ws, source.scan->staticModels, config, models,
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
			seasonCatalogRetried_ = false;
			cachedSeasonConfigSource_ = nullptr;
			resolvedBosSource_ = nullptr;
			worldspaceDirty_ = true;
			worldDataChanged_ = false;
		}
	}
	// On first launch discovery can finish before po3 generates MainFormSwap_WIN.ini
	// in its DataLoaded callback. Retry once per scan when an exterior is active.
	if (!seasonCatalogRetried_ && bundle && bundle->vfs && bundle->seasonCatalog &&
		bundle->seasonCatalog->RuleCount() == 0u && Util::SeasonsOfSkyrim::QuerySeasonsOfSkyrimLive().pluginLoaded) {
		seasonCatalogRetried_ = true;
		try {
			auto catalog = streamlod::SeasonSwapCatalog::LoadFromVfs(*bundle->vfs, bundle->scan->pluginSlots);
			if (catalog.RuleCount() > 0u) {
				auto refreshed = std::make_shared<WorldDataBundle>(*bundle);
				refreshed->SetSeasonCatalog(std::make_shared<streamlod::SeasonSwapCatalog>(std::move(catalog)));
				{
					std::scoped_lock lk(worldDataMutex_);
					if (worldData_ != bundle)
						return;  // A newer discovery won the race.
					worldData_ = refreshed;
				}
				bundle = std::move(refreshed);
				worldspaceDirty_ = true;
				logger::info("[StreamLOD] Reloaded Seasons of Skyrim catalog after po3_SeasonsOfSkyrim init ({} files, {} rules)",
					bundle->seasonRuleFiles, bundle->seasonRulesLoaded);
			}
		} catch (const std::exception& ex) {
			logger::warn("[StreamLOD] Could not reload Seasons of Skyrim catalog: {}", ex.what());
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
	ApplyPendingCacheRebuilds();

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
					bundle->index.staticExtras,
					bundle->TextureSets(),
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
					bundle->index.staticExtras,
					bundle->TextureSets(),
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
					bundle->index.staticExtras,
					bundle->TextureSets(),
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
				bundle->scan->staticModels,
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

	ClearSharedTextures();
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
	bool treeMeshesActive = false;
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
					bundle->index.staticExtras,
					bundle->TextureSets(),
					activeModelIndices_,
					BuildBakerConfig());
			} else {
				(void)surfelBaker_.BeginWorldspaceModels(
					device,
					bundle->vfs,
					bundle->pbrCatalog,
					bundle->index.models,
					bundle->index.staticExtras,
					bundle->TextureSets(),
					activeModelIndices_,
					BuildSurfelConfig());
			}
			treeMeshesActive = tree3DManager_.BeginWorldspaceModels(
				device,
				bundle->vfs,
				bundle->pbrCatalog,
				bundle->index.models,
				bundle->index.staticExtras,
				bundle->TextureSets(),
				activeModelIndices_,
				activeModelPlacementCounts_,
				BuildTree3DConfig(),
				activeTreeInstances_);
		}
	}

	// Worlds without tree models skip BeginWorldspaceModels entirely.
	// Drop the previous world's geometry and its references to cached textures.
	if (!treeMeshesActive && tree3DManager_.IsReady())
		tree3DManager_.Release();

	timings.Mark("World.Trees");

	// Only the render thread activates a world and joins the proxy task.
	// On exceptional exits, drain before the active tree span can be reused.
	const bool largeWorld = ws->staticPlacements.size() + activeTreeInstances_.size() >= 32768u;
	const bool usePreparedProxy = prepared && activeTreeInstances_.size() == treeCount;
	std::future<streamlod::adapter::WorldSceneProxy::SpatialIndex> proxyIndex;
	const SKSE::stl::scope_exit drainProxy([&]() noexcept {
		if (proxyIndex.valid())
			proxyIndex.wait();
	});
	if (!usePreparedProxy && largeWorld) {
		const auto activeTrees = std::span<const streamlod::GpuInstanceData>(activeTreeInstances_);
		proxyIndex = jobPool_.SubmitBackground([bundle, grassWorld, activeTrees] {
			return streamlod::adapter::WorldSceneProxy::BuildIndex(bundle->index, *grassWorld, activeTrees);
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
		bundle->scan->staticModels,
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
	if (usePreparedProxy)
		worldSceneProxy_.BeginWorldspace(worldspaceId, std::move(prepared->proxy));
	else if (proxyIndex.valid())
		worldSceneProxy_.BeginWorldspace(worldspaceId, proxyIndex.get());
	else
		worldSceneProxy_.BeginWorldspace(worldspaceId, streamlod::adapter::WorldSceneProxy::BuildIndex(bundle->index, *ws, activeTreeInstances_));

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

#undef I18N_KEY_PREFIX
