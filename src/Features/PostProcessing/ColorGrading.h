#pragma once
#include "LUT.h"
#include "OpenDRT.h"
#include "PostProcessFeature.h"

#include "Buffer.h"

struct ColorGrading : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Color Grading and Tone Mapping"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.color_grading.name", "Color Grading and Tone Mapping"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.color_grading.description", "Color grading operations and multiple tone mapping options."); }
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	template <size_t N, typename T>
	constexpr auto make_array(T value) -> std::array<T, N>
	{
		std::array<T, N> a{};
		for (auto& x : a)
			x = value;
		return a;
	}

	const std::string outputPath = "SKSE\\Plugins\\CommunityShaders\\PostProcessing\\ColorGrading";

	struct Settings
	{
		bool skipLDR = false;
		bool skipLUT = false;

		// ASC CDL
		float4 slope = { 1.f, 1.f, 1.f, 0.f };
		float4 power = { 1.f, 1.f, 1.f, 0.f };
		float4 cdlOffset = { 0.f, 0.f, 0.f, 0.f };

		// Lift Gamma Gain
		float4 lift = { 0.f, 0.f, 0.f, 0.f };
		float4 gamma = { 0.f, 0.f, 0.f, 0.f };
		float4 gain = { 1.f, 1.f, 1.f, 1.f };

		// Input/Output Gamma
		float4 inOutGamma = { 1.f, 1.f, 1.f, 1.f };

		// OKLCH
		float4 oklchSaturation = { 1.f, 1.f, 0.f, 0.f };
		std::array<float4, 7> oklchColorMixer = {
			float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
			float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f }, float4{ 0.f, 1.f, 0.f, 0.f },
			float4{ 0.f, 1.f, 0.f, 0.f }
		};

		// Contrast
		float4 contrast = { 1.f, 1.f, 1.f, 0.f };
		float4 pivot = { 0.18f, 0.18f, 0.18f, 0.f };

		// Exposure/Temperature/Tint
		float4 exposureTemperatureTint = { 1.f, 65.f, 0.f, 0.f };

		// Shadows/Midtones/Highlights
		float4 shadowsGain = { 1.f, 1.f, 1.f, 0.f };
		float4 midtonesGain = { 1.f, 1.f, 1.f, 0.f };
		float4 highlightsGain = { 1.f, 1.f, 1.f, 0.f };
		float4 shadowsHighlightsRange = { 0.f, 0.3f, 0.55f, 1.f };

		// SMH color offsets
		float4 shadowsOffset = { 0.f, 0.f, 0.f, 0.f };
		float4 midtonesOffset = { 0.f, 0.f, 0.f, 0.f };
		float4 highlightsOffset = { 0.f, 0.f, 0.f, 0.f };

		// Skin-tone protection qualifier (OKLCH): pulls graded hue/relative chroma back toward the
		// pre-grade value for colours inside the skin hue/chroma/lightness window.
		float skinProtection = 0.f;     ///< 0 = off, 1 = skin keeps its pre-grade hue and relative chroma.
		float skinHueCenter = 42.f;     ///< OKLCH hue of the protected skin line, degrees.
		float skinHueWidth = 25.f;      ///< Half-width of the cosine hue falloff, degrees.
		float skinChromaLimit = 0.25f;  ///< Upper relative chroma (C / L) still treated as skin.

		bool useOpenDrt = false;
		std::string currentTonemapper = "GT7";
		std::array<float4, 2> tonemapParams = { float4{ 1.f, 1e-4f, 0.f, 0.f }, float4{ 0.f, 0.f, 0.f, 0.f } };
		float3 gameCinematicBlend = { 0.f, 0.f, 0.f };
		float gameFadeBlend = 1.0f;
		float gameTintBlend = 0.f;
		bool useLog = true;
		uint logType = 0;
		bool invertLog = true;
		bool enableTonemap = true;
		/// When HDR Display is on and the selected tonemapper is SDR-only, expand via Pumbo AutoHDR.
		bool enableAutoHDR = true;
		int processColorSpace = 5;

		OpenDRTSettings odrtConfig;
	} settings;

	// Color-space indices are the only inputs to the five D65-adapted transforms.
	std::array<int, 5> transformSpaces{ -1, -1, -1, -1, -1 };
	// Computed matrices (not serialized)
	std::array<float3, 3> inputToWorkingMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> workingToTonemapMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> tonemapToOutputMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> workingToXYZMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };
	std::array<float3, 3> xyzToWorkingMatrix = { float3{ 1.0f, 0.0f, 0.0f }, float3{ 0.0f, 1.0f, 0.0f }, float3{ 0.0f, 0.0f, 1.0f } };

	int tonemapperType = 10;

	enum class LogType : uint32_t
	{
		ACEScct = 1 << 0,
		ARRIlogC4 = 1 << 1,
		SonySLog3 = 1 << 2,
		Invert = 1 << 3
	};

	struct alignas(16) ColorCB
	{
		float4 asccdl[3];
		float4 liftgammagain[3];  // lift，gamma，gain
		float4 inOutGamma;        // .z = input gamma, .w = output gamma
		float4 oklchSaturation;
		float4 oklchColorMixer[7];
		float4 contrast;
		float4 pivot;
		float4 exposureTemperatureTint;
		float4 shadows;
		float4 midtones;
		float4 highlights;
		float4 shadowsHighlightsRange;  // shadowBegin, shadowEnd, highlightBegin, highlightEnd

		float4 tonemapParams[2];
		float4 inputToWorking[3];    // sRGB → working color space
		float4 workingToTonemap[3];  // working → tonemapper native space
		float4 tonemapToOutput[3];   // tonemapper native → output space

		float4 workingToXYZ[3];  // working → CIE XYZ (for white balance)
		float4 xyzToWorking[3];  // CIE XYZ → working (for white balance)

		float4 workingWhitePoint;  // .xy = native white chromaticity of working space

		float4 shadowsOffset;  // SMH color offsets
		float4 midtonesOffset;
		float4 highlightsOffset;

		// game value
		float4 cinematic;  // saturation, brightness, contrast
		float4 fade;       // color
		float4 tint;       // color

		float4 skinProtectionParams;  // .x = strength, .y = hue centre (rad), .z = hue half-width (rad), .w = relative chroma limit

		uint logType;
		uint skipLDR;
		uint skipLUT;
		uint enableTonemap;
		uint enableColorSpaceTransform;
		uint enableHDR;           // HDR display is enabled (auto-set from HDR feature)
		float hdrPeakNits;        // Maximum display brightness in nits for HDR
		float hdrPaperWhiteNits;  // Reference white brightness in nits for HDR

		OpenDRTSettings odrtConfig;
	};
	STATIC_ASSERT_ALIGNAS_16(ColorCB);
	static_assert(offsetof(ColorCB, skinProtectionParams) % 16 == 0, "ColorCB::skinProtectionParams must start a 16-byte register.");
	static_assert(offsetof(ColorCB, logType) % 16 == 0, "ColorCB::logType must start a 16-byte register.");
	std::unique_ptr<ConstantBuffer> colorCB = nullptr;
	std::unique_ptr<ConstantBuffer> externalLutCB = nullptr;

	std::unique_ptr<Texture3D> texLUT = nullptr;

	static constexpr int LUTDim = 64;

	bool recompileFlag = true;
	bool saveImagesFlag = false;
	winrt::com_ptr<ID3D11VertexShader> colorgradingVS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> colorgradingPS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> lutgenCS = nullptr;

	winrt::com_ptr<ID3D11SamplerState> linearSampler = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	/** @brief Drop in-memory PS/CS and recompile for the current tonemapper; keeps disk cache. */
	void ReloadActiveShaders();
	void ReleaseActiveShaders();
	void CompileShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;
	virtual void ApplyContextualDefaults(json&) const override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;
	/// @brief Refreshes the active shaders if needed and checks whether grading can run.
	bool PrepareDraw();
	/// @brief Updates grading constants, regenerates the cached LUT if needed and returns the current external looks.
	LUT::BakeState UpdateConstantsAndLUT();
	/// @brief Draws a cached or direct color grade for the scene or diagnostics.
	void DrawGrade(ID3D11ShaderResourceView* input, const Texture2D& target, const LUT::BakeState* direct);
	/// @brief Runs requested diagnostic captures after the graded output is ready.
	void FinishDraw(const Texture2D& colorOutput, const LUT::BakeState* direct = nullptr);
	void UpdateColorSpaceTransforms(bool hdrEnabled = false);

	/**
	 * @brief True when HDR Display is on, tonemapping is enabled, the active tonemapper is
	 *        SDR-only (not OpenDRT / not supportsHDR), and the user enabled AutoHDR.
	 */
	bool WantsAutoHDR() const;

	/**
	 * @brief True when the external looks are already included in this frame’s cached or direct grade.
	 */
	bool HasAppliedExternalLutThisFrame() const;

	void OutputTextures(const Texture2D& colorOutput);

	// Debug: tonemapping curve via GPU evaluation
	static constexpr int CurveSamples = 256;
	static constexpr float CurveMaxInput = 4.f;
	eastl::unique_ptr<Texture2D> texCurveInput = nullptr;   // 256x1 RGBA16F ramp (0-4 linear)
	eastl::unique_ptr<Texture2D> texCurveOutput = nullptr;  // 256x1 RGBA16F result
	winrt::com_ptr<ID3D11Texture2D> curveStaging = nullptr;
	std::array<float, CurveSamples> curveR = {};
	std::array<float, CurveSamples> curveG = {};
	std::array<float, CurveSamples> curveB = {};
	bool curveReadbackRequested = false;
	int64_t curveReadbackRequestFrame = -1;
	bool curveNeedsUpdate = true;
	std::array<char, sizeof(ColorCB)> prevCurveCB = {};
	// Inputs of the last LUT generation, so an unchanged LUT is not regenerated every frame.
	std::array<char, sizeof(ColorCB)> lutKey = {};
	LUT::BakeKey extLutKey = {};
	ID3D11ComputeShader* lutShader = nullptr;
	uint64_t lutGeneration = 0;
	bool lutValid = false;
	bool appliedExternalLut = false;
	uint64_t appliedExternalLutFrame = UINT64_MAX;

	// Debug: real-time grading scopes. The compute passes run only on frames where the Debug
	// section drew a scope view (this frame or the previous one), so gameplay pays nothing.
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	static constexpr uint ScopeWidth = 256;           ///< Waveform / parade panel width (mirrors SCOPE_WIDTH).
	static constexpr uint ScopeHeight = 128;          ///< Waveform / parade panel height (mirrors SCOPE_HEIGHT).
	static constexpr uint VectorscopeSize = 256;      ///< Vectorscope edge (mirrors VECTORSCOPE_SIZE).
	static constexpr uint ScopeMaxSampleWidth = 960;  ///< Sub-sampled accumulate grid width cap.
	static constexpr uint FalseColorWidth = 512;      ///< False-colour preview width; height follows the output aspect.

	/// Mirrors ScopeCB in scopes.cs.hlsl (b1).
	struct alignas(16) ScopeCB
	{
		uint SourceSize[2];
		uint SampleGrid[2];
		uint FalseColorSize[2];
		uint EnableHDR;
		uint Pad0;
		float PaperWhiteNits;
		float PeakNits;
		float Brightness;
		float SkinHueCenter;
		float SkinHueWidth;
		float Pad1[3];
	};
	STATIC_ASSERT_ALIGNAS_16(ScopeCB);

	enum class ScopeView : int
	{
		Waveform = 0,
		Parade,
		Vectorscope,
		FalseColor
	};

	std::unique_ptr<ConstantBuffer> scopeCB = nullptr;
	eastl::unique_ptr<Texture2D> texScopeWaveformAccum = nullptr;  // R32_UINT, ScopeWidth x ScopeHeight*4 (luma, R, G, B)
	eastl::unique_ptr<Texture2D> texScopeVectorAccum = nullptr;    // R32_UINT, VectorscopeSize^2
	eastl::unique_ptr<Texture2D> texScopeWaveform = nullptr;       // RGBA8, ScopeWidth x ScopeHeight
	eastl::unique_ptr<Texture2D> texScopeParade = nullptr;         // RGBA8, ScopeWidth*3 x ScopeHeight
	eastl::unique_ptr<Texture2D> texScopeVectorscope = nullptr;    // RGBA8, VectorscopeSize^2
	eastl::unique_ptr<Texture2D> texScopeFalseColor = nullptr;     // RGBA8, FalseColorWidth x aspect height
	winrt::com_ptr<ID3D11ComputeShader> scopeAccumulateCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> scopeResolveCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> scopeFalseColorCS = nullptr;
	uint64_t scopeCompileGeneration = UINT64_MAX;
	int64_t scopesRequestFrame = -1;
	ScopeView scopeView = ScopeView::Waveform;
	float scopeBrightness = 1.f;
	bool waveformScopesRendered = false;
	bool falseColorRendered = false;

	/** @brief Queues the scope compute shaders on first use (and after a shader-cache clear). @return true once all are ready. */
	bool EnsureScopeShaders();
	/** @brief Creates the scope textures on first use and resizes the false-colour preview to the output aspect. */
	void EnsureScopeResources(uint sourceWidth, uint sourceHeight);
	/** @brief Accumulates and resolves the scope view selected in the Debug section from the graded output. */
	void DispatchScopes(const Texture2D& colorOutput);
	/** @brief Draws the waveform / parade / vectorscope / false-colour tabs (inside the Debug section). */
	void DrawScopes();
};
