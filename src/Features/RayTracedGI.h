#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "Buffer.h"
#include "GIBackend.h"

struct SharedDataCB;

namespace streamlod
{
	struct WorldSceneProxySnapshot;
}

/**
 * @brief DX12 Inline Ray Tracing (RayQuery) + Spatial-Hash Radiance Cache (SHaRC) + ReSTIR DI/GI feature.
 *
 * Uses DX12RayTracing's camera-relative TLAS (near-field depth surface + Dynamic LOD terrain,
 * static meshes, and coarse world proxies) alongside a persistent 1,048,576-entry world-space
 * SHaRC hash table and ReSTIR DI with Eric Heitz's SIGGRAPH 2025 Histogram Stratification over
 * LightLimitFix active lights + sun/moon.
 *
 * Automatically degrades to a DX11 SM 5.0 software hybrid fallback (Hi-Z + Skylighting +
 * Dynamic LOD proxies + ReSTIR bounce) on non-DXR GPUs or when dxcompiler.dll is absent.
 * Outputs directly onto DeferredCompositeCS's unified t10-t13 GI contract and exposes clean
 * integration hooks for external denoisers (UniversalDenoiser) and Online Neural Radiance Cache.
 */
struct RayTracedGI : Feature, IGIBackend
{
public:
	RayTracedGI();
	~RayTracedGI();

	static constexpr uint32_t kSharcCapacity = 1048576u;  ///< 2^20 spatial-hash cache slots (32 MB total across keys/accum/resolved)
	static constexpr uint32_t kMaxActiveLights = 256u;    ///< Max active lights fed into ReSTIR DI per frame

	/** @brief Returns the registered RayTracedGI Feature instance, or nullptr if not yet constructed. */
	static RayTracedGI* GetSingleton() noexcept { return s_instance; }

	virtual inline std::string GetName() override { return "Ray Traced GI"; }
	virtual std::string GetDisplayName() override { return T("feature.ray_traced_gi.name", "Ray Traced GI"); }
	virtual inline std::string GetShortName() override { return "RayTracedGI"; }
	virtual inline std::string_view GetShaderDefineName() override { return "RAY_TRACED_GI"; }
	bool IsInMenu() const override;
	bool IsInSceneManager() const override { return true; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }

	/** @brief Returns a localized summary and key-feature list for the settings UI. */
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.ray_traced_gi.description", "Hardware-accelerated DX12 Inline Ray Tracing (RayQuery) Global Illumination combining a persistent world-space Spatial-Hash Radiance Cache (SHaRC), Histogram-Stratified ReSTIR DI, and Dynamic LOD world geometry with graceful software hybrid fallback."),
			{ T("feature.ray_traced_gi.key_feature_1", "DXR 1.1 Inline RayQuery over near-field depth proxies and Dynamic LOD terrain/statics"),
				T("feature.ray_traced_gi.key_feature_2", "Persistent 1M-entry world-space SHaRC spatial-hash cache for multi-bounce GI"),
				T("feature.ray_traced_gi.key_feature_3", "ReSTIR DI with Histogram Stratification over active lights and sun/moon"),
				T("feature.ray_traced_gi.key_feature_4", "Unified t10-t13 GI contract with external denoiser and Neural Radiance Cache hooks"),
				T("feature.ray_traced_gi.key_feature_5", "Automatic software hybrid fallback on GPUs without DXR 1.1 or runtime DXC") } };
	}

	/** @brief Resets all settings to default values and invalidates temporal and SHaRC caches. */
	virtual void RestoreDefaultSettings() override;
	/** @brief Draws the localized ImGui settings UI including presets, SHaRC, ReSTIR DI, and backend readout. */
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	/** @brief Draws the Debug section with BLAS/TLAS/SHaRC telemetry, Reset button, and BUFFER_VIEWER_NODE previews. */
	virtual void DrawDebugSection() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	/** @brief Registers the loading-screen listener that resets temporal and spatial-hash caches. */
	virtual void PostPostLoad() override;
	/** @brief Allocates constant buffers, samplers, working textures, and compiles compute shaders. */
	virtual void SetupResources() override;
	/** @brief Releases and recompiles all DX11 and DX12 RayTracedGI compute shaders. */
	virtual void ClearShaderCache() override;

	/** @brief Compiles all DX11 SM 5.0 prepare, fallback, and stabilize compute shaders. */
	void CompileComputeShaders();
	/** @brief Returns true when every required DX11 SM 5.0 compute shader compiled successfully. */
	bool ShadersOK() const;

	/** @brief Executes the full Ray Traced GI pipeline (DXR 1.1 or software hybrid fallback) for the current frame. */
	void DrawRayTracedGI();
	/** @brief Releases working textures and resets history when another GI backend is active. */
	void ClearInactiveOutputs();
	/** @brief Queues a full clear of the persistent SHaRC spatial-hash cache on the next dispatch. */
	void QueueSharcReset() { queuedResetSharc.store(true, std::memory_order_relaxed); }

	// IGIBackend
	/** @brief Returns true when RayTracedGI is loaded, enabled by the user, and its shaders are valid. */
	bool IsGIActive() const override { return loaded && settings.Enabled && ShadersOK(); }
	/** @brief Dispatches RayTracedGI via the unified GI backend interface. */
	void RenderGI() override { DrawRayTracedGI(); }
	/** @brief Returns the current frame's full-res t10-t13 SRVs matching DeferredCompositeCS.hlsl. */
	GIOutputs GetGIOutputs() const override;
	/** @brief Returns the stable GI backend identifier. */
	std::string_view GetGIBackendName() const override { return "RayTracedGI"; }

	// -----------------------------------------------------------------------
	// Plug-in Hooks for Milestone 3.2 (UniversalDenoiser) & Milestone 3.3 (OnlineNRC)
	// -----------------------------------------------------------------------

	/** @brief Descriptor passed to an external denoiser callback (e.g. UniversalDenoiser::Denoise). */
	struct DenoiserDispatchInput
	{
		ID3D11ShaderResourceView* noisyAO = nullptr;             ///< Full-res noisy directional AO (R8_UNORM)
		ID3D11ShaderResourceView* noisyIlY = nullptr;            ///< Full-res noisy L1 SH Y (R16G16B16A16_FLOAT)
		ID3D11ShaderResourceView* noisyIlCoCg = nullptr;         ///< Full-res noisy CoCg (R16G16_FLOAT)
		ID3D11ShaderResourceView* noisySpecular = nullptr;       ///< Full-res noisy glossy specular (R16G16B16A16_FLOAT)
		ID3D11ShaderResourceView* depthR32SRV = nullptr;         ///< Single-plane R32_FLOAT scene depth
		ID3D11ShaderResourceView* normalRoughnessSRV = nullptr;  ///< Deferred NormalRoughness G-buffer SRV
		ID3D11ShaderResourceView* motionVectorSRV = nullptr;     ///< Screen-space motion vector SRV
		ID3D11UnorderedAccessView* outAOUAV = nullptr;           ///< Destination denoised AO UAV
		ID3D11UnorderedAccessView* outIlYUAV = nullptr;          ///< Destination denoised L1 SH Y UAV
		ID3D11UnorderedAccessView* outIlCoCgUAV = nullptr;       ///< Destination denoised CoCg UAV
		ID3D11UnorderedAccessView* outSpecularUAV = nullptr;     ///< Destination denoised glossy specular UAV
		uint32_t width = 0u;                                     ///< Full-res dispatch width
		uint32_t height = 0u;                                    ///< Full-res dispatch height
		uint32_t frameIndex = 0u;                                ///< Monotonic frame counter
		bool reverseZ = false;                                   ///< True when Reverse-Z depth is active
		bool resetHistory = false;                               ///< True on camera cuts / loading screens / settings reset
		float temporalAlpha = 0.15f;                             ///< Recommended temporal blend factor
		uint32_t atrousIterations = 3u;                          ///< Recommended A-trous wavelet pass count
	};

	using DenoiserCallback = std::function<bool(const DenoiserDispatchInput&)>;
	using NRCRadianceProvider = std::function<std::pair<ID3D11ShaderResourceView*, float>()>;

	/**
	 * @brief Registers an external denoiser callback (e.g. UniversalDenoiser, Milestone 3.2).
	 *
	 * When set and returning true, replaces the built-in spatio-temporal filter with the external denoiser.
	 */
	void SetDenoiserCallback(DenoiserCallback a_callback) { denoiserCallback = std::move(a_callback); }

	/**
	 * @brief Supplies an optional Online Neural Radiance Cache (Milestone 3.3) predicted multi-bounce SRV.
	 * @param a_srv Predicted linear HDR multi-bounce radiance texture (R16G16B16A16_FLOAT), or nullptr to disable.
	 * @param a_blendStrength Multi-bounce blend weight in [0, 1].
	 */
	void SetNRCRadianceSRV(ID3D11ShaderResourceView* a_srv, float a_blendStrength = 0.35f);

	/** @brief Registers a per-frame provider returning `{nrcRadianceSRV, blendStrength}` (Milestone 3.3 integration). */
	void SetNRCRadianceProvider(NRCRadianceProvider a_provider) { nrcRadianceProvider = std::move(a_provider); }

	/** @brief Returns true when DXR 1.1 Inline Ray Tracing executed on the most recent frame. */
	bool IsDXRActive() const { return dxrActiveThisFrame; }

	/** @brief Returns the human-readable reason DXR 1.1 fell back to software on the latest frame, or empty when active. */
	const std::string& GetDXRFallbackReason() const noexcept { return dxrFallbackReason; }

	/** @brief Live SHaRC occupancy telemetry read back asynchronously from GPU. */
	struct SharcStatsSnapshot
	{
		uint32_t occupied = 0u;
		uint32_t updated = 0u;
		uint32_t evicted = 0u;
		uint32_t collisions = 0u;
	};
	SharcStatsSnapshot GetSharcStats() const { return sharcStats; }

	class MenuOpenCloseEventHandler : public RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
	public:
		virtual RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override;
		static bool Register();
	};

	struct Settings
	{
		bool Enabled = false;
		bool PreferDXR = true;
		bool HalfResolutionTrace = true;
		bool EnableSpecularGI = true;
		bool EnableVanillaSSAO = false;
		bool UseExternalDenoiser = true;

		// Primary tracing
		uint RaysPerPixel = 1u;          // 1..4 diffuse hemisphere rays per trace pixel
		uint MaxRaySteps = 10u;          // 4..24 contact / fallback Hi-Z steps
		float MaxRayDistance = 2400.0f;  // World units (~34 m)
		float NormalBias = 2.5f;
		float Thickness = 36.0f;

		// SHaRC persistent world-space spatial-hash radiance cache
		bool SharcEnabled = true;
		float SharcVoxelSize = 32.0f;     // Base voxel size near camera (Skyrim units)
		float SharcSceneScale = 384.0f;   // Distance where LOD transitions from 0 -> 1
		float SharcAccumulation = 32.0f;  // History cap frames for EMA convergence
		float SharcBounceWeight = 0.75f;  // Multi-bounce indirect contribution scale
		uint SharcMaxAgeFrames = 90u;     // Idle frames before spatial slot eviction
		uint SharcUpdateStride = 4u;      // Sparse ray update stride (2..8)

		// ReSTIR DI with Histogram Stratification
		bool RestirEnabled = true;
		bool EnableHistogramStratification = true;
		uint RestirSpatialRadius = 12u;       // Spatial reuse radius in trace pixels (2..32)
		uint RestirHistogramBuckets = 4u;     // Eric Heitz SIGGRAPH 2025 bucket count (2..8)
		uint RestirTemporalHistoryMax = 20u;  // Temporal reservoir M cap (1..32)
		float RestirDirectWeight = 0.25f;     // Shadowed multi-light fill weight
		float RestirBounceInjectWeight = 0.85f;

		// World geometry & memory
		bool UseWorldSceneProxy = true;
		bool UseSkylighting = true;
		uint RTMemoryBudgetMB = 64u;  // Acceleration structure VRAM budget (16..256 MB)

		// Visual mix & filtering
		float GIStrength = 1.0f;
		float GISaturation = 0.92f;
		float AOPower = 1.0f;
		float SpecularStrength = 0.65f;
		float SkyRadianceWeight = 0.18f;
		float InteriorFallbackWeight = 0.35f;
		float2 DepthFadeRange = { 3.5e4f, 5.0e4f };
		float TemporalBlend = 0.75f;
		float BilateralDepthSigma = 14.0f;

		// Connected Universal Denoiser (Milestone 3.2) controls
		uint32_t DenoiserTier = 0u;  // 0=Auto, 1=DLSS RR, 2=DX12 SM 6.6 SVGF++, 3=DX11 SM 5.0 SVGF++, 4=NRD
		float DenoiserTemporalAlpha = 0.12f;
		uint32_t DenoiserAtrousIterations = 3u;
	} settings;

	/** @brief GPU constant buffer layout mirrored in RayTracedGI_SM66.hlsli and DX11 shaders (416 bytes, register b1). */
	struct alignas(16) RayTracedGICB
	{
		float4x4 PrevViewProjUnjittered;  // 64B (rows 0-3)

		float4 CameraPosAbsAndTime;     // 16B (row 4)
		float4 PrevCameraPosAbsAndPad;  // 16B (row 5)
		float4 CameraData;              // 16B (row 6)

		float4 DirLightDirAndScale;       // 16B (row 7)
		float4 DirLightColorAndInterior;  // 16B (row 8)
		float4 AmbientSH_R;               // 16B (row 9)
		float4 AmbientSH_G;               // 16B (row 10)
		float4 AmbientSH_B;               // 16B (row 11)

		float2 TexDim;  // 16B (row 12)
		float2 RcpTexDim;

		float2 FrameDim;  // 16B (row 13)
		float2 RcpFrameDim;

		float2 TraceDim;  // 16B (row 14)
		float2 RcpTraceDim;

		DirectX::XMUINT2 HiZTexDim;  // 16B (row 15)
		uint HiZMipCount;
		uint FrameIndex;

		uint RaysPerPixel;  // 16B (row 16)
		uint MaxRaySteps;
		uint ActiveLightCount;
		uint InstanceCount;

		uint SharcEnabled;  // 16B (row 17)
		uint SharcHashCapacity;
		uint SharcMaxAgeFrames;
		uint SharcUpdateStride;

		float SharcVoxelSize;  // 16B (row 18)
		float SharcSceneScale;
		float SharcAccumulation;
		float SharcBounceWeight;

		uint RestirEnabled;  // 16B (row 19)
		uint RestirSpatialRadius;
		uint RestirHistogramBuckets;
		uint RestirTemporalHistoryMax;

		float RestirDirectWeight;  // 16B (row 20)
		float RestirBounceInjectWeight;
		float MaxRayDistance;
		float NormalBias;

		float GIStrength;  // 16B (row 21)
		float GISaturation;
		float AOPower;
		float SpecularStrength;

		float DepthFadeStart;  // 16B (row 22)
		float DepthFadeEnd;
		float DepthFadeScaleConst;
		float Thickness;

		float4 TerrainOriginAndScale;  // 16B (row 23)

		float2 TerrainHeightMinMax;  // 16B (row 24)
		float SkyRadianceWeight;
		float NrcBlendStrength;

		uint Flags;  // 16B (row 25)
		float TemporalBlend;
		float BilateralDepthSigma;
		float InteriorFallbackWeight;
	};
	STATIC_ASSERT_ALIGNAS_16(RayTracedGICB);
	static_assert(sizeof(RayTracedGICB) == 416u, "RayTracedGICB must match 416-byte HLSL layout");

	/** @brief Compact active light descriptor mirrored in RayTracedGI_SM66.hlsli (48 bytes). */
	struct alignas(16) RTLight
	{
		float3 positionWS{ 0.0f, 0.0f, 0.0f };
		float radius = 0.0f;

		float3 color{ 0.0f, 0.0f, 0.0f };
		float emitterRadius = 8.0f;

		float invRadius = 0.0f;
		float fadeZone = 0.0f;
		float sizeBias = 16.0f;
		uint32_t flags = 0u;
	};
	STATIC_ASSERT_ALIGNAS_16(RTLight);
	static_assert(sizeof(RTLight) == 48u, "RTLight must match 48-byte HLSL layout");

	/** @brief Spatio-temporal ReSTIR DI reservoir mirrored in RayTracedGI_SM66.hlsli (32 bytes). */
	struct alignas(16) RestirReservoir
	{
		uint32_t lightIndex = 0xFFFFFFFFu;
		float wSum = 0.0f;
		float weightW = 0.0f;
		uint32_t M = 0u;

		float3 samplePosWS{ 0.0f, 0.0f, 0.0f };
		float targetPdf = 0.0f;
	};
	STATIC_ASSERT_ALIGNAS_16(RestirReservoir);
	static_assert(sizeof(RestirReservoir) == 32u, "RestirReservoir must match 32-byte HLSL layout");

	bool recompileFlag = false;
	std::atomic<bool> queuedResetHistory{ true };
	std::atomic<bool> queuedResetSharc{ true };

	eastl::unique_ptr<ConstantBuffer> rtgiCB;
	eastl::unique_ptr<Buffer> activeLightsBuf;

	// Working & output textures (all named via Texture2D constructor / Util::SetResourceName)
	eastl::unique_ptr<Texture2D> texRadiance;
	eastl::unique_ptr<Texture2D> texDepthR32Fallback;
	eastl::unique_ptr<Texture2D> texRestirDirect;

	// Trace-res raw noisy outputs (either half-res or full-res)
	eastl::unique_ptr<Texture2D> texRawAo;
	eastl::unique_ptr<Texture2D> texRawIlY;
	eastl::unique_ptr<Texture2D> texRawIlCoCg;
	eastl::unique_ptr<Texture2D> texRawSpecular;

	// Full-res upsampled noisy inputs handed to external denoiser when HalfResolutionTrace is true
	eastl::unique_ptr<Texture2D> texUpsampledAo;
	eastl::unique_ptr<Texture2D> texUpsampledIlY;
	eastl::unique_ptr<Texture2D> texUpsampledIlCoCg;
	eastl::unique_ptr<Texture2D> texUpsampledSpecular;

	// Full-res double-buffered outputs matching DeferredCompositeCS t10-t13 + linear depth history
	std::array<eastl::unique_ptr<Texture2D>, 2> texAo;
	std::array<eastl::unique_ptr<Texture2D>, 2> texIlY;
	std::array<eastl::unique_ptr<Texture2D>, 2> texIlCoCg;
	std::array<eastl::unique_ptr<Texture2D>, 2> texSpecular;
	std::array<eastl::unique_ptr<Texture2D>, 2> texPrevDepth;

	winrt::com_ptr<ID3D11SamplerState> pointClampSampler;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
	winrt::com_ptr<ID3D11SamplerState> skyWrapLinearSampler;

	winrt::com_ptr<ID3D11ComputeShader> prepareInputsCS;
	winrt::com_ptr<ID3D11ComputeShader> fallbackTraceCS;
	winrt::com_ptr<ID3D11ComputeShader> stabilizeCS;

private:
	struct DX12PipelineResources;

	bool EnsureWorkingTextures(uint32_t a_fullW, uint32_t a_fullH, uint32_t a_traceW, uint32_t a_traceH);
	void ReleaseWorkingTextures();
	void ReleaseDX12Resources(bool a_waitForGpu);
	uint32_t GatherActiveLights(const float4& a_camPosAbs, const SharedDataCB& a_sharedData, std::vector<RTLight>& a_outLights);
	bool TryExecuteDX12RayTracedPasses(
		const RayTracedGICB& a_cbData,
		const std::vector<RTLight>& a_lights,
		ID3D11ShaderResourceView* a_normalRoughnessSRV,
		ID3D11ShaderResourceView* a_albedoSRV,
		ID3D11ShaderResourceView* a_motionVectorSRV,
		ID3D11ShaderResourceView* a_prevDepthSRV,
		ID3D11ShaderResourceView* a_nrcSRV,
		const streamlod::WorldSceneProxySnapshot& a_worldProxy);

	static inline RayTracedGI* s_instance = nullptr;

	uint32_t fullWidth = 0u;
	uint32_t fullHeight = 0u;
	uint32_t traceWidth = 0u;
	uint32_t traceHeight = 0u;

	uint32_t historyIdx = 0u;
	uint32_t lastDrawnFrame = UINT32_MAX;
	float4 prevCameraPosAbs{ 0.0f, 0.0f, 0.0f, 0.0f };
	bool hasPrevCameraPos = false;
	bool outputReady = false;
	bool dxrActiveThisFrame = false;
	bool externalDenoiserUsedThisFrame = false;
	bool nrcActiveThisFrame = false;
	uint32_t activeLightCountThisFrame = 0u;
	std::string dxrFallbackReason;

	SharcStatsSnapshot sharcStats{};
	std::vector<RTLight> activeLightsCPU;

	DenoiserCallback denoiserCallback;
	NRCRadianceProvider nrcRadianceProvider;
	ID3D11ShaderResourceView* explicitNrcSRV = nullptr;
	float explicitNrcBlend = 0.0f;

	std::unique_ptr<DX12PipelineResources> dx12Res;
};
