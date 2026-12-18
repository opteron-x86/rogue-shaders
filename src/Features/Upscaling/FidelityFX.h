#pragma once

#include <atomic>
#include <cstdint>
#include <d3d12.h>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <winrt/base.h>

#include <FidelityFX/host/backends/dx11/ffx_dx11.h>
#include <FidelityFX/host/ffx_fsr3.h>
#include <FidelityFX/host/ffx_interface.h>

#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <FidelityFX/api/include/ffx_api.hpp>
#include <FidelityFX/api/include/ffx_api_loader.h>
#include <FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.hpp>
#include <FidelityFX/framegeneration/include/ffx_framegeneration.hpp>
#include <FidelityFX/upscalers/include/dx12/ffx_api_upscale_dx12.hpp>

#include "../../Buffer.h"
#include "../../DX12/DX12SharedResource.h"
#include "../../State.h"
#include "Utils/Logging.h"

/**
 * @brief Manages AMD FidelityFX Super Resolution upscaling (native DX12 FSR 4.x/3.1 via DX12Bridge
 *        with automatic DX11 FSR 3.1 legacy fallback) and FSR 3/4 frame generation.
 */
class FidelityFX
{
public:
	~FidelityFX();

	// Shared by the SDK C++ wrappers and raw loader calls. Frame generation
	// can re-enter Dispatch through its callback on the calling thread.
	static inline std::recursive_mutex loaderMutex;

	static constexpr const wchar_t* PluginDir = L"Data\\Shaders\\Upscaling\\FidelityFX";

	/** @brief User-selectable FSR backend tier stored in Upscaling::Settings::fsrBackendMode. */
	enum class BackendMode : uint32_t
	{
		kAuto = 0,       ///< Auto (Highest Supported): DX12 FSR 4.x ML -> DX12 FSR 3.1 -> DX11 FSR 3.1
		kFSR4DX12 = 1,   ///< FSR 4.x (DX12 ML) with automatic fallback if unavailable
		kFSR31DX12 = 2,  ///< FSR 3.1 (DX12) via OverrideVersion with automatic DX11 fallback
		kFSR31DX11 = 3   ///< FSR 3.1 (DX11 Legacy) built-in path
	};

	/** @brief Active runtime upscaling path currently executing in FidelityFX::Upscale(). */
	enum class ActiveFSRPath : uint32_t
	{
		kNone = 0,
		kDX12FSR4 = 1,   ///< Native DX12 FSR 4.x ML upscaler via DX12Bridge
		kDX12FSR31 = 2,  ///< Native DX12 FSR 3.1 upscaler via DX12Bridge
		kDX11FSR31 = 3   ///< Legacy DX11 FSR 3.1 upscaler
	};

	/** @brief Version entry returned by ffx::Query(QueryDescGetVersions) for the DX12 upscaler. */
	struct VersionEntry
	{
		uint64_t id = 0;
		std::string name;
		uint32_t major = 0;
		uint32_t minor = 0;
		uint32_t patch = 0;
		bool isDriverProvided = false;
	};

	HMODULE module = nullptr;
	HMODULE upscalerModule = nullptr;

	ffx::Context swapChainContext{};
	ffx::Context frameGenContext{};
	ffx::Context dx12UpscaleContext{};
	FfxFsr3Context fsrContext[2]{};

	bool featureFSR3FG = false;
	bool featureDX12Upscaler = false;
	bool hasLoaderFunctions = false;

	// Track if FidelityFX is currently being used for frame generation
	bool isFrameGenActive = false;

	// Track HDR state for frame generation callback (needs to be accessible from static callback)
	// Using atomic for thread safety since async workloads may read this from different threads
	static inline std::atomic<bool> isHDRActive = false;
	static inline std::atomic<float> hdrPeakNits = 1000.0f;
	static inline std::atomic<bool> needsReset = false;

	// Track previous HDR parameters to detect changes that require FG reset
	bool prevHDRActive = false;
	float prevPeakNits = 1000.0f;

	// Cached DLL version info for FidelityFX plugin directory
	static std::vector<std::pair<std::string, std::string>> dllVersions;

	/** @brief Dynamically loads FidelityFX loader, upscaler, and frame generation DLLs from PluginDir. */
	void LoadFFX();

	/** @brief Creates the FidelityFX frame generation context for the current swap chain. */
	void SetupFrameGeneration();

	/**
	 * @brief Presents the current frame, optionally performing FidelityFX frame generation.
	 * @param a_useFrameGeneration Whether to enable frame generation for this present call.
	 * @param a_isHDR Whether HDR output is active, affecting color space configuration.
	 */
	void Present(bool a_useFrameGeneration, bool a_isHDR = false);

	/** @brief Queries and caches available DX12 upscaler provider versions via ffx::Query(GetVersions). */
	void QueryDX12UpscaleVersions();

	/** @brief Prepare translation-layer FSR 4 pipelines on the shader pool without touching the live FSR history. */
	void QueuePipelineWarmup();

	/** @brief Probes DX12 upscaler provider versions eagerly; actual FSR context creation is deferred to PrepareForEncode()/Upscale() once real dynamic render resolution is known. */
	void CreateFSRResources();

	/** @brief Destroys active DX12 and DX11 FSR upscaling contexts and shared interop textures. */
	void DestroyFSRResources();

	/**
	 * @brief Ensures FSR context and DX12 shared resources match the active frame before EncodeTexturesCS runs.
	 * @param a_upscalingTexture Skyrim kMAIN texture used to match format and display dimensions.
	 * @param a_motionVectors Skyrim kMOTION_VECTOR texture used to match motion vector format.
	 */
	void PrepareForEncode(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_motionVectors);

	/**
	 * @brief Returns the plain R32_FLOAT shared depth UAV when DX12 FSR is active so EncodeTexturesCS can populate it directly.
	 * @return D3D11 UAV for shared R32_FLOAT depth, or nullptr when running on DX11 legacy fallback.
	 */
	ID3D11UnorderedAccessView* GetSharedDepthUAV() const;

	/** @brief Records whether EncodeTexturesCS already populated the shared R32_FLOAT depth texture this frame. */
	void MarkDepthCopiedInEncode(bool a_copied) { depthCopiedInEncode = a_copied; }

	/** @brief Forces FSR context rebuild on the next frame (e.g. after changing FSR Backend mode in UI). */
	void NotifyBackendModeChanged();

	/**
	 * @brief Queries the DX12 FSR upscaler jitter phase count via FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT.
	 * @return True if populated by the active DX12 FSR context; false if caller should use the Halton fallback.
	 */
	bool QueryJitterPhaseCount(uint32_t a_renderWidth, uint32_t a_displayWidth, int32_t& a_outPhaseCount) const;

	/**
	 * @brief Queries the DX12 FSR upscaler subpixel jitter offset via FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET.
	 * @return True if populated by the active DX12 FSR context; false if caller should use the Halton fallback.
	 */
	bool QueryJitterOffset(int32_t a_index, int32_t a_phaseCount, float& a_outX, float& a_outY) const;

	/**
	 * @brief Dispatches FSR upscaling for the current frame (DX12 FSR 4.x/3.1 via DX12Bridge or DX11 FSR 3.1 fallback).
	 * @param a_upscalingTexture The input/output color texture (kMAIN) to upscale.
	 * @param a_reactiveMask Reactive mask identifying areas needing temporal stability.
	 * @param a_transparencyCompositionMask Mask for transparency and composition handling.
	 * @param a_motionVectors Per-pixel motion vectors for temporal reprojection.
	 * @param a_sharpness RCAS sharpening strength applied after upscaling.
	 */
	void Upscale(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_reactiveMask, ID3D11Resource* a_transparencyCompositionMask, ID3D11Resource* a_motionVectors, float a_sharpness);

	/** @brief Returns true when native DX12 FSR (4.x or 3.1) is currently active. */
	bool IsDX12UpscalingActive() const
	{
		return activeFSRPath == ActiveFSRPath::kDX12FSR4 || activeFSRPath == ActiveFSRPath::kDX12FSR31;
	}

	/** @brief Returns true if at least one FSR 4.x provider was enumerated by amd_fidelityfx_upscaler_dx12.dll. */
	bool HasFSR4Provider() const;

	/** @brief Returns the active runtime FSR upscaling path. */
	ActiveFSRPath GetActiveFSRPath() const { return activeFSRPath; }

	/** @brief Returns the active FSR provider version string (e.g. "4.1.2" or "3.1 (DX11 Legacy)"). */
	const std::string& GetActiveVersionString() const { return activeVersionString; }

	/** @brief Returns the active DX12 provider version ID, or 0 on DX11 fallback. */
	uint64_t GetActiveVersionId() const { return activeVersionId; }

	/** @brief Returns a human-readable explanation if DX12 FSR fell back or was bypassed, or empty when primary succeeded. */
	const std::string& GetDX12FallbackReason() const { return dx12FallbackReason; }

	/** @brief Returns all DX12 upscaler provider versions enumerated via ffx::Query(GetVersions). */
	const std::vector<VersionEntry>& GetAvailableDX12Versions() const { return availableDX12Versions; }

	uint32_t GetActiveRenderWidth() const { return activeRenderWidth; }
	uint32_t GetActiveRenderHeight() const { return activeRenderHeight; }
	uint32_t GetActiveDisplayWidth() const { return activeDisplayWidth; }
	uint32_t GetActiveDisplayHeight() const { return activeDisplayHeight; }

private:
	bool EnsureFSRContext(uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight, bool a_reverseZ);
	bool TryCreateDX12Context(uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight, bool a_reverseZ, BackendMode a_mode);
	bool CreateDX11FSRContext(uint32_t a_renderWidth, uint32_t a_renderHeight, uint32_t a_displayWidth, uint32_t a_displayHeight, bool a_reverseZ);
	void DestroyDX12FSRContext();
	void DestroyDX11FSRContext();
	bool EnsureDX12SharedTextures(
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		DXGI_FORMAT a_colorFormat,
		DXGI_FORMAT a_motionVectorFormat);
	void ReleaseDX12SharedTextures();
	bool CopyDepthToSharedR32F(ID3D11ShaderResourceView* a_depthSRV, uint32_t a_renderWidth, uint32_t a_renderHeight, bool& a_shadersPending);
	bool UpscaleDX12(
		ID3D11Resource* a_upscalingTexture,
		ID3D11Resource* a_reactiveMask,
		ID3D11Resource* a_transparencyCompositionMask,
		ID3D11Resource* a_motionVectors,
		ID3D11ShaderResourceView* a_depthSRV,
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		float a_sharpness,
		bool& a_shadersPending);
	void UpscaleDX11(
		ID3D11Resource* a_upscalingTexture,
		ID3D11Resource* a_reactiveMask,
		ID3D11Resource* a_transparencyCompositionMask,
		ID3D11Resource* a_motionVectors,
		ID3D11Resource* a_depthResource,
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		float a_sharpness);

	// Legacy DX11 FSR3 scratch buffer - freed in DestroyDX11FSRContext
	void* fsrScratchBuffer = nullptr;

	/** @brief Configuration for which DX11 FSR 3.1 context creation last failed. */
	struct DX11CreateFailure
	{
		bool valid = false;
		uint32_t renderWidth = 0;
		uint32_t renderHeight = 0;
		uint32_t displayWidth = 0;
		uint32_t displayHeight = 0;
		bool reverseZ = false;
		bool hdr = false;
	};
	// A configuration whose DX11 FSR 3.1 creation failed is not retried: EnsureFSRContext() runs
	// twice per frame, and each attempt allocates the full set of display-resolution SDK textures.
	// Cleared by DestroyFSRResources() and NotifyBackendModeChanged(), so an explicit user change
	// gets one fresh attempt.
	DX11CreateFailure dx11CreateFailure;

	// DX12 shared interop textures for native FSR 4.x / 3.1 execution via DX12Bridge
	DX12SharedTexture sharedColorIn;
	DX12SharedTexture sharedColorOut;
	DX12SharedTexture sharedDepth;
	DX12SharedTexture sharedMotionVectors;
	DX12SharedTexture sharedReactiveMask;
	DX12SharedTexture sharedTransparencyMask;

	uint32_t sharedRenderWidth = 0;
	uint32_t sharedRenderHeight = 0;
	uint32_t sharedDisplayWidth = 0;
	uint32_t sharedDisplayHeight = 0;
	DXGI_FORMAT sharedColorFormat = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT sharedMotionVectorFormat = DXGI_FORMAT_UNKNOWN;

	// Active context configuration tracking
	ActiveFSRPath activeFSRPath = ActiveFSRPath::kNone;
	BackendMode activeBackendMode = BackendMode::kAuto;
	uint32_t activeRenderWidth = 0;
	uint32_t activeRenderHeight = 0;
	uint32_t activeDisplayWidth = 0;
	uint32_t activeDisplayHeight = 0;
	bool activeReverseZ = false;
	bool dx12ResetPending = false;
	bool dx12RuntimeFaulted = false;
	bool depthCopiedInEncode = false;

	// Version enumeration and active provider diagnostics
	ID3D12Device* queriedDevice12 = nullptr;
	bool dx12VersionsQueried = false;
	std::vector<VersionEntry> availableDX12Versions;
	uint64_t activeVersionId = 0;
	std::string activeVersionString;
	std::string dx12FallbackReason;

	// Flags to prevent spamming the log with dispatch crash messages
	Util::OnceFlag fsrDispatchCrashLogged;
	Util::OnceFlag dx12DispatchErrorLogged;
};
