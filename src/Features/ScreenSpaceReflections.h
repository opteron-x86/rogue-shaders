#pragma once

#include "Buffer.h"
#include "Utils/AsyncShaderSet.h"

/**
 * ScreenSpaceReflections: lightweight hierarchical Hi-Z screen-space specular
 * ray-march with GGX importance sampling and built-in joint bilateral / temporal
 * denoising. Shares CS's core HiZPyramid (closest depth in .g) and runs
 * standalone with low GPU and VRAM overhead.
 */
struct ScreenSpaceReflections : Feature
{
	ScreenSpaceReflections();
	~ScreenSpaceReflections();

	FeatureOverride::Slot GetOverrideSlot() const override { return FeatureOverride::Slot::SSR; }
	virtual inline std::string GetName() override { return "Screen Space Reflections"; }
	virtual std::string GetDisplayName() override { return T("feature.screen_space_reflections.name", "Screen Space Reflections"); }
	virtual inline std::string GetShortName() override { return "ScreenSpaceReflections"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		std::string desc = T(
			"feature.screen_space_reflections.description",
			"Lightweight hierarchical screen-space specular reflections. Reuses the shared Hi-Z depth pyramid for fast ray marching, uses GGX importance sampling for glossy and rough surfaces, and stabilizes output with a built-in bilateral temporal denoiser.");

		return std::make_pair(
			desc,
			std::vector<std::string>{
				T("feature.screen_space_reflections.key_feature_1", "Shared Hi-Z hierarchical ray marching"),
				T("feature.screen_space_reflections.key_feature_2", "GGX importance sampling with roughness gating"),
				T("feature.screen_space_reflections.key_feature_3", "Dynamic cubemap fallback for off-screen rays"),
				T("feature.screen_space_reflections.key_feature_4", "Built-in lightweight temporal and bilateral denoising") });
	}

	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileComputeShaders();
	bool ShadersOK() const;

	void DrawSSR();
	void UpdateSB(bool a_spatialOnly = false);

	ID3D11ShaderResourceView* GetOutputTexture();

	//////////////////////////////////////////////////////////////////////////////////

	/// The native menu requests a history reset on the render thread.
	std::atomic<bool> queuedEnabledChange{ false };

	struct Settings
	{
		bool Enabled = false;
		bool HalfRes = true;

		float SpecularMult = 1.0f;
		float MaxTraceRoughness = 0.45f;
		uint SpecMaxSteps = 64;
		float SpecThickness = 5.0f;
		float NormalBias = 0.2f;
		float BRDFBias = 0.1f;
		float OcclusionStrength = 1.0f;

		bool UseDynamicCubemapsAsFallback = true;
		float SpecCubemapMult = 1.0f;

		bool EnableHybridRTFallback = true;
		float HybridRTMaxRoughness = 0.40f;
		float HybridRTMaxDistance = 2048.0f;
		bool UseUniversalDenoiser = false;

		float TemporalBlend = 0.85f;
		float SpatialBlurRadius = 1.0f;

		float E11AmountScale = 1.0f;
	} settings;
	/** @brief The settings as the user left them; settings holds them with the Effects 11 overlay applied. */
	Settings userSettings;

	/** @brief The values an active Effects 11 preset drives: [EFFECT] EnableReflection and [REFLECTION]. */
	struct ReflectionOverlay
	{
		bool active = false;
		bool enabled = false;
		float specularMult = 1.0f;
		bool operator==(const ReflectionOverlay&) const = default;
	};
	ReflectionOverlay appliedOverlay;

	/** @brief The overlay the active preset asks for now; inactive when Effects 11 does not drive SSR. */
	ReflectionOverlay GetExternalOverlay() const;
	/** @brief Reapplies the user's settings when the preset's overlay has changed since the last load. */
	void RefreshExternalOverlay();

	struct alignas(16) SSRCB
	{
		float2 TexDim;
		float2 RcpTexDim;
		float2 FrameDim;
		float2 RcpFrameDim;

		DirectX::XMUINT2 HiZTexDim;
		uint FrameIndex;
		uint ResetHistory;

		uint SpecMaxSteps;
		uint SpecMaxMips;
		float SpecThickness;
		float NormalBias;

		float BRDFBias;
		float OcclusionStrength;
		uint SpecUseDynamicCubemap;
		float SpecCubemapMult;

		float MaxTraceRoughness;
		float TemporalBlend;
		float SpatialBlurRadius;
		uint HalfRes;
	};
	STATIC_ASSERT_ALIGNAS_16(SSRCB);
	eastl::unique_ptr<ConstantBuffer> ssrCB;

	struct alignas(16) SharedData
	{
		uint Enabled;
		float SpecularMult;
		float SpecCubemapMult;
		uint pad0;
	};
	STATIC_ASSERT_ALIGNAS_16(SharedData);

	SharedData GetCommonBufferData();

	/** @brief Half-resolution linear scene colour pyramid that hits sample at a footprint matched to the reflection lobe. */
	eastl::unique_ptr<Texture2D> texColorPyramid = nullptr;
	static constexpr uint kColorPyramidMips = 5;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kColorPyramidMips> colorPyramidUAVs = { nullptr };

	/** @brief Raw ray-march output (half-res when HalfRes is enabled, otherwise full-res). */
	eastl::unique_ptr<Texture2D> texRawTrace = nullptr;
	/** @brief Ping-pong full-resolution denoised specular history (RGB radiance, A availability). */
	std::array<eastl::unique_ptr<Texture2D>, 2> texHistory = { nullptr, nullptr };
	/** @brief Ping-pong full-resolution linear view-Z history for temporal disocclusion checks. */
	std::array<eastl::unique_ptr<Texture2D>, 2> texPrevDepth = { nullptr, nullptr };
	uint32_t historyIdx = 0;

	uint32_t fullWidth = 0;
	uint32_t fullHeight = 0;

	winrt::com_ptr<ID3D11SamplerState> linearClampSampler = nullptr;
	winrt::com_ptr<ID3D11SamplerState> pointClampSampler = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> prefilterColorCompute = nullptr;
	struct TraceShaders
	{
		winrt::com_ptr<ID3D11ComputeShader> trace;
		winrt::com_ptr<ID3D11ComputeShader> hybridTrace;
		winrt::com_ptr<ID3D11ComputeShader> denoise;
	};
	std::array<TraceShaders, 2> traceShaders;  // Full and half resolution, indexed by HalfRes.
	Util::AsyncShaderSet pendingShaders;

	bool resetHistory = true;
	uint lastDrawnFrame = 0;
	// True only after the current DrawSSR invocation has produced a denoised output.
	bool outputReady = false;

private:
	enum class HybridStatus
	{
		Inactive,
		Disabled,
		Unsupported,
		NoDXC,
		Compiling,
		ShaderFailure,
		InteropFailure,
		NoTLAS,
		SubmissionFailure,
		Active
	};
	struct HybridResources;
	std::unique_ptr<HybridResources> hybrid;
	HybridStatus hybridStatus = HybridStatus::Inactive;
	bool hybridWasActive = false;
	bool universalWasActive = false;
	bool universalFailed = false;
	bool hybridShadersRequested = false;

	bool PrepareHybrid(std::array<ID3D11UnorderedAccessView*, 4>& a_outputs);
	void DispatchHybrid(uint32_t a_width, uint32_t a_height);
	void ReleaseHybrid();
	void SetupTraceTexture(uint32_t a_fullW, uint32_t a_fullH, bool a_halfRes);
	void SetupWorkingTextures(uint32_t a_fullW, uint32_t a_fullH);
	void ReleaseWorkingTextures();
};
