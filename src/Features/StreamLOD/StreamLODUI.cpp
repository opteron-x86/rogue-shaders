#include "Features/StreamLOD.h"

#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Profiler.h"
#include "Utils/DebugSection.h"
#include "Utils/SeasonsOfSkyrim.h"
#include "Utils/UI.h"
#include "streamlod/PathUtf8.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <future>
#include <imgui_stdlib.h>

#define I18N_KEY_PREFIX "feature.stream_lod."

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
			ImGui::TextColored(col, T(TKEY("adaptive_scale_full"), "Adaptive Scale: %.0f%% (Full configured quality)"), pct);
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
		if (ImGui::Checkbox(T(TKEY("enable_rules"), "Enable Dynamic LOD JSON Rules (rules/*.json in the cache folder)"), &settings.EnableRulesEngine)) {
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
		const char* seasonItems[] = {
			T(TKEY("season_auto"), "Auto (Seasons of Skyrim / Calendar)"),
			T(TKEY("season_spring"), "Spring"), T(TKEY("season_summer"), "Summer"),
			T(TKEY("season_autumn"), "Autumn"), T(TKEY("season_winter"), "Winter")
		};
		int seasonIdx = static_cast<int>(std::min(settings.SeasonOverride, 4u));
		if (ImGui::Combo(T(TKEY("season_override"), "Season Selection"), &seasonIdx, seasonItems, 5)) {
			settings.SeasonOverride = static_cast<uint32_t>(seasonIdx);
		}

		const auto live = Util::SeasonsOfSkyrim::QuerySeasonsOfSkyrimLive();
		if (live.pluginLoaded) {
			const auto seasonName = [&](std::uint32_t value) {
				const auto season = streamlod::SeasonFromPo3Enum(static_cast<int>(value));
				return season == streamlod::Season::Default ? T(TKEY("season_none"), "None") : seasonItems[static_cast<size_t>(season)];
			};
			if (live.seasonOverride != 0u)
				ImGui::TextDisabled(T(TKEY("season_live_override"), "Seasons of Skyrim reports %s (override set to %s)"),
					seasonName(live.currentSeason), seasonName(live.seasonOverride));
			else
				ImGui::TextDisabled(T(TKEY("season_live"), "Seasons of Skyrim reports %s"), seasonName(live.currentSeason));
		}

		std::shared_ptr<WorldDataBundle> bundleSnap;
		{
			std::scoped_lock lk(worldDataMutex_);
			bundleSnap = worldData_;
		}
		if (bundleSnap) {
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
				ImGui::TextWrapped("%s", T(TKEY("season_manual_override_hint"),
											 "Manual selection sets the season for Dynamic LOD and Snow Cover. Nearby models still follow the game. Select Auto to match them."));
			} else if (!live.pluginLoaded && bundleSnap->seasonConfigFound) {
				static constexpr const char* kMonthNames[12] = {
					"Morning Star", "Sun's Dawn", "First Seed", "Rain's Hand",
					"Second Seed", "Mid Year", "Sun's Height", "Last Seed",
					"Hearthfire", "Frostfall", "Sun's Dusk", "Evening Star"
				};
				const int curMonth = streamlod::host::QuerySkyrimCalendarMonth();
				const streamlod::Season autoSeason = cachedSeasonConfig_.ResolveAutoSeason(curMonth);
				const char* monthLabel = (curMonth >= 0 && curMonth < 12) ? kMonthNames[curMonth] : "Unknown";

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

		if (ImGui::Checkbox(T(TKEY("enable_rules_world"), "Enable Dynamic LOD External JSON Rules (rules/*.json in the cache folder)"), &settings.EnableRulesEngine)) {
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
		ApplyPendingCacheRebuilds();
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

	DrawStatusOverlay(bStats, m3Stats, sStats);
}

void StreamLOD::DrawStatusOverlay(
	const streamlod::adapter::ImpostorBakerStats& bStats,
	const streamlod::adapter::Tree3DStats& m3Stats,
	const streamlod::adapter::StaticObjectStats& sStats)
{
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
		"Live diagnostics for the Shared World Scene Proxy and 2D Gaussian Surfel foliage baker."));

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
}

#undef I18N_KEY_PREFIX
