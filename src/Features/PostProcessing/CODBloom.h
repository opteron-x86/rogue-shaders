#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"

struct CODBloom : public PostProcessFeature
{
	bool outputReady = false;
	virtual inline std::string GetType() const override { return "COD Bloom"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.codbloom.name", "COD Bloom"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.codbloom.description", "Bloom effect used in Call of Duty: Advanced Warfare. Expect HDR linear RGB inputs."); }
	virtual bool WritesToMainTexture() const override { return false; }

	/// Get mip 1 of the accumulated bloom; Composite performs the final upsample.
	TextureInfo GetBloomOutput() const { return outputReady ? TextureInfo{ texBloom->resource.get(), texBloomMipSRVs[1].get() } : TextureInfo{}; }

	/// @brief Film halation drawn this frame (half resolution, pre-exposed linear HDR, already tinted and scaled).
	/// @return Empty when halation is off, the pyramid is too short, or its shader is not ready.
	TextureInfo GetHalationOutput() const { return halationReady && texHalation ? TextureInfo{ texHalation->resource.get(), texHalation->srv.get() } : TextureInfo{}; }

	/// @brief Lens dirt mask SRV, or null when no texture is loaded or DirtIntensity is zero (Composite skips the tap).
	ID3D11ShaderResourceView* GetDirtSRV() const { return settings.DirtIntensity > 0.f && dirtTexture ? dirtTexture->srv.get() : nullptr; }

	/// @brief Horizontal bloom squeeze driven by Cinematic Camera when active, otherwise the user setting.
	/// @return Value in [kMinAnamorphicSqueeze, 1]; 1 is spherical, lower values widen the bloom by 1 / squeeze.
	float GetEffectiveAnamorphicSqueeze() const;

	constexpr static size_t s_BloomMips = 9;
	constexpr static float kMinAnamorphicSqueeze = 0.25f;
	/// Fraction of the above-threshold radiance re-emitted as halation at HalationStrength = 1.
	constexpr static float kHalationEnergyScale = 0.15f;
	/// Folder (under Data/SKSE/Plugins/CommunityShaders and inside the active pack) scanned for lens dirt masks.
	constexpr static std::string_view kLensDirtFolder = "LensDirt";

	struct Settings
	{
		// bloom & lens
		float Threshold = 0.f;         // Scene EV100: 0 EV100 = 0.125 cd/m^2, K = 12.5, before exposure.
		float ThresholdKnee = 0.f;     // Soft-knee width in EV below Threshold; 0 keeps the hard threshold.
		float HighlightRolloff = 0.f;  // Blend a soft shoulder into the bloom source only.
		float UpsampleRadius = 5.f;
		float BlendFactor = .01f;
		std::array<float, s_BloomMips - 1> MipBlendFactor = { 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 0.f };
		// color & shape
		float BloomSaturation = 1.f;
		float3 BloomTint = { 1.f, 1.f, 1.f };
		float AnamorphicSqueeze = 1.f;
		// lens dirt
		std::string DirtTexturePath = "";
		float DirtIntensity = 0.f;
		// film halation
		float HalationStrength = 0.f;
		float HalationSpread = 1.f;
		float3 HalationTint = { 1.f, .22f, .04f };
		float HalationThresholdBias = 0.f;  // EV above the bloom threshold
	} settings;

	struct alignas(16) BloomCB
	{
		// threshold
		float Threshold;
		// upsample
		float UpsampleRadius;
		float UpsampleMult;  // in composite: bloom mult
		float CurrentMipMult;
		// c1
		float ThresholdKneeFraction;  // knee width as a fraction of the threshold, 1 - 2^-ThresholdKnee
		float UpsampleScaleX;         // 1 / anamorphic squeeze
		float HalationStrength;       // HalationStrength * kHalationEnergyScale
		float HalationCenterMip;      // mip-space centre of the halation kernel, [1, 3]
		// c2
		float HalationTint[3];
		float HalationRadius;  // tent radius in source texels for the mip 1-3 taps
		// c3
		float HalationExcess;  // extra threshold as a fraction of the bloom threshold, 2^bias - 1
		float HighlightRolloff;
		float BloomCBPadding[2];
	};
	static_assert(sizeof(BloomCB) == 64);
	static_assert(offsetof(BloomCB, ThresholdKneeFraction) == 16);
	static_assert(offsetof(BloomCB, HalationTint) == 32);
	static_assert(offsetof(BloomCB, HalationExcess) == 48);
	static_assert(offsetof(BloomCB, HighlightRolloff) == 52);
	std::unique_ptr<ConstantBuffer> bloomCB = nullptr;

	winrt::com_ptr<ID3D11SamplerState> colorSampler = nullptr;

	std::unique_ptr<Texture2D> texBloom = nullptr;
	uint mipCount = s_BloomMips;
	std::array<winrt::com_ptr<ID3D11ShaderResourceView>, s_BloomMips> texBloomMipSRVs = { nullptr };
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, s_BloomMips> texBloomMipRTVs = { nullptr };

	/// Half-resolution halation target, allocated the first frame halation is drawn.
	std::unique_ptr<Texture2D> texHalation = nullptr;
	bool halationReady = false;

	/// Lens dirt mask loaded from DirtTexturePath. Loads happen in Draw, keyed by active pack + path, so a
	/// scene blend that reloads settings every frame touches the disk only when the path actually changes.
	struct DirtCacheEntry
	{
		std::shared_ptr<Texture2D> texture;
		std::string errMsg;  // failed loads are cached too, so a bad path is not retried every frame
	};
	constexpr static size_t kMaxDirtCacheEntries = 8;
	std::shared_ptr<Texture2D> dirtTexture = nullptr;
	std::unordered_map<std::string, DirtCacheEntry> dirtCache;
	std::string dirtLoadedKey;
	std::string dirtErrMsg;
	bool dirtReloadRequested = false;
	std::string dirtPathInput;
	std::string dirtLastSyncedPath;
	std::vector<std::string> dirtFileList;
	std::string dirtFileListPackId;
	bool dirtFileListScanned = false;

	/// Last active Cinematic Camera anamorphic squeeze in [kMinAnamorphicSqueeze, 1] (1 = spherical, 0.5 = 2x
	/// horizontal stretch), mirrored from PhysicalCameraState::AnamorphicSqueeze during Draw. Not persisted.
	float cameraAnamorphicSqueeze = 1.f;

	/// Blend state for the upsample-accumulate passes: PS emits the scaled
	/// upsample contribution, ROP adds it to the destination mip multiplied by
	/// CurrentMipMult (SrcBlend = ONE, DestBlend = BLEND_FACTOR).
	winrt::com_ptr<ID3D11BlendState> upsampleBlendState = nullptr;

	winrt::com_ptr<ID3D11PixelShader> thresholdPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> downsamplePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> downsampleFirstMipPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> upsamplePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> compositePS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> halationPS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileRasterShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void Draw(TextureInfo&) override;

private:
	/// @brief Clamps the artistic settings into their UI ranges and replaces non-finite values with defaults.
	void SanitizeSettings();
	/// @brief Reconciles dirtTexture with DirtTexturePath and the active pack; reads the disk only on change.
	void UpdateDirtTexture();
	/// @brief Loads a PNG/BMP/DDS lens dirt mask (enblensmask.png compatible).
	/// @param a_requestedPath Game-relative or pack-relative UTF-8 path.
	/// @param a_errMsg Receives a localized error when loading fails.
	/// @return The texture with an SRV, or null on failure.
	std::shared_ptr<Texture2D> LoadDirtTexture(const std::string& a_requestedPath, std::string& a_errMsg) const;
	/// @brief Rescans the global and active-pack LensDirt folders for the dirt picker.
	void ScanDirtFiles();
	/// @brief Allocates texHalation at mip-1 resolution when missing or resized.
	void EnsureHalationTexture();
	void DrawDirtSettings();
};
