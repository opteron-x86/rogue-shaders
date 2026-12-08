#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "Feature.h"
#include "Features/TextureStreaming/MipStreamWorker.h"
#include "Features/TextureStreaming/TextureBudgetManager.h"

struct ID3D11Device;

/**
 * @brief Beta CORE feature providing hybrid runtime GPU texture mip-streaming and dynamic VRAM budget management.
 *
 * Combines a re-entrancy-guarded ID3D11Device::CreateTexture2D / CreateShaderResourceView vtable hook with
 * live IDXGIAdapter3::QueryVideoMemoryInfo budget polling and an asynchronous background DDS mip re-streamer.
 * Enforces strict protection pinning for UI/HUD/fonts, character skin/face/hair/eyes, weapons/1st-person,
 * cubemaps/sky/water/LUTs, and optional normal maps while cutting 4K/8K texture VRAM pressure on demand and
 * streaming Mip 0 back in asynchronously using a 3-frame deferred-release COM swap ring.
 */
struct TextureStreaming : Feature
{
public:
	TextureStreaming();
	~TextureStreaming();

	/** @brief Returns the active TextureStreaming feature instance (or a fallback instance before registration). */
	static TextureStreaming* GetSingleton();

	/**
	 * @brief Installs idempotent D3D11 device vtable hooks (CreateTexture2D + CreateShaderResourceView) and engine stream hooks.
	 *
	 * Safe to invoke early from Hooks.cpp right after InitD3D as well as from SetupResources() as a fallback.
	 * @param a_device The D3D11 device created by Skyrim's renderer.
	 */
	static void InstallDeviceHooks(ID3D11Device* a_device);

	virtual inline std::string GetName() override { return "Texture Streaming"; }
	virtual std::string GetDisplayName() override { return T("feature.texture_streaming.name", "Texture Streaming"); }
	virtual inline std::string GetShortName() override { return "TextureStreaming"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }

	/** @brief Returns a localized description and capability list for the feature summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.texture_streaming.description",
				"Manages GPU VRAM pressure dynamically using hybrid load-time BCn mip trimming, per-category resolution caps, and asynchronous background Mip 0 re-streaming with strict visual protection for UI, characters, weapons, and LUTs."),
			{ T("feature.texture_streaming.key_feature_1", "Live IDXGIAdapter3 VRAM budget monitoring with configurable target usage threshold and headroom reserve"),
				T("feature.texture_streaming.key_feature_2", "Zero-hitch load-time BCn mip-chain trimming saving 75% (4K->2K) to 93.75% (8K->2K) VRAM under pressure"),
				T("feature.texture_streaming.key_feature_3", "Strict protection pinning for UI, fonts, character skin/face/hair/eyes, weapons, cubemaps, sky/water, LUTs, and normal maps"),
				T("feature.texture_streaming.key_feature_4", "Background async DDS Mip 0 re-streaming and cold 4K/8K LRU demotion with 3-frame deferred COM retirement"),
				T("feature.texture_streaming.key_feature_5", "Per-category maximum resolution caps and live VRAM / streaming activity telemetry in Debug") }
		};
	}

	/** @brief Installs BSResource stream path capture and NiSourceTexture lifetime hooks during SKSE Load. */
	virtual void Load() override;
	/** @brief Ensures D3D11 device hooks are installed, initializes DXGI VRAM polling, and starts the async mip worker. */
	virtual void SetupResources() override;
	/** @brief Polls live VRAM, advances deferred COM retirement, applies ready async swaps, and schedules streaming work. */
	virtual void Prepass() override;
	/** @brief Refreshes DXGI adapter bindings and synchronizes budget settings. */
	virtual void Reset() override;
	/** @brief Clears transient async job queues and proximity timestamps on save load or new game. */
	virtual void GameReset() override;

	/** @brief Draws VRAM budget status, threshold controls, per-category resolution caps, and protection pin toggles. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws live VRAM diagnostics, tracked texture counts, async worker telemetry, and recent streaming log. */
	virtual void DrawDebugSection() override;

	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	/**
	 * @brief Stops background streaming cleanly and disables interception immediately.
	 * @param a_fromDestructor When true, avoids joining the worker thread under the Windows loader lock.
	 */
	void Shutdown(bool a_fromDestructor = false);

	/** @brief Returns true when TextureStreaming is loaded and enabled by the user. */
	bool IsActive() const noexcept { return loaded && settings.Enabled; }

	/** @brief Returns the live VRAM budget manager instance. */
	texture_streaming::TextureBudgetManager& GetBudgetManager() noexcept { return budgetManager_; }

	/** @brief Returns the async mip streaming worker instance. */
	texture_streaming::MipStreamWorker& GetStreamWorker() noexcept { return streamWorker_; }

	/** @brief Returns true once CreateTexture2D / CreateShaderResourceView vtable hooks are active. */
	static bool AreDeviceHooksInstalled() noexcept;

	/** @brief Returns true once BSResource stream and NiSourceTexture lifetime hooks are active. */
	static bool AreEngineHooksInstalled() noexcept;

	struct Settings
	{
		bool Enabled = true;
		float TargetVRAMUsagePercent = 80.0f;
		uint32_t MinHeadroomMB = 2560u;
		bool EnableDynamicBudgetTrim = true;
		bool EnableAsyncRestream = true;
		uint32_t MaxUploadMBPerFrame = 16u;

		uint32_t MaxResDefault = 4096u;
		uint32_t MaxResLandscape = 4096u;
		uint32_t MaxResArchitecture = 4096u;
		uint32_t MaxResClutter = 2048u;
		uint32_t MaxResFoliage = 2048u;
		uint32_t MaxResEffects = 2048u;

		bool ProtectNormalMaps = true;
		bool ProtectCharactersAndWeapons = true;
		bool ProtectUIAndFonts = true;
		bool ProtectSkyWaterAndLUTs = true;
	} settings;

private:
	void ClampSettings();
	void SyncBudgetConfig();
	static void InstallEngineHooks();

	static inline TextureStreaming* s_instance = nullptr;

	texture_streaming::TextureBudgetManager budgetManager_{};
	texture_streaming::MipStreamWorker streamWorker_{};
};
