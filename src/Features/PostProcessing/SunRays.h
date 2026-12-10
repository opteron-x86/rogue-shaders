#pragma once

#include "Buffer.h"
#include "PostProcessFeature.h"

/**
 * @brief Native screen-space sun and moon light shafts for the Post Processing pipeline.
 *
 * Extracts an occluded half-resolution sky disc around the active celestial body (Sun,
 * Masser, or Secunda), applies a 3-pass radial blur ping-pong, and composites the
 * resulting shafts additively onto the linear HDR scene buffer in pre-exposed units.
 */
struct SunRays : public PostProcessFeature
{
	/** @brief Returns the internal feature identifier used for settings serialization. */
	virtual inline std::string GetType() const override { return "Sun Rays"; }
	/** @brief Returns the localized user-facing feature name. */
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.sun_rays.name", "Sun Rays"); }
	/** @brief Returns the localized feature description. */
	virtual inline std::string GetDesc() const override
	{
		return T("feature.post_processing.sun_rays.description",
			"Screen-space sun and moon light shafts occluded by scene depth and clouds, composited in linear HDR.");
	}
	/** @brief Disables sun rays while the main or loading menu is active. */
	virtual bool DisableInMainLoadingMenu() const override { return true; }
	/** @brief Writes the composited linear HDR output back into the main pipeline chain. */
	virtual bool WritesToMainTexture() const override { return true; }

	static constexpr uint32_t kFlagReverseZ = 1u << 0;
	static constexpr uint32_t kFlagHasCloudOcclusion = 1u << 1;
	static constexpr uint32_t kFlagHasVolumetricClouds = 1u << 2;
	static constexpr uint32_t kFlagWeightedSteps = 1u << 3;
	static constexpr uint32_t kFlagUseNoise = 1u << 4;

	static constexpr int kMinQuality = 0;
	static constexpr int kMaxQuality = 2;
	static constexpr int kMinRayStyle = 0;
	static constexpr int kMaxRayStyle = 4;

	enum class LightSource : uint8_t
	{
		None = 0,
		Sun,
		Masser,
		Secunda
	};

	enum class SkipReason : uint8_t
	{
		None = 0,
		Interior,
		Menu,
		NoSky,
		Disabled,
		NoLight,
		ZeroIntensity,
		Offscreen,
		NoDepth
	};

	struct Settings
	{
		bool EnableSun = true;
		bool EnableMoon = true;
		float SunIntensity = 1.0f;
		float MoonIntensity = 0.5f;
		float SkyColorMix = 0.25f;
		float Density = 1.0f;
		float Falloff = 1.0f;
		int Quality = 1;   // 0 = Low, 1 = Medium, 2 = High
		int RayStyle = 0;  // 0..4 radial blur stretch presets
		bool UseLinearMath = true;
	} settings;

	/** @brief Mirrors cbuffer SunRaysCB in PostProcessing/SunRays/sunrays.ps.hlsl. */
	struct alignas(16) SunRaysCB
	{
		// c0..c3: inverse view-projection matrix (row-major, camera-relative world space)
		Matrix CameraViewProjInverse{};

		// c4
		float2 LightUV{};
		float2 UVScale{};

		// c5
		float2 UVMax{};
		float BlurFactor = 0.0f;
		uint32_t StepCount = 0u;

		// c6
		float3 LightDirection{};
		float LightBillboardTan = 0.0f;

		// c7
		float3 RaysColor{};  // linear Rec.709 ray radiance
		float MaskBrightness = 0.0f;

		// c8
		float MaskExponent = 32.0f;
		float RadialFalloff = 1.0f;
		float InvScreenWidth = 0.0f;
		float CompositeStepScale = 6.0f;

		// c9
		float2 DepthUVScale{ 1.0f, 1.0f };
		float2 VolCloudUVScale{ 1.0f, 1.0f };

		// c10
		uint32_t Flags = 0u;
		uint32_t pad[3]{};
	};
	static_assert(sizeof(SunRaysCB) == 176 && (sizeof(SunRaysCB) % 16) == 0, "SunRaysCB must be 16-byte aligned and match HLSL layout");
	static_assert(offsetof(SunRaysCB, LightUV) == 64);
	static_assert(offsetof(SunRaysCB, UVMax) == 80);
	static_assert(offsetof(SunRaysCB, LightDirection) == 96);
	static_assert(offsetof(SunRaysCB, RaysColor) == 112);
	static_assert(offsetof(SunRaysCB, MaskExponent) == 128);
	static_assert(offsetof(SunRaysCB, DepthUVScale) == 144);
	static_assert(offsetof(SunRaysCB, Flags) == 160);

	std::unique_ptr<ConstantBuffer> sunRaysCB = nullptr;
	std::unique_ptr<Texture2D> texA = nullptr;
	std::unique_ptr<Texture2D> texB = nullptr;
	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;

	winrt::com_ptr<ID3D11PixelShader> maskPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> blurPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> compositePS = nullptr;

	/** @brief Allocates GPU buffers, sampler, and starts asynchronous shader compilation. */
	virtual void SetupResources() override;
	/** @brief Releases compiled pixel shaders and queues a fresh async compilation. */
	virtual void ClearShaderCache() override;
	/** @brief Queues async pixel shader compilation for the mask, blur, and composite passes. */
	void CompileRasterShaders();

	/** @brief Resets all settings to their defaults. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Deserializes and sanitizes settings from JSON. */
	virtual void LoadSettings(json& o_json) override;
	/** @brief Serializes current settings to JSON. */
	virtual void SaveSettings(json& o_json) override;

	/** @brief Draws the user-facing Sun Rays ImGui settings panel. */
	virtual void DrawSettings() override;
	/** @brief Opts Sun Rays into the Post Processing Debug section tab. */
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws live celestial readout and the half-res shafts buffer viewer. */
	virtual void DrawDebugSection() override;

	/** @brief Executes mask, radial blur, and additive HDR composite into inout_tex. */
	virtual void Draw(TextureInfo& inout_tex) override;

private:
	struct CelestialLight
	{
		LightSource source = LightSource::None;
		float3 color{};
		RE::NiPoint3 direction{};
		float billboardTan = 0.0f;
		float baseMaskExponent = 32.0f;
		float visibility = 0.0f;
	};

	struct DebugState
	{
		LightSource source = LightSource::None;
		SkipReason skipReason = SkipReason::None;
		float2 lightUV{};
		float3 raysColor{};
		float visibility = 0.0f;
		bool hasScreenUV = false;
		bool active = false;
	} debugState;

	/** @brief Clamps settings to safe ranges and replaces non-finite floats with defaults. */
	void SanitizeSettings();
	/** @brief Allocates or resizes the half-resolution R16F ping-pong textures. */
	bool EnsureHalfResTextures(uint32_t a_width, uint32_t a_height);
	/** @brief Selects the active sun or SkySync moon light for the current frame. */
	bool SelectLight(RE::Sky* a_sky, CelestialLight& a_outLight) const;
	/** @brief Computes the linear Rec.709 ray radiance color from the active light and horizon sky. */
	float3 ComputeRaysColor(const CelestialLight& a_light, float a_lightPeak, const float3& a_skyColor) const;
};
