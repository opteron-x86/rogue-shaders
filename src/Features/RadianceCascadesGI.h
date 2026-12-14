#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>

#include "Buffer.h"
#include "GIBackend.h"
#include "RadianceCascadesHistory.h"
#include "Utils/AsyncShaderSet.h"

/**
 * @brief Direction-first 3D Hybrid Radiance Cascades Global Illumination feature.
 *
 * Traces near-field cascades (0-2) against the shared Hi-Z depth pyramid and prefiltered linear
 * radiance, hands off mid/far-field cascades (3-5) to Skylighting's 3D visibility volume,
 * optional StreamLOD WorldSceneProxy geometry, and PhysicalSky / DynamicCubemaps sky radiance,
 * then merges cascades far-to-near with exact transmittance composition into DeferredCompositeCS's
 * unified t10-t13 GI contract (AO, L1 SH Y, CoCg, Glossy Specular).
 */
struct RadianceCascadesGI : Feature, IGIBackend
{
public:
	RadianceCascadesGI();
	~RadianceCascadesGI();

	static constexpr uint32_t kMinCascades = 4u;
	static constexpr uint32_t kMaxCascades = 6u;
	static constexpr uint32_t kBaseAngularRes = 4u;  ///< 4x4 = 16 octahedral directions at Cascade 0 (4x per cascade)
	static constexpr uint32_t kRadiancePyramidMips = 5u;

	virtual inline std::string GetName() override { return "Radiance Cascades GI"; }
	virtual std::string GetDisplayName() override { return T("feature.radiance_cascades_gi.name", "Radiance Cascades GI"); }
	virtual inline std::string GetShortName() override { return "RadianceCascadesGI"; }
	virtual inline std::string_view GetShaderDefineName() override { return "RADIANCE_CASCADES_GI"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized description and list of key features for the UI summary panel. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.radiance_cascades_gi.description", "Direction-first 3D Hybrid Radiance Cascades provide noise-free, stable indirect lighting and multi-scale ambient occlusion by seamlessly merging near-field screen-space Hi-Z traces with world-space Skylighting, Dynamic LOD proxies, and sky radiance."),
			{ T("feature.radiance_cascades_gi.key_feature_1", "Direction-first cascade probe atlases with interval-preserving far-to-near merging"),
				T("feature.radiance_cascades_gi.key_feature_2", "Near-field Hi-Z ray marching with Reverse-Z and disocclusion handling"),
				T("feature.radiance_cascades_gi.key_feature_3", "Seamless world-space handoff to Skylighting, Dynamic LOD proxies, and Physical Sky"),
				T("feature.radiance_cascades_gi.key_feature_4", "Depth-aware bilateral probe resolve with variance-clamped temporal stabilization"),
				T("feature.radiance_cascades_gi.key_feature_5", "Live runtime switching and A/B comparison against Screen Space GI") } };
	}

	/** @brief Resets all settings to default values and flags shaders for recompilation if needed. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the ImGui settings UI including quality presets, cascade parameters, and backend status. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws the Debug section with cascade telemetry and BUFFER_VIEWER_NODE texture previews. */
	virtual void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Registers the loading-screen listener that resets temporal stabilization state. */
	virtual void PostPostLoad() override;
	/** @brief Creates constant buffers, samplers, working textures, and compiles compute shaders. */
	virtual void SetupResources() override;
	/** @brief Releases and recompiles all Radiance Cascades compute shaders. */
	virtual void ClearShaderCache() override;

	/** @brief Compiles all DX11 SM 5.0 compute shaders with active feature permutation defines. */
	void CompileComputeShaders();
	/** @brief Returns true when every required DX11 SM 5.0 compute shader compiled successfully. */
	bool ShadersOK() const;
	void PublishShaders() { pendingShaders.Publish(); }

	/** @brief Executes the full Radiance Cascades GI pipeline for the current frame. */
	void DrawRadianceCascades();
	/** @brief Clears output textures and resets temporal history when the backend is inactive. */
	void ClearInactiveOutputs();

	// IGIBackend
	/** @brief Returns true when RadianceCascadesGI is loaded, enabled, and all shaders are valid. */
	// The trace and resolve use mono camera matrices with no eye index, so the feature stays off in VR.
	bool IsGIActive() const override { return loaded && settings.Enabled && ShadersOK() && !REL::Module::IsVR(); }
	/** @brief Executes the Radiance Cascades pipeline via the unified GI backend contract. */
	void RenderGI() override { DrawRadianceCascades(); }
	/** @brief Returns the current frame's t10-t13 SRVs matching DeferredCompositeCS.hlsl. */
	GIOutputs GetGIOutputs() const override;
	/** @brief Returns the stable GI backend identifier. */
	std::string_view GetGIBackendName() const override { return "RadianceCascadesGI"; }

	/**
	 * @brief Optional far-field world geometry snapshot bound to t25-t27 when StreamLOD's WorldSceneProxy is active.
	 *
	 * Layout mirrors streamlod::WorldSceneProxySnapshot so Phase 2A integration connects
	 * StreamLOD::GetWorldSceneProxy() directly without duplicating proxy structures.
	 */
	struct WorldSceneProxyBindings
	{
		bool valid = false;
		ID3D11ShaderResourceView* terrainHeightSRV = nullptr;
		ID3D11ShaderResourceView* terrainAlbedoSRV = nullptr;
		float4 terrainOriginAndScale{ 0.0f, 0.0f, 0.0f, 0.0f };
		float2 terrainHeightMinMax{ 0.0f, 0.0f };
		ID3D11ShaderResourceView* proxyBoundsSRV = nullptr;
		uint32_t proxyPrimitiveCount = 0u;
	};

	using WorldSceneProxyProvider = std::function<WorldSceneProxyBindings()>;

	/** @brief Registers an external WorldSceneProxy provider (e.g., StreamLOD::GetWorldSceneProxy). */
	void SetWorldSceneProxyProvider(WorldSceneProxyProvider a_provider) { worldSceneProxyProvider = std::move(a_provider); }

	struct RadianceCascadesCB;

	/**
	 * @brief Dispatch descriptor handed to the optional DX12 SM 6.6+ wave-ops cascade trace hook.
	 *
	 * Uses DX12Bridge + DX12ShaderCache to execute
	 * Data\\Shaders\\RadianceCascadesGI\\DX12\\RadianceCascadeTrace_SM66.cs.hlsl (cs_6_6).
	 */
	struct DX12TraceDispatchDesc
	{
		uint32_t cascadeIndex = 0u;
		uint32_t probeGridX = 0u;
		uint32_t probeGridY = 0u;
		uint32_t angularRes = 0u;
		const RadianceCascadesCB* cbData = nullptr;
		ID3D11Buffer* constantBuffer = nullptr;
		ID3D11ShaderResourceView* depthSRV = nullptr;
		ID3D11ShaderResourceView* normalRoughnessSRV = nullptr;
		ID3D11ShaderResourceView* hiZSRV = nullptr;
		ID3D11ShaderResourceView* radiancePyramidSRV = nullptr;
		ID3D11ShaderResourceView* vrsMaskSRV = nullptr;
		ID3D11Texture2D* outCascadeAtlasTex = nullptr;
		ID3D11Texture2D* outProbeDepthTex = nullptr;
	};

	/** @brief Attempts to execute the current cascade trace via DX12 SM 6.6+ compute; returns false to run DX11 SM 5.0. */
	virtual bool TryExecuteDX12CascadeTrace(const DX12TraceDispatchDesc& a_desc);
	/** @brief Returns true if the DX12 SM 6.6+ compute path executed during the most recent frame. */
	bool IsDX12ComputeActive() const { return dx12ActiveThisFrame; }

	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;

		static bool Register();
	};

	struct Settings
	{
		bool Enabled = true;
		bool EnableSpecularGI = true;
		bool EnableVanillaSSAO = false;
		bool PreferDX12Compute = true;

		// Cascade hierarchy
		uint CascadeCount = 5u;            // 4..6 cascades
		uint BaseProbeSpacing = 4u;        // 4..16 px at Cascade 0
		uint NearFieldCascades = 3u;       // 1..3 near-field screen-space cascades
		uint RaySteps = 12u;               // 4..32 march steps per cascade interval
		float BaseIntervalLength = 48.0f;  // Game units (~0.7 m) for Cascade 0

		// Near-field screen-space ray marching
		float Thickness = 36.0f;
		float NormalBias = 2.5f;
		float2 DepthFadeRange = { 3.5e4f, 5.0e4f };

		// World-space mid/far field
		bool UseSkylighting = true;
		bool UseWorldSceneProxy = true;
		float SkylightingWeight = 0.85f;
		float WorldProxyWeight = 1.0f;
		float SkyRadianceWeight = 0.15f;
		float InteriorFallbackWeight = 0.35f;
		bool EnableInteriorCache = false;
		float InteriorCacheWeight = 0.65f;

		// Visual mix
		float GIStrength = 1.0f;
		float GISaturation = 0.9f;
		float MultiBounce = 0.0f;  // Share of last frame's resolved GI fed back into the radiance input as extra bounces
		float AOPower = 1.0f;
		float SpecularStrength = 0.65f;

		// Resolve & light-touch filtering
		bool EnableBilateralFilter = true;
		float BilateralDepthSigma = 12.0f;
		float BilateralNormalPower = 16.0f;
		float TemporalBlend = 0.9f;  // Longest history share kept per frame: up to 1 / (1 - TemporalBlend) accumulated frames
	} settings;

	/** @brief GPU constant buffer layout mirrored in RadianceCascadesGI/Common.hlsli (register b1). */
	struct alignas(16) RadianceCascadesCB
	{
		float4x4 PrevViewProjUnjittered;  // 64B (rows 0-3)

		float2 TexDim;  // 16B (row 4)
		float2 RcpTexDim;

		float2 FrameDim;  // 16B (row 5)
		float2 RcpFrameDim;

		DirectX::XMUINT2 HiZTexDim;  // 16B (row 6)
		uint HiZMipCount;
		uint FrameIndex;

		uint CascadeIndex;  // 16B (row 7)
		uint CascadeCount;
		uint BaseProbeSpacing;
		uint BaseAngularRes;

		DirectX::XMUINT2 ProbeGridDim;  // 16B (row 8)
		DirectX::XMUINT2 NextProbeGridDim;

		uint AngularRes;  // 16B (row 9)
		uint NextAngularRes;
		uint NearFieldCascades;
		uint RaySteps;

		float2 AtlasTexDim;  // 16B (row 10)
		float2 RcpAtlasTexDim;

		float BaseIntervalLength;  // 16B (row 11)
		float Thickness;
		float NormalBias;
		float DepthFadeStart;

		float DepthFadeEnd;  // 16B (row 12)
		float GIStrength;
		float GISaturation;
		float AOPower;

		float SpecularStrength;  // 16B (row 13)
		float SkyRadianceWeight;
		float SkylightingWeight;
		float WorldProxyWeight;

		float TemporalBlend;  // 16B (row 14)
		float BilateralDepthSigma;
		float BilateralNormalPower;
		float InteriorFallbackWeight;

		uint EnableSpecularGI;  // 16B (row 15)
		uint EnableSkylighting;
		uint EnablePhysicalSky;
		uint EnableDynamicCubemaps;

		uint UseWorldSceneProxy;  // 16B (row 16)
		uint WorldProxyPrimitiveCount;
		uint ResetHistory;
		uint ActiveBackendMode;

		float4 TerrainOriginAndScale;  // 16B (row 17)

		float2 TerrainHeightMinMax;  // 16B (row 18)
		float DepthFadeScaleConst;
		uint EnableBilateralFilter;

		float MultiBounce;       // 16B (row 19) effective feedback share (0 when history is invalid)
		float MaxHistoryFrames;  // Accumulated-frame cap for the temporal filter (>= 1)
		uint WriteResolveHistory;
		uint UseProxyGrid;

		float InteriorCacheWeight;  // 16B (row 20)
		uint InteriorTimeMS;
		uint TraceProbeTiles;
		uint Padding;
	};
	STATIC_ASSERT_ALIGNAS_16(RadianceCascadesCB);
	static_assert(sizeof(RadianceCascadesCB) == 336);

	Util::AsyncShaderSet pendingShaders;
	// Whether the DX11 and DX12 trace shaders were compiled with ADAPTIVE_VRS (dev flag rcgi.vrsTrace)
	// and with Adaptive VRS's FP16 fast path enabled, so toggling either triggers a recompile.
	bool vrsTraceCompiled = false;
	bool vrsTraceFp16Compiled = true;
	std::atomic<bool> queuedResetHistory{ true };

	eastl::unique_ptr<ConstantBuffer> cascadeCB;

	// Prefiltered half-res linear radiance mip chain (5 mips)
	eastl::unique_ptr<Texture2D> texRadiancePyramid;
	std::array<winrt::com_ptr<ID3D11UnorderedAccessView>, kRadiancePyramidMips> uavRadiancePyramid;

	// Direction-first cascade atlases (RGBA16F: rgb = linear radiance, a = transmittance)
	eastl::unique_ptr<Texture2D> texCascadeTrace;
	eastl::unique_ptr<Texture2D> texCascadeMerged;
	// Quarter-size angular averages, or a second full atlas for the direct merge reference.
	eastl::unique_ptr<Texture2D> texCascadeAux;
	std::array<eastl::unique_ptr<Texture2D>, 2> texProbeDepth;
	eastl::unique_ptr<Texture2D> texProbeOrigins;
	eastl::unique_ptr<Texture2D> texDebugCascade;

	// Full-res outputs matching DeferredCompositeCS t10-t13 + ping-pong history / bilateral targets
	std::array<eastl::unique_ptr<Texture2D>, 2> texAo;
	std::array<eastl::unique_ptr<Texture2D>, 2> texIlY;
	std::array<eastl::unique_ptr<Texture2D>, 2> texIlCoCg;
	std::array<eastl::unique_ptr<Texture2D>, 2> texSpecular;
	// R32_UINT stores half depth, an octahedral world normal and accumulated frames per pixel.
	std::array<eastl::unique_ptr<Texture2D>, 2> texHistory;

	eastl::unique_ptr<Texture2D> texAoFiltered;
	eastl::unique_ptr<Texture2D> texIlYFiltered;
	eastl::unique_ptr<Texture2D> texIlCoCgFiltered;
	eastl::unique_ptr<Texture2D> texSpecularFiltered;

	winrt::com_ptr<ID3D11SamplerState> pointClampSampler;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
	winrt::com_ptr<ID3D11SamplerState> skyWrapLinearSampler;

	winrt::com_ptr<ID3D11ComputeShader> prepareRadianceCS;
	winrt::com_ptr<ID3D11ComputeShader> captureInteriorCS;
	winrt::com_ptr<ID3D11ComputeShader> interiorEnvironmentCS;
	winrt::com_ptr<ID3D11ComputeShader> mergeInteriorCS;
	winrt::com_ptr<ID3D11ComputeShader> traceCascadeCS;
	winrt::com_ptr<ID3D11ComputeShader> prepareProbesCS;
	winrt::com_ptr<ID3D11ComputeShader> traceCachedCS;
	winrt::com_ptr<ID3D11ComputeShader> mergeCascadeCS;
	winrt::com_ptr<ID3D11ComputeShader> reduceCascadeCS;
	winrt::com_ptr<ID3D11ComputeShader> mergeReducedCS;
	winrt::com_ptr<ID3D11ComputeShader> mergeEmptyCS;
	winrt::com_ptr<ID3D11ComputeShader> resolveDiffuseCS;
	winrt::com_ptr<ID3D11ComputeShader> bilateralDiffuseCS;
	winrt::com_ptr<ID3D11ComputeShader> resolveGICS;
	winrt::com_ptr<ID3D11ComputeShader> bilateralFilterCS;

private:
	struct CascadeDims
	{
		uint32_t probeW = 1u;
		uint32_t probeH = 1u;
		uint32_t angularRes = kBaseAngularRes;
		uint32_t atlasW = kBaseAngularRes;
		uint32_t atlasH = kBaseAngularRes;
	};

	struct DX12CascadeResources;

	CascadeDims ComputeCascadeDims(uint32_t a_cascadeIdx, uint32_t a_activeW, uint32_t a_activeH) const;
	bool EnsureInteriorCache();
	bool EnsureWorkingTextures(uint32_t a_fullW, uint32_t a_fullH);
	bool EnsureCascadeAtlases(uint32_t a_fullW, uint32_t a_fullH);
	void UpdateDebugAtlas(bool a_visible);
	void ReleaseWorkingTextures();
	void ReleaseDX12Resources(bool a_waitForGpu);
	bool PrepareDX12DepthInterop(uint32_t a_width, uint32_t a_height);
	WorldSceneProxyBindings QueryWorldSceneProxy();

	uint32_t fullWidth = 0u;
	uint32_t fullHeight = 0u;
	uint32_t allocatedAtlasWidth = 0u;
	uint32_t allocatedAtlasHeight = 0u;
	uint32_t allocatedProbeWidth = 0u;
	uint32_t allocatedProbeHeight = 0u;

	uint32_t historyIdx = 0u;
	bool useReducedMerge = false;
	RCGI::History history;
	eastl::unique_ptr<StructuredBuffer> interiorSurfaces;
	eastl::unique_ptr<StructuredBuffer> interiorEnvironment;
	bool interiorCacheActiveThisFrame = false;
	bool interiorAllocationFailed = false;
	bool loggedPath = false;
	bool debugAllocationFailed = false;
	bool outputReady = false;
	bool dx12InitAttempted = false;
	bool dx12ActiveThisFrame = false;
	bool worldProxyActiveThisFrame = false;
	uint32_t worldProxyCountThisFrame = 0u;
	eastl::unique_ptr<StructuredBuffer> proxyGrid;
	eastl::unique_ptr<StructuredBuffer> proxyMasks;
	uint64_t gridRevision = 0u;
	uint32_t gridOverflowTiles = 0u;
	bool gridActiveThisFrame = false;
	int debugCascadeIndex = 0;
	// The debug allocation and copy are limited to the expanded cascade viewer.
	std::atomic<uint32_t> debugViewDrawnFrame{ UINT32_MAX - 2u };

	WorldSceneProxyProvider worldSceneProxyProvider;
	std::unique_ptr<DX12CascadeResources> dx12Resources;
};
