#pragma once

#include "PostProcessFeature.h"

#include "Buffer.h"
#include "Utils/ReadbackEvent.h"

struct HistogramAutoExposure : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Histogram Auto Exposure"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.histogram_auto_exposure.name", "Histogram Auto Exposure"); }
	virtual inline std::string GetDesc() const override
	{
		return T("feature.post_processing.histogram_auto_exposure.description",
			"Auto exposure and eye adaptation method that uses a histogram to calculate average screen brightness. Expects HDR linear RGB inputs.");
	}
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }
	virtual bool IsActive() const override;

	/// Runs pre-upscale at render resolution when Upscaling is loaded.
	virtual bool DrawBeforeUpscaling() const override { return true; }

	/// This feature no longer writes to the main texture.
	/// It only computes the adaptation value which is consumed by the Composite pass.
	virtual bool WritesToMainTexture() const override { return false; }

	struct Settings
	{
		float ExposureCompensation = 0.f;

		// auto exposure
		float2 AdaptationRange = { -2.f, 6.f };  // Scene EV100: L = 2^(EV100 - 3) cd/m^2, K = 12.5.
		float2 AdaptArea = { .6f, .6f };

		float AdaptSpeed = 1.5f;
		bool UseEVAdaptation = false;
		float DarkAdaptSpeed = 0.85f;
		float LightningHoldSeconds = 0.f;

		// metering weights
		float HighlightSuppression = 0.f;
		float HighlightStartEV = 2.f;
		float SkyWeight = 1.f;         // Histogram weight multiplier for sky pixels (0 = ignore sky, 1 = full weight).
		float SunDiscExclusion = 0.f;  // Suppresses sky metering inside the projected sun disc (0 = off, 1 = full exclusion).
		float SunDiscRadius = 3.f;     // Angular radius in degrees around the sun center (smooth outer falloff).

		// purkinje / mesopic-scotopic night vision
		float PurkinjeStartEV = 1.5f;  // Scene EV100 before exposure, same calibration as AdaptationRange.
		float PurkinjeMaxEV = -1.f;    // Scene EV100 before exposure.
		float PurkinjeStrength = 0.f;
		float PurkinjeLocalWeight = 0.75f;     // Blends global dark-adaptation EV100 with per-pixel pre-exposed EV100.
		float ScotopicDesaturation = 0.35f;    // Rod-cone chromatic attenuation in deep scotopic luminance.
		float ScotopicGrainStrength = 0.015f;  // Temporally animated low-light photon/neural grain in rod-dominated shadows.
	} settings;

	static constexpr uint32_t kMeteringFlagHasDepth = 1u << 0;
	static constexpr uint32_t kMeteringFlagReverseZ = 1u << 1;
	static constexpr uint32_t kMeteringFlagEVAdaptation = 1u << 2;
	static constexpr uint32_t kMeteringFlagReset = 1u << 3;

	// buffers
	// Mirrors AutoExposureCB in features/Post Processing/Shaders/PostProcessing/HistogramAutoExposure/common.hlsli.
	struct alignas(16) AutoExposureCB
	{
		float2 AdaptArea;
		float2 AdaptationRange;
		float AdaptLerp;
		float ExposureCompensation;
		float PurkinjeStartEV;
		float PurkinjeMaxEV;
		float PurkinjeStrength;
		float ExposureTarget;  // Metered luminance after exposure, before tone mapping.
		float PurkinjeLocalWeight;
		float ScotopicDesaturation;
		float ScotopicGrainStrength;
		uint32_t AutoExposureFrameCount;
		float SkyWeight;
		float SunExclusionStrength;
		float2 SunNDC;
		float2 InvProjScale;
		float SunInnerCos;
		float SunOuterCos;
		uint32_t MeterWidth;
		uint32_t MeterHeight;
		uint32_t MeteringFlags;
		float DarkAdaptLerp;
		float HighlightSuppression;
		float HighlightStartEV;
	};
	STATIC_ASSERT_ALIGNAS_16(AutoExposureCB);
	static_assert(sizeof(AutoExposureCB) == 112);
	static_assert(offsetof(AutoExposureCB, ExposureTarget) == 36);
	static_assert(offsetof(AutoExposureCB, PurkinjeLocalWeight) == 40);
	static_assert(offsetof(AutoExposureCB, ScotopicDesaturation) == 44);
	static_assert(offsetof(AutoExposureCB, ScotopicGrainStrength) == 48);
	static_assert(offsetof(AutoExposureCB, AutoExposureFrameCount) == 52);
	static_assert(offsetof(AutoExposureCB, SkyWeight) == 56);
	static_assert(offsetof(AutoExposureCB, SunExclusionStrength) == 60);
	static_assert(offsetof(AutoExposureCB, SunNDC) == 64);
	static_assert(offsetof(AutoExposureCB, InvProjScale) == 72);
	static_assert(offsetof(AutoExposureCB, SunInnerCos) == 80);
	static_assert(offsetof(AutoExposureCB, SunOuterCos) == 84);
	static_assert(offsetof(AutoExposureCB, MeterWidth) == 88);
	static_assert(offsetof(AutoExposureCB, MeterHeight) == 92);
	static_assert(offsetof(AutoExposureCB, MeteringFlags) == 96);
	static_assert(offsetof(AutoExposureCB, DarkAdaptLerp) == 100);
	static_assert(offsetof(AutoExposureCB, HighlightSuppression) == 104);
	static_assert(offsetof(AutoExposureCB, HighlightStartEV) == 108);
	std::unique_ptr<ConstantBuffer> autoExposureCB = nullptr;
	std::unique_ptr<StructuredBuffer> histogramSB = nullptr;
	std::unique_ptr<StructuredBuffer> adaptationSB = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> histogramCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> histogramAvgCS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void ResetMeterHistory();
	void CompileComputeShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;
	void DrawCameraExposureReadout();
	void DrawMeterHistory() const;
	void PollMeterReadback(bool histogramActive, bool cameraActive);

	virtual void Draw(TextureInfo&) override;

	/// Element zero is the adapted luminance used by Composite and Effects 11. Element one is the raw meter.
	ID3D11ShaderResourceView* GetAdaptationSRV() const { return adaptationSB && !resetAdaptation ? adaptationSB->SRV() : nullptr; }

	/// Get the constant buffer containing exposure parameters (for Composite pass).
	ID3D11Buffer* GetConstantBuffer() const { return autoExposureCB ? autoExposureCB->CB() : nullptr; }

	// Histogram visualization
	winrt::com_ptr<ID3D11Buffer> histogramStagingBuffer = nullptr;
	winrt::com_ptr<ID3D11Buffer> adaptationStagingBuffer = nullptr;
	std::array<uint32_t, 256> histogramData = {};
	// The raw and adapted EV100 values are paired in one GPU copy.
	std::array<float2, 128> meterHistory = {};
	size_t historyCount = 0;
	size_t historyNext = 0;
	Util::ReadbackEvent histogramCopy;
	Util::ReadbackEvent adaptationCopy;
	bool histogramPending = false;
	bool adaptationPending = false;
	float adaptationValue = 0.f;
	float meteredValue = 0.f;
	float lightningHoldRemaining = 0.f;
	bool resetAdaptation = true;
	bool histogramReadbackRequested = false;
	int64_t histogramReadbackRequestFrame = -1;
	int64_t exposureReadbackRequestFrame = -1;
	int64_t adaptationReadbackFrame = -1;

	struct ExposureParameters
	{
		float2 LuminanceRange;
		float CompensationEV = 0.0f;
		float ExposureAtISO100 = 1.0f;
		float ExposureTarget = 0.18f;
	};
	ExposureParameters GetExposureParameters() const;
	/// Last completed GPU metering result; never waits for the GPU.
	float GetPreExposure();
	std::array<winrt::com_ptr<ID3D11Buffer>, 3> preExposureReadback;
	std::array<Util::ReadbackEvent, 3> preExposureCopy;
	std::array<bool, 3> preExposureReadbackPending{};
	std::array<uint, 3> preExposureReadbackFrames{};
	uint preExposureCompletedFrame = 0;
	float preExposureLuminance = 0.18f;
};
