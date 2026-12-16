#pragma once

#include <cstdint>
#include <d3d11.h>
#include <d3d12.h>
#include <string>
#include <utility>
#include <vector>
#include <winrt/base.h>

#include "../../DX12/DX12SharedResource.h"
#include "Utils/Logging.h"
#include "XeSSPolicy.h"

/**
 * @brief Manages Intel XeSS Super Resolution upscaling (primary DX12 via DX12Bridge with
 *        libxess.dll for Intel XMX + AMD/NVIDIA DP4a, plus optional native DX11 fallback
 *        via libxess_dx11.dll on Intel Arc GPUs).
 */
class XeSS
{
public:
	static constexpr const wchar_t* PluginDir = L"Data\\Shaders\\Upscaling\\XeSS";

	using BackendMode = XeSSPolicy::BackendMode;
	using ActivePath = XeSSPolicy::ActivePath;

	HMODULE dx12Module = nullptr;
	HMODULE dx11Module = nullptr;

	bool featureDX12 = false;
	bool featureDX11 = false;

	// Cached DLL version info for XeSS plugin directory
	static std::vector<std::pair<std::string, std::string>> dllVersions;

	/** @brief Dynamically loads libxess.dll and optional libxess_dx11.dll from PluginDir. */
	void LoadXeSS();

	/** @brief Returns true if at least one XeSS runtime DLL (DX12 or DX11) loaded cleanly. */
	bool IsAvailable() const noexcept { return featureDX12 || featureDX11; }

	/** @brief Returns true if XeSS hit an unrecoverable fault on the current configuration. */
	bool HasRuntimeFaulted() const noexcept { return runtimeFaulted; }

	/** @brief Clears fault state and probes context availability (heavy init is deferred until real render dims). */
	void CreateResources();

	/** @brief Destroys active DX12 and DX11 XeSS contexts and shared interop textures. */
	void DestroyResources();

	/** @brief Forces context rebuild on next frame (e.g. after changing XeSS Backend mode in UI). */
	void NotifyBackendModeChanged();

	/**
	 * @brief Queries optimal input resolution for the given display size and quality preset.
	 *        Uses xessGetOptimalInputResolution when a context is ready, or XeSS 2.x/3.x
	 *        scaling ratios otherwise.
	 */
	bool QueryOptimalInputResolution(
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		uint32_t a_qualityMode,
		uint32_t& a_outRenderWidth,
		uint32_t& a_outRenderHeight);

	/**
	 * @brief Ensures XeSS context and DX12 shared resources match the active frame before EncodeTexturesCS runs.
	 */
	void PrepareForEncode(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_motionVectors);

	/**
	 * @brief Returns the plain R32_FLOAT shared depth UAV when DX12 XeSS is active so EncodeTexturesCS can populate it directly.
	 */
	ID3D11UnorderedAccessView* GetSharedDepthUAV() const;

	/** @brief Records whether EncodeTexturesCS already populated the shared R32_FLOAT depth texture this frame. */
	void MarkDepthCopiedInEncode(bool a_copied) { depthCopiedInEncode = a_copied; }

	/**
	 * @brief Dispatches XeSS upscaling for the current frame.
	 * @param a_upscalingTexture Skyrim kMAIN texture (render-res input; receives output unless a_outputTarget is provided).
	 * @param a_outputTarget Optional separate output target (e.g., Upscaling::sharpenerTexture when RCAS is enabled).
	 * @param a_reactiveMask Reactive/responsive pixel mask (R8_UNORM).
	 * @param a_motionVectors Per-pixel UV-space motion vectors (R16G16_FLOAT).
	 * @return True if XeSS executed cleanly; false if a fault occurred (caller falls back cleanly).
	 */
	bool Upscale(
		ID3D11Resource* a_upscalingTexture,
		ID3D11Resource* a_outputTarget,
		ID3D11Resource* a_reactiveMask,
		ID3D11Resource* a_motionVectors);

	ActivePath GetActivePath() const noexcept { return activePath; }
	bool IsDX12Active() const noexcept { return activePath == ActivePath::kDX12XMX || activePath == ActivePath::kDX12DP4a; }
	bool IsOldDriverWarning() const noexcept { return oldDriverWarning; }
	const std::string& GetSDKVersionString() const noexcept { return sdkVersionString; }
	const std::string& GetXeFXVersionString() const noexcept { return xefxVersionString; }
	const std::string& GetFallbackReason() const noexcept { return fallbackReason; }

	uint32_t GetActiveRenderWidth() const noexcept { return activeRenderWidth; }
	uint32_t GetActiveRenderHeight() const noexcept { return activeRenderHeight; }
	uint32_t GetActiveDisplayWidth() const noexcept { return activeDisplayWidth; }
	uint32_t GetActiveDisplayHeight() const noexcept { return activeDisplayHeight; }

private:
	bool EnsureContext(
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		uint32_t a_qualityMode,
		bool a_reverseZ,
		bool a_ldrColor);
	bool TryInitDX12(
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		uint32_t a_qualityMode,
		bool a_reverseZ,
		bool a_ldrColor);
	bool TryInitDX11(
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		uint32_t a_qualityMode,
		bool a_reverseZ,
		bool a_ldrColor);
	void DestroyDX12Context();
	void DestroyDX11Context();

	bool EnsureDX12SharedTextures(
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		DXGI_FORMAT a_colorFormat,
		DXGI_FORMAT a_motionVectorFormat);
	void ReleaseDX12SharedTextures();

	bool EnsureDX11ScratchTextures(
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight,
		DXGI_FORMAT a_colorFormat);
	void ReleaseDX11ScratchTextures();

	bool CopyDepthToRTV(ID3D11ShaderResourceView* a_depthSRV, ID3D11RenderTargetView* a_dstRTV, uint32_t a_renderWidth, uint32_t a_renderHeight);

	bool UpscaleDX12(
		ID3D11Resource* a_upscalingTexture,
		ID3D11Resource* a_outputTarget,
		ID3D11Resource* a_reactiveMask,
		ID3D11Resource* a_motionVectors,
		ID3D11ShaderResourceView* a_depthSRV,
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight);

	bool UpscaleDX11(
		ID3D11Resource* a_upscalingTexture,
		ID3D11Resource* a_outputTarget,
		ID3D11Resource* a_reactiveMask,
		ID3D11Resource* a_motionVectors,
		ID3D11ShaderResourceView* a_depthSRV,
		uint32_t a_renderWidth,
		uint32_t a_renderHeight,
		uint32_t a_displayWidth,
		uint32_t a_displayHeight);

	// Active SDK context handles
	XeSSPolicy::ContextHandle dx12Context = nullptr;
	XeSSPolicy::ContextHandle dx11Context = nullptr;

	// DX12 shared interop textures via DX12Bridge
	DX12SharedTexture sharedColorIn;
	DX12SharedTexture sharedColorOut;
	DX12SharedTexture sharedDepth;
	DX12SharedTexture sharedMotionVectors;
	DX12SharedTexture sharedReactiveMask;

	uint32_t sharedRenderWidth = 0;
	uint32_t sharedRenderHeight = 0;
	uint32_t sharedDisplayWidth = 0;
	uint32_t sharedDisplayHeight = 0;
	DXGI_FORMAT sharedColorFormat = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT sharedMotionVectorFormat = DXGI_FORMAT_UNKNOWN;

	// Native DX11 scratch textures (separate color input + R32_FLOAT depth so input/output never alias)
	winrt::com_ptr<ID3D11Texture2D> dx11ColorIn;
	winrt::com_ptr<ID3D11Texture2D> dx11ColorOut;
	winrt::com_ptr<ID3D11Texture2D> dx11DepthR32F;
	winrt::com_ptr<ID3D11RenderTargetView> dx11DepthRTV;
	uint32_t dx11RenderWidth = 0;
	uint32_t dx11RenderHeight = 0;
	uint32_t dx11DisplayWidth = 0;
	uint32_t dx11DisplayHeight = 0;
	DXGI_FORMAT dx11ColorFormat = DXGI_FORMAT_UNKNOWN;

	// Active configuration tracking
	ActivePath activePath = ActivePath::kNone;
	BackendMode activeBackendMode = BackendMode::kAuto;
	uint32_t activeQualityMode = UINT32_MAX;
	uint32_t activeRenderWidth = 0;
	uint32_t activeRenderHeight = 0;
	uint32_t activeDisplayWidth = 0;
	uint32_t activeDisplayHeight = 0;
	XeSSPolicy::Extent2D minInputRes{};
	XeSSPolicy::Extent2D maxInputRes{};
	bool activeReverseZ = false;
	bool activeLdrColor = false;
	bool resetPending = false;
	bool depthCopiedInEncode = false;
	bool dx12Faulted = false;
	bool dx11Faulted = false;
	bool runtimeFaulted = false;
	bool oldDriverWarning = false;
	bool dx12ContextInitialized = false;
	bool dx11ContextInitialized = false;

	std::string sdkVersionString;
	std::string xefxVersionString;
	std::string fallbackReason;

	Util::OnceFlag dispatchErrorLogged;
};
