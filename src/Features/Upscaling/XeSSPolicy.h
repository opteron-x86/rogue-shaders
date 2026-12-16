#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace XeSSPolicy
{
	// Clean-room binary ABI definitions matching Intel XeSS SDK (libxess.dll / libxess_dx11.dll).
	struct ContextOpaque;
	using ContextHandle = ContextOpaque*;

	enum class QualitySetting : int32_t
	{
		UltraPerformance = 100,
		Performance = 101,
		Balanced = 102,
		Quality = 103,
		UltraQuality = 104,
		UltraQualityPlus = 105,
		AA = 106
	};

	enum InitFlags : uint32_t
	{
		kInitFlagNone = 0u,
		kInitFlagHighResMV = 1u << 0,
		kInitFlagInvertedDepth = 1u << 1,
		kInitFlagExposureScaleTexture = 1u << 2,
		kInitFlagResponsivePixelMask = 1u << 3,
		kInitFlagUseNDCVelocity = 1u << 4,
		kInitFlagExternalDescriptorHeap = 1u << 5,
		kInitFlagLDRInputColor = 1u << 6,
		kInitFlagJitteredMV = 1u << 7,
		kInitFlagEnableAutoExposure = 1u << 8
	};

	enum class Result : int32_t
	{
		WarningOldDriver = 2,
		WarningNonExistingFolder = 1,
		Success = 0,
		ErrorUnsupportedDevice = -1,
		ErrorUnsupportedDriver = -2,
		ErrorUninitialized = -3,
		ErrorInvalidArgument = -4,
		ErrorDeviceOutOfMemory = -5,
		ErrorDevice = -6,
		ErrorNotImplemented = -7,
		ErrorInvalidContext = -8,
		ErrorOperationInProgress = -9,
		ErrorUnsupported = -10,
		ErrorCantLoadLibrary = -11,
		ErrorWrongCallOrder = -12,
		ErrorUnknown = -1000
	};

	enum class LoggingLevel : int32_t
	{
		Debug = 0,
		Info = 1,
		Warning = 2,
		Error = 3
	};

	using LogCallback = void (*)(const char* message, LoggingLevel level);

#pragma pack(push, 8)
	struct Version
	{
		uint16_t major = 0;
		uint16_t minor = 0;
		uint16_t patch = 0;
		uint16_t reserved = 0;
	};

	struct Extent2D
	{
		uint32_t x = 0;
		uint32_t y = 0;
	};

	struct Properties
	{
		uint32_t requiredDescriptorCount = 0;
		uint64_t tempBufferHeapSize = 0;
		uint64_t tempTextureHeapSize = 0;
	};

	struct D3D12ExecuteParams
	{
		void* pColorTexture = nullptr;
		void* pVelocityTexture = nullptr;
		void* pDepthTexture = nullptr;
		void* pExposureScaleTexture = nullptr;
		void* pResponsivePixelMaskTexture = nullptr;
		void* pOutputTexture = nullptr;
		float jitterOffsetX = 0.0f;
		float jitterOffsetY = 0.0f;
		float exposureScale = 1.0f;
		uint32_t resetHistory = 0;
		uint32_t inputWidth = 0;
		uint32_t inputHeight = 0;
		Extent2D inputColorBase{};
		Extent2D inputMotionVectorBase{};
		Extent2D inputDepthBase{};
		Extent2D inputResponsiveMaskBase{};
		Extent2D reserved0{};
		Extent2D outputColorBase{};
		void* pDescriptorHeap = nullptr;
		uint32_t descriptorHeapOffset = 0;
	};

	struct D3D12InitParams
	{
		Extent2D outputResolution{};
		QualitySetting qualitySetting = QualitySetting::Quality;
		uint32_t initFlags = 0;
		uint32_t creationNodeMask = 0;
		uint32_t visibleNodeMask = 0;
		void* pTempBufferHeap = nullptr;
		uint64_t bufferHeapOffset = 0;
		void* pTempTextureHeap = nullptr;
		uint64_t textureHeapOffset = 0;
		void* pPipelineLibrary = nullptr;
	};

	struct D3D11ExecuteParams
	{
		void* pColorTexture = nullptr;
		void* pVelocityTexture = nullptr;
		void* pDepthTexture = nullptr;
		void* pExposureScaleTexture = nullptr;
		void* pResponsivePixelMaskTexture = nullptr;
		void* pOutputTexture = nullptr;
		float jitterOffsetX = 0.0f;
		float jitterOffsetY = 0.0f;
		float exposureScale = 1.0f;
		uint32_t resetHistory = 0;
		uint32_t inputWidth = 0;
		uint32_t inputHeight = 0;
		Extent2D inputColorBase{};
		Extent2D inputMotionVectorBase{};
		Extent2D inputDepthBase{};
		Extent2D inputResponsiveMaskBase{};
		Extent2D reserved0{};
		Extent2D outputColorBase{};
	};

	struct D3D11InitParams
	{
		Extent2D outputResolution{};
		QualitySetting qualitySetting = QualitySetting::Quality;
		uint32_t initFlags = 0;
	};
#pragma pack(pop)

	// Verify 64-bit binary ABI parity against libxess.dll / libxess_dx11.dll.
	static_assert(sizeof(QualitySetting) == 4);
	static_assert(sizeof(Result) == 4);
	static_assert(sizeof(LoggingLevel) == 4);
	static_assert(sizeof(Version) == 8);
	static_assert(sizeof(Extent2D) == 8);
	static_assert(sizeof(Properties) == 24);
	static_assert(offsetof(Properties, tempBufferHeapSize) == 8);
	static_assert(offsetof(Properties, tempTextureHeapSize) == 16);
	static_assert(sizeof(D3D12InitParams) == 64);
	static_assert(offsetof(D3D12InitParams, qualitySetting) == 8);
	static_assert(offsetof(D3D12InitParams, initFlags) == 12);
	static_assert(offsetof(D3D12InitParams, pTempBufferHeap) == 24);
	static_assert(offsetof(D3D12InitParams, pPipelineLibrary) == 56);
	static_assert(sizeof(D3D12ExecuteParams) == 136);
	static_assert(offsetof(D3D12ExecuteParams, pOutputTexture) == 40);
	static_assert(offsetof(D3D12ExecuteParams, jitterOffsetX) == 48);
	static_assert(offsetof(D3D12ExecuteParams, inputWidth) == 64);
	static_assert(offsetof(D3D12ExecuteParams, outputColorBase) == 112);
	static_assert(offsetof(D3D12ExecuteParams, pDescriptorHeap) == 120);
	static_assert(offsetof(D3D12ExecuteParams, descriptorHeapOffset) == 128);
	static_assert(sizeof(D3D11InitParams) == 16);
	static_assert(sizeof(D3D11ExecuteParams) == 120);
	static_assert(offsetof(D3D11ExecuteParams, outputColorBase) == 112);

	enum class BackendMode : uint32_t
	{
		kAuto = 0,  ///< Prefer DX12 via DX12Bridge (XMX on Intel Arc, DP4a on AMD/NVIDIA), fall back to DX11 on Intel Arc
		kDX12 = 1,  ///< DX12 via DX12Bridge (libxess.dll)
		kDX11 = 2   ///< Native DX11 (libxess_dx11.dll, Intel Arc GPUs only)
	};

	enum class ActivePath : uint32_t
	{
		kNone = 0,
		kDX12XMX = 1,   ///< DX12 via DX12Bridge with Intel XMX acceleration (XeFX loaded)
		kDX12DP4a = 2,  ///< DX12 via DX12Bridge with SM 6.4 DP4a shaders (AMD/NVIDIA/non-XMX)
		kDX11 = 3       ///< Native DX11 (libxess_dx11.dll, Intel Arc)
	};

	constexpr const char* ResultToString(Result a_result) noexcept
	{
		switch (a_result) {
		case Result::Success:
			return "SUCCESS";
		case Result::WarningNonExistingFolder:
			return "WARNING_NONEXISTING_FOLDER";
		case Result::WarningOldDriver:
			return "WARNING_OLD_DRIVER";
		case Result::ErrorUnsupportedDevice:
			return "ERROR_UNSUPPORTED_DEVICE";
		case Result::ErrorUnsupportedDriver:
			return "ERROR_UNSUPPORTED_DRIVER";
		case Result::ErrorUninitialized:
			return "ERROR_UNINITIALIZED";
		case Result::ErrorInvalidArgument:
			return "ERROR_INVALID_ARGUMENT";
		case Result::ErrorDeviceOutOfMemory:
			return "ERROR_DEVICE_OUT_OF_MEMORY";
		case Result::ErrorDevice:
			return "ERROR_DEVICE";
		case Result::ErrorNotImplemented:
			return "ERROR_NOT_IMPLEMENTED";
		case Result::ErrorInvalidContext:
			return "ERROR_INVALID_CONTEXT";
		case Result::ErrorOperationInProgress:
			return "ERROR_OPERATION_IN_PROGRESS";
		case Result::ErrorUnsupported:
			return "ERROR_UNSUPPORTED";
		case Result::ErrorCantLoadLibrary:
			return "ERROR_CANT_LOAD_LIBRARY";
		case Result::ErrorWrongCallOrder:
			return "ERROR_WRONG_CALL_ORDER";
		default:
			return "ERROR_UNKNOWN";
		}
	}

	/**
	 * @brief Maps Rogue Shaders' 5-tier Upscaling qualityMode (0=Native AA .. 4=Ultra Performance)
	 *        to Intel XeSS quality settings.
	 */
	constexpr QualitySetting MapQualityMode(uint32_t a_qualityMode) noexcept
	{
		switch (a_qualityMode) {
		case 0:
			return QualitySetting::AA;
		case 1:
			return QualitySetting::Quality;
		case 2:
			return QualitySetting::Balanced;
		case 3:
			return QualitySetting::Performance;
		case 4:
			return QualitySetting::UltraPerformance;
		default:
			return QualitySetting::Quality;
		}
	}

	/** @brief Returns XeSS 2.x/3.x default resolution scale ratios (output / input) for fallback before context init. */
	constexpr float FallbackUpscaleRatio(uint32_t a_qualityMode) noexcept
	{
		switch (a_qualityMode) {
		case 0:
			return 1.0f;
		case 1:
			return 1.7f;
		case 2:
			return 2.0f;
		case 3:
			return 2.3f;
		case 4:
			return 3.0f;
		default:
			return 1.7f;
		}
	}

	/** @brief Computes deterministic fallback input resolution matching XeSS 2.x/3.x scaling ratios. */
	inline Extent2D ComputeFallbackInputResolution(uint32_t a_displayWidth, uint32_t a_displayHeight, uint32_t a_qualityMode) noexcept
	{
		if (a_displayWidth == 0 || a_displayHeight == 0)
			return { 0u, 0u };
		if (a_qualityMode == 0)
			return { a_displayWidth, a_displayHeight };
		const float ratio = FallbackUpscaleRatio(a_qualityMode);
		const uint32_t w = std::clamp(static_cast<uint32_t>(std::lround(static_cast<double>(a_displayWidth) / ratio)), 1u, a_displayWidth);
		const uint32_t h = std::clamp(static_cast<uint32_t>(std::lround(static_cast<double>(a_displayHeight) / ratio)), 1u, a_displayHeight);
		return { w, h };
	}

	/**
	 * @brief Builds XeSS initialization flags for Skyrim's rendering pipeline.
	 *
	 * Uses NDC velocity mode (velocityScale = +2.0, -2.0) so UV-space backward motion vectors
	 * (prev_uv - curr_uv) map cleanly without resolution-rounding drift.
	 */
	constexpr uint32_t BuildInitFlags(bool a_reverseZ, bool a_ldrInputColor, bool a_useResponsiveMask) noexcept
	{
		uint32_t flags = kInitFlagUseNDCVelocity | kInitFlagEnableAutoExposure;
		if (a_reverseZ)
			flags |= kInitFlagInvertedDepth;
		if (a_ldrInputColor)
			flags |= kInitFlagLDRInputColor;
		if (a_useResponsiveMask)
			flags |= kInitFlagResponsivePixelMask;
		return flags;
	}

	// UpscaleMethod indices (must mirror Upscaling::UpscaleMethod enum values 0..4).
	constexpr uint32_t kMethodNone = 0u;
	constexpr uint32_t kMethodTAA = 1u;
	constexpr uint32_t kMethodFSR = 2u;
	constexpr uint32_t kMethodDLSS = 3u;
	constexpr uint32_t kMethodXeSS = 4u;
	constexpr uint32_t kMethodCount = 5u;

	/** @brief Sanitizes persisted Upscaling::Settings method indices, keeping kDLSS disallowed when DLSS is absent. */
	constexpr uint32_t SanitizeStoredMethod(uint32_t a_rawMethod, bool a_allowDLSS) noexcept
	{
		if (a_rawMethod >= kMethodCount)
			return kMethodFSR;
		if (!a_allowDLSS && a_rawMethod == kMethodDLSS)
			return kMethodFSR;
		return a_rawMethod;
	}

	/** @brief Maps a stored UpscaleMethod enum value to a compact dropdown index when DLSS may be hidden. */
	constexpr int MethodToComboIndex(uint32_t a_method, bool a_hasDLSS) noexcept
	{
		if (a_hasDLSS) {
			return a_method < kMethodCount ? static_cast<int>(a_method) : static_cast<int>(kMethodFSR);
		}
		switch (a_method) {
		case kMethodNone:
			return 0;
		case kMethodTAA:
			return 1;
		case kMethodFSR:
			return 2;
		case kMethodXeSS:
			return 3;
		default:
			return 2;
		}
	}

	/** @brief Maps a compact dropdown index back to a stable UpscaleMethod enum value. */
	constexpr uint32_t ComboIndexToMethod(int a_comboIndex, bool a_hasDLSS) noexcept
	{
		if (a_hasDLSS) {
			if (a_comboIndex < 0 || a_comboIndex >= static_cast<int>(kMethodCount))
				return kMethodFSR;
			return static_cast<uint32_t>(a_comboIndex);
		}
		switch (a_comboIndex) {
		case 0:
			return kMethodNone;
		case 1:
			return kMethodTAA;
		case 2:
			return kMethodFSR;
		case 3:
			return kMethodXeSS;
		default:
			return kMethodFSR;
		}
	}
}
