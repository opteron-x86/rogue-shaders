#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"
#include "Utils/SceneBlend.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct LUT : PostProcessFeature
{
	virtual inline std::string GetType() const override { return "LUT"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.lut.name", "LUT"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.lut.description", "Look-up table application."); }
	virtual inline bool DrawAfterColorGrading() const override { return true; }

	enum class Placement : int
	{
		PostDRT = 0,
		PreDRT = 1
	};

	struct LutResource
	{
		int lutType = -1;  // -1 = null, 0 = 1D luma, 1 = 1D per-channel, 2 = 3D-in-2D, 3 = 3D
		bool isCube = false;
		uint32_t dimX = 0;
		uint32_t dimY = 0;
		uint32_t dimZ = 0;
		float3 domainMin{ 0.f, 0.f, 0.f };
		float3 domainMax{ 1.f, 1.f, 1.f };
		eastl::unique_ptr<Texture2D> tex2D = nullptr;
		eastl::unique_ptr<Texture3D> tex3D = nullptr;
		uint64_t generation = 0;
		std::string errMsg;
	};

	std::string errMsg = "";
	std::string tempPath = "";
	/// User override for 1D LUT interpretation (-1 = auto: per-channel for .cube, luma for images; 0 = luma; 1 = per-channel).
	int lut1DMode = -1;

	struct Settings
	{
		std::string LutPath = "";
		float3 InputMin{ 0.f };
		float3 InputMax{ 1.f };
		float Intensity = 1.f;
		int Placement = static_cast<int>(LUT::Placement::PostDRT);
		SceneBlend SceneLut;
	} settings;

	/// Mirrors ExternalLUTCB in lut.ps.hlsl (b1) and colorgrading.hlsl (b2).
	struct alignas(16) ExternalLUTCB
	{
		float3 DomainMinA{ 0.f, 0.f, 0.f };
		int LutTypeA = -1;
		float3 DomainMaxA{ 1.f, 1.f, 1.f };
		int LutTypeB = -1;
		float3 DomainMinB{ 0.f, 0.f, 0.f };
		float BlendWeight = 0.f;
		float3 DomainMaxB{ 1.f, 1.f, 1.f };
		float Intensity = 0.f;
		int Placement = static_cast<int>(LUT::Placement::PostDRT);
		uint EnableHDR = 0u;
		uint Active = 0u;
		uint Pad = 0u;
	};
	STATIC_ASSERT_ALIGNAS_16(ExternalLUTCB);
	static_assert(sizeof(ExternalLUTCB) == 80, "ExternalLUTCB must match 5-register HLSL cbuffer layout.");

	/// Cache invalidation key consumed by ColorGrading::UpdateConstantsAndLUT().
	struct BakeKey
	{
		bool active = false;
		uint64_t textureGenA = 0;
		uint64_t textureGenB = 0;
		int lutTypeA = -1;
		int lutTypeB = -1;
		std::array<float, 3> domainMinA{ 0.f, 0.f, 0.f };
		std::array<float, 3> domainMaxA{ 1.f, 1.f, 1.f };
		std::array<float, 3> domainMinB{ 0.f, 0.f, 0.f };
		std::array<float, 3> domainMaxB{ 1.f, 1.f, 1.f };
		float blendWeight = 0.f;
		float intensity = 0.f;
		int placement = static_cast<int>(LUT::Placement::PostDRT);

		bool operator==(const BakeKey&) const = default;
	};

	/// Snapshot of active LUT textures and shader constants for ColorGrading baking and standalone fallback.
	struct BakeState
	{
		ExternalLUTCB cb{};
		BakeKey key{};
		ID3D11ShaderResourceView* srv2DA = nullptr;
		ID3D11ShaderResourceView* srv3DA = nullptr;
		ID3D11ShaderResourceView* srv2DB = nullptr;
		ID3D11ShaderResourceView* srv3DB = nullptr;
	};

	eastl::unique_ptr<ConstantBuffer> lutCB = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;
	winrt::com_ptr<ID3D11PixelShader> lutPS = nullptr;

	// Active dual-LUT blend state resolved from SceneLut (or legacy LutPath).
	std::shared_ptr<LutResource> activeSlotA;
	std::shared_ptr<LutResource> activeSlotB;
	std::string activePathA;
	std::string activePathB;
	float activeBlendWeight = 0.f;
	float activeSceneCoverage = 0.f;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileRasterShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	void UpdateTexture();

	virtual void DrawSettings() override;

	/** @brief Clears the base LUT settings and active GPU bindings. */
	void Clear();
	/** @brief Loads a base LUT from a game-relative, absolute, or active-pack-relative path. A failed load keeps the path. */
	void ReadTexture(std::string requestedPath);
	/** @brief Error text for a LUT file that cannot be loaded, or empty when its extension and existence check out. */
	static std::string ValidateLutFile(const std::filesystem::path& resolvedPath);

	/** @brief Wraps a single LUT path as a 100%-weighted SceneBlend state (empty states when path is empty). */
	static SceneBlend MakeSingleSceneLut(const std::string& path);
	/** @brief Extracts the highest-weight LUT path from a SceneBlend, or empty when none is set. */
	static std::string ExtractPrimaryScenePath(const SceneBlend& blend);

	/** @brief Builds the current shader constants, SRVs, and cache key for ColorGrading baking or fallback Draw(). */
	BakeState GetBakeState(bool hdrEnabled) const;

	struct DiscoveredLut
	{
		std::string relativePath;  ///< Relative path suitable for ReadTexture() / ResolveActivePackPath().
		std::string displayName;   ///< Short user-facing label relative to its LUT root folder.
		bool fromActivePack = false;
	};

	/** @brief Rescans CommunityShaders/LUTs and the active preset pack for supported LUT files. */
	void RefreshDiscoveredLuts();
	/** @brief Returns the cached LUT file list, automatically rescanning when the active preset pack changes. */
	const std::vector<DiscoveredLut>& GetDiscoveredLuts();
	/**
	 * @brief Draws the LUT file picker dropdown and Refresh button.
	 * @param currentPath Currently active LUT path to preview and highlight (falls back to tempPath).
	 * @param disabled Disables choosing a LUT from the dropdown when true.
	 * @param disabledTooltip Optional tooltip shown when hovering the disabled dropdown.
	 * @return True when the user picked an entry (tempPath is updated to its relativePath).
	 */
	bool DrawLutPicker(std::string_view currentPath = {}, bool disabled = false, const char* disabledTooltip = nullptr);

	virtual void Draw(TextureInfo&) override;

private:
	struct CacheEntry
	{
		std::string key;
		std::shared_ptr<LutResource> resource;
		uint64_t lastUsed = 0;
	};

	static constexpr size_t kMaxCachedLuts = 8;

	std::vector<CacheEntry> lutCache;
	uint64_t cacheTick = 0;
	uint64_t nextTextureGeneration = 1;

	uint64_t settingsVersion = 0;
	uint64_t resolvedSettingsVersion = UINT64_MAX;
	std::string resolvedPackId;

	/// Backward compatibility for legacy SceneManager.json entries targeting LutPath instead of SceneLut.
	bool useLegacyLutPath = false;
	std::string lastLoadedLutPath;
	nlohmann::json lastLoadedSceneLutStates = nlohmann::json::array();
	std::string lastSyncedPrimaryPath;

	bool lutCatalogScanned = false;
	std::string lutCatalogPackId;
	std::vector<DiscoveredLut> discoveredLuts;
	std::string lutPickerSearch;

	std::shared_ptr<LutResource> LoadLutFromDisk(const std::string& requestedPath);
	std::shared_ptr<LutResource> GetOrLoadLut(const std::string& requestedPath, bool forceReload = false);
	int ResolveEffectiveLutType(const LutResource& res) const;
};
