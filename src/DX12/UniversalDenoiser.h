#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <d3d11.h>
#include <memory>
#include <mutex>
#include <string>
#include <winrt/base.h>

/** @brief Execution tier selector for the 3-tier Universal Denoiser stack. */
enum class DenoiserTier : uint32_t
{
	Auto = 0,
	DLSSRayReconstruction = 1,
	DX12SM66SVGF = 2,
	DX11SM50SVGF = 3,
	OptionalNRD = 4
};

/**
 * @brief Per-frame input/output bindings and tuning parameters for UniversalDenoiser::Denoise().
 *
 * Matches Skyrim Community Shaders' GI contract (L1 SH Y, CoCg, AO, Glossy Specular) plus
 * single-plane depth, G-Buffer normal/roughness, and screen-space motion vectors.
 * Optional channels (e.g. specular or AO) may be left null and will be skipped cleanly.
 */
struct DenoiserInputDesc
{
	ID3D11ShaderResourceView* noisyDiffuseYSh = nullptr;     ///< R16G16B16A16_FLOAT L1 SH Y indirect diffuse
	ID3D11ShaderResourceView* noisyDiffuseCoCg = nullptr;    ///< R16G16_FLOAT YCoCg chrominance
	ID3D11ShaderResourceView* noisyAO = nullptr;             ///< R8_UNORM or R16_FLOAT ambient occlusion
	ID3D11ShaderResourceView* noisySpecular = nullptr;       ///< R16G16B16A16_FLOAT glossy specular radiance (rgb) + occlusion (a)
	ID3D11ShaderResourceView* depthSRV = nullptr;            ///< Single-plane R32_FLOAT linear/device depth (or scene depth SRV)
	ID3D11ShaderResourceView* normalRoughnessSRV = nullptr;  ///< Octahedral view-space normal (rg) + glossiness (b)
	ID3D11ShaderResourceView* motionVectorSRV = nullptr;     ///< Screen-space UV motion vectors (prevUV = currUV + mv)

	ID3D11UnorderedAccessView* outDiffuseYShUAV = nullptr;   ///< Denoised L1 SH Y output UAV
	ID3D11UnorderedAccessView* outDiffuseCoCgUAV = nullptr;  ///< Denoised CoCg output UAV
	ID3D11UnorderedAccessView* outAOUAV = nullptr;           ///< Denoised AO output UAV
	ID3D11UnorderedAccessView* outSpecularUAV = nullptr;     ///< Denoised glossy specular output UAV

	uint32_t width = 0u;
	uint32_t height = 0u;
	uint32_t frameIndex = 0u;

	float temporalAlpha = 0.1f;      ///< Minimum current-frame blend weight in [0.02, 1.0]
	float phiDepth = 1.0f;           ///< Slope-adaptive depth edge-stopping sensitivity
	float phiNormal = 128.0f;        ///< Normal cosine edge-stopping exponent
	float phiLuminance = 4.0f;       ///< Variance-guided luminance edge-stopping sigma
	uint32_t atrousIterations = 4u;  ///< Number of À-trous wavelet passes (0..5; typical 3..5)
	bool reverseZ = false;           ///< True when depthSRV stores Reverse-Z device depth (1 = near, 0 = far)
	bool resetHistory = false;       ///< Clears temporal history and restarts accumulation ramp
};

/**
 * @brief GPU constant buffer shared identically by DX12 SM 6.6 and DX11 SM 5.0 SVGF++ shaders.
 *
 * Byte layout is mirrored explicitly in:
 *   - package/Shaders/Common/UniversalDenoiser/DenoiserCommon.hlsli
 *   - package/Shaders/Common/UniversalDenoiser/DX12/DenoiserTemporal_SM66.cs.hlsl
 *   - package/Shaders/Common/UniversalDenoiser/DX12/DenoiserAtrous_SM66.cs.hlsl
 */
struct alignas(16) UniversalDenoiserCB
{
	uint32_t Width = 0u;
	uint32_t Height = 0u;
	uint32_t FrameIndex = 0u;
	uint32_t StepSize = 1u;

	float RcpWidth = 1.0f;
	float RcpHeight = 1.0f;
	float TemporalAlpha = 0.1f;
	float PhiDepth = 1.0f;

	float PhiNormal = 128.0f;
	float PhiLuminance = 4.0f;
	float HistoryMaxLength = 32.0f;
	float RoughnessLobeWeight = 1.0f;

	float CameraFar = 353840.0f;
	float CameraNear = 15.0f;
	float CameraRange = 353825.0f;
	float CameraFarNear = 5307600.0f;

	uint32_t ReverseZ = 0u;
	uint32_t ResetHistory = 0u;
	uint32_t IterationIndex = 0u;
	uint32_t IterationCount = 4u;

	uint32_t ChannelFlags = 0u;
	uint32_t WriteFinalOutput = 0u;
	uint32_t HistoryWritePass = 0u;
	uint32_t Pad0 = 0u;
};

static_assert(sizeof(UniversalDenoiserCB) == 96u, "UniversalDenoiserCB must be exactly 96 bytes");
static_assert(sizeof(UniversalDenoiserCB) % 16u == 0u, "UniversalDenoiserCB must be 16-byte aligned");
static_assert(offsetof(UniversalDenoiserCB, RcpWidth) == 16u);
static_assert(offsetof(UniversalDenoiserCB, PhiNormal) == 32u);
static_assert(offsetof(UniversalDenoiserCB, CameraFar) == 48u);
static_assert(offsetof(UniversalDenoiserCB, ReverseZ) == 64u);
static_assert(offsetof(UniversalDenoiserCB, ChannelFlags) == 80u);

/**
 * @brief Cross-vendor 3-tier spatio-temporal denoiser stack over DX12Bridge and D3D11.
 *
 * Architecture:
 *   - Tier 1 (NVIDIA RTX Probe): Dynamically probes sl.dlss_d.dll (Streamline DLSS Ray Reconstruction)
 *     with zero static linkage and safe graceful fallback when absent.
 *   - Tier 2 (AMD / Cross-Vendor MIT): Probes optional amd_fidelityfx_denoiser_dx12.dll AND executes
 *     a full self-contained DX12 SM 6.6 wave-optimized SVGF++ denoiser via DX12Bridge + DX12ShaderCache.
 *   - Tier 3 (Universal Fallback): Full matching DX11 SM 5.0 SVGF++ denoiser plus optional dynamic
 *     NRD.dll probe, guaranteeing out-of-the-box denoising on every GPU even without dxcompiler.dll.
 */
class UniversalDenoiser
{
public:
	/** @brief Probed runtime availability of each denoiser backend tier. */
	struct BackendAvailability
	{
		bool dlssRR = false;
		bool ffxDenoiser = false;
		bool dx12SM66 = false;
		bool nrd = false;
		bool dx11SM50 = false;
	};

	/** @brief Returns the process-wide UniversalDenoiser singleton. */
	static UniversalDenoiser* GetSingleton();

	/** @brief Isolated specular history so SSR and GI can denoise in the same frame. */
	static UniversalDenoiser* GetReflections();

	/**
	 * @brief Initializes device references, probes optional vendor DLLs, and prepares backend availability.
	 * @param device Active D3D11 device.
	 * @param context Active D3D11 immediate device context.
	 * @return True if at least one denoiser backend can execute, false on invalid device/context.
	 */
	bool Initialize(ID3D11Device* device, ID3D11DeviceContext* context);

	/** @brief Drains pending GPU work, releases all D3D11/D3D12 denoiser resources, and unloads owned probe DLLs. */
	void Shutdown();

	/** @brief Releases cached SM 5.0 and SM 6.6 shaders/PSOs and invalidates DX12ShaderCache entries for hot-reload. */
	void ClearShaderCache();

	/**
	 * @brief Runs spatio-temporal SVGF++ denoising across the supplied GI/AO/Specular channels.
	 *
	 * Preserves caller D3D11 compute shader state, handles resolution changes and history resets safely,
	 * and falls back gracefully down the 3-tier hierarchy whenever a requested tier is unavailable.
	 *
	 * @param desc Input/output views, viewport dimensions, and SVGF++ tuning parameters.
	 * @param requestedTier Preferred denoiser tier (defaults to DenoiserTier::Auto).
	 * @return True if denoising succeeded and outputs were written, false otherwise.
	 */
	bool Denoise(const DenoiserInputDesc& desc, DenoiserTier requestedTier = DenoiserTier::Auto);

	/** @brief Returns the denoiser tier that most recently executed (or best available before first dispatch). */
	DenoiserTier GetActiveTier() const;

	/** @brief Returns a human-readable label describing the active denoiser tier. */
	std::string GetActiveTierLabel() const;

	/** @brief Returns the probed availability snapshot for all 3 denoiser tiers and optional vendor DLLs. */
	BackendAvailability GetAvailability() const;

	/**
	 * @brief Draws localized ImGui controls and backend availability diagnostics for embedding in GI feature panels.
	 * @param selectedTier In/out user-selected DenoiserTier.
	 * @param temporalAlpha In/out minimum temporal blend weight [0.02, 1.0].
	 * @param atrousIterations In/out À-trous wavelet pass count [0, 5].
	 */
	void DrawControlsUI(DenoiserTier& selectedTier, float& temporalAlpha, uint32_t& atrousIterations);

private:
	UniversalDenoiser() = default;
	~UniversalDenoiser();

	UniversalDenoiser(const UniversalDenoiser&) = delete;
	UniversalDenoiser& operator=(const UniversalDenoiser&) = delete;

	struct DX11Resources;
	struct DX12Resources;
	struct VendorProbes;

	void ProbeVendorLibraries();
	void RefreshBackendAvailabilityLocked();
	DenoiserTier ResolvePreferredTierLocked(DenoiserTier requestedTier);
	bool ExecuteDX12SM66Locked(const DenoiserInputDesc& desc, const UniversalDenoiserCB& baseCB);
	bool ExecuteDX11SM50Locked(const DenoiserInputDesc& desc, const UniversalDenoiserCB& baseCB);
	bool CopyDepthToR32FDX11Locked(ID3D11ShaderResourceView* srcDepthSRV, ID3D11UnorderedAccessView* dstDepthUAV, const UniversalDenoiserCB& cbData);

	mutable std::mutex stateMutex;
	bool initialized = false;
	uint32_t adapterVendorId = 0u;
	uint32_t lastDenoisedFrame = UINT32_MAX;
	DenoiserTier activeTier = DenoiserTier::DX11SM50SVGF;
	DenoiserTier lastExecutedTier = DenoiserTier::Auto;
	BackendAvailability availability{};

	std::atomic<bool> queuedResetHistory{ false };
	bool loggedDlssFallback = false;
	bool loggedNrdFallback = false;

	winrt::com_ptr<ID3D11Device> d3d11Device;
	winrt::com_ptr<ID3D11DeviceContext> d3d11Context;

	std::unique_ptr<VendorProbes> vendorProbes;
	std::unique_ptr<DX11Resources> dx11;
	std::unique_ptr<DX12Resources> dx12;
};
