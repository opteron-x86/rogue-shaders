#include "HostBridge.h"

#include "Deferred.h"
#include "FeatureOverridePolicy.h"
#include "Features/CloudShadows.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/GrassLighting.h"
#include "Features/GrassOptimizations.h"
#include "Features/IBL.h"
#include "Features/LODBlending.h"
#include "Features/LinearLighting.h"
#include "Features/PhysicalSky.h"
#include "Features/ReverseZ.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainShadows.h"
#include "Features/TerrainVariation.h"
#include "Features/WetnessEffects.h"
#include "Globals.h"
#include "HiZPyramid.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/FileSystem.h"
#include "streamlod/BosSwapCatalog.h"
#include "streamlod/PathUtf8.h"
#include "streamlod/PluginScanner.h"

#include <ShObjIdl.h>
#include <ShlObj.h>
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <dxgi1_4.h>
#include <memory>
#include <winrt/base.h>

namespace streamlod::host
{
	bool IsReverseZActive() noexcept
	{
		return globals::features::reverseZ.IsActive();
	}

	// Use the current shader permutation to detect a water reflection pass.
	// activeReflections stays set from the reflection prepasses until Present, including Main_RenderDepth.
	bool IsInReflectionPass() noexcept
	{
		if (!globals::state) {
			return false;
		}
		return (globals::state->permutationData.ExtraShaderDescriptor &
				   static_cast<std::uint32_t>(State::ExtraShaderDescriptors::IsReflections)) != 0u;
	}

	// True while Skylighting is rendering its zenith/occlusion pass (we keep vanilla `.bto` active there
	// so Skylighting occlusion maps continue to see distant architecture/mountains).
	bool IsInSkylightingOcclusionPass() noexcept
	{
		return globals::features::skylighting.loaded && globals::features::skylighting.inOcclusion;
	}

	// Restrict Main_RenderDepth to the world Z prepass when Terrain Blending tracks the call site.
	bool IsTerrainBlendingInMainDepthPass() noexcept
	{
		if (globals::features::terrainBlending.loaded && globals::features::terrainBlending.settings.Enabled) {
			return globals::features::terrainBlending.renderDepth;
		}
		return true;
	}

	// Diagnostic state for TerrainBlending::renderDepth (-1 = absent/disabled, 0 = false, 1 = true).
	int GetTerrainBlendingRenderDepthState() noexcept
	{
		if (globals::features::terrainBlending.loaded && globals::features::terrainBlending.settings.Enabled) {
			return globals::features::terrainBlending.renderDepth ? 1 : 0;
		}
		return -1;
	}

	// Returns true when the current host state is showing a full-screen menu (Main, Loading, Stats)
	// where exterior world LOD / post-deferred overlays should never render.
	bool IsFullScreenOrLoadingMenuOpen() noexcept
	{
		return globals::state && globals::state->IsFullScreenMenuOpen();
	}

	FallbackPerFrameCB SnapshotCachedFrameBuffer() noexcept
	{
		return std::bit_cast<FallbackPerFrameCB>(globals::game::frameBufferCached.data);
	}

	// Returns true iff `shadowState->cameraData.projMat` currently holds a Reverse-Z perspective
	// projection, mirroring `ReverseZ::PublishedProjectionIsReversed()` (`ReverseZ::g_projectionReversed`).
	bool IsShadowStateProjectionReversed() noexcept
	{
		auto* shadowState = globals::game::shadowState;
		if (!shadowState) {
			return false;
		}
		const auto& p = shadowState->GetRuntimeData().cameraData.getEye().projMat;
		if (!std::isfinite(p.m[2][2]) || !std::isfinite(p.m[3][3]) || std::abs(p.m[3][3]) > 1e-4f) {
			return false;
		}
		const float rowDev = std::abs(std::abs(p.m[2][3]) - 1.0f);
		const float colDev = std::abs(std::abs(p.m[3][2]) - 1.0f);
		const bool isRow2 = std::isfinite(p.m[2][3]) && rowDev < 1e-3f;
		const bool isCol2 = std::isfinite(p.m[3][2]) && colDev < 1e-3f;
		if (!isRow2 && !isCol2) {
			return false;
		}
		const bool useRow2 = isRow2 && (!isCol2 || rowDev <= colDev);
		const float persp = useRow2 ? p.m[2][3] : p.m[3][2];
		return (p.m[2][2] * persp) < 0.0f;
	}

	namespace
	{
		float SafeUnitDot(
			float ax, float ay, float az,
			float bx, float by, float bz) noexcept
		{
			const float la2 = ax * ax + ay * ay + az * az;
			const float lb2 = bx * bx + by * by + bz * bz;
			if (!std::isfinite(la2) || !std::isfinite(lb2) || la2 < 1e-8f || lb2 < 1e-8f) {
				return 0.0f;
			}
			const float d = (ax * bx + ay * by + az * bz) / std::sqrt(la2 * lb2);
			return std::isfinite(d) ? d : 0.0f;
		}
	}  // namespace

	// Validates that `*globals::game::perFrame` (`b12`, mirrored by `globals::game::frameBufferCached`)
	// currently holds a perspective world camera matching `cam` (eye, orientation, FOV) and the
	// expected Reverse-Z polarity. Rejects shadow/skylighting ortho cameras, water reflection cubemap
	// faces, sky/first-person cameras, and stale rotated frames.
	PerFrameValidation ValidatePerFrameCamera(
		const RE::NiCamera& cam,
		bool expectReverseZ) noexcept
	{
		PerFrameValidation out{};
		if (globals::game::shadowState) {
			out.shadowDepthStencil = static_cast<std::int32_t>(globals::game::shadowState->GetRuntimeData().depthStencil);
		}

		const auto& fb = globals::game::frameBufferCached;
		const auto& pos = fb.GetCameraPosAdjust();
		const auto& view = fb.GetCameraView();
		const auto& proj = fb.GetCameraProj();

		const float dx = pos.x - cam.world.translate.x;
		const float dy = pos.y - cam.world.translate.y;
		const float dz = pos.z - cam.world.translate.z;
		const float distSq = dx * dx + dy * dy + dz * dz;
		out.eyeDist = std::isfinite(distSq) ? std::sqrt(distSq) : 1e30f;
		out.eyeMatch = std::isfinite(out.eyeDist) && out.eyeDist < 64.0f;

		// HLSL row_major CameraView rows 1 and 2 are world-space Up and Forward axes
		// (matching FidelityFX/Streamline `CameraViewInverse.Transpose()` and `mul(CameraView, posWS)`).
		const auto& rot = cam.world.rotate;
		out.fwdDot = SafeUnitDot(
			view.m[2][0], view.m[2][1], view.m[2][2],
			rot.entry[0][0], rot.entry[1][0], rot.entry[2][0]);
		out.upDot = SafeUnitDot(
			view.m[1][0], view.m[1][1], view.m[1][2],
			rot.entry[0][1], rot.entry[1][1], rot.entry[2][1]);
		out.orientMatch = (out.fwdDot > 0.99f) && (out.upDot > 0.99f);

		out.perspective =
			std::isfinite(proj.m[2][2]) &&
			std::isfinite(proj.m[3][2]) &&
			std::isfinite(proj.m[3][3]) &&
			std::abs(proj.m[3][3]) < 1e-4f &&
			std::abs(std::abs(proj.m[3][2]) - 1.0f) < 1e-3f;
		out.reversed = out.perspective && (proj.m[2][2] * proj.m[3][2] < 0.0f);

		// Verify projection X/Y scale matches `cam.viewFrustum` (rejects 1st-person near=5/different-FOV
		// camera and 90x90 cubemap faces that happen to share eye position).
		const auto& vf = cam.GetRuntimeData2().viewFrustum;
		const float frustW = vf.fRight - vf.fLeft;
		const float frustH = vf.fTop - vf.fBottom;
		if (!vf.bOrtho && std::isfinite(frustW) && std::isfinite(frustH) && frustW > 1e-4f && frustH > 1e-4f) {
			const float expP00 = 2.0f / frustW;
			const float expP11 = 2.0f / frustH;
			const float gotP00 = std::abs(proj.m[0][0]);
			const float gotP11 = std::abs(proj.m[1][1]);
			out.fovMatch =
				std::isfinite(gotP00) && std::isfinite(gotP11) &&
				(std::abs(gotP00 - expP00) <= std::max(0.06f, 0.06f * expP00)) &&
				(std::abs(gotP11 - expP11) <= std::max(0.06f, 0.06f * expP11));
		} else {
			out.fovMatch = out.perspective;
		}

		out.valid = out.eyeMatch && out.orientMatch && out.fovMatch && out.perspective && (!expectReverseZ || out.reversed);
		return out;
	}

	// Checks whether `shadowState->cameraData` & `posAdjust` currently hold `cam` with the expected
	// orientation and Reverse-Z polarity (which also reflects whether ReverseZ's `g_projectionReversed` is aligned).
	bool IsShadowStateCameraReady(
		const RE::NiCamera& cam,
		bool expectReverseZ) noexcept
	{
		auto* shadowState = globals::game::shadowState;
		if (!shadowState) {
			return false;
		}
		auto& rt = shadowState->GetRuntimeData();
		const auto pos = rt.posAdjust.getEye();
		const float dx = pos.x - cam.world.translate.x;
		const float dy = pos.y - cam.world.translate.y;
		const float dz = pos.z - cam.world.translate.z;
		const float distSq = dx * dx + dy * dy + dz * dz;
		if (!std::isfinite(distSq) || distSq >= 64.0f * 64.0f) {
			return false;
		}

		const auto vd = rt.cameraData.getEye();
		const auto& p = vd.projMat;
		if (!std::isfinite(p.m[2][2]) || !std::isfinite(p.m[3][3]) || std::abs(p.m[3][3]) > 1e-4f) {
			return false;
		}
		const float rowDev = std::abs(std::abs(p.m[2][3]) - 1.0f);
		const float colDev = std::abs(std::abs(p.m[3][2]) - 1.0f);
		const bool isRow2 = std::isfinite(p.m[2][3]) && rowDev < 1e-3f;
		const bool isCol2 = std::isfinite(p.m[3][2]) && colDev < 1e-3f;
		if (!isRow2 && !isCol2) {
			return false;
		}
		const bool useRow2 = isRow2 && (!isCol2 || rowDev <= colDev);
		const float persp = useRow2 ? p.m[2][3] : p.m[3][2];
		const bool reversed = (p.m[2][2] * persp) < 0.0f;
		if (expectReverseZ && !reversed) {
			return false;
		}

		// Row-vector `viewMat` has Forward/Up in columns 2/1; column-vector has them in rows 2/1.
		const auto& v = vd.viewMat;
		const auto& rot = cam.world.rotate;
		const float fwdDot = useRow2 ? SafeUnitDot(v.m[0][2], v.m[1][2], v.m[2][2], rot.entry[0][0], rot.entry[1][0], rot.entry[2][0]) : SafeUnitDot(v.m[2][0], v.m[2][1], v.m[2][2], rot.entry[0][0], rot.entry[1][0], rot.entry[2][0]);
		const float upDot = useRow2 ? SafeUnitDot(v.m[0][1], v.m[1][1], v.m[2][1], rot.entry[0][1], rot.entry[1][1], rot.entry[2][1]) : SafeUnitDot(v.m[1][0], v.m[1][1], v.m[1][2], rot.entry[0][1], rot.entry[1][1], rot.entry[2][1]);
		return (fwdDot > 0.99f) && (upDot > 0.99f);
	}

	// Publishes `cam` via `graphicsState->SetCameraData(cam, 1)` (ensuring ReverseZ's
	// `g_projectionReversed` is synced) and builds a verified 720-byte `FrameBuffer` constant buffer
	// transposed into HLSL `row_major` column-vector layout for binding to `b12`.
	bool BuildFallbackPerFrameBuffer(
		RE::NiCamera* cam,
		bool reverseZ,
		FallbackPerFrameCB& outCB) noexcept
	{
		if (!cam || !globals::game::graphicsState || !globals::game::shadowState) {
			return false;
		}

		globals::game::graphicsState->SetCameraData(cam, 1);

		auto& rt = globals::game::shadowState->GetRuntimeData();
		const auto vd = rt.cameraData.getEye();
		const auto pos = rt.posAdjust.getEye();
		const auto prevPos = rt.previousPosAdjust.getEye();

		const float dx = pos.x - cam->world.translate.x;
		const float dy = pos.y - cam->world.translate.y;
		const float dz = pos.z - cam->world.translate.z;
		const float distSq = dx * dx + dy * dy + dz * dz;
		if (!std::isfinite(distSq) || distSq >= 64.0f * 64.0f) {
			return false;
		}

		const float colDev = std::abs(std::abs(vd.projMat.m[3][2]) - 1.0f);
		const float rowDev = std::abs(std::abs(vd.projMat.m[2][3]) - 1.0f);
		const bool isRow2 = std::isfinite(vd.projMat.m[3][3]) && std::abs(vd.projMat.m[3][3]) < 1e-4f &&
		                    std::isfinite(vd.projMat.m[2][3]) && rowDev < 1e-3f;
		const bool isCol2 = std::isfinite(vd.projMat.m[3][3]) && std::abs(vd.projMat.m[3][3]) < 1e-4f &&
		                    std::isfinite(vd.projMat.m[3][2]) && colDev < 1e-3f;
		if (!isRow2 && !isCol2) {
			return false;
		}

		const bool transposeForHlsl = isRow2 && (!isCol2 || rowDev <= colDev);
		const auto toHlsl = [transposeForHlsl](const Matrix& m) -> Matrix {
			return transposeForHlsl ? m.Transpose() : m;
		};

		outCB = {};
		outCB.CameraView = toHlsl(vd.viewMat);
		outCB.CameraProj = toHlsl(vd.projMat);
		outCB.CameraViewProj = toHlsl(vd.viewProjMat);
		outCB.CameraViewProjUnjittered = toHlsl(vd.viewProjMatrixUnjittered);
		outCB.CameraPreviousViewProjUnjittered = toHlsl(vd.previousViewProjMatrixUnjittered);
		outCB.CameraProjUnjittered = toHlsl(vd.projMatrixUnjittered);

		// Verify final HLSL row_major column-vector projection matrix invariants.
		const bool uploadedPersp =
			std::isfinite(outCB.CameraProj.m[2][2]) &&
			std::isfinite(outCB.CameraProj.m[3][2]) &&
			std::isfinite(outCB.CameraProj.m[3][3]) &&
			std::abs(outCB.CameraProj.m[3][3]) < 1e-4f &&
			std::abs(std::abs(outCB.CameraProj.m[3][2]) - 1.0f) < 1e-3f;
		if (!uploadedPersp) {
			return false;
		}
		if (reverseZ && !(outCB.CameraProj.m[2][2] * outCB.CameraProj.m[3][2] < 0.0f)) {
			return false;
		}

		const float vpNorm =
			std::abs(outCB.CameraViewProj.m[0][0]) +
			std::abs(outCB.CameraViewProj.m[1][1]) +
			std::abs(outCB.CameraViewProj.m[2][2]) +
			std::abs(outCB.CameraViewProj.m[3][2]);
		if (!std::isfinite(vpNorm) || vpNorm < 1e-5f) {
			return false;
		}

		outCB.CameraProjUnjitteredInverse = outCB.CameraProjUnjittered.Invert();
		outCB.CameraViewInverse = outCB.CameraView.Invert();
		outCB.CameraViewProjInverse = outCB.CameraViewProj.Invert();
		outCB.CameraProjInverse = outCB.CameraProj.Invert();

		float drClampOffset = 0.0f;
		float4 frameParams{ 1.0f / 2.2f, 0.0f, 0.0f, 0.0f };
		const auto& fb = globals::game::frameBufferCached;
		const auto& cachedPrevPos = fb.GetCameraPreviousPosAdjust();
		if (std::isfinite(cachedPrevPos.w)) {
			drClampOffset = cachedPrevPos.w;
		}
		const auto& cachedFp = fb.GetFrameParams();
		if (std::isfinite(cachedFp.x) && cachedFp.x > 0.0f) {
			frameParams = cachedFp;
		}

		outCB.CameraPosAdjust = float4{ pos.x, pos.y, pos.z, 0.0f };
		outCB.CameraPreviousPosAdjust = float4{ prevPos.x, prevPos.y, prevPos.z, drClampOffset };
		outCB.FrameParams = frameParams;

		const auto& gsRt = globals::game::graphicsState->GetRuntimeData();
		const float drW = (gsRt.dynamicResolutionWidthRatio > 1e-4f && gsRt.dynamicResolutionWidthRatio <= 1.0f) ? gsRt.dynamicResolutionWidthRatio : 1.0f;
		const float drH = (gsRt.dynamicResolutionHeightRatio > 1e-4f && gsRt.dynamicResolutionHeightRatio <= 1.0f) ? gsRt.dynamicResolutionHeightRatio : 1.0f;
		const float drPrevW = (gsRt.dynamicResolutionPreviousWidthRatio > 1e-4f && gsRt.dynamicResolutionPreviousWidthRatio <= 1.0f) ? gsRt.dynamicResolutionPreviousWidthRatio : drW;
		const float drPrevH = (gsRt.dynamicResolutionPreviousHeightRatio > 1e-4f && gsRt.dynamicResolutionPreviousHeightRatio <= 1.0f) ? gsRt.dynamicResolutionPreviousHeightRatio : drH;

		outCB.DynamicResolutionParams1 = float4{ drW, drH, drPrevW, drPrevH };
		outCB.DynamicResolutionParams2 = float4{
			1.0f / drW,
			1.0f / drH,
			drW - drClampOffset,
			drPrevW - drClampOffset
		};
		return true;
	}

	// True when the host's ReverseZ feature hooks ID3D11DeviceContext::OMSetDepthStencilState
	// and automatically flips D3D11_COMPARISON_LESS_EQUAL -> GREATER_EQUAL for main depth targets.
	// Passing an already-reversed state in that case would double-flip back to LESS_EQUAL!
	bool HostAutoFlipsDepthStencilState() noexcept
	{
		return IsReverseZActive();
	}

	bool IsHostLinearLightingActive() noexcept
	{
		return globals::features::linearLighting.loaded && globals::features::linearLighting.IsLinearLightingActive();
	}

	bool IsHostTerrainVariationLodEnabled() noexcept
	{
		if (globals::features::terrainVariation.loaded) {
			return globals::features::terrainVariation.settings.enableLODTerrainTilingFix != 0u;
		}
		return true;
	}

	void AppendHostShaderDefines(
		std::vector<std::pair<const char*, const char*>>& defines,
		bool deferredPass,
		bool reverseZ)
	{
		if (deferredPass) {
			defines.emplace_back("DEFERRED", "1");
		}
		if (reverseZ) {
			defines.emplace_back("STREAMLOD_REVERSE_Z", "1");
		}
		if (IsHostLinearLightingActive()) {
			defines.emplace_back("ENABLE_LL", "");
		}
		if (FeatureOverride::GetSnapshot().loaded) {
			defines.emplace_back("EFFECTS11", "1");
		}
		if (globals::features::truePBR.loaded) {
			defines.emplace_back("TRUE_PBR", "1");
		}
		if (globals::features::terrainShadows.loaded) {
			defines.emplace_back("TERRAIN_SHADOWS", "1");
		}
		if (globals::features::cloudShadows.loaded) {
			defines.emplace_back("CLOUD_SHADOWS", "1");
		}
		if (globals::features::dynamicCubemaps.loaded) {
			defines.emplace_back("DYNAMIC_CUBEMAPS", "1");
			if (globals::features::ibl.loaded) {
				defines.emplace_back("IBL", "1");
			}
		}
		if (globals::features::exponentialHeightFog.loaded) {
			defines.emplace_back("EXP_HEIGHT_FOG", "1");
		}
		if (globals::features::lodBlending.loaded) {
			defines.emplace_back("LOD_BLENDING", "1");
		}
		if (globals::features::wetnessEffects.loaded) {
			defines.emplace_back("WETNESS_EFFECTS", "1");
		}
		if (globals::features::snowCover.loaded) {
			defines.emplace_back("SNOW_COVER", "1");
		}
	}

	/// Keep grass-only includes out of other passes and use identical warmup and draw keys.
	void AppendGrassShaderDefines(
		std::vector<std::pair<const char*, const char*>>& defines, bool deferredPass, bool reverseZ)
	{
		AppendHostShaderDefines(defines, deferredPass, reverseZ);
		if (globals::features::grassLighting.loaded)
			defines.emplace_back("GRASS_LIGHTING", "1");
		if (globals::features::physicalSky.loaded)
			defines.emplace_back("PHYSICAL_SKY", "1");
		if (globals::features::skylighting.loaded)
			defines.emplace_back("SKYLIGHTING", "1");
	}

	// Reads Skyrim's live attached exterior cell grid (normally 5x5) into a 64-bit GPU mask.
	// Mirrors UnifiedWater's proven lookup path including the Skyrim AE 1.7.99 read-lock.
	ActiveCellGrid ReadActiveCellGrid()
	{
		ActiveCellGrid grid{};
		const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
		if (!tes || !tes->gridCells) {
			return grid;
		}

		const auto* gridCells = tes->gridCells;
		const std::uint32_t length = std::min<std::uint32_t>(gridCells->length, ActiveCellGrid::kMaxGridLength);
		if (length == 0u) {
			return grid;
		}

		grid.Reset(tes->currentGridX, tes->currentGridY, length);

		const auto readCell = [&](std::uint32_t lx, std::uint32_t ly) -> RE::TESObjectCELL* {
			if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
				static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
				const RE::BSReadLockGuard lock(*terrainCellMapLock);
				return gridCells->GetCell(lx, ly);
			}
			return gridCells->GetCell(lx, ly);
		};

		for (std::uint32_t y = 0u; y < length; ++y) {
			for (std::uint32_t x = 0u; x < length; ++x) {
				if (const RE::TESObjectCELL* cell = readCell(x, y)) {
					// Exact equality check (`cellState == CellState::kAttached == 7`):
					// note that REX::EnumSet::any(kAttached) performs a bitwise `& 7 != 0`, which
					// falsely matched states 1..6 (kLoading/kLoaded/kAttaching) and dropped Dynamic LOD
					// before Skyrim had finished attaching live cell 3D!
					if (cell->IsAttached()) {
						grid.SetLocalCellAttached(x, y, true);
					}
				}
			}
		}

		return grid;
	}

	// Samples up to 48 visible TREE/STAT/MSTT references in an attached exterior cell to determine
	// whether Skyrim's native BSFadeNode models have finished loading 3D and fading in (~currentFade >= 0.88).
	// Called only for newly-attached border cells currently in the brief handoff window (0 calls when steady).
	CellLiveFadeReadiness QueryCellLiveFadeReadiness(
		std::int32_t cx,
		std::int32_t cy)
	{
		CellLiveFadeReadiness out{};
		const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
		if (!tes || !tes->gridCells) {
			return out;
		}

		const auto* gridCells = tes->gridCells;
		const std::int32_t lx = cx - tes->currentGridX;
		const std::int32_t ly = cy - tes->currentGridY;
		if (lx < 0 || ly < 0 ||
			static_cast<std::uint32_t>(lx) >= gridCells->length ||
			static_cast<std::uint32_t>(ly) >= gridCells->length) {
			return out;
		}

		const RE::TESObjectCELL* cell = nullptr;
		if (REL::Module::IsAE() && REL::Module::IsAtLeast(SKSE::RUNTIME_SSE_1_7_99)) {
			static REL::Relocation<RE::BSReadWriteLock*> terrainCellMapLock{ REL::ID(564236) };
			const RE::BSReadLockGuard lock(*terrainCellMapLock);
			cell = gridCells->GetCell(static_cast<std::uint32_t>(lx), static_cast<std::uint32_t>(ly));
		} else {
			cell = gridCells->GetCell(static_cast<std::uint32_t>(lx), static_cast<std::uint32_t>(ly));
		}
		if (!cell || !cell->IsAttached()) {
			return out;
		}
		out.attached = true;

		constexpr std::uint32_t kMaxSamples = 48u;
		cell->ForEachReference([&](RE::TESObjectREFR* ref) -> RE::BSContainer::ForEachResult {
			if (!ref || ref->IsDeleted() || ref->IsDisabled()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const RE::TESBoundObject* base = ref->GetBaseObject();
			if (!base) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			const auto ft = base->GetFormType();
			if (ft != RE::FormType::Tree && ft != RE::FormType::Static && ft != RE::FormType::MovableStatic) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			// Skip tiny props and zero-bound invisible markers so they never stall cell readiness.
			if (ft != RE::FormType::Tree) {
				const auto& b = base->boundData;
				const int dx = std::abs(static_cast<int>(b.boundMax.x) - static_cast<int>(b.boundMin.x));
				const int dy = std::abs(static_cast<int>(b.boundMax.y) - static_cast<int>(b.boundMin.y));
				const int dz = std::abs(static_cast<int>(b.boundMax.z) - static_cast<int>(b.boundMin.z));
				if (std::max({ dx, dy, dz }) < 192) {
					return RE::BSContainer::ForEachResult::kContinue;
				}
			}

			++out.sampled;
			if (RE::NiAVObject* obj3d = ref->Get3D()) {
				++out.with3D;
				if (RE::BSFadeNode* fade = obj3d->AsFadeNode()) {
					const float f = fade->GetRuntimeData().currentFade;
					if (f >= 0.88f) {
						++out.solid3D;
					} else if (f > 0.01f) {
						++out.fadingIn;
					}
				} else {
					++out.solid3D;
				}
			}

			return (out.sampled >= kMaxSamples) ? RE::BSContainer::ForEachResult::kStop : RE::BSContainer::ForEachResult::kContinue;
		});

		return out;
	}

	// Extracts active weather fog colors and distance ramp parameters from RE::Sky.
	WeatherFogSnapshot ReadWeatherFogParams()
	{
		WeatherFogSnapshot fog{};
		const auto* sky = globals::game::sky ? globals::game::sky : RE::Sky::GetSingleton();
		if (!sky) {
			return fog;
		}

		const auto& nearCol = sky->skyColor[static_cast<std::uint32_t>(RE::TESWeather::ColorTypes::kFogNear)];
		const auto& farCol = sky->skyColor[static_cast<std::uint32_t>(RE::TESWeather::ColorTypes::kFogFar)];

		fog.nearColor[0] = nearCol.red;
		fog.nearColor[1] = nearCol.green;
		fog.nearColor[2] = nearCol.blue;
		fog.farColor[0] = farCol.red;
		fog.farColor[1] = farCol.green;
		fog.farColor[2] = farCol.blue;

		const float fogNear = std::max(0.0f, sky->fogNear);
		const float fogFar = std::max(fogNear + 1.0f, sky->fogFar);
		const float invRange = 1.0f / (fogFar - fogNear);

		fog.fogParam[0] = fogNear * invRange;
		fog.fogParam[1] = invRange;
		fog.fogParam[2] = std::max(0.01f, sky->fogPower);
		fog.fogParam[3] = 1.0f;
		fog.valid = true;
		return fog;
	}

	HiZSnapshot AcquireHiZPyramid(
		HiZPyramid& localHiZ,
		ID3D11Device* device,
		ID3D11DeviceContext* ctx)
	{
		HiZSnapshot snap{};
		if (!device || !ctx) {
			return snap;
		}

		HiZPyramid* pyramid = globals::hiZPyramid ? globals::hiZPyramid : &localHiZ;
		if (!pyramid->Build(device, ctx, true) || !pyramid->IsValid()) {
			return snap;
		}
		snap.srv = pyramid->GetSRV();
		snap.width = static_cast<float>(pyramid->GetWidth());
		snap.height = static_cast<float>(pyramid->GetHeight());
		snap.mipCount = static_cast<float>(pyramid->GetMipCount());
		// Shared HiZPyramid::GetUVScale() returns fractional texel extent (srcSize / 4);
		// normalize by (width, height) so shader `uv * hiZSize * HiZUVScale` equals `uv * uvScale`.
		const auto uvScale = pyramid->GetUVScale();
		snap.uvScaleX = snap.width > 0.0f ? (uvScale.x / snap.width) : 1.0f;
		snap.uvScaleY = snap.height > 0.0f ? (uvScale.y / snap.height) : 1.0f;
		// Estimate texel-to-pixel ratio for projected radius -> mip level selection.
		const float screenW = static_cast<float>(std::max<std::uint32_t>(1u, globals::game::graphicsState->screenWidth));
		snap.texelPixels = snap.width > 0.0f ? (screenW / snap.width) : 4.0f;
		snap.valid = snap.srv != nullptr;

		return snap;
	}

	// Last-resort cache location if LocalAppData is unavailable.
	std::filesystem::path GetLegacyStreamLODDataDir()
	{
		return Util::PathHelpers::GetCommunityShaderPath() / "StreamLOD";
	}

	// Returns the persistent writable cache directory for StreamLOD (`world_index.bin` and `DDC/`).
	// Stored outside Skyrim's Data/ tree in `%LOCALAPPDATA%\StreamLOD` so MO2 USVFS and Linux/Fluorine
	// FUSE VFS_staging never index or fsync-copy gigabytes of baked DDC files into `overwrite/`.
	std::filesystem::path GetDefaultStreamLODCacheDir()
	{
		static const auto cachedPath = [] {
			std::filesystem::path baseDir;
			PWSTR knownPath = nullptr;
			if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_CREATE, nullptr, &knownPath)) && knownPath) {
				baseDir = std::filesystem::path(knownPath);
				CoTaskMemFree(knownPath);
			} else {
				wchar_t envBuf[32768]{};
				const DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, static_cast<DWORD>(std::size(envBuf)));
				if (len > 0u && len < std::size(envBuf)) {
					baseDir = std::filesystem::path(envBuf, envBuf + len);
				}
			}

			if (!baseDir.empty()) {
				const std::filesystem::path candidate = baseDir / L"StreamLOD";
				std::error_code ec;
				std::filesystem::create_directories(candidate, ec);
				if (!ec && std::filesystem::is_directory(candidate, ec)) {
					logger::info("[StreamLOD] Using out-of-VFS persistent cache directory: {}", PathToUtf8(candidate));
					return candidate;
				}
			}

			const std::filesystem::path fallback = GetLegacyStreamLODDataDir();
			logger::warn("[StreamLOD] Could not resolve %LOCALAPPDATA%; falling back to {}", PathToUtf8(fallback));
			return fallback;
		}();
		return cachedPath;
	}

	// Returns the currently active exterior worldspace FormID, or kInvalidFormId in interiors/menus.
	WorldspaceId GetActiveWorldspaceId() noexcept
	{
		const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
		if (!tes) {
			return kInvalidFormId;
		}
		if (const auto* ws = tes->GetRuntimeData2().worldSpace) {
			return ws->GetFormID();
		}
		return kInvalidFormId;
	}

	// Reads the exact active plugin load order (normal + ESL light slots) straight from Skyrim's
	// live RE::TESDataHandler so FormID resolution matches the running game 100%.
	std::vector<PluginSlot> ReadLiveLoadOrder(const std::filesystem::path& dataDir)
	{
		std::vector<PluginSlot> slots;
		auto* dh = RE::TESDataHandler::GetSingleton();
		if (!dh) {
			return slots;
		}

		for (const RE::TESFile* file : dh->files) {
			if (!file || !file->fileName[0]) {
				continue;
			}
			if (file->compileIndex == 0xFFu) {
				continue;  // Inactive / unloaded plugin
			}
			PluginSlot slot{};
			slot.fullPath = dataDir / PathFromBytes(file->fileName);
			slot.name = PathToUtf8(slot.fullPath.filename());
			std::transform(slot.name.begin(), slot.name.end(), slot.name.begin(),
				[](unsigned char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c); });
			slot.isLight = file->IsLight() || (file->compileIndex == 0xFEu);
			slot.slotIndex = slot.isLight ? file->smallFileCompileIndex : file->compileIndex;
			slots.push_back(std::move(slot));
		}
		return slots;
	}

	// Extracts 6 world-space frustum planes from Skyrim's active NiCamera.
	FrustumPlanes ComputeWorldCameraFrustum(
		const RE::NiCamera& cam,
		float edgePadding) noexcept
	{
		const auto& m = cam.world.rotate;
		const auto& t = cam.world.translate;
		const auto& vf = cam.GetRuntimeData2().viewFrustum;

		// Skyrim NiCamera columns: col0 = forward, col1 = up, col2 = right (negated/left matches GrassOptimizations).
		const Vec3 forward{ m.entry[0][0], m.entry[1][0], m.entry[2][0] };
		const Vec3 up{ m.entry[0][1], m.entry[1][1], m.entry[2][1] };
		const Vec3 right{ -m.entry[0][2], -m.entry[1][2], -m.entry[2][2] };
		const Vec3 eye{ t.x, t.y, t.z };

		return BuildCameraFrustumPlanes(
			eye,
			forward,
			right,
			up,
			vf.fLeft,
			vf.fRight,
			vf.fBottom,
			vf.fTop,
			vf.fNear,
			vf.fFar,
			edgePadding);
	}

	// Binds the host deferred G-Buffer render targets + main depth stencil view.
	void BindDeferredGBufferTargets(ID3D11DeviceContext* ctx)
	{
		auto* renderer = globals::game::renderer;
		if (!renderer || !ctx) {
			return;
		}

		auto& rts = renderer->GetRuntimeData().renderTargets;
		auto& dsvs = renderer->GetDepthStencilData().depthStencils;

		ID3D11RenderTargetView* targets[8]{
			rts[RE::RENDER_TARGET::kMAIN].RTV,
			rts[RE::RENDER_TARGET::kMOTION_VECTOR].RTV,
			rts[NORMALROUGHNESS].RTV,
			rts[ALBEDO].RTV,
			rts[SPECULAR].RTV,
			rts[REFLECTANCE].RTV,
			rts[MASKS].RTV,
			rts[MASKS2].RTV
		};
		ID3D11DepthStencilView* mainDSV = dsvs[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0];
		ctx->OMSetRenderTargets(8, targets, mainDSV);
	}

	// Binds only the main hardware depth-stencil view (`kMAIN`) with zero color render targets
	// for StreamLOD's depth prepass inside `Main_RenderDepth`.
	bool BindMainDepthOnlyTarget(ID3D11DeviceContext* ctx)
	{
		auto* renderer = globals::game::renderer;
		if (!renderer || !ctx) {
			return false;
		}
		auto& dsvs = renderer->GetDepthStencilData().depthStencils;
		ID3D11DepthStencilView* mainDSV = dsvs[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].views[0];
		if (!mainDSV) {
			return false;
		}
		ctx->OMSetRenderTargets(0, nullptr, mainDSV);
		return true;
	}

	// Binds Skyrim's main HDR color target (matching `Deferred::forwardRenderTargets[0]` / `kMAIN`)
	// paired with read-only `kMAIN` depth for post-deferred transparent/additive overlays
	// (`StreamLOD::DistantVfx` & `StreamLOD::DistantLights`).
	bool BindMainColorAndReadOnlyDepthTarget(ID3D11DeviceContext* ctx)
	{
		auto* renderer = globals::game::renderer;
		if (!renderer || !ctx) {
			return false;
		}
		auto& rts = renderer->GetRuntimeData().renderTargets;
		RE::RENDER_TARGET colorTarget = RE::RENDER_TARGETS::kMAIN;
		if (globals::deferred) {
			const auto fwd0 = globals::deferred->forwardRenderTargets[0];
			if (fwd0 != RE::RENDER_TARGET::kNONE && static_cast<std::size_t>(fwd0) < static_cast<std::size_t>(RE::RENDER_TARGETS::kTOTAL)) {
				colorTarget = fwd0;
			}
		}
		ID3D11RenderTargetView* mainRTV = rts[colorTarget].RTV ? rts[colorTarget].RTV : rts[RE::RENDER_TARGETS::kMAIN].RTV;
		auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		ID3D11DepthStencilView* mainDSV = mainDepth.readOnlyViews[0] ? mainDepth.readOnlyViews[0] : mainDepth.views[0];
		if (!mainRTV || !mainDSV) {
			return false;
		}
		ctx->OMSetRenderTargets(1, &mainRTV, mainDSV);
		return true;
	}

	// Smooth night/twilight visibility factor [0..1] from Skyrim's live in-game clock:
	//   20:00..05:30 -> 1.0 (full night), 05:30..07:30 -> dawn fade, 18:00..20:00 -> dusk fade, 07:30..18:00 -> 0.0.
	float ComputeSkyrimNightFactor() noexcept
	{
		if (const auto* cal = RE::Calendar::GetSingleton()) {
			const float h = cal->GetHour();
			if (std::isfinite(h) && h >= 0.0f && h <= 24.5f) {
				if (h >= 20.0f || h <= 5.5f) {
					return 1.0f;
				}
				if (h < 7.5f) {
					return std::clamp((7.5f - h) * 0.5f, 0.0f, 1.0f);
				}
				if (h > 18.0f) {
					return std::clamp((h - 18.0f) * 0.5f, 0.0f, 1.0f);
				}
				return 0.0f;
			}
		}
		return 0.5f;
	}

	// Resolves a list of BOS EditorIDs once on the main thread against Skyrim's live form table.
	// Returns a map of lowercase EditorID -> runtime FormID.
	std::unordered_map<std::string, FormId> ResolveBosEditorIds(
		std::span<const std::string> editorIds)
	{
		std::unordered_map<std::string, FormId> resolved;
		resolved.reserve(editorIds.size());
		for (const std::string& edid : editorIds) {
			if (edid.empty()) {
				continue;
			}
			if (const auto* form = RE::TESForm::LookupByEditorID(edid)) {
				const FormId id = form->GetFormID();
				if (id != kInvalidFormId) {
					resolved.emplace(BosSwapCatalog::ToLowerAscii(edid), id);
				}
			}
		}
		return resolved;
	}

	namespace
	{
		std::atomic<bool> g_tllConsoleHidden{ false };
		RE::SCRIPT_FUNCTION::Execute_t* g_origToggleLodLandExecute = nullptr;

		bool ToggleLodLandExecuteHook(
			const RE::SCRIPT_PARAMETER* a_paramInfo,
			RE::SCRIPT_FUNCTION::ScriptData* a_scriptData,
			RE::TESObjectREFR* a_thisObj,
			RE::TESObjectREFR* a_containingObj,
			RE::Script* a_scriptObj,
			RE::ScriptLocals* a_locals,
			double& a_result,
			std::uint32_t& a_opcodeOffsetPtr)
		{
			auto* tes = RE::TES::GetSingleton();
			auto* ws = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
			auto* tm = ws ? ws->GetTerrainManager() : nullptr;

			const bool beforeRootCulled = (tes && tes->lodLandRoot) ? tes->lodLandRoot->GetAppCulled() : false;
			const bool beforeTreesHidden = tm ? tm->lodTreesHidden : false;
			const std::uint16_t numParams = a_scriptData ? a_scriptData->numParams : 0u;

			const bool ok = g_origToggleLodLandExecute ? g_origToggleLodLandExecute(
															 a_paramInfo, a_scriptData, a_thisObj, a_containingObj, a_scriptObj, a_locals, a_result, a_opcodeOffsetPtr) :
			                                             false;

			tes = RE::TES::GetSingleton();
			ws = tes ? tes->GetRuntimeData2().worldSpace : nullptr;
			tm = ws ? ws->GetTerrainManager() : nullptr;

			const bool afterRootCulled = (tes && tes->lodLandRoot) ? tes->lodLandRoot->GetAppCulled() : false;
			const bool afterTreesHidden = tm ? tm->lodTreesHidden : false;

			if (afterRootCulled != beforeRootCulled) {
				g_tllConsoleHidden.store(afterRootCulled, std::memory_order_relaxed);
			} else if (afterTreesHidden != beforeTreesHidden) {
				g_tllConsoleHidden.store(afterTreesHidden, std::memory_order_relaxed);
			} else if (numParams == 0u) {
				// Engine flipped an internal LOD visibility flag rather than lodLandRoot/lodTreesHidden.
				g_tllConsoleHidden.store(!g_tllConsoleHidden.load(std::memory_order_relaxed), std::memory_order_relaxed);
			} else {
				// Explicit parameterized `tll <land> <objects> <trees> ...`: mirror observed state when available,
				// otherwise toggle cleanly so parameterized console calls also respond.
				g_tllConsoleHidden.store(!g_tllConsoleHidden.load(std::memory_order_relaxed), std::memory_order_relaxed);
			}

			logger::info(
				"[StreamLOD] Console ToggleLODLand (tll): numParams={}, lodLandRootCulled={}->{}, lodTreesHidden={}->{}, streamLodHidden={}",
				numParams,
				beforeRootCulled,
				afterRootCulled,
				beforeTreesHidden,
				afterTreesHidden,
				g_tllConsoleHidden.load(std::memory_order_relaxed));
			return ok;
		}
	}  // namespace

	bool InstallToggleLodCommandHook()
	{
		if (g_origToggleLodLandExecute != nullptr) {
			return true;
		}
		if (auto* fn = RE::SCRIPT_FUNCTION::LocateConsoleCommand("ToggleLODLand"); fn && fn->executeFunction) {
			g_origToggleLodLandExecute = fn->executeFunction;
			fn->executeFunction = &ToggleLodLandExecuteHook;
			return true;
		}
		return false;
	}

	EngineLodVisibility QueryEngineLodVisibility() noexcept
	{
		EngineLodVisibility vis{};
		const bool consoleHidden = g_tllConsoleHidden.load(std::memory_order_relaxed);
		bool rootCulled = false;
		bool treesHidden = false;
		if (const auto* tes = RE::TES::GetSingleton()) {
			if (tes->lodLandRoot && tes->lodLandRoot->GetAppCulled()) {
				rootCulled = true;
			}
			if (const auto* ws = tes->GetRuntimeData2().worldSpace) {
				if (const auto* tm = ws->GetTerrainManager()) {
					treesHidden = tm->lodTreesHidden;
				}
			}
		}
		vis.terrainHidden = consoleHidden || rootCulled;
		vis.objectsHidden = consoleHidden || rootCulled;
		vis.treesHidden = consoleHidden || rootCulled || treesHidden;
		return vis;
	}

	ScopedD3D11StateGuard::ScopedD3D11StateGuard(ID3D11DeviceContext* ctx) :
		ctx_(ctx)
	{
		if (!ctx_) {
			return;
		}
		ctx_->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, &dsv_);
		ctx_->OMGetBlendState(&blendState_, blendFactor_, &sampleMask_);
		ctx_->OMGetDepthStencilState(&depthStencilState_, &stencilRef_);
		ctx_->RSGetState(&rasterState_);
		ctx_->RSGetViewports(&numViewports_, viewports_);
		ctx_->IAGetInputLayout(&inputLayout_);
		ctx_->IAGetPrimitiveTopology(&topology_);
		ctx_->IAGetIndexBuffer(&indexBuffer_, &indexFormat_, &indexOffset_);
		ctx_->VSGetShader(&vs_, nullptr, nullptr);
		ctx_->PSGetShader(&ps_, nullptr, nullptr);
		ctx_->GSGetShader(&gs_, nullptr, nullptr);
		ctx_->HSGetShader(&hs_, nullptr, nullptr);
		ctx_->DSGetShader(&ds_, nullptr, nullptr);
		ctx_->CSGetShader(&cs_, nullptr, nullptr);
		ctx_->VSGetConstantBuffers(0u, kSavedCBSlots, vsCBs_);
		ctx_->PSGetConstantBuffers(0u, kSavedCBSlots, psCBs_);
		ctx_->CSGetConstantBuffers(0u, kSavedCBSlots, csCBs_);
		ctx_->VSGetSamplers(0u, kSavedSamplerSlots, vsSamplers_);
		ctx_->PSGetSamplers(0u, kSavedSamplerSlots, psSamplers_);
		ctx_->CSGetSamplers(0u, kSavedSamplerSlots, csSamplers_);
		ctx_->VSGetShaderResources(0u, kSavedSrvSlots, vsSRVs_);
		ctx_->PSGetShaderResources(0u, kSavedSrvSlots, psSRVs_);
	}

	ScopedD3D11StateGuard::~ScopedD3D11StateGuard()
	{
		if (!ctx_) {
			return;
		}
		// Restore render targets/DSV FIRST so ReverseZ's OMSetRenderTargets hook updates
		// `g_reverseTargetBound` before OMSetDepthStencilState/RSSetState/RSSetViewports remap.
		// (ReverseZ hooks OMGetDepthStencilState/RSGetState/RSGetViewports to return unreversed
		// canonical states, so rebinding them here never double-flips.)
		ctx_->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs_, dsv_);
		ctx_->OMSetBlendState(blendState_, blendFactor_, sampleMask_);
		ctx_->OMSetDepthStencilState(depthStencilState_, stencilRef_);
		ctx_->RSSetState(rasterState_);
		if (numViewports_ > 0u) {
			ctx_->RSSetViewports(numViewports_, viewports_);
		}
		ctx_->IASetInputLayout(inputLayout_);
		ctx_->IASetPrimitiveTopology(topology_);
		ctx_->IASetIndexBuffer(indexBuffer_, indexFormat_, indexOffset_);
		ctx_->VSSetShader(vs_, nullptr, 0);
		ctx_->PSSetShader(ps_, nullptr, 0);
		ctx_->GSSetShader(gs_, nullptr, 0);
		ctx_->HSSetShader(hs_, nullptr, 0);
		ctx_->DSSetShader(ds_, nullptr, 0);
		ctx_->CSSetShader(cs_, nullptr, 0);
		ctx_->VSSetConstantBuffers(0u, kSavedCBSlots, vsCBs_);
		ctx_->PSSetConstantBuffers(0u, kSavedCBSlots, psCBs_);
		ctx_->CSSetConstantBuffers(0u, kSavedCBSlots, csCBs_);
		ctx_->VSSetSamplers(0u, kSavedSamplerSlots, vsSamplers_);
		ctx_->PSSetSamplers(0u, kSavedSamplerSlots, psSamplers_);
		ctx_->CSSetSamplers(0u, kSavedSamplerSlots, csSamplers_);
		ctx_->VSSetShaderResources(0u, kSavedSrvSlots, vsSRVs_);
		ctx_->PSSetShaderResources(0u, kSavedSrvSlots, psSRVs_);

		auto releaseArray = [](auto& arr) {
			for (auto*& p : arr) {
				if (p) {
					p->Release();
					p = nullptr;
				}
			}
		};
		releaseArray(rtvs_);
		if (dsv_)
			dsv_->Release();
		if (blendState_)
			blendState_->Release();
		if (depthStencilState_)
			depthStencilState_->Release();
		if (rasterState_)
			rasterState_->Release();
		if (inputLayout_)
			inputLayout_->Release();
		if (indexBuffer_)
			indexBuffer_->Release();
		if (vs_)
			vs_->Release();
		if (ps_)
			ps_->Release();
		if (gs_)
			gs_->Release();
		if (hs_)
			hs_->Release();
		if (ds_)
			ds_->Release();
		if (cs_)
			cs_->Release();
		releaseArray(vsCBs_);
		releaseArray(psCBs_);
		releaseArray(csCBs_);
		releaseArray(vsSamplers_);
		releaseArray(psSamplers_);
		releaseArray(csSamplers_);
		releaseArray(vsSRVs_);
		releaseArray(psSRVs_);
	}

	// Returns the EditorID of the worldspace that owns land data for the active exterior
	// (walking parentWorld when kUseLandData is set, matching TerrainShadows::GetLandWorldspace()).
	std::string GetLandWorldspaceEditorId()
	{
		const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
		if (!tes) {
			return {};
		}
		const RE::TESWorldSpace* ws = tes->GetRuntimeData2().worldSpace;
		int depth = 0;
		while (ws && ws->parentWorld &&
			   ws->parentUseFlags.any(RE::TESWorldSpace::ParentUseFlag::kUseLandData) &&
			   depth++ < 8) {
			ws = ws->parentWorld;
		}
		if (!ws) {
			return {};
		}
		const char* edid = ws->GetFormEditorID();
		return (edid && edid[0]) ? std::string(edid) : std::string{};
	}

	// Pass the live north-at-top R16_UNORM heightmap directly to Terrain Shadows.
	bool FeedTerrainShadowsLiveHeightmap(
		const std::string& worldspaceEditorId,
		ID3D11Texture2D* heightTexR16Unorm,
		float minX,
		float minY,
		float maxX,
		float maxY,
		float minZ,
		float maxZ,
		bool preferOverDisk)
	{
		return globals::features::terrainShadows.SetLiveHeightmap(worldspaceEditorId, heightTexR16Unorm, minX, minY, maxX, maxY, minZ, maxZ, preferOverDisk);
	}

	void ClearTerrainShadowsLiveHeightmap()
	{
		globals::features::terrainShadows.ClearLiveHeightmap();
	}

	// Returns current Skyrim in-game calendar month [0..11] (Morning Star = 0 .. Evening Star = 11),
	// or -1 if RE::Calendar is unavailable.
	int QuerySkyrimCalendarMonth() noexcept
	{
		if (auto* cal = RE::Calendar::GetSingleton()) {
			return static_cast<int>(cal->GetMonth());
		}
		return -1;
	}

	// Queries the active grass maximum draw distance from GrassOptimizations or Skyrim INI so
	// M7 Distant Grass LOD smoothly cross-fades right past the active-cell grass edge.
	float QueryActiveGrassFadeDistance() noexcept
	{
		float startFade = 6000.0f;
		float fadeRange = 2000.0f;
		if (auto* ini = RE::INIPrefSettingCollection::GetSingleton()) {
			if (auto* s = ini->GetSetting("fGrassStartFadeDistance:Grass")) {
				const float v = s->GetFloat();
				if (std::isfinite(v) && v >= 500.0f && v <= 40000.0f) {
					startFade = v;
				}
			}
		}
		if (auto* s = RE::GetINISetting("fGrassFadeRange:Grass")) {
			const float v = s->GetFloat();
			if (std::isfinite(v) && v >= 0.0f && v <= 20000.0f) {
				fadeRange = v;
			}
		}
		float dist = startFade + fadeRange * 0.5f;
		if (globals::features::grassOptimizations.loaded) {
			const float ov = globals::features::grassOptimizations.settings.RenderDistanceOverride;
			if (ov > 500.0f) {
				dist = std::min(ov, 100000.0f);
			}
		}
		return std::clamp(dist, 2048.0f, 100000.0f);
	}

	// Returns true when Skyrim is rendering the 3D perspective World Map (never the 2D ortho local map).
	bool IsWorldMapPerspectiveActive(const RE::NiCamera* cam) noexcept
	{
		if (!globals::state || !globals::state->isMapMenuOpen || !cam) {
			return false;
		}
		return !cam->GetRuntimeData2().viewFrustum.bOrtho;
	}

	// Queries the active D3D11 adapter's physical VRAM and live OS memory budget/usage via IDXGIAdapter3.
	GpuVramInfo QueryGpuVramInfo(ID3D11Device* device)
	{
		GpuVramInfo out{};
		if (!device) {
			return out;
		}

		winrt::com_ptr<IDXGIDevice> dxgiDevice;
		if (FAILED(device->QueryInterface(__uuidof(IDXGIDevice), dxgiDevice.put_void())) || !dxgiDevice) {
			return out;
		}
		winrt::com_ptr<IDXGIAdapter> adapter;
		if (FAILED(dxgiDevice->GetAdapter(adapter.put())) || !adapter) {
			return out;
		}

		DXGI_ADAPTER_DESC desc{};
		if (SUCCEEDED(adapter->GetDesc(&desc))) {
			out.dedicatedVramBytes = static_cast<std::uint64_t>(desc.DedicatedVideoMemory);
			const int utf8Len = WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, nullptr, 0, nullptr, nullptr);
			if (utf8Len > 1) {
				out.adapterName.resize(static_cast<std::size_t>(utf8Len - 1));
				WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, out.adapterName.data(), utf8Len, nullptr, nullptr);
			}
			out.valid = (out.dedicatedVramBytes > 0u);
		}

		winrt::com_ptr<IDXGIAdapter3> adapter3;
		if (SUCCEEDED(adapter->QueryInterface(__uuidof(IDXGIAdapter3), adapter3.put_void())) && adapter3) {
			DXGI_QUERY_VIDEO_MEMORY_INFO memInfo{};
			if (SUCCEEDED(adapter3->QueryVideoMemoryInfo(0u, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &memInfo))) {
				out.budgetBytes = static_cast<std::uint64_t>(memInfo.Budget);
				out.currentUsageBytes = static_cast<std::uint64_t>(memInfo.CurrentUsage);
				out.valid = true;
			}
		}

		if (out.budgetBytes == 0u && out.dedicatedVramBytes > 0u) {
			out.budgetBytes = out.dedicatedVramBytes;
		}
		return out;
	}

	/// Open on a dedicated STA. A cancelled dialog leaves the edit field unchanged.
	std::filesystem::path BrowseForCacheFolder(const std::filesystem::path& initialDir)
	{
		const HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
		if (init != RPC_E_CHANGED_MODE)
			winrt::check_hresult(init);
		struct Apartment
		{
			bool owns;
			~Apartment()
			{
				if (owns)
					CoUninitialize();
			}
		} apartment{ SUCCEEDED(init) };

		winrt::com_ptr<IFileOpenDialog> dialog;
		winrt::check_hresult(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dialog.put())));
		FILEOPENDIALOGOPTIONS options{};
		winrt::check_hresult(dialog->GetOptions(&options));
		winrt::check_hresult(dialog->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST));
		winrt::com_ptr<IShellItem> folder;
		if (!initialDir.empty() && SUCCEEDED(SHCreateItemFromParsingName(initialDir.c_str(), nullptr, IID_PPV_ARGS(folder.put()))))
			dialog->SetFolder(folder.get());

		const HRESULT shown = dialog->Show(nullptr);
		if (shown == HRESULT_FROM_WIN32(ERROR_CANCELLED))
			return {};
		winrt::check_hresult(shown);
		winrt::com_ptr<IShellItem> selected;
		winrt::check_hresult(dialog->GetResult(selected.put()));
		PWSTR name = nullptr;
		winrt::check_hresult(selected->GetDisplayName(SIGDN_FILESYSPATH, &name));
		const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(name, CoTaskMemFree);
		return std::filesystem::path(path.get());
	}

	namespace detail
	{
		CacheProbeResult ProbeCacheFile(const std::filesystem::path& sentinel)
		{
			const HANDLE file = CreateFileW(sentinel.c_str(), GENERIC_WRITE | DELETE, 0, nullptr, CREATE_NEW,
				FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return CacheProbeResult::CreateFailed;
			DWORD count = 0;
			const bool written = WriteFile(file, "", 1, &count, nullptr) && count == 1;
			const bool closed = CloseHandle(file) != 0;
			std::error_code ec;
			if (std::filesystem::exists(sentinel, ec) || ec)
				return CacheProbeResult::DeleteFailed;
			return written && closed ? CacheProbeResult::Success : CacheProbeResult::WriteFailed;
		}

		void LogInvalidCacheDirectory(const std::filesystem::path& path, const std::string& error)
		{
			logger::warn("[StreamLOD] Invalid cache folder '{}', using the default. {}", PathToUtf8(path), error);
		}
	}
}  // namespace streamlod::host
