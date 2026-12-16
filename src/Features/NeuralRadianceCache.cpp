#include "NeuralRadianceCache.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "DX12/DX12Bridge.h"
#include "Features/RadianceCascadesGI.h"
#include "Features/RayTracedGI.h"
#include "GIBackendSelection.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "NRC/OnlineNRC.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"
#include "Utils/WeatherContext.h"

#define I18N_KEY_PREFIX "feature.neural_radiance_cache."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NeuralRadianceCache::Settings,
	Enabled,
	PreferDX12Compute,
	FullResInference,
	EnableErrorHeatmap,
	TrainingSamplesPerFrame,
	LearningRate,
	HashScale,
	MultiBounceStrength)

namespace
{
	void ClampFloat(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	const char* LocalizedTierLabel(nrc::BackendTier a_tier)
	{
		switch (a_tier) {
		case nrc::BackendTier::DX12_CoopVec_SM69:
			return T(TKEY("tier_coopvec"), "DX12 CoopVec SM 6.9+");
		case nrc::BackendTier::DX12_SM66_FP16:
			return T(TKEY("tier_dx12_sm66"), "DX12 SM 6.6 FP16 Wave VALU");
		case nrc::BackendTier::DX11_SM50:
			return T(TKEY("tier_dx11_sm50"), "DX11 SM 5.0 VALU");
		case nrc::BackendTier::None:
		default:
			return T(TKEY("tier_inactive"), "Inactive");
		}
	}
}  // namespace

NeuralRadianceCache::NeuralRadianceCache()
{
	if (!s_instance) {
		s_instance = this;
	}
}

NeuralRadianceCache::~NeuralRadianceCache()
{
	if (s_instance == this) {
		s_instance = nullptr;
	}
}

NeuralRadianceCache* NeuralRadianceCache::GetSingleton()
{
	if (s_instance) {
		return s_instance;
	}
	static NeuralRadianceCache fallbackInstance;
	return &fallbackInstance;
}

void NeuralRadianceCache::ClampSettings()
{
	settings.TrainingSamplesPerFrame = std::clamp(settings.TrainingSamplesPerFrame, nrc::kMinTrainingSamples, nrc::kMaxTrainingSamples);
	settings.TrainingSamplesPerFrame = (settings.TrainingSamplesPerFrame + 32u) & ~63u;
	settings.TrainingSamplesPerFrame = std::clamp(settings.TrainingSamplesPerFrame, nrc::kMinTrainingSamples, nrc::kMaxTrainingSamples);

	ClampFloat(settings.LearningRate, 0.0005f, 0.05f, 0.01f);
	ClampFloat(settings.HashScale, 0.25f, 4.0f, 1.0f);
	ClampFloat(settings.MultiBounceStrength, 0.0f, nrc::kMaxMultiBounceStrength, nrc::kDefaultMultiBounceStrength);
}

bool NeuralRadianceCache::IsInMenu() const
{
	return !globals::features::radianceCascadesGI.loaded;
}

void NeuralRadianceCache::RestoreDefaultSettings()
{
	settings = {};
	ClampSettings();
}

void NeuralRadianceCache::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampSettings();
}

void NeuralRadianceCache::SaveSettings(json& o_json)
{
	o_json = settings;
}

void NeuralRadianceCache::SetupResources()
{
	if (IsActive() && HasActiveConsumer())
		nrc::OnlineNRC::GetSingleton()->Initialize();
}

void NeuralRadianceCache::Reset()
{
	if (lastTrainingFrame_ && globals::state->IsMainOrLoadingMenuOpen()) {
		lastTrainingFrame_.reset();
		GameReset();
	}
}

void NeuralRadianceCache::GameReset()
{
	nrc::OnlineNRC::GetSingleton()->ResetWeights();
}

void NeuralRadianceCache::ClearShaderCache()
{
	nrc::OnlineNRC::GetSingleton()->ClearShaderCache();
}

bool NeuralRadianceCache::HasActiveConsumer() const
{
	// The menu can draw after the deferred pass.
	const bool preview = debugSectionFrame_ && globals::state->frameCount - *debugSectionFrame_ <= 1u;
	return GI::HasNRCConsumer(globals::features::rayTracedGI, globals::features::radianceCascadesGI, preview);
}

NeuralRadianceCache::TrainingFrame NeuralRadianceCache::CurrentFrame()
{
	const auto& scene = WeatherContext::Get();
	const auto& shared = globals::state->GetSharedData();
	return { globals::state->frameCount, scene.interiorCell ? scene.cell : scene.worldspace,
		scene.interiorCell, shared.InInterior != 0, shared.HideSky != 0 };
}

bool NeuralRadianceCache::CanReuse(const TrainingFrame& current) const
{
	return lastTrainingFrame_ && current.frame == lastTrainingFrame_->frame + 1u &&
	       current.space == lastTrainingFrame_->space && current.interiorCell == lastTrainingFrame_->interiorCell &&
	       current.interior == lastTrainingFrame_->interior && current.hideSky == lastTrainingFrame_->hideSky &&
	       !globals::state->ShouldResetHistory();
}

void NeuralRadianceCache::UpdateAndInfer()
{
	if (!IsActive() || !HasActiveConsumer() || !globals::state->inWorld || globals::state->IsMainLoadingOrFlatMapOpen())
		return;

	const auto current = CurrentFrame();
	if (lastTrainingFrame_ && current.frame == lastTrainingFrame_->frame)
		return;

	auto* engine = nrc::OnlineNRC::GetSingleton();
	if (lastTrainingFrame_ && !CanReuse(current))
		engine->ResetWeights();
	lastTrainingFrame_ = current;
	// ExecuteFrame initializes lazily, including when the first consumer is
	// enabled after SetupResources or while async shaders are still pending.
	nrc::Config cfg{};
	cfg.enabled = settings.Enabled;
	cfg.preferDX12 = settings.PreferDX12Compute;
	cfg.fullResInference = settings.FullResInference;
	cfg.generateErrorHeatmap = settings.EnableErrorHeatmap;
	cfg.trainingSamplesPerFrame = settings.TrainingSamplesPerFrame;
	cfg.learningRate = settings.LearningRate;
	cfg.hashScale = settings.HashScale;
	cfg.multiBounceStrength = settings.MultiBounceStrength;

	engine->ExecuteFrame(cfg);
}

ID3D11ShaderResourceView* NeuralRadianceCache::GetPredictedRadianceSRV() const
{
	// GI runs before training. Reject the old SRV here, before the weight
	// reset in UpdateAndInfer can happen on the first frame of a new room.
	if (!IsActive() || !CanReuse(CurrentFrame()) || globals::state->IsMainLoadingOrFlatMapOpen())
		return nullptr;
	return nrc::OnlineNRC::GetSingleton()->GetPredictedRadianceSRV();
}

ID3D11ShaderResourceView* NeuralRadianceCache::GetErrorHeatmapSRV() const
{
	if (!IsActive()) {
		return nullptr;
	}
	return nrc::OnlineNRC::GetSingleton()->GetErrorHeatmapSRV();
}

void NeuralRadianceCache::DrawSettings()
{
	auto* engine = nrc::OnlineNRC::GetSingleton();
	engine->RefreshCapabilities();
	const auto telemetry = engine->GetTelemetry();
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;

	ImGui::Checkbox(T(TKEY("enabled"), "Enable Online Neural Radiance Cache"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("enabled_gi_tooltip"),
									 "Allow GPU training and inference for Radiance Cascades, Ray Traced GI and the live preview."));
	}

	const bool running = IsActive() && HasActiveConsumer();
	if (IsActive() && !running)
		ImGui::TextWrapped("%s", T(TKEY("standby_gi"), "Cache on standby. Enable the Radiance Cascades fallback, use Ray Traced GI or open the cache preview to start training."));

	{
		auto disableGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("prefer_dx12"), "Prefer DX12 SM 6.6 Compute"), &settings.PreferDX12Compute);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("prefer_dx12_tooltip"),
										 "Runs the FP16 wave-cooperative SM 6.6 training, GPU Adam optimizer, and tiny-MLP inference through DX12Bridge when dxcompiler.dll is installed. Falls back seamlessly to DX11 SM 5.0."));
		}

		ImGui::Checkbox(T(TKEY("full_res_inference"), "Full-Resolution Inference"), &settings.FullResInference);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("full_res_inference_tooltip"),
										 "Evaluates the neural radiance field at full native resolution instead of half resolution. Half resolution is recommended for smooth indirect multi-bounce lighting at minimal GPU cost."));
		}

		int sampleCount = static_cast<int>(settings.TrainingSamplesPerFrame);
		if (ImGui::SliderInt(T(TKEY("training_samples"), "Training Samples / Frame"), &sampleCount, static_cast<int>(nrc::kMinTrainingSamples), static_cast<int>(nrc::kMaxTrainingSamples), "%d", ImGuiSliderFlags_AlwaysClamp)) {
			settings.TrainingSamplesPerFrame = static_cast<uint32_t>((sampleCount + 32) & ~63);
			ClampSettings();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("training_samples_tooltip"),
										 "Number of stratified screen-space pixels sampled each frame for online backpropagation (1024-8192). Higher counts converge faster when lighting changes rapidly."));
		}

		ImGui::SliderFloat(T(TKEY("learning_rate"), "Learning Rate"), &settings.LearningRate, 0.0005f, 0.05f, "%.4f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("learning_rate_tooltip"),
										 "Step size for the in-place GPU Adam optimizer (beta1=0.9, beta2=0.99). Higher values adapt faster to moving torches and spells; lower values produce calmer temporal stability."));
		}

		if (ImGui::SliderFloat(T(TKEY("hash_scale"), "Spatial Hash Scale"), &settings.HashScale, 0.25f, 4.0f, "%.2fx", ImGuiSliderFlags_AlwaysClamp)) {
			ClampSettings();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("hash_scale_tooltip"),
										 "Global scale multiplier on the 4-level spatial hash voxel sizes (base 32 / 96 / 288 / 864 Skyrim units). Smaller values preserve finer interior detail; larger values span wider exteriors."));
		}

		if (IsInMenu() || SceneWidgetInterceptor::IsArmed() || GI::GetSelection().Preferred() == GI::Backend::RayTraced) {
			ImGui::SliderFloat(T(TKEY("multi_bounce_strength"), "Multi-Bounce Blend Strength"), &settings.MultiBounceStrength, 0.0f, nrc::kMaxMultiBounceStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextWrapped("%s", T(TKEY("multi_bounce_strength_tooltip"),
											 "Strength of the neural multi-bounce indirect radiance blended into Ray Traced GI."));
			}
		}

		if (Util::Button(T(TKEY("reset_weights"), "Reset Neural Weights"))) {
			engine->ResetWeights();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("reset_weights_tooltip"),
										 "Re-initializes all 1,635 MLP weights, all 65,536 spatial hash buckets, GPU Adam moments, and the convergence loss history immediately."));
		}
	}

	ImGui::SeparatorText(T(TKEY("backend_status"), "Backend Tier & Capabilities"));

	if (ImGui::BeginTable("##NRCBackendTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
		ImGui::TableSetupColumn(T(TKEY("col_component"), "Component"), ImGuiTableColumnFlags_WidthFixed, 230.0f * Util::GetUIScale());
		ImGui::TableSetupColumn(T(TKEY("col_status"), "Status"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_active_tier"), "Active Backend Tier"));
		ImGui::TableNextColumn();
		const auto tier = running ? telemetry.activeTier : nrc::BackendTier::None;
		const ImVec4 activeColor = tier == nrc::BackendTier::DX12_SM66_FP16 ?
		                               palette.SuccessColor :
		                               (tier == nrc::BackendTier::DX11_SM50 ? palette.InfoColor : palette.Warning);
		ImGui::TextColored(activeColor, "%s", LocalizedTierLabel(tier));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_max_tier"), "Highest Hardware Tier"));
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(LocalizedTierLabel(telemetry.hardwareMaxTier));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_coopvec"), "DX12 Cooperative Vectors (SM 6.9+)"));
		ImGui::TableNextColumn();
		if (telemetry.dx12CoopVec) {
			ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("status_coopvec_ready"), "Supported by hardware"));
		} else {
			const std::string smStr = telemetry.maxShaderModel > 0u ? DX12Bridge::FormatShaderModel(telemetry.maxShaderModel) : "5.0";
			ImGui::TextColored(palette.Disable, T(TKEY("status_coopvec_fallback"), "Unavailable (SM %s GPU)"), smStr.c_str());
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_dxc"), "Runtime DXC (SM 6.6 Path)"));
		ImGui::TableNextColumn();
		if (telemetry.dxcAvailable && telemetry.dx12Sm66) {
			ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("status_dxc_ready"), "Available (DX12 SM 6.6 FP16 Wave VALU ready)"));
		} else if (!telemetry.dxcAvailable) {
			ImGui::TextColored(palette.Disable, "%s", T(TKEY("status_dxc_missing"), "Not Installed (run tools/fetch_dxc.py to enable SM 6.6)"));
		} else {
			ImGui::TextColored(palette.Disable, "%s", T(TKEY("status_dx12_fallback"), "DX12 Bridge inactive"));
		}

		ImGui::EndTable();
	}

	ImGui::SeparatorText(T(TKEY("live_convergence"), "Live Training Loss & Convergence"));

	if (ImGui::BeginTable("##NRCTelemetryTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
		ImGui::TableSetupColumn(T(TKEY("col_metric"), "Metric"), ImGuiTableColumnFlags_WidthFixed, 230.0f * Util::GetUIScale());
		ImGui::TableSetupColumn(T(TKEY("col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_rolling_loss"), "Rolling Relative-L2 Loss"));
		ImGui::TableNextColumn();
		if (telemetry.lossHistoryCount > 0u) {
			const ImVec4 lossColor = (telemetry.rollingLoss < 0.25f) ? palette.SuccessColor : (telemetry.rollingLoss < 1.0f ? palette.InfoColor : palette.Warning);
			ImGui::TextColored(lossColor, T(TKEY("value_rolling_loss"), "%.4f EMA (%.4f last frame)"), telemetry.rollingLoss, telemetry.currentLoss);
		} else {
			ImGui::TextColored(palette.Disable, "%s", T(TKEY("value_warming_up"), "Waiting for world frames..."));
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_convergence"), "Convergence Progress"));
		ImGui::TableNextColumn();
		char convBuf[64]{};
		std::snprintf(convBuf, sizeof(convBuf), "%.1f%%", telemetry.convergencePercent);
		ImGui::ProgressBar(std::clamp(telemetry.convergencePercent * 0.01f, 0.0f, 1.0f), ImVec2(-1.0f, 0.0f), convBuf);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_training_steps"), "Training Steps & Samples"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_training_steps"), "Step %u (%u valid samples / frame)"),
			telemetry.trainingStep,
			telemetry.validSamplesLastFrame);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_hash_util"), "Spatial Hash Utilization"));
		ImGui::TableNextColumn();
		const float utilPct = telemetry.totalHashBuckets > 0u ?
		                          (static_cast<float>(telemetry.activeHashBucketsTotal) * 100.0f / static_cast<float>(telemetry.totalHashBuckets)) :
		                          0.0f;
		ImGui::Text(T(TKEY("value_hash_util"), "%u / %u buckets (%.1f%% populated, %u touched/frame)"),
			telemetry.activeHashBucketsTotal,
			telemetry.totalHashBuckets,
			utilPct,
			telemetry.touchedHashBucketsLastFrame);

		ImGui::EndTable();
	}
}

void NeuralRadianceCache::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed()) {
		return;
	}

	Util::DebugSection section(IsInMenu() ? nullptr : T(TKEY("preview"), "Online Multi-Bounce Cache Preview"));
	if (!section) {
		return;
	}

	debugSectionFrame_ = globals::state->frameCount;
	auto* engine = nrc::OnlineNRC::GetSingleton();
	const auto telemetry = engine->GetTelemetry();

	section.Hint(T(TKEY("debug_hint"),
		"Inspect real-time online Relative-L2 training loss convergence, 4-level spatial hash utilization, predicted multi-bounce radiance, and per-pixel residual error."));

	ImGui::Text(T(TKEY("debug_backend_dims"), "Active Tier: %s | Output: %ux%u | MLP: 16->32->32->3 (1,635 weights)"),
		LocalizedTierLabel(IsActive() ? telemetry.activeTier : nrc::BackendTier::None),
		telemetry.outputWidth,
		telemetry.outputHeight);

	const float utilPct = telemetry.totalHashBuckets > 0u ?
	                          (static_cast<float>(telemetry.activeHashBucketsTotal) * 100.0f / static_cast<float>(telemetry.totalHashBuckets)) :
	                          0.0f;
	ImGui::Text(T(TKEY("debug_hash_stats"), "Hash Grid: 4 levels x 16,384 buckets | Active: %u (%.1f%%) | Touched: %u / frame"),
		telemetry.activeHashBucketsTotal,
		utilPct,
		telemetry.touchedHashBucketsLastFrame);

	// Reorder circular loss history oldest-to-newest for ImGui::PlotLines sparkline.
	std::array<float, nrc::kLossHistorySize> orderedLoss{};
	const uint32_t count = std::min(telemetry.lossHistoryCount, static_cast<uint32_t>(nrc::kLossHistorySize));
	float maxLoss = 0.25f;
	if (count > 0u) {
		const uint32_t startIdx = (telemetry.lossHistoryWriteIndex + static_cast<uint32_t>(nrc::kLossHistorySize) - count) % static_cast<uint32_t>(nrc::kLossHistorySize);
		for (uint32_t i = 0u; i < count; ++i) {
			const float v = telemetry.lossHistory[(startIdx + i) % static_cast<uint32_t>(nrc::kLossHistorySize)];
			orderedLoss[i] = v;
			maxLoss = std::max(maxLoss, v * 1.15f);
		}
	}

	char overlayBuf[96]{};
	std::snprintf(overlayBuf, sizeof(overlayBuf), T(TKEY("sparkline_overlay"), "Rel-L2 Loss: %.4f (%.1f%% converged)"),
		telemetry.rollingLoss,
		telemetry.convergencePercent);
	ImGui::PlotLines(
		"##nrc_loss_sparkline",
		orderedLoss.data(),
		static_cast<int>(std::max(1u, count)),
		0,
		overlayBuf,
		0.0f,
		maxLoss,
		ImVec2(-1.0f, 80.0f * Util::GetUIScale()));

	ImGui::Checkbox(T(TKEY("enable_error_heatmap"), "Generate Prediction Error Heatmap"), &settings.EnableErrorHeatmap);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("enable_error_heatmap_tooltip"),
									 "Computes a per-pixel residual error visualization comparing predicted neural radiance against live HDR scene radiance (blue = converged, red = high residual)."));
	}

	static float previewScale = 0.5f;
	ImGui::SliderFloat(T(TKEY("preview_scale"), "Preview Scale"), &previewScale, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);

	BUFFER_VIEWER_NODE_TITLE(engine->GetPredictedRadianceTexture(), T(TKEY("preview_predicted_radiance"), "Predicted Neural Radiance"), previewScale)
	BUFFER_VIEWER_NODE_TITLE(engine->GetErrorHeatmapTexture(), T(TKEY("preview_error_heatmap"), "Prediction Error Heatmap"), previewScale)
}

#undef I18N_KEY_PREFIX
