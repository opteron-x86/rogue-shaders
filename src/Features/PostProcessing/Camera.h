#pragma once

#include "Buffer.h"
#include "PostProcessFeature.h"

struct Camera : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Camera"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.camera.name", "Camera"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.camera.description", "Lens distortion, chromatic aberration, peripheral softness, luma RCAS sharpening, silver-halide film grain, and perceptual dithering."); }
	virtual inline bool DrawAfterColorGrading() const override { return true; }

	struct Settings
	{
		float LensDistortion = 0.12f;
		float LensFOV = 90.0f;
		float3 ChromaticAberration = { -1.6f, -0.8f, 0.0f };
		float AberrationFalloff = 3.5f;
		float BlurRadius = 25.0f;
		float BlurStrength = 1.0f;
		float BlurFalloff = 10.0f;
		float GrainIntensity = 0.08f;
		float GrainSize = 1.25f;
		float GrainColor = 0.15f;
		bool EnableDithering = true;
		bool SharpenEnabled = false;
		float SharpenStrength = 0.5f;
		float SharpenDepthFade = 0.0f;
		bool EnableLensRaindrops = false;
		float RaindropStrength = 0.5f;
		float RaindropSpeed = 1.0f;
	} settings;

	// Mirrors cbuffer CameraCB in features/Post Processing/Shaders/PostProcessing/Camera/camera.hlsli.
	struct alignas(16) CameraCB
	{
		float4 Screen;
		float4 Lens;
		float4 Aberration;
		float4 Softness;     // xyz: disk radius/strength/falloff, w: HDR active flag (1.0 = HDR10 Rec.2020, 0.0 = SDR Rec.709)
		float4 Grain;        // x: size, y: dye-cloud color correlation, z: intensity, w: HDR paper white nits
		float4 Sharpen;      // x: RCAS weight [0..1], y: depth fade [0..1], z: dither step (1/255 SDR, 1/1023 HDR10), w: fused border active
		float4 BorderColor;  // xyz: border color, w: depth threshold
		float4 BorderScale;  // xyzw: top, bottom, left, right
		float4 Raindrops;    // x: effective raindrop strength [0..1], y: animation time (s), z: condensation haze [0..1], w: camera pitch sin [-1..1]
	};
	static_assert(sizeof(CameraCB) == 144 && (sizeof(CameraCB) % 16) == 0, "CameraCB must be 16-byte aligned");

	eastl::unique_ptr<ConstantBuffer> cameraCB = nullptr;

	winrt::com_ptr<ID3D11PixelShader> cameraPS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> finishPS = nullptr;

	winrt::com_ptr<ID3D11SamplerState> colorSampler = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileRasterShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;

private:
	float smoothedRainWetness = 0.0f;
	float raindropTime = 0.0f;
	unsigned lastRainFrame = ~0u;
};
