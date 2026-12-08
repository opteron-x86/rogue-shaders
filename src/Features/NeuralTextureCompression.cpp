#include "NeuralTextureCompression.h"

#include <algorithm>
#include <format>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "DX12/DX12Bridge.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "NTC/NTCCodec.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.neural_texture_compression."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	NeuralTextureCompression::Settings,
	Enabled,
	PreferLibNTC,
	PreferDX12Compute,
	EnableTruePBRHook,
	EnableStreamLODHook,
	MaxCacheVramMB,
	SelfTestResolution)

void NeuralTextureCompression::ClampSettings()
{
	settings.MaxCacheVramMB = std::clamp(settings.MaxCacheVramMB, 64u, 4096u);
	if (settings.SelfTestResolution != 256u && settings.SelfTestResolution != 512u && settings.SelfTestResolution != 1024u) {
		settings.SelfTestResolution = 512u;
	}
}

void NeuralTextureCompression::RestoreDefaultSettings()
{
	settings = {};
	ntc::NTCCodec::GetSingleton()->SetMaxCacheVramMB(settings.MaxCacheVramMB);
}

void NeuralTextureCompression::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampSettings();
	ntc::NTCCodec::GetSingleton()->SetMaxCacheVramMB(settings.MaxCacheVramMB);
}

void NeuralTextureCompression::SaveSettings(json& o_json)
{
	o_json = settings;
}

void NeuralTextureCompression::SetupResources()
{
	auto* codec = ntc::NTCCodec::GetSingleton();
	codec->SetMaxCacheVramMB(settings.MaxCacheVramMB);
	codec->Initialize();
}

void NeuralTextureCompression::Prepass()
{
	ntc::NTCCodec::GetSingleton()->OnFrameBegin();
}

void NeuralTextureCompression::Reset()
{
	auto* codec = ntc::NTCCodec::GetSingleton();
	codec->RefreshBackendCapabilities();
	codec->SetMaxCacheVramMB(settings.MaxCacheVramMB);
}

void NeuralTextureCompression::ClearShaderCache()
{
	ntc::NTCCodec::GetSingleton()->ClearShaderCache();
}

void NeuralTextureCompression::DrawSettings()
{
	auto* codec = ntc::NTCCodec::GetSingleton();
	codec->RefreshBackendCapabilities();
	const auto status = codec->GetBackendStatus(settings.PreferLibNTC, settings.PreferDX12Compute);
	const auto telemetry = codec->GetTelemetry();
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;

	ImGui::Checkbox(T(TKEY("enabled"), "Enable Neural Texture Compression"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"),
									 "Enables GPU decoding of compact .rntc neural material archives (and optional LibNTC .ntc archives) with automatic fallback to standard DDS textures."));
	}

	{
		auto disableGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("prefer_libntc"), "Prefer LibNTC (ntc.dll) When Installed"), &settings.PreferLibNTC);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("prefer_libntc_tooltip"),
										 "Uses dynamically loaded NVIDIA LibNTC (ntc.dll / libntc.dll) for .ntc archives when installed. When absent, the built-in GPL-3.0 RNTC GPU decoder handles .rntc archives automatically."));
		}

		ImGui::Checkbox(T(TKEY("prefer_dx12_compute"), "Prefer DX12 SM 6.6 Compute Decoder"), &settings.PreferDX12Compute);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("prefer_dx12_compute_tooltip"),
										 "Runs the half-precision wave-optimized SM 6.6 decoder through DX12Bridge when dxcompiler.dll is installed (use tools/fetch_dxc.py). Falls back seamlessly to D3D11 SM 5.0 compute."));
		}

		ImGui::Checkbox(T(TKEY("enable_truepbr_hook"), "Enable TruePBR .rntc / .ntc Interception"), &settings.EnableTruePBRHook);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("enable_truepbr_hook_tooltip"),
										 "Checks for sibling .rntc or .ntc neural material archives on TruePBR texture sets and decodes them on-load, seamlessly falling back to standard DDS maps when absent."));
		}

		ImGui::Checkbox(T(TKEY("enable_streamlod_hook"), "Enable Dynamic LOD DDC NTC Hook"), &settings.EnableStreamLODHook);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("enable_streamlod_hook_tooltip"),
										 "Allows Dynamic LOD's Derived Data Cache loader to decode neural-compressed terrain and proxy atlases via NTCCodec."));
		}

		int cacheMB = static_cast<int>(settings.MaxCacheVramMB);
		if (ImGui::SliderInt(T(TKEY("max_cache_vram_mb"), "Max Decoded Cache VRAM (MB)"), &cacheMB, 64, 4096, "%d MB", ImGuiSliderFlags_AlwaysClamp)) {
			settings.MaxCacheVramMB = static_cast<uint32_t>(cacheMB);
			codec->SetMaxCacheVramMB(settings.MaxCacheVramMB);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("max_cache_vram_mb_tooltip"),
										 "Maximum GPU memory budget for resident decoded neural textures before least-recently-used materials are evicted."));
		}

		if (Util::Button(T(TKEY("clear_cache"), "Clear Decode Cache"))) {
			codec->ClearCache();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("clear_cache_tooltip"),
										 "Evicts all resident decoded neural textures and resets the missing-archive lookup cache so newly installed .rntc/.ntc packs are picked up immediately."));
		}
	}

	ImGui::SeparatorText(T(TKEY("backend_status"), "Backend Status"));

	if (ImGui::BeginTable("##NTCBackendTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
		ImGui::TableSetupColumn(T(TKEY("col_component"), "Component"), ImGuiTableColumnFlags_WidthFixed, 230.0f * Util::GetUIScale());
		ImGui::TableSetupColumn(T(TKEY("col_status"), "Status"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_active_backend"), "Active Decoder Backend"));
		ImGui::TableNextColumn();
		ImGui::TextColored(status.d3d11DecoderReady || status.libNtcDecodeReady ? palette.SuccessColor : palette.Warning, "%s", status.activeBackendLabel.c_str());

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_libntc_status"), "LibNTC (ntc.dll)"));
		ImGui::TableNextColumn();
		if (status.libNtcDecodeReady) {
			ImGui::TextColored(palette.SuccessColor, T(TKEY("status_libntc_available"), "Available (%s)"), status.libNtcVersion.c_str());
		} else if (status.libNtcLoaded) {
			ImGui::TextColored(palette.Warning, T(TKEY("status_libntc_partial"), "Loaded (missing C-ABI exports) — using built-in RNTC GPU decoder"));
		} else {
			ImGui::TextColored(palette.InfoColor, "%s", T(TKEY("status_libntc_missing"), "Not Installed — using built-in RNTC GPU decoder"));
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_coopvec_status"), "DX12 Cooperative Vectors (SM 6.9+)"));
		ImGui::TableNextColumn();
		if (status.dx12CoopVec) {
			ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("status_coopvec_ready"), "Supported (Decode-on-Sample ready)"));
		} else {
			const std::string smStr = status.maxShaderModel > 0u ? DX12Bridge::FormatShaderModel(status.maxShaderModel) : "5.0";
			ImGui::TextColored(palette.Disable, T(TKEY("status_coopvec_unavailable"), "Unavailable (SM %s GPU — using Decode-on-Load)"), smStr.c_str());
		}

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("label_dxc_status"), "Runtime DXC (SM 6.6 Path)"));
		ImGui::TableNextColumn();
		if (status.dxcAvailable && status.dx12Sm66) {
			ImGui::TextColored(palette.SuccessColor, "%s", T(TKEY("status_dxc_ready"), "Available (SM 6.6 FP16 wave decoder ready)"));
		} else if (!status.dxcAvailable) {
			ImGui::TextColored(palette.Disable, "%s", T(TKEY("status_dxc_missing"), "Not Installed (run tools/fetch_dxc.py to enable SM 6.6)"));
		} else {
			ImGui::TextColored(palette.Disable, "%s", T(TKEY("status_dx12_unavailable"), "DX12 Bridge inactive (using D3D11 SM 5.0)"));
		}

		ImGui::EndTable();
	}

	ImGui::SeparatorText(T(TKEY("live_telemetry"), "Live Telemetry"));

	if (ImGui::BeginTable("##NTCTelemetryTable", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
		ImGui::TableSetupColumn(T(TKEY("col_metric"), "Metric"), ImGuiTableColumnFlags_WidthFixed, 230.0f * Util::GetUIScale());
		ImGui::TableSetupColumn(T(TKEY("col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		constexpr double kBytesPerMB = 1024.0 * 1024.0;
		const double diskSavedMB = static_cast<double>(telemetry.diskBytesSaved) / kBytesPerMB;
		const double vramUsedMB = static_cast<double>(telemetry.cachedVramBytes) / kBytesPerMB;
		const double vramMaxMB = static_cast<double>(telemetry.maxCacheVramBytes) / kBytesPerMB;
		const double vramSavedMB = static_cast<double>(telemetry.vramBytesSaved) / kBytesPerMB;

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_decoded_materials"), "Decoded Materials"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_decoded_materials"), "%llu cached / %llu total (%llu TruePBR binds)"),
			static_cast<unsigned long long>(telemetry.cachedMaterialCount),
			static_cast<unsigned long long>(telemetry.decodedMaterialsTotal),
			static_cast<unsigned long long>(telemetry.truePbrInterceptHits));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_disk_saved"), "Disk Footprint Saved vs BC7"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_disk_saved"), "%.2f MB saved"), diskSavedMB);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_vram_usage"), "Decode Cache VRAM / Saved"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_vram_usage"), "%.2f / %.0f MB resident (%.2f MB saved vs raw)"), vramUsedMB, vramMaxMB, vramSavedMB);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_decode_time"), "GPU Decode Time (Avg / Last)"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_decode_time"), "%.2f ms avg / %.2f ms last"), telemetry.avgDecodeMs, telemetry.lastDecodeMs);

		ImGui::EndTable();
	}
}

void NeuralTextureCompression::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed()) {
		return;
	}

	Util::DebugSection section;
	if (!section) {
		return;
	}

	auto* codec = ntc::NTCCodec::GetSingleton();
	const auto telemetry = codec->GetTelemetry();
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;

	section.Hint(T(TKEY("debug_hint"),
		"Verify live GPU .rntc neural decoding on your graphics card with an in-memory 4-map PBR synthetic test archive (Albedo, Normal, RMAOS, Height) and inspect the decoded outputs below."));

	static constexpr std::array<uint32_t, 3> kResOptions = { 256u, 512u, 1024u };
	int currentResIdx = 1;
	for (int i = 0; i < static_cast<int>(kResOptions.size()); ++i) {
		if (settings.SelfTestResolution == kResOptions[static_cast<size_t>(i)]) {
			currentResIdx = i;
			break;
		}
	}

	const std::array<const char*, 3> resLabels = {
		T(TKEY("res_256"), "256 x 256"),
		T(TKEY("res_512"), "512 x 512"),
		T(TKEY("res_1024"), "1024 x 1024")
	};
	if (ImGui::Combo(T(TKEY("self_test_resolution"), "Self-Test Resolution"), &currentResIdx, resLabels.data(), static_cast<int>(resLabels.size()))) {
		settings.SelfTestResolution = kResOptions[static_cast<size_t>(currentResIdx)];
	}

	if (Util::Button(T(TKEY("run_self_test"), "Run Built-in Synthetic GPU Self-Test"))) {
		codec->RunSyntheticSelfTest(settings.SelfTestResolution, settings.PreferDX12Compute);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("run_self_test_tooltip"),
									 "Generates an in-memory .rntc 4-map PBR material, verifies CRC32 round-trip parsing, dispatches DecodeRNTC on your live GPU, and exposes all 4 decoded maps below."));
	}

	const auto testResult = codec->GetLastSelfTestResult();
	if (testResult.executed) {
		if (testResult.passed) {
			ImGui::TextColored(palette.SuccessColor,
				T(TKEY("self_test_passed"), "Self-Test PASSED (%ux%u, %u maps, %s)"),
				testResult.width,
				testResult.height,
				testResult.mapCount,
				testResult.backendUsed.c_str());
			ImGui::Text(T(TKEY("self_test_timing_ratio"), "GPU Decode: %.2f ms | Archive: %.1f KB vs %.1f KB BC7 (%.2fx smaller, %.2fx vs raw)"),
				testResult.decodeMs,
				static_cast<double>(testResult.archiveBytes) / 1024.0,
				static_cast<double>(testResult.equivalentBc7Bytes) / 1024.0,
				testResult.compressionRatioVsBc7,
				testResult.compressionRatioVsRaw);
		} else {
			ImGui::TextColored(palette.Error,
				T(TKEY("self_test_failed"), "Self-Test FAILED: %s"),
				testResult.errorMessage.c_str());
		}

		if (testResult.passed && testResult.decodedSet) {
			static float previewScale = 0.5f;
			ImGui::SliderFloat(T(TKEY("preview_scale"), "Preview Scale"), &previewScale, 0.1f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);

			const auto& set = *testResult.decodedSet;
			if (const auto* map = set.FindMap(ntc::MapSemantic::Albedo)) {
				BUFFER_VIEWER_NODE_TITLE(map->texture, T(TKEY("preview_albedo"), "Synthetic Decoded Albedo"), previewScale)
			}
			if (const auto* map = set.FindMap(ntc::MapSemantic::Normal)) {
				BUFFER_VIEWER_NODE_TITLE(map->texture, T(TKEY("preview_normal"), "Synthetic Decoded Normal"), previewScale)
			}
			if (const auto* map = set.FindMap(ntc::MapSemantic::RMAOS)) {
				BUFFER_VIEWER_NODE_TITLE(map->texture, T(TKEY("preview_rmaos"), "Synthetic Decoded RMAOS"), previewScale)
			}
			if (const auto* map = set.FindMap(ntc::MapSemantic::Height)) {
				BUFFER_VIEWER_NODE_TITLE(map->texture, T(TKEY("preview_height"), "Synthetic Decoded Height"), previewScale)
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("cache_diagnostics"), "Cache Diagnostics"));
	ImGui::Text(T(TKEY("cache_stats_line"), "Hits: %llu | Misses: %llu | Evictions: %llu | Failures: %llu | Negative Cache: %llu"),
		static_cast<unsigned long long>(telemetry.cacheHits),
		static_cast<unsigned long long>(telemetry.cacheMisses),
		static_cast<unsigned long long>(telemetry.evictionCount),
		static_cast<unsigned long long>(telemetry.decodeFailures),
		static_cast<unsigned long long>(telemetry.negativeCacheEntries));
}

#undef I18N_KEY_PREFIX
