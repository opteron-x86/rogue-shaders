#include "AdaptiveVRS.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "../DX12/DX12Bridge.h"
#include "../I18n/I18n.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "Profiler.h"
#include "State.h"
#include "TerrainBlending.h"
#include "Util.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.adaptive_vrs."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	AdaptiveVRS::Settings,
	Enabled,
	MotionThreshold,
	ContrastThreshold,
	Allow2x2,
	EnableFP16FastPath,
	ShowDebugHeatmap)

namespace
{
	constexpr uint32_t kFlagEnabled = 1u << 0u;
	constexpr uint32_t kFlagAllow2x2 = 1u << 1u;
	constexpr uint32_t kFlagWriteHeatmap = 1u << 2u;
	constexpr uint32_t kFlagEnableFP16 = 1u << 3u;

	constexpr uint32_t kCompositeFlagEnabled = 1u << 0u;
	constexpr uint32_t kCompositeFlagShowHeatmap = 1u << 1u;
	constexpr uint32_t kCompositeFlagEnableFP16 = 1u << 2u;

	// Conservative quality guardrail constants matching ComputeShadingRateMask.cs.hlsl and DeferredCompositeCS.hlsl.
	constexpr float kDepthEdgeThreshold = 0.025f;
	constexpr float kNormalEdgeDot = 0.92f;
	constexpr float kCompositeNormalDotThreshold = 0.94f;
	constexpr float kMinRoughnessForVRS = 0.35f;
	constexpr float kCompositeLumaGuard = 0.12f;
	constexpr float kFarFogDistance = 18000.0f;
	constexpr float kFastMotionMultiplier = 3.0f;

	void ClampFloat(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}
}

AdaptiveVRS::AdaptiveVRS()
{
	s_instance = this;
}

AdaptiveVRS::~AdaptiveVRS()
{
	ResetTileState();
	if (s_instance == this) {
		s_instance = nullptr;
	}
}

void AdaptiveVRS::RestoreDefaultSettings()
{
	const bool prevFp16 = settings.EnableFP16FastPath;
	const bool prevEnabledSetting = settings.Enabled;
	settings = {};
	if (prevEnabledSetting != settings.Enabled) {
		OnEnabledStateChanged();
	}
	if (prevFp16 != settings.EnableFP16FastPath && globals::deferred) {
		globals::deferred->ClearShaderCache();
	}
}

void AdaptiveVRS::LoadSettings(json& o_json)
{
	const bool prevFp16 = settings.EnableFP16FastPath;
	const bool prevEnabledSetting = settings.Enabled;
	const Settings defaults{};
	settings = o_json;

	ClampFloat(settings.MotionThreshold, 0.5f, 16.0f, defaults.MotionThreshold);
	ClampFloat(settings.ContrastThreshold, 0.005f, 0.20f, defaults.ContrastThreshold);

	if (prevEnabledSetting != settings.Enabled) {
		OnEnabledStateChanged();
	}
	if (prevFp16 != settings.EnableFP16FastPath && globals::deferred) {
		globals::deferred->ClearShaderCache();
	}
}

void AdaptiveVRS::SaveSettings(json& o_json)
{
	o_json = settings;
}

void AdaptiveVRS::DrawSettings()
{
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;

	if (!ShadersOK()) {
		ImGui::TextColored(palette.Error, "%s", T(TKEY("shader_compile_error"), "Adaptive VRS compute shader failed to compile; feature is disabled."));
	}

	if (ImGui::Checkbox(T(TKEY("enabled"), "Enable Adaptive VRS"), &settings.Enabled)) {
		OnEnabledStateChanged();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted(T(TKEY("enabled_tooltip"),
			"Enables conservative 16x16 motion- and contrast-adaptive compute Variable Rate Shading during Deferred Composite. "
			"Edges, faces/skin, foliage, and glossy specular surfaces always remain locked to full 1x1 shading."));
	}

	ImGui::SeparatorText(T(TKEY("presets_heading"), "Presets"));
	{
		auto disableGuard = Util::DisableGuard(!settings.Enabled);
		const float spacing = ThemeManager::Constants::BUTTON_SPACING * Util::GetUIScale();

		if (Util::Button(T(TKEY("preset_conservative"), "Conservative (Default)"))) {
			settings.MotionThreshold = 2.5f;
			settings.ContrastThreshold = 0.04f;
			settings.Allow2x2 = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("preset_conservative_tooltip"), "Strict edge, skin, specular, and contrast guardrails for visually lossless quality."));
		}

		ImGui::SameLine(0.0f, spacing);
		if (Util::Button(T(TKEY("preset_strict"), "Ultra-Strict (2x1/1x2 Only)"))) {
			settings.MotionThreshold = 3.5f;
			settings.ContrastThreshold = 0.025f;
			settings.Allow2x2 = false;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("preset_strict_tooltip"), "Disables 2x2 shading tiles and tightens contrast tolerance for maximum sharpness."));
		}

		ImGui::SameLine(0.0f, spacing);
		if (Util::Button(T(TKEY("preset_performance"), "Balanced Performance"))) {
			settings.MotionThreshold = 1.75f;
			settings.ContrastThreshold = 0.06f;
			settings.Allow2x2 = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("preset_performance_tooltip"), "Increases coarse shading coverage on smooth diffuse surfaces and camera pans while preserving silhouette and skin locks."));
		}
	}

	ImGui::SeparatorText(T(TKEY("thresholds_heading"), "Tile Classification Guardrails"));
	{
		auto disableGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SliderFloat(
			T(TKEY("motion_threshold"), "Motion Threshold (px/frame)"),
			&settings.MotionThreshold,
			0.5f,
			16.0f,
			"%.2f",
			ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("motion_threshold_tooltip"),
				"Minimum pixel velocity required to coarsen shading along the motion axis (2x1 or 1x2). Fast motion (3x threshold) may use 2x2 when allowed."));
		}

		ImGui::SliderFloat(
			T(TKEY("contrast_threshold"), "Contrast Guardrail Threshold"),
			&settings.ContrastThreshold,
			0.005f,
			0.20f,
			"%.3f",
			ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("contrast_threshold_tooltip"),
				"Maximum perceptual log-luminance standard deviation within a 16x16 tile before forcing full 1x1 shading. Lower values are stricter."));
		}

		ImGui::Checkbox(T(TKEY("allow_2x2"), "Allow 2x2 Coarse Tiles"), &settings.Allow2x2);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("allow_2x2_tooltip"),
				"Permits 2x2 shading rate ONLY on fast motion, distant fog/sky, or flat low-contrast diffuse surfaces."));
		}
	}

	ImGui::SeparatorText(T(TKEY("fp16_heading"), "Precision & Diagnostics"));
	{
		if (ImGui::Checkbox(T(TKEY("enable_fp16"), "Enable FP16 Fast Path (min16float)"), &settings.EnableFP16FastPath)) {
			if (globals::deferred) {
				globals::deferred->ClearShaderCache();
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("enable_fp16_tooltip"),
				"Promotes Deferred Composite lighting color accumulation to packed 16-bit floating point (min16float) while keeping all coordinates, depths, and matrices strictly FP32."));
		}

		auto disableGuard = Util::DisableGuard(!settings.Enabled);
		ImGui::Checkbox(T(TKEY("show_debug_heatmap"), "Show Live Shading Rate Heatmap"), &settings.ShowDebugHeatmap);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted(T(TKEY("show_debug_heatmap_tooltip"),
				"Overlays color-coded 16x16 tile shading rates directly on the viewport: Green = 1x1, Yellow = 2x1/1x2, Orange = 2x2."));
		}
	}
}

void AdaptiveVRS::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	debugSectionOpenThisFrame = true;

	section.Hint(T(TKEY("debug_hint"),
		"Inspect DX12 Tier-2 VRS hardware support, live 16x16 tile rate distribution, and the color-coded shading rate heatmap (Green = 1x1, Yellow = 2x1/1x2, Orange = 2x2)."));

	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const auto* bridge = DX12Bridge::GetSingleton();
	const auto& caps = bridge->GetCapabilities();

	if (ImGui::BeginTable("##AdaptiveVRSStatusTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_BordersInnerH)) {
		ImGui::TableSetupColumn(T(TKEY("col_metric"), "Metric"), ImGuiTableColumnFlags_WidthFixed);
		ImGui::TableSetupColumn(T(TKEY("col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_dx12_vrs_tier"), "DX12 Hardware VRS Tier"));
		ImGui::TableNextColumn();
		if (!bridge->IsReady()) {
			ImGui::TextColored(palette.Warning, "%s", T(TKEY("vrs_bridge_inactive"), "DX12 Bridge Inactive (DX11 Compute VRS Active)"));
		} else if (caps.vrsTier >= static_cast<uint32_t>(D3D12_VARIABLE_SHADING_RATE_TIER_2)) {
			ImGui::TextColored(palette.SuccessColor, T(TKEY("vrs_tier2_fmt"), "Tier 2 (Image Tile %upx)"), caps.vrsTileSize);
		} else if (caps.vrsTier == static_cast<uint32_t>(D3D12_VARIABLE_SHADING_RATE_TIER_1)) {
			ImGui::TextColored(palette.InfoColor, "%s", T(TKEY("vrs_tier1_fmt"), "Tier 1 (Per-Draw)"));
		} else {
			ImGui::TextColored(palette.Disable, "%s", T(TKEY("vrs_not_supported"), "Not Supported (Compute VRS Fallback)"));
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_tile_grid"), "Compute VRS Tile Grid"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("tile_grid_fmt"), "%ux%u tiles (%upx, %u total)"), allocatedTileW, allocatedTileH, kTileSize, tileStats.totalTiles);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_fp16_path"), "FP16 Lighting ALU Fast Path"));
		ImGui::TableNextColumn();
		Util::Badge(
			settings.EnableFP16FastPath ? T(TKEY("status_enabled"), "Enabled") : T(TKEY("status_disabled"), "Disabled"),
			settings.EnableFP16FastPath ? palette.SuccessColor : palette.Disable);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_rate_1x1"), "1x1 Full Rate (Green)"));
		ImGui::TableNextColumn();
		ImGui::TextColored(palette.SuccessColor, T(TKEY("rate_single_fmt"), "%.1f%% (%u tiles)"), tileStats.pct1x1, tileStats.count1x1);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_rate_2x1_1x2"), "2x1 / 1x2 Directional (Yellow)"));
		ImGui::TableNextColumn();
		ImGui::TextColored(
			palette.CurrentHotkey,
			T(TKEY("rate_dir_fmt"), "%.1f%% (%u = %u 2x1 + %u 1x2)"),
			tileStats.pct2x1 + tileStats.pct1x2,
			tileStats.count2x1 + tileStats.count1x2,
			tileStats.count2x1,
			tileStats.count1x2);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_rate_2x2"), "2x2 Coarse (Orange)"));
		ImGui::TableNextColumn();
		ImGui::TextColored(palette.Warning, T(TKEY("rate_single_fmt"), "%.1f%% (%u tiles)"), tileStats.pct2x2, tileStats.count2x2);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_alu_savings"), "Est. Composite ALU Reduction"));
		ImGui::TableNextColumn();
		ImGui::TextColored(palette.InfoColor, T(TKEY("alu_savings_fmt"), "%.1f%% shaded invocations skipped"), tileStats.estimatedAluSavingsPct);

		ImGui::EndTable();
	}

	ImGui::Spacing();
	static float debugRescale = 4.0f;
	ImGui::SliderFloat(T(TKEY("heatmap_scale"), "Heatmap Preview Scale"), &debugRescale, 1.0f, 8.0f, "%.1fx", ImGuiSliderFlags_AlwaysClamp);

	BUFFER_VIEWER_NODE_TITLE(texDebugHeatmap, T(TKEY("heatmap_viewer_title"), "Shading Rate Heatmap (1x1 Green / 2x1-1x2 Yellow / 2x2 Orange)"), debugRescale)
}

void AdaptiveVRS::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	ResetTileState();
	pendingGameReset.store(false, std::memory_order_release);
	prevEnabled = settings.Enabled;

	if (!DX12Bridge::GetSingleton()->IsReady() && globals::d3d::context) {
		DX12Bridge::GetSingleton()->InitializeFromD3D11(device, globals::d3d::context);
	}

	classifyCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<ClassifyCB>(), "AdaptiveVRS::ClassifyCB");
	compositeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<CompositeCB>(), "AdaptiveVRS::CompositeCB");

	// 4 uint32 counters: [0]=1x1, [1]=2x1, [2]=1x2, [3]=2x2
	{
		D3D11_BUFFER_DESC counterDesc{};
		counterDesc.Usage = D3D11_USAGE_DEFAULT;
		counterDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
		counterDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		counterDesc.StructureByteStride = sizeof(uint32_t);
		counterDesc.ByteWidth = sizeof(uint32_t) * 4u;

		tileCounterBuffer = eastl::make_unique<Buffer>(counterDesc, nullptr, "AdaptiveVRS::TileCounters");

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_UNKNOWN;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 0u;
		uavDesc.Buffer.NumElements = 4u;
		tileCounterBuffer->CreateUAV(uavDesc);

		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		stagingDesc.ByteWidth = sizeof(uint32_t) * 4u;

		for (uint32_t i = 0u; i < kStagingRingSize; ++i) {
			tileCounterStaging[i] = nullptr;
			DX::ThrowIfFailed(device->CreateBuffer(&stagingDesc, nullptr, tileCounterStaging[i].put()));
			Util::SetResourceName(tileCounterStaging[i].get(), "AdaptiveVRS::TileCountersStaging[%u]", i);
		}
	}

	CompileComputeShaders();
}

void AdaptiveVRS::Reset()
{
	// Feature::Reset() runs every frame after Present(). Keep tile textures, previous-frame
	// shading-rate mask, tileStats, and the staging counter readback ring intact across frames;
	// only tear down on a queued GameReset() or invalidate the mask when Enabled transitions.
	if (pendingGameReset.exchange(false, std::memory_order_acq_rel)) {
		ResetTileState();
	} else if (settings.Enabled != prevEnabled) {
		OnEnabledStateChanged();
	}
}

void AdaptiveVRS::GameReset()
{
	// Invalidate immediately so no consumer reads a previous-session mask, and defer D3D11
	// texture teardown to the render thread's next Reset() / DispatchClassification().
	lastMaskValid.store(false, std::memory_order_release);
	pendingGameReset.store(true, std::memory_order_release);
}

void AdaptiveVRS::ClearShaderCache()
{
	classifyCS = nullptr;
	lastMaskValid.store(false, std::memory_order_release);
	CompileComputeShaders();
}

void AdaptiveVRS::CompileComputeShaders()
{
	classifyCS = nullptr;

	std::vector<std::pair<const char*, const char*>> defines;
	if (globals::features::terrainBlending.loaded) {
		defines.push_back({ "TERRAIN_BLENDING", nullptr });
	}

	if (auto* raw = static_cast<ID3D11ComputeShader*>(
			Util::CompileShader(L"Data\\Shaders\\AdaptiveVRS\\ComputeShadingRateMask.cs.hlsl", defines, "cs_5_0"))) {
		classifyCS.attach(raw);
		Util::SetResourceName(classifyCS.get(), "AdaptiveVRS::ComputeShadingRateMaskCS");
	} else {
		logger::error("[AdaptiveVRS] Failed to compile ComputeShadingRateMask.cs.hlsl; disabling Adaptive VRS");
	}
}

bool AdaptiveVRS::EnsureTileTextures(uint32_t a_tileW, uint32_t a_tileH)
{
	if (a_tileW == 0u || a_tileH == 0u) {
		return false;
	}
	if (texShadingRate && texDebugHeatmap && allocatedTileW == a_tileW && allocatedTileH == a_tileH) {
		return true;
	}

	try {
		D3D11_TEXTURE2D_DESC rateDesc{};
		rateDesc.Width = a_tileW;
		rateDesc.Height = a_tileH;
		rateDesc.MipLevels = 1u;
		rateDesc.ArraySize = 1u;
		rateDesc.Format = DXGI_FORMAT_R8_UINT;
		rateDesc.SampleDesc = { 1u, 0u };
		rateDesc.Usage = D3D11_USAGE_DEFAULT;
		rateDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		auto newRate = eastl::make_unique<Texture2D>(rateDesc, "AdaptiveVRS::ShadingRateMask");
		newRate->CreateSRV({ .Format = DXGI_FORMAT_R8_UINT,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0u, .MipLevels = 1u } });
		newRate->CreateUAV({ .Format = DXGI_FORMAT_R8_UINT,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0u } });

		D3D11_TEXTURE2D_DESC heatDesc = rateDesc;
		heatDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;

		auto newHeat = eastl::make_unique<Texture2D>(heatDesc, "AdaptiveVRS::DebugHeatmap");
		newHeat->CreateSRV({ .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0u, .MipLevels = 1u } });
		newHeat->CreateUAV({ .Format = DXGI_FORMAT_R8G8B8A8_UNORM,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0u } });

		if (auto* context = globals::d3d::context) {
			constexpr UINT kZeroRate[4]{ 0u, 0u, 0u, 0u };
			constexpr float kZeroHeat[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			context->ClearUnorderedAccessViewUint(newRate->uav.get(), kZeroRate);
			context->ClearUnorderedAccessViewFloat(newHeat->uav.get(), kZeroHeat);
		}

		texShadingRate = std::move(newRate);
		texDebugHeatmap = std::move(newHeat);
		allocatedTileW = a_tileW;
		allocatedTileH = a_tileH;
		lastMaskValid.store(false, std::memory_order_release);
		tileStats = {};
		stagingWriteIdx = 0u;
		stagingFramesQueued = 0u;
		return true;
	} catch (...) {
		logger::error("[AdaptiveVRS] Failed to allocate {}x{} shading-rate textures", a_tileW, a_tileH);
		ResetTileState();
		return false;
	}
}

void AdaptiveVRS::ReleaseTileTextures()
{
	texShadingRate = nullptr;
	texDebugHeatmap = nullptr;
	allocatedTileW = 0u;
	allocatedTileH = 0u;
}

void AdaptiveVRS::ResetTileState()
{
	ReleaseTileTextures();
	tileStats = {};
	stagingWriteIdx = 0u;
	stagingFramesQueued = 0u;
	lastMaskValid.store(false, std::memory_order_release);
	debugSectionOpenThisFrame = false;
}

void AdaptiveVRS::OnEnabledStateChanged()
{
	lastMaskValid.store(false, std::memory_order_release);
	if (!settings.Enabled) {
		tileStats = {};
		stagingWriteIdx = 0u;
		stagingFramesQueued = 0u;
	}
	prevEnabled = settings.Enabled;
}

void AdaptiveVRS::WriteDisabledCompositeCB() const
{
	if (!compositeCB) {
		return;
	}
	CompositeCB compData{};
	compData.Flags = settings.EnableFP16FastPath ? kCompositeFlagEnableFP16 : 0u;
	compData.TileDim = { allocatedTileW, allocatedTileH };
	compData.DepthThreshold = kDepthEdgeThreshold;
	compData.NormalDotThreshold = kCompositeNormalDotThreshold;
	compData.LumaGuard = kCompositeLumaGuard;
	compData.RoughnessGuard = kMinRoughnessForVRS;
	compositeCB->Update(compData);
}

void AdaptiveVRS::ReadbackTileCounters(ID3D11DeviceContext* a_context)
{
	if (!a_context || !tileCounterBuffer) {
		return;
	}

	// Non-blocking readback from the oldest staging slot (kStagingRingSize frames old)
	// before overwriting it with this frame's counters so we never stall the render thread.
	if (stagingFramesQueued >= kStagingRingSize) {
		if (ID3D11Buffer* readBuf = tileCounterStaging[stagingWriteIdx].get()) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(a_context->Map(readBuf, 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) && mapped.pData) {
				uint32_t counts[4]{};
				std::memcpy(counts, mapped.pData, sizeof(counts));
				a_context->Unmap(readBuf, 0u);

				const uint32_t total = counts[0] + counts[1] + counts[2] + counts[3];
				tileStats.count1x1 = counts[0];
				tileStats.count2x1 = counts[1];
				tileStats.count1x2 = counts[2];
				tileStats.count2x2 = counts[3];
				tileStats.totalTiles = total;

				if (total > 0u) {
					const float invTotal = 100.0f / static_cast<float>(total);
					tileStats.pct1x1 = static_cast<float>(counts[0]) * invTotal;
					tileStats.pct2x1 = static_cast<float>(counts[1]) * invTotal;
					tileStats.pct1x2 = static_cast<float>(counts[2]) * invTotal;
					tileStats.pct2x2 = static_cast<float>(counts[3]) * invTotal;
					const float effectiveInvocations =
						(static_cast<float>(counts[0]) * 1.0f +
							static_cast<float>(counts[1] + counts[2]) * 0.5f +
							static_cast<float>(counts[3]) * 0.25f) /
						static_cast<float>(total);
					tileStats.estimatedAluSavingsPct = std::clamp((1.0f - effectiveInvocations) * 100.0f, 0.0f, 75.0f);
				} else {
					tileStats.pct1x1 = 100.0f;
					tileStats.pct2x1 = 0.0f;
					tileStats.pct1x2 = 0.0f;
					tileStats.pct2x2 = 0.0f;
					tileStats.estimatedAluSavingsPct = 0.0f;
				}
			}
		}
	}

	// Copy current GPU counters into the active staging slot and advance the ring.
	if (auto* writeBuf = tileCounterStaging[stagingWriteIdx].get()) {
		a_context->CopyResource(writeBuf, tileCounterBuffer->resource.get());
	}

	stagingWriteIdx = (stagingWriteIdx + 1u) % kStagingRingSize;
	if (stagingFramesQueued < kStagingRingSize) {
		++stagingFramesQueued;
	}
}

void AdaptiveVRS::DispatchClassification()
{
	if (pendingGameReset.exchange(false, std::memory_order_acq_rel)) {
		ResetTileState();
	}

	auto* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	if (!context || !renderer || !classifyCB || !compositeCB || !tileCounterBuffer) {
		lastMaskValid.store(false, std::memory_order_release);
		return;
	}

	// Always keep compositeCB up to date so DeferredCompositeCS sees disabled/FP16 state cleanly.
	const bool active = IsActive();
	if (!active) {
		WriteDisabledCompositeCB();
		lastMaskValid.store(false, std::memory_order_release);
		tileStats = {};
		stagingWriteIdx = 0u;
		stagingFramesQueued = 0u;
		debugSectionOpenThisFrame = false;
		prevEnabled = settings.Enabled;
		return;
	}

	if (settings.Enabled != prevEnabled) {
		OnEnabledStateChanged();
	}

	auto& rts = renderer->GetRuntimeData().renderTargets;
	const auto mainTarget = (globals::deferred && globals::deferred->forwardRenderTargets[0] != RE::RENDER_TARGET::kNONE) ?
	                            globals::deferred->forwardRenderTargets[0] :
	                            RE::RENDER_TARGETS::kMAIN;
	auto& mainRT = rts[mainTarget];
	auto& normalRoughnessRT = rts[NORMALROUGHNESS];
	auto& motionVectorsRT = rts[RE::RENDER_TARGETS::kMOTION_VECTOR];
	auto& masksRT = rts[MASKS];
	auto& masks2RT = rts[MASKS2];
	auto& albedoRT = rts[ALBEDO];
	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);

	if (!mainRT.texture || !mainRT.SRV || !depthSRV || !normalRoughnessRT.SRV ||
		!motionVectorsRT.SRV || !masksRT.SRV || !masks2RT.SRV || !albedoRT.SRV) {
		lastMaskValid.store(false, std::memory_order_release);
		WriteDisabledCompositeCB();
		debugSectionOpenThisFrame = false;
		return;
	}

	D3D11_TEXTURE2D_DESC mainDesc{};
	mainRT.texture->GetDesc(&mainDesc);
	if (mainDesc.Width == 0u || mainDesc.Height == 0u) {
		lastMaskValid.store(false, std::memory_order_release);
		WriteDisabledCompositeCB();
		debugSectionOpenThisFrame = false;
		return;
	}

	const float2 dynamicSize = Util::ConvertToDynamic(
		float2{ static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) });
	const uint32_t activeW = std::clamp(static_cast<uint32_t>(std::ceil(dynamicSize.x)), 1u, mainDesc.Width);
	const uint32_t activeH = std::clamp(static_cast<uint32_t>(std::ceil(dynamicSize.y)), 1u, mainDesc.Height);

	const uint32_t tileW = (activeW + kTileSize - 1u) / kTileSize;
	const uint32_t tileH = (activeH + kTileSize - 1u) / kTileSize;

	if (!EnsureTileTextures(tileW, tileH)) {
		lastMaskValid.store(false, std::memory_order_release);
		WriteDisabledCompositeCB();
		debugSectionOpenThisFrame = false;
		return;
	}

	const bool writeHeatmap = settings.ShowDebugHeatmap || debugSectionOpenThisFrame;
	debugSectionOpenThisFrame = false;

	ClassifyCB cbData{};
	cbData.TexDim = { static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) };
	cbData.RcpTexDim = { 1.0f / cbData.TexDim.x, 1.0f / cbData.TexDim.y };
	cbData.ActiveDim = { static_cast<float>(activeW), static_cast<float>(activeH) };
	cbData.TileDim = { tileW, tileH };
	cbData.MotionThreshold = settings.MotionThreshold;
	cbData.FastMotionThreshold = settings.MotionThreshold * kFastMotionMultiplier;
	cbData.ContrastThreshold = settings.ContrastThreshold;
	cbData.DepthEdgeThreshold = kDepthEdgeThreshold;
	cbData.NormalEdgeDot = kNormalEdgeDot;
	cbData.MinRoughnessForVRS = kMinRoughnessForVRS;
	cbData.FarFogDistance = kFarFogDistance;
	cbData.Flags = kFlagEnabled |
	               (settings.Allow2x2 ? kFlagAllow2x2 : 0u) |
	               (writeHeatmap ? kFlagWriteHeatmap : 0u) |
	               (settings.EnableFP16FastPath ? kFlagEnableFP16 : 0u);
	classifyCB->Update(cbData);

	CompositeCB compData{};
	compData.Flags = kCompositeFlagEnabled |
	                 (settings.ShowDebugHeatmap ? kCompositeFlagShowHeatmap : 0u) |
	                 (settings.EnableFP16FastPath ? kCompositeFlagEnableFP16 : 0u);
	compData.TileDim = { tileW, tileH };
	compData.DepthThreshold = kDepthEdgeThreshold;
	compData.NormalDotThreshold = kCompositeNormalDotThreshold;
	compData.LumaGuard = kCompositeLumaGuard;
	compData.RoughnessGuard = kMinRoughnessForVRS;
	compositeCB->Update(compData);

	const UINT clearZero[4]{ 0u, 0u, 0u, 0u };
	context->ClearUnorderedAccessViewUint(tileCounterBuffer->uav.get(), clearZero);

	ID3D11Buffer* cbs0 = classifyCB->CB();
	ID3D11Buffer* sharedCBs[2]{ globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	ID3D11Buffer* perFrameCB = *globals::game::perFrame;
	context->CSSetConstantBuffers(0u, 1u, &cbs0);
	context->CSSetConstantBuffers(5u, 2u, sharedCBs);
	context->CSSetConstantBuffers(12u, 1u, &perFrameCB);

	ID3D11ShaderResourceView* srvs[7]{
		mainRT.SRV,             // t0 ColorTexture
		depthSRV,               // t1 DepthTexture
		normalRoughnessRT.SRV,  // t2 NormalRoughnessTexture
		motionVectorsRT.SRV,    // t3 MotionVectorTexture
		masksRT.SRV,            // t4 MasksTexture
		masks2RT.SRV,           // t5 Masks2Texture
		albedoRT.SRV            // t6 AlbedoTexture
	};
	context->CSSetShaderResources(0u, ARRAYSIZE(srvs), srvs);

	ID3D11UnorderedAccessView* uavs[3]{
		texShadingRate->uav.get(),
		texDebugHeatmap->uav.get(),
		tileCounterBuffer->uav.get()
	};
	context->CSSetUnorderedAccessViews(0u, ARRAYSIZE(uavs), uavs, nullptr);
	context->CSSetShader(classifyCS.get(), nullptr, 0u);

	{
		ZoneScopedN("AdaptiveVRS::Classify");
		TracyD3D11Zone(globals::state->tracyCtx, "AdaptiveVRS::Classify");
		globals::profiler->BeginPass("AdaptiveVRS::Classify");
		context->Dispatch(tileW, tileH, 1u);
		globals::profiler->EndPass();
	}

	// Restore compute pipeline bindings cleanly.
	ID3D11UnorderedAccessView* nullUavs[3]{};
	context->CSSetUnorderedAccessViews(0u, ARRAYSIZE(nullUavs), nullUavs, nullptr);

	ID3D11ShaderResourceView* nullSrvs[7]{};
	context->CSSetShaderResources(0u, ARRAYSIZE(nullSrvs), nullSrvs);

	ID3D11Buffer* nullCb = nullptr;
	context->CSSetConstantBuffers(0u, 1u, &nullCb);
	context->CSSetShader(nullptr, nullptr, 0u);

	ReadbackTileCounters(context);
	lastMaskValid.store(true, std::memory_order_release);
}

void AdaptiveVRS::BindForDeferredComposite(ID3D11DeviceContext* a_context) const
{
	if (!a_context) {
		return;
	}

	ID3D11ShaderResourceView* rateSrv = (IsActive() && lastMaskValid.load(std::memory_order_acquire) && texShadingRate) ? texShadingRate->srv.get() : nullptr;
	ID3D11Buffer* compCb = compositeCB ? compositeCB->CB() : nullptr;

	a_context->CSSetShaderResources(kDeferredCompositeSRVSlot, 1u, &rateSrv);
	a_context->CSSetConstantBuffers(kDeferredCompositeCBSlot, 1u, &compCb);
}

void AdaptiveVRS::UnbindForDeferredComposite(ID3D11DeviceContext* a_context) const
{
	if (!a_context) {
		return;
	}

	ID3D11ShaderResourceView* nullSrv = nullptr;
	ID3D11Buffer* nullCb = nullptr;

	a_context->CSSetShaderResources(kDeferredCompositeSRVSlot, 1u, &nullSrv);
	a_context->CSSetConstantBuffers(kDeferredCompositeCBSlot, 1u, &nullCb);
}

#undef I18N_KEY_PREFIX
