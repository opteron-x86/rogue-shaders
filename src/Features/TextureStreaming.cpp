#include "TextureStreaming.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <mutex>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "RE/A/ArchiveStream.h"
#include "RE/C/CompressedArchiveStream.h"
#include "RE/L/LooseFileStream.h"
#include "RE/N/NiSourceTexture.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.texture_streaming."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	TextureStreaming::Settings,
	Enabled,
	TargetVRAMUsagePercent,
	MinHeadroomMB,
	EnableDynamicBudgetTrim,
	EnableAsyncRestream,
	MaxUploadMBPerFrame,
	MaxResDefault,
	MaxResLandscape,
	MaxResArchitecture,
	MaxResClutter,
	MaxResFoliage,
	MaxResEffects,
	ProtectNormalMaps,
	ProtectCharactersAndWeapons,
	ProtectUIAndFonts,
	ProtectSkyWaterAndLUTs)

namespace
{
	constexpr std::array<uint32_t, 5> kResolutionCaps = { 512u, 1024u, 2048u, 4096u, 8192u };
	constexpr uint64_t kThreadDdsPathStaleMs = 3000ull;
	constexpr double kBytesPerMB = 1024.0 * 1024.0;
	constexpr double kBytesPerGB = 1024.0 * 1024.0 * 1024.0;

	std::atomic<bool> g_deviceHooksInstalled{ false };
	std::atomic<bool> g_engineHooksInstalled{ false };
	std::mutex g_hookInstallMutex;

	thread_local bool t_inCreateTexture2DHook = false;
	thread_local bool t_inCreateSRVHook = false;
	thread_local const RE::BSResource::Stream* t_lastObservedStream = nullptr;
	thread_local std::string t_lastDdsPath;
	thread_local uint64_t t_lastDdsPathTickMs = 0u;

	struct ScopedBoolGuard
	{
		bool& flag;
		bool previous;

		explicit ScopedBoolGuard(bool& a_flag) noexcept :
			flag(a_flag), previous(a_flag)
		{
			flag = true;
		}
		~ScopedBoolGuard() noexcept { flag = previous; }

		ScopedBoolGuard(const ScopedBoolGuard&) = delete;
		ScopedBoolGuard& operator=(const ScopedBoolGuard&) = delete;
	};

	struct ScopedStyleColor
	{
		ScopedStyleColor(ImGuiCol a_idx, const ImVec4& a_col) { ImGui::PushStyleColor(a_idx, a_col); }
		~ScopedStyleColor() { ImGui::PopStyleColor(); }

		ScopedStyleColor(const ScopedStyleColor&) = delete;
		ScopedStyleColor& operator=(const ScopedStyleColor&) = delete;
	};

	uint32_t SanitizeResolutionCap(uint32_t a_value, uint32_t a_fallback) noexcept
	{
		for (const uint32_t option : kResolutionCaps) {
			if (a_value == option) {
				return option;
			}
		}
		return a_fallback;
	}

	bool EndsWithDdsInsensitive(std::string_view a_text) noexcept
	{
		if (a_text.size() < 4u) {
			return false;
		}
		const auto suffix = a_text.substr(a_text.size() - 4u);
		return _strnicmp(suffix.data(), ".dds", 4u) == 0;
	}

	void CaptureStreamDdsPath(const RE::BSResource::Stream* a_stream, bool a_forceRefresh)
	{
		if (a_stream == nullptr || texture_streaming::ScopedInternalCallGuard::IsActive()) {
			return;
		}
		if (!a_forceRefresh && a_stream == t_lastObservedStream) {
			return;
		}
		t_lastObservedStream = a_stream;

		RE::BSFixedString name;
		if (a_stream->DoGetName(name) && name.c_str() != nullptr && name.c_str()[0] != '\0') {
			const std::string_view sv(name.c_str());
			if (EndsWithDdsInsensitive(sv)) {
				t_lastDdsPath = texture_streaming::NormalizeResourcePath(sv);
				t_lastDdsPathTickMs = GetTickCount64();
			}
		}
	}

	std::string_view PeekThreadDdsPath() noexcept
	{
		if (t_lastDdsPath.empty()) {
			return {};
		}
		const uint64_t nowMs = GetTickCount64();
		if ((nowMs - t_lastDdsPathTickMs) > kThreadDdsPathStaleMs) {
			t_lastDdsPath.clear();
			return {};
		}
		return t_lastDdsPath;
	}

	void ClearThreadDdsPath() noexcept
	{
		t_lastDdsPath.clear();
		t_lastDdsPathTickMs = 0u;
	}

	template <int StreamKind>
	struct BSResourceStream_DoOpen
	{
		static RE::BSResource::ErrorCode thunk(RE::BSResource::Stream* a_this)
		{
			const auto result = func(a_this);
			if (result == RE::BSResource::ErrorCode::kNone) {
				CaptureStreamDdsPath(a_this, true);
			}
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <int StreamKind>
	struct BSResourceStream_DoRead
	{
		static RE::BSResource::ErrorCode thunk(const RE::BSResource::Stream* a_this, void* a_buffer, std::uint64_t a_toRead, std::uint64_t& a_read)
		{
			CaptureStreamDdsPath(a_this, false);
			return func(a_this, a_buffer, a_toRead, a_read);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct NiSourceTexture_Dtor
	{
		// MSVC x64 scalar deleting destructor takes (this, flags) and returns this.
		static void* thunk(RE::NiSourceTexture* a_this, std::uint32_t a_flags)
		{
			if (auto* instance = TextureStreaming::GetSingleton()) {
				instance->GetStreamWorker().OnNiSourceTextureDestroyed(a_this);
			}
			return func(a_this, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void EraseStalePendingIfNonTrimmed(TextureStreaming* a_instance, HRESULT a_hr, ID3D11Texture2D** a_outTexture)
	{
		if (SUCCEEDED(a_hr) && a_outTexture != nullptr && *a_outTexture != nullptr &&
			a_instance != nullptr && a_instance->GetStreamWorker().HasTrimmedPendingRecords()) {
			a_instance->GetStreamWorker().ErasePendingCreatedTexture(*a_outTexture);
		}
	}

	struct ID3D11Device_CreateTexture2D
	{
		static HRESULT STDMETHODCALLTYPE thunk(
			ID3D11Device* a_this,
			const D3D11_TEXTURE2D_DESC* a_desc,
			const D3D11_SUBRESOURCE_DATA* a_initialData,
			ID3D11Texture2D** a_outTexture)
		{
			auto* instance = TextureStreaming::GetSingleton();
			if (instance == nullptr ||
				!instance->IsActive() ||
				!instance->GetBudgetManager().IsEnabledFast() ||
				a_desc == nullptr ||
				a_initialData == nullptr ||
				a_outTexture == nullptr ||
				t_inCreateTexture2DHook ||
				texture_streaming::ScopedInternalCallGuard::IsActive()) {
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			ScopedBoolGuard reentrancyGuard(t_inCreateTexture2DHook);

			const std::string_view normPath = PeekThreadDdsPath();
			texture_streaming::TextureCategory category = texture_streaming::TextureCategory::Other;
			bool pinned = false;
			const uint32_t skip = instance->GetBudgetManager().ComputeLoadTimeMipSkip(*a_desc, a_initialData, normPath, category, pinned);

			if (pinned) {
				if (texture_streaming::IsBlockCompressedFormat(a_desc->Format) && (a_desc->Width >= 1024u || a_desc->Height >= 1024u)) {
					instance->GetStreamWorker().RecordLoadTimePinned();
					ClearThreadDdsPath();
				}
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			if (skip == 0u) {
				const HRESULT hr = func(a_this, a_desc, a_initialData, a_outTexture);
				if (SUCCEEDED(hr) && *a_outTexture != nullptr &&
					texture_streaming::IsDescEligibleForStreaming(*a_desc, true, a_initialData)) {
					const uint32_t origMips = texture_streaming::ComputeEffectiveMipLevels(a_desc->Width, a_desc->Height, a_desc->MipLevels);
					const uint64_t origBytes = texture_streaming::EstimateTexture2DBytes(a_desc->Width, a_desc->Height, origMips, a_desc->Format);
					texture_streaming::CreatedTextureRecord rec{};
					rec.normalizedPath = std::string(normPath);
					rec.category = category;
					rec.pinned = false;
					rec.originalWidth = a_desc->Width;
					rec.originalHeight = a_desc->Height;
					rec.originalMipLevels = origMips;
					rec.actualWidth = a_desc->Width;
					rec.actualHeight = a_desc->Height;
					rec.actualMipLevels = origMips;
					rec.mipSkip = 0u;
					rec.textureFormat = a_desc->Format;
					rec.originalBytes = origBytes;
					rec.actualBytes = origBytes;
					rec.savedBytes = 0u;
					instance->GetStreamWorker().RecordCreatedTexture(*a_outTexture, rec);
					ClearThreadDdsPath();
				} else {
					EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				}
				return hr;
			}

			const uint32_t origMips = texture_streaming::ComputeEffectiveMipLevels(a_desc->Width, a_desc->Height, a_desc->MipLevels);
			D3D11_TEXTURE2D_DESC trimmedDesc = *a_desc;
			trimmedDesc.Width = a_desc->Width >> skip;
			trimmedDesc.Height = a_desc->Height >> skip;
			trimmedDesc.MipLevels = origMips - skip;

			HRESULT hr = func(a_this, &trimmedDesc, a_initialData + skip, a_outTexture);
			if (FAILED(hr) || *a_outTexture == nullptr) {
				// Fail-safe fallback: never break texture loading if the driver rejects the shifted descriptor.
				hr = func(a_this, a_desc, a_initialData, a_outTexture);
				EraseStalePendingIfNonTrimmed(instance, hr, a_outTexture);
				return hr;
			}

			const uint64_t origBytes = texture_streaming::EstimateTexture2DBytes(a_desc->Width, a_desc->Height, origMips, a_desc->Format);
			const uint64_t actualBytes = texture_streaming::EstimateTexture2DBytes(trimmedDesc.Width, trimmedDesc.Height, trimmedDesc.MipLevels, trimmedDesc.Format);

			texture_streaming::CreatedTextureRecord rec{};
			rec.normalizedPath = std::string(normPath);
			rec.category = category;
			rec.pinned = false;
			rec.originalWidth = a_desc->Width;
			rec.originalHeight = a_desc->Height;
			rec.originalMipLevels = origMips;
			rec.actualWidth = trimmedDesc.Width;
			rec.actualHeight = trimmedDesc.Height;
			rec.actualMipLevels = trimmedDesc.MipLevels;
			rec.mipSkip = skip;
			rec.textureFormat = a_desc->Format;
			rec.originalBytes = origBytes;
			rec.actualBytes = actualBytes;
			rec.savedBytes = (origBytes > actualBytes) ? (origBytes - actualBytes) : 0u;

			instance->GetStreamWorker().RecordCreatedTexture(*a_outTexture, rec);
			ClearThreadDdsPath();
			return hr;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct ID3D11Device_CreateShaderResourceView
	{
		static HRESULT STDMETHODCALLTYPE thunk(
			ID3D11Device* a_this,
			ID3D11Resource* a_resource,
			const D3D11_SHADER_RESOURCE_VIEW_DESC* a_desc,
			ID3D11ShaderResourceView** a_outSRV)
		{
			auto* instance = TextureStreaming::GetSingleton();
			if (instance == nullptr ||
				a_resource == nullptr ||
				a_desc == nullptr ||
				a_desc->ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D ||
				t_inCreateSRVHook ||
				texture_streaming::ScopedInternalCallGuard::IsActive()) {
				return func(a_this, a_resource, a_desc, a_outSRV);
			}

			uint32_t cachedMips = 0u;
			if (!instance->GetStreamWorker().TryGetTrimmedMipLevels(a_resource, cachedMips) || cachedMips == 0u) {
				return func(a_this, a_resource, a_desc, a_outSRV);
			}

			ScopedBoolGuard reentrancyGuard(t_inCreateSRVHook);

			if (a_desc->Texture2D.MipLevels != static_cast<UINT>(-1)) {
				// Verify live resource mip count via pure-CPU GetDesc() so address reuse (ABA) can never clamp an untrimmed texture.
				winrt::com_ptr<ID3D11Texture2D> liveTex;
				if (SUCCEEDED(a_resource->QueryInterface(liveTex.put())) && liveTex) {
					D3D11_TEXTURE2D_DESC liveDesc{};
					liveTex->GetDesc(&liveDesc);
					const uint32_t liveMips = liveDesc.MipLevels;
					if (liveMips > 0u) {
						const bool needsClamp = (a_desc->Texture2D.MostDetailedMip >= liveMips) ||
						                        (a_desc->Texture2D.MipLevels > (liveMips - a_desc->Texture2D.MostDetailedMip));
						if (needsClamp) {
							D3D11_SHADER_RESOURCE_VIEW_DESC clamped = *a_desc;
							clamped.Texture2D.MostDetailedMip = std::min(clamped.Texture2D.MostDetailedMip, liveMips - 1u);
							const UINT remaining = liveMips - clamped.Texture2D.MostDetailedMip;
							clamped.Texture2D.MipLevels = std::min(clamped.Texture2D.MipLevels, remaining);
							return func(a_this, a_resource, &clamped, a_outSRV);
						}
					}
				}
			}

			return func(a_this, a_resource, a_desc, a_outSRV);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	const char* LocalizedPressureLabel(texture_streaming::PressureState a_state)
	{
		switch (a_state) {
		case texture_streaming::PressureState::Recovery:
			return T(TKEY("pressure_recovery"), "Recovery (Streaming Mip 0)");
		case texture_streaming::PressureState::Normal:
			return T(TKEY("pressure_normal"), "Normal");
		case texture_streaming::PressureState::High:
			return T(TKEY("pressure_high"), "High (Trimming Loads)");
		case texture_streaming::PressureState::Critical:
			return T(TKEY("pressure_critical"), "Critical (Trim + LRU Demote)");
		default:
			return T(TKEY("pressure_unknown"), "Unknown");
		}
	}

	const char* LocalizedActionLabel(texture_streaming::StreamAction a_action)
	{
		switch (a_action) {
		case texture_streaming::StreamAction::LoadTrim:
			return T(TKEY("action_trim"), "TRIM");
		case texture_streaming::StreamAction::Promote:
			return T(TKEY("action_promote"), "PROMOTE");
		case texture_streaming::StreamAction::Demote:
			return T(TKEY("action_demote"), "DEMOTE");
		default:
			return T(TKEY("action_unknown"), "OTHER");
		}
	}

	bool DrawResolutionCapCombo(const char* a_label, uint32_t& a_value)
	{
		int currentIdx = 3;  // Default 4096
		for (int i = 0; i < static_cast<int>(kResolutionCaps.size()); ++i) {
			if (a_value == kResolutionCaps[static_cast<size_t>(i)]) {
				currentIdx = i;
				break;
			}
		}

		const std::array<const char*, 5> labels = {
			T(TKEY("cap_512"), "512 x 512"),
			T(TKEY("cap_1024"), "1024 x 1024"),
			T(TKEY("cap_2048"), "2048 x 2048"),
			T(TKEY("cap_4096"), "4096 x 4096"),
			T(TKEY("cap_8192"), "8192 x 8192 (Uncapped)")
		};

		if (ImGui::Combo(a_label, &currentIdx, labels.data(), static_cast<int>(labels.size()))) {
			a_value = kResolutionCaps[static_cast<size_t>(currentIdx)];
			return true;
		}
		return false;
	}
}  // namespace

TextureStreaming::TextureStreaming()
{
	if (s_instance == nullptr) {
		s_instance = this;
	}
	SyncBudgetConfig();
}

TextureStreaming::~TextureStreaming()
{
	Shutdown(true);
	if (s_instance == this) {
		s_instance = nullptr;
	}
}

TextureStreaming* TextureStreaming::GetSingleton()
{
	if (s_instance != nullptr) {
		return s_instance;
	}
	static TextureStreaming fallbackInstance;
	return &fallbackInstance;
}

bool TextureStreaming::AreDeviceHooksInstalled() noexcept
{
	return g_deviceHooksInstalled.load(std::memory_order_acquire);
}

bool TextureStreaming::AreEngineHooksInstalled() noexcept
{
	return g_engineHooksInstalled.load(std::memory_order_acquire);
}

void TextureStreaming::InstallEngineHooks()
{
	std::scoped_lock lock(g_hookInstallMutex);
	if (g_engineHooksInstalled.load(std::memory_order_acquire)) {
		return;
	}

	logger::info("[TextureStreaming] Installing BSResource stream path and NiSourceTexture lifetime hooks");
	stl::write_vfunc<0x01, BSResourceStream_DoOpen<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);
	stl::write_vfunc<0x06, BSResourceStream_DoRead<0>>(RE::VTABLE_BSResource____LooseFileStream[0]);

	stl::write_vfunc<0x01, BSResourceStream_DoOpen<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);
	stl::write_vfunc<0x06, BSResourceStream_DoRead<1>>(RE::VTABLE_BSResource__ArchiveStream[0]);

	stl::write_vfunc<0x01, BSResourceStream_DoOpen<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);
	stl::write_vfunc<0x06, BSResourceStream_DoRead<2>>(RE::VTABLE_BSResource__CompressedArchiveStream[0]);

	stl::write_vfunc<0x00, NiSourceTexture_Dtor>(RE::VTABLE_NiSourceTexture[0]);
	g_engineHooksInstalled.store(true, std::memory_order_release);
}

void TextureStreaming::InstallDeviceHooks(ID3D11Device* a_device)
{
	if (a_device == nullptr) {
		return;
	}

	InstallEngineHooks();

	std::scoped_lock lock(g_hookInstallMutex);
	if (g_deviceHooksInstalled.load(std::memory_order_acquire)) {
		return;
	}

	logger::info("[TextureStreaming] Installing ID3D11Device CreateTexture2D and CreateShaderResourceView vtable hooks");
	// ID3D11DeviceVtbl: 5 = CreateTexture2D, 7 = CreateShaderResourceView.
	stl::detour_vfunc<5, ID3D11Device_CreateTexture2D>(a_device);
	stl::detour_vfunc<7, ID3D11Device_CreateShaderResourceView>(a_device);
	g_deviceHooksInstalled.store(true, std::memory_order_release);

	if (auto* instance = GetSingleton()) {
		instance->GetBudgetManager().Initialize(a_device);
	}
}

void TextureStreaming::ClampSettings()
{
	settings.TargetVRAMUsagePercent = std::isfinite(settings.TargetVRAMUsagePercent) ?
	                                      std::clamp(settings.TargetVRAMUsagePercent, 50.0f, 95.0f) :
	                                      80.0f;
	settings.MinHeadroomMB = std::clamp(settings.MinHeadroomMB, 256u, 8192u);
	settings.MaxUploadMBPerFrame = std::clamp(settings.MaxUploadMBPerFrame, 2u, 64u);

	settings.MaxResDefault = SanitizeResolutionCap(settings.MaxResDefault, 4096u);
	settings.MaxResLandscape = SanitizeResolutionCap(settings.MaxResLandscape, 4096u);
	settings.MaxResArchitecture = SanitizeResolutionCap(settings.MaxResArchitecture, 4096u);
	settings.MaxResClutter = SanitizeResolutionCap(settings.MaxResClutter, 2048u);
	settings.MaxResFoliage = SanitizeResolutionCap(settings.MaxResFoliage, 2048u);
	settings.MaxResEffects = SanitizeResolutionCap(settings.MaxResEffects, 2048u);
}

void TextureStreaming::SyncBudgetConfig()
{
	texture_streaming::BudgetConfig cfg{};
	cfg.enabled = loaded && settings.Enabled;
	cfg.targetVramUsagePercent = settings.TargetVRAMUsagePercent;
	cfg.minHeadroomMB = settings.MinHeadroomMB;
	cfg.enableDynamicBudgetTrim = settings.EnableDynamicBudgetTrim;
	cfg.enableAsyncRestream = settings.EnableAsyncRestream;
	cfg.maxUploadMBPerFrame = settings.MaxUploadMBPerFrame;

	cfg.maxResDefault = settings.MaxResDefault;
	cfg.maxResLandscape = settings.MaxResLandscape;
	cfg.maxResArchitecture = settings.MaxResArchitecture;
	cfg.maxResClutter = settings.MaxResClutter;
	cfg.maxResFoliage = settings.MaxResFoliage;
	cfg.maxResEffects = settings.MaxResEffects;

	cfg.protectNormalMaps = settings.ProtectNormalMaps;
	cfg.protectCharactersAndWeapons = settings.ProtectCharactersAndWeapons;
	cfg.protectUIAndFonts = settings.ProtectUIAndFonts;
	cfg.protectSkyWaterAndLUTs = settings.ProtectSkyWaterAndLUTs;

	budgetManager_.UpdateConfig(cfg);
}

void TextureStreaming::Load()
{
	InstallEngineHooks();
	SyncBudgetConfig();
}

void TextureStreaming::SetupResources()
{
	SyncBudgetConfig();
	if (auto* device = globals::d3d::device) {
		InstallDeviceHooks(device);
		budgetManager_.Initialize(device);
		streamWorker_.Initialize(device, &budgetManager_);
	}
}

void TextureStreaming::Prepass()
{
	if (!loaded) {
		return;
	}
	const auto vram = budgetManager_.PollVramInfo(true);
	streamWorker_.ProcessFrame(vram);
}

void TextureStreaming::Reset()
{
	SyncBudgetConfig();
	if (auto* device = globals::d3d::device) {
		budgetManager_.Initialize(device);
	}
}

void TextureStreaming::GameReset()
{
	streamWorker_.OnGameReset();
}

void TextureStreaming::Shutdown(bool a_fromDestructor)
{
	const bool detachForExit = a_fromDestructor || globals::game::quitGame.load(std::memory_order_acquire);
	texture_streaming::BudgetConfig disabled{};
	disabled.enabled = false;
	budgetManager_.UpdateConfig(disabled);
	streamWorker_.Shutdown(detachForExit);
	budgetManager_.Shutdown(detachForExit);
}

void TextureStreaming::RestoreDefaultSettings()
{
	settings = {};
	ClampSettings();
	SyncBudgetConfig();
}

void TextureStreaming::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampSettings();
	SyncBudgetConfig();
}

void TextureStreaming::SaveSettings(json& o_json)
{
	o_json = settings;
}

void TextureStreaming::DrawSettings()
{
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const auto vram = budgetManager_.GetCachedVramSnapshot();
	const auto telemetry = streamWorker_.GetTelemetry();

	bool changed = false;

	if (ImGui::Checkbox(T(TKEY("enabled"), "Enable Texture Streaming"), &settings.Enabled)) {
		changed = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"),
									 "Dynamically trims high-resolution BCn mip chains when GPU VRAM approaches your target threshold and streams Mip 0 back asynchronously as headroom recovers."));
	}

	// Compact live VRAM summary bar
	if (vram.valid && vram.budgetBytes > 0u) {
		const double usedGB = static_cast<double>(vram.currentUsageBytes) / kBytesPerGB;
		const double budgetGB = static_cast<double>(vram.budgetBytes) / kBytesPerGB;
		const double savedMB = static_cast<double>(telemetry.loadTimeBytesSaved) / kBytesPerMB;
		const float fraction = std::clamp(vram.usagePercent / 100.0f, 0.0f, 1.0f);

		ImVec4 barColor = palette.SuccessColor;
		if (vram.pressure == texture_streaming::PressureState::Critical) {
			barColor = palette.Error;
		} else if (vram.pressure == texture_streaming::PressureState::High) {
			barColor = palette.Warning;
		}

		ImGui::TextColored(barColor,
			T(TKEY("vram_summary_line"), "Local VRAM: %.2f / %.2f GB (%.1f%%) | %s | Load Trim Saved: %.1f MB"),
			usedGB,
			budgetGB,
			vram.usagePercent,
			LocalizedPressureLabel(vram.pressure),
			savedMB);

		{
			ScopedStyleColor barStyle(ImGuiCol_PlotHistogram, barColor);
			ImGui::ProgressBar(fraction, ImVec2(-FLT_MIN, 0.0f), "");
		}
	}

	{
		auto disableGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SeparatorText(T(TKEY("section_vram_budget"), "VRAM Budget & Async Streaming"));

		if (ImGui::SliderFloat(T(TKEY("target_vram_percent"), "Target VRAM Usage (%)"), &settings.TargetVRAMUsagePercent, 50.0f, 95.0f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("target_vram_percent_tooltip"),
										 "GPU local VRAM usage percentage at which load-time mip trimming activates. Mip 0 recovery begins below Target - 5%, and cold LRU demotion activates above Target + 3%."));
		}

		int headroomMB = static_cast<int>(settings.MinHeadroomMB);
		if (ImGui::SliderInt(T(TKEY("min_headroom_mb"), "Minimum VRAM Headroom (MB)"), &headroomMB, 256, 8192, "%d MB", ImGuiSliderFlags_AlwaysClamp)) {
			settings.MinHeadroomMB = static_cast<uint32_t>(headroomMB);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("min_headroom_mb_tooltip"),
										 "Minimum free VRAM reserve kept available for render targets, frame generation, and DX12 buffers before trimming engages."));
		}

		if (ImGui::Checkbox(T(TKEY("dynamic_budget_trim"), "Dynamic Load-Time Budget Trimming"), &settings.EnableDynamicBudgetTrim)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("dynamic_budget_trim_tooltip"),
										 "Drops top BCn mip levels at CreateTexture2D load time when VRAM exceeds target pressure, cutting 4K->2K memory by 75% with zero frame hitch."));
		}

		if (ImGui::Checkbox(T(TKEY("async_restream"), "Async Background Mip 0 Re-Streaming & LRU Demotion"), &settings.EnableAsyncRestream)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("async_restream_tooltip"),
										 "Streams full-resolution Mip 0 back from disk/BSA on a background thread when VRAM recovers or you approach trimmed objects, and LRU-demotes cold 4K/8K textures during spikes."));
		}

		int uploadMB = static_cast<int>(settings.MaxUploadMBPerFrame);
		if (ImGui::SliderInt(T(TKEY("max_upload_mb"), "Async Upload Budget (MB / Frame)"), &uploadMB, 2, 64, "%d MB", ImGuiSliderFlags_AlwaysClamp)) {
			settings.MaxUploadMBPerFrame = static_cast<uint32_t>(uploadMB);
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("max_upload_mb_tooltip"),
										 "Maximum GPU texture upload budget per frame for background Mip 0 promotions and demotions to prevent frame-time spikes."));
		}

		ImGui::SeparatorText(T(TKEY("section_category_caps"), "Per-Category Resolution Caps"));

		if (DrawResolutionCapCombo(T(TKEY("cap_default"), "Default / Other Cap"), settings.MaxResDefault)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_landscape"), "Landscape & Terrain Cap"), settings.MaxResLandscape)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_architecture"), "Architecture & Dungeons Cap"), settings.MaxResArchitecture)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_clutter"), "Clutter & Props Cap"), settings.MaxResClutter)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_foliage"), "Foliage & Flora Cap"), settings.MaxResFoliage)) {
			changed = true;
		}
		if (DrawResolutionCapCombo(T(TKEY("cap_effects"), "Effects & Decals Cap"), settings.MaxResEffects)) {
			changed = true;
		}

		ImGui::SeparatorText(T(TKEY("section_protection_pins"), "Strict Protection Pinning"));

		if (ImGui::Checkbox(T(TKEY("protect_normals"), "Protect Normal Maps (_n.dds / _msn.dds)"), &settings.ProtectNormalMaps)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_normals_tooltip"),
										 "Prevents normal maps from being trimmed or demoted, preserving crisp surface lighting and specular micro-detail."));
		}

		if (ImGui::Checkbox(T(TKEY("protect_characters"), "Protect Characters, Skin, Face, Hair, Eyes & Weapons"), &settings.ProtectCharactersAndWeapons)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_characters_tooltip"),
										 "Strictly pins character skin, FaceGen, eyes, hair, brows, beards, warpaint, scars, 1st-person hands, and weapon textures at native resolution."));
		}

		if (ImGui::Checkbox(T(TKEY("protect_ui"), "Protect UI, HUD & Fonts"), &settings.ProtectUIAndFonts)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_ui_tooltip"),
										 "Strictly pins interface, HUD, menu, loading screen, and font textures so text and icons stay razor-sharp."));
		}

		if (ImGui::Checkbox(T(TKEY("protect_sky_water_luts"), "Protect Sky, Water, Cubemaps & LUTs"), &settings.ProtectSkyWaterAndLUTs)) {
			changed = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T(TKEY("protect_sky_water_luts_tooltip"),
										 "Strictly pins sky domes, water maps, reflection cubemaps, and color-grading LUTs."));
		}
	}

	if (changed) {
		ClampSettings();
		SyncBudgetConfig();
	}
}

void TextureStreaming::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed()) {
		return;
	}

	Util::DebugSection section;
	if (!section) {
		return;
	}

	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const auto vram = budgetManager_.GetCachedVramSnapshot();
	const auto telemetry = streamWorker_.GetTelemetry();
	const float labelColWidth = 240.0f * Util::GetUIScale();

	section.Hint(T(TKEY("debug_hint"),
		"Inspect live DXGI VRAM budget pressure, D3D11 hook state, resident vs. trimmed texture counts, async mip worker queues, and recent streaming operations."));

	// Live VRAM progress bar
	if (vram.valid && vram.budgetBytes > 0u) {
		const double usedGB = static_cast<double>(vram.currentUsageBytes) / kBytesPerGB;
		const double budgetGB = static_cast<double>(vram.budgetBytes) / kBytesPerGB;
		const double headroomMB = static_cast<double>(vram.headroomBytes) / kBytesPerMB;
		const float fraction = std::clamp(vram.usagePercent / 100.0f, 0.0f, 1.0f);

		ImVec4 barColor = palette.SuccessColor;
		if (vram.pressure == texture_streaming::PressureState::Critical) {
			barColor = palette.Error;
		} else if (vram.pressure == texture_streaming::PressureState::High) {
			barColor = palette.Warning;
		}

		ImGui::TextColored(barColor,
			T(TKEY("debug_vram_detail"), "VRAM: %.2f / %.2f GB (%.1f%%) | Headroom: %.0f MB | Regime: %s"),
			usedGB,
			budgetGB,
			vram.usagePercent,
			headroomMB,
			LocalizedPressureLabel(vram.pressure));

		{
			ScopedStyleColor barStyle(ImGuiCol_PlotHistogram, barColor);
			ImGui::ProgressBar(fraction, ImVec2(-FLT_MIN, 0.0f), "");
		}
	} else {
		ImGui::TextColored(palette.Warning, "%s", T(TKEY("debug_vram_unavailable"), "DXGI VRAM telemetry unavailable (adapter not initialized)."));
	}

	if (ImGui::BeginTable("##TextureStreamingTelemetry", 2, ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
		ImGui::TableSetupColumn(T(TKEY("col_metric"), "Metric"), ImGuiTableColumnFlags_WidthFixed, labelColWidth);
		ImGui::TableSetupColumn(T(TKEY("col_value"), "Value"), ImGuiTableColumnFlags_WidthStretch);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_hook_status"), "Hook Status"));
		ImGui::TableNextColumn();
		const bool hooksReady = AreDeviceHooksInstalled() && AreEngineHooksInstalled();
		ImGui::TextColored(hooksReady ? palette.SuccessColor : palette.Warning,
			T(TKEY("value_hook_status"), "D3D11 VTable: %s | BSResource/NiSourceTexture: %s"),
			AreDeviceHooksInstalled() ? T(TKEY("status_active"), "Active") : T(TKEY("status_inactive"), "Inactive"),
			AreEngineHooksInstalled() ? T(TKEY("status_active"), "Active") : T(TKEY("status_inactive"), "Inactive"));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_vram_saved"), "Estimated VRAM Saved"));
		ImGui::TableNextColumn();
		const double loadSavedMB = static_cast<double>(telemetry.loadTimeBytesSaved) / kBytesPerMB;
		const double runtimeSavedMB = static_cast<double>(-telemetry.runtimeNetBytesDelta) / kBytesPerMB;
		const double trackedActiveMB = static_cast<double>(telemetry.activeTrackedBytes) / kBytesPerMB;
		const double trackedOrigMB = static_cast<double>(telemetry.activeOriginalBytes) / kBytesPerMB;
		ImGui::Text(T(TKEY("value_vram_saved"), "%.2f MB load-trimmed | %.2f MB runtime net | Tracked: %.1f / %.1f MB"),
			loadSavedMB,
			runtimeSavedMB,
			trackedActiveMB,
			trackedOrigMB);

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_texture_counts"), "Tracked Textures"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_texture_counts"), "%llu total (%llu resident / %llu trimmed / %llu pinned)"),
			static_cast<unsigned long long>(telemetry.totalTracked),
			static_cast<unsigned long long>(telemetry.residentCount),
			static_cast<unsigned long long>(telemetry.trimmedCount),
			static_cast<unsigned long long>(telemetry.pinnedTrackedCount));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_load_counts"), "Load-Time Decisions"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_load_counts"), "%llu trimmed | %llu pinned"),
			static_cast<unsigned long long>(telemetry.loadTimeTrimmedTotal),
			static_cast<unsigned long long>(telemetry.loadTimePinnedTotal));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_async_queues"), "Async Worker Queues"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_async_queues"), "Queued: %llu | Ready Swaps: %llu | Deferred Release Ring: %llu"),
			static_cast<unsigned long long>(telemetry.asyncQueueDepth),
			static_cast<unsigned long long>(telemetry.readySwapDepth),
			static_cast<unsigned long long>(telemetry.deferredReleaseCount));

		ImGui::TableNextRow();
		ImGui::TableNextColumn();
		ImGui::TextUnformatted(T(TKEY("metric_stream_counters"), "Runtime Stream Counters"));
		ImGui::TableNextColumn();
		ImGui::Text(T(TKEY("value_stream_counters"), "Promoted: %llu | Demoted: %llu | Failed DDS Reads: %llu"),
			static_cast<unsigned long long>(telemetry.promotedCount),
			static_cast<unsigned long long>(telemetry.demotedCount),
			static_cast<unsigned long long>(telemetry.failedLoadsCount));

		ImGui::EndTable();
	}

	if (Util::Button(T(TKEY("btn_manual_demote"), "Run Cold 4K/8K Demote Sweep"))) {
		streamWorker_.RequestManualDemoteSweep();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T(TKEY("btn_manual_demote_tooltip"),
									 "Queues a single-pass LRU demotion of the coldest eligible 4K/8K non-pinned tracked textures on the next frame."));
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("btn_clear_log"), "Clear Stream Log"))) {
		streamWorker_.ClearEventLog();
	}

	ImGui::SeparatorText(T(TKEY("section_recent_log"), "Recent Stream Activity"));

	if (telemetry.recentEvents.empty()) {
		ImGui::TextDisabled("%s", T(TKEY("recent_log_empty"), "No trim, promote, or demote events recorded yet."));
	} else if (ImGui::BeginTable("##TextureStreamingLog", 4, ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
		const float uiScale = Util::GetUIScale();
		ImGui::TableSetupColumn(T(TKEY("col_action"), "Action"), ImGuiTableColumnFlags_WidthFixed, 85.0f * uiScale);
		ImGui::TableSetupColumn(T(TKEY("col_resolution"), "Transition"), ImGuiTableColumnFlags_WidthFixed, 175.0f * uiScale);
		ImGui::TableSetupColumn(T(TKEY("col_delta"), "Delta"), ImGuiTableColumnFlags_WidthFixed, 95.0f * uiScale);
		ImGui::TableSetupColumn(T(TKEY("col_path"), "Texture Path"), ImGuiTableColumnFlags_WidthStretch);
		ImGui::TableHeadersRow();

		for (const auto& ev : telemetry.recentEvents) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImVec4 actionColor = palette.InfoColor;
			if (ev.action == texture_streaming::StreamAction::Promote) {
				actionColor = palette.SuccessColor;
			} else if (ev.action == texture_streaming::StreamAction::Demote) {
				actionColor = palette.Warning;
			}
			ImGui::TextColored(actionColor, "%s", LocalizedActionLabel(ev.action));

			ImGui::TableNextColumn();
			ImGui::Text(T(TKEY("log_res_transition"), "%ux%u -> %ux%u"), ev.oldWidth, ev.oldHeight, ev.newWidth, ev.newHeight);

			ImGui::TableNextColumn();
			const double deltaMB = static_cast<double>(ev.deltaBytes) / kBytesPerMB;
			ImGui::Text(T(TKEY("log_delta_mb"), "%+.2f MB"), deltaMB);

			ImGui::TableNextColumn();
			ImGui::TextUnformatted(ev.path.c_str());
		}

		ImGui::EndTable();
	}
}

#undef I18N_KEY_PREFIX
