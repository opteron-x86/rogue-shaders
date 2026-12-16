#include "XeSS.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <format>

#include "../../DX12/DX12Bridge.h"
#include "../../State.h"
#include "../../Utils/FileSystem.h"
#include "../ReverseZ.h"
#include "../Upscaling.h"

std::vector<std::pair<std::string, std::string>> XeSS::dllVersions = {};

namespace
{
	using namespace XeSSPolicy;

	struct DX12Exports
	{
		using PFN_GetVersion = Result (*)(Version*);
		using PFN_GetIntelXeFXVersion = Result (*)(ContextHandle, Version*);
		using PFN_GetOptimalInputResolution = Result (*)(ContextHandle, const Extent2D*, QualitySetting, Extent2D*, Extent2D*, Extent2D*);
		using PFN_DestroyContext = Result (*)(ContextHandle);
		using PFN_SetVelocityScale = Result (*)(ContextHandle, float, float);
		using PFN_SetExposureMultiplier = Result (*)(ContextHandle, float);
		using PFN_SetLoggingCallback = Result (*)(ContextHandle, LoggingLevel, LogCallback);
		using PFN_IsOptimalDriver = Result (*)(ContextHandle);
		using PFN_D3D12CreateContext = Result (*)(ID3D12Device*, ContextHandle*);
		using PFN_D3D12Init = Result (*)(ContextHandle, const D3D12InitParams*);
		using PFN_D3D12Execute = Result (*)(ContextHandle, ID3D12GraphicsCommandList*, const D3D12ExecuteParams*);

		PFN_GetVersion GetVersion = nullptr;
		PFN_GetIntelXeFXVersion GetIntelXeFXVersion = nullptr;
		PFN_GetOptimalInputResolution GetOptimalInputResolution = nullptr;
		PFN_DestroyContext DestroyContext = nullptr;
		PFN_SetVelocityScale SetVelocityScale = nullptr;
		PFN_SetExposureMultiplier SetExposureMultiplier = nullptr;
		PFN_SetLoggingCallback SetLoggingCallback = nullptr;
		PFN_IsOptimalDriver IsOptimalDriver = nullptr;
		PFN_D3D12CreateContext D3D12CreateContext = nullptr;
		PFN_D3D12Init D3D12Init = nullptr;
		PFN_D3D12Execute D3D12Execute = nullptr;

		bool IsValid() const noexcept
		{
			return GetVersion && DestroyContext && D3D12CreateContext && D3D12Init && D3D12Execute;
		}
	};

	struct DX11Exports
	{
		using PFN_GetVersion = Result (*)(Version*);
		using PFN_GetIntelXeFXVersion = Result (*)(ContextHandle, Version*);
		using PFN_GetOptimalInputResolution = Result (*)(ContextHandle, const Extent2D*, QualitySetting, Extent2D*, Extent2D*, Extent2D*);
		using PFN_DestroyContext = Result (*)(ContextHandle);
		using PFN_SetVelocityScale = Result (*)(ContextHandle, float, float);
		using PFN_SetExposureMultiplier = Result (*)(ContextHandle, float);
		using PFN_SetLoggingCallback = Result (*)(ContextHandle, LoggingLevel, LogCallback);
		using PFN_IsOptimalDriver = Result (*)(ContextHandle);
		using PFN_D3D11CreateContext = Result (*)(ID3D11Device*, ContextHandle*);
		using PFN_D3D11Init = Result (*)(ContextHandle, const D3D11InitParams*);
		using PFN_D3D11Execute = Result (*)(ContextHandle, const D3D11ExecuteParams*);

		PFN_GetVersion GetVersion = nullptr;
		PFN_GetIntelXeFXVersion GetIntelXeFXVersion = nullptr;
		PFN_GetOptimalInputResolution GetOptimalInputResolution = nullptr;
		PFN_DestroyContext DestroyContext = nullptr;
		PFN_SetVelocityScale SetVelocityScale = nullptr;
		PFN_SetExposureMultiplier SetExposureMultiplier = nullptr;
		PFN_SetLoggingCallback SetLoggingCallback = nullptr;
		PFN_IsOptimalDriver IsOptimalDriver = nullptr;
		PFN_D3D11CreateContext D3D11CreateContext = nullptr;
		PFN_D3D11Init D3D11Init = nullptr;
		PFN_D3D11Execute D3D11Execute = nullptr;

		bool IsValid() const noexcept
		{
			return GetVersion && DestroyContext && D3D11CreateContext && D3D11Init && D3D11Execute;
		}
	};

	DX12Exports g_dx12{};
	DX11Exports g_dx11{};

	void XeSSLogCallback(const char* a_message, LoggingLevel a_level)
	{
		if (!a_message || !*a_message)
			return;
		switch (a_level) {
		case LoggingLevel::Error:
			logger::error("[XeSS:SDK] {}", a_message);
			break;
		case LoggingLevel::Warning:
			logger::warn("[XeSS:SDK] {}", a_message);
			break;
		case LoggingLevel::Info:
			logger::info("[XeSS:SDK] {}", a_message);
			break;
		default:
			logger::debug("[XeSS:SDK] {}", a_message);
			break;
		}
	}

	// SEH-guarded wrappers around external DLL entry points (must not hold C++ objects with destructors).
	bool SafeDX12CreateContext(ID3D12Device* a_dev, ContextHandle* a_outCtx, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx12.D3D12CreateContext(a_dev, a_outCtx);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX12Init(ContextHandle a_ctx, const D3D12InitParams* a_params, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx12.D3D12Init(a_ctx, a_params);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX12Execute(ContextHandle a_ctx, ID3D12GraphicsCommandList* a_cmdList, const D3D12ExecuteParams* a_params, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx12.D3D12Execute(a_ctx, a_cmdList, a_params);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX12Destroy(ContextHandle a_ctx, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx12.DestroyContext(a_ctx);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX11CreateContext(ID3D11Device* a_dev, ContextHandle* a_outCtx, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx11.D3D11CreateContext(a_dev, a_outCtx);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX11Init(ContextHandle a_ctx, const D3D11InitParams* a_params, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx11.D3D11Init(a_ctx, a_params);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX11Execute(ContextHandle a_ctx, const D3D11ExecuteParams* a_params, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx11.D3D11Execute(a_ctx, a_params);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	bool SafeDX11Destroy(ContextHandle a_ctx, Result* a_outRc)
	{
		__try {
			*a_outRc = g_dx11.DestroyContext(a_ctx);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = Result::ErrorUnknown;
			return false;
		}
	}

	DXGI_FORMAT ResolveConcreteDXGIFormat(DXGI_FORMAT a_format) noexcept
	{
		switch (a_format) {
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return DXGI_FORMAT_R32G32B32A32_FLOAT;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R32G32_TYPELESS:
			return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R16G16_TYPELESS:
			return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
			return DXGI_FORMAT_B8G8R8A8_UNORM;
		case DXGI_FORMAT_R32_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_FLOAT;
		case DXGI_FORMAT_R8_TYPELESS:
			return DXGI_FORMAT_R8_UNORM;
		default:
			return a_format;
		}
	}

	bool IsLDRColorFormat(DXGI_FORMAT a_format) noexcept
	{
		switch (ResolveConcreteDXGIFormat(a_format)) {
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			return true;
		default:
			return false;
		}
	}

	DXGI_FORMAT QueryTexture2DFormat(ID3D11Resource* a_resource, DXGI_FORMAT a_fallback) noexcept
	{
		if (!a_resource)
			return a_fallback;
		winrt::com_ptr<ID3D11Texture2D> tex;
		if (FAILED(a_resource->QueryInterface(IID_PPV_ARGS(tex.put()))) || !tex)
			return a_fallback;
		D3D11_TEXTURE2D_DESC desc{};
		tex->GetDesc(&desc);
		return ResolveConcreteDXGIFormat(desc.Format);
	}

	bool ResolveUpscaleDimensions(
		ID3D11Resource* a_upscalingTexture,
		uint32_t& a_outRenderWidth,
		uint32_t& a_outRenderHeight,
		uint32_t& a_outDisplayWidth,
		uint32_t& a_outDisplayHeight) noexcept
	{
		if (!globals::game::graphicsState)
			return false;

		uint32_t displayWidth = static_cast<uint32_t>(globals::game::graphicsState->screenWidth);
		uint32_t displayHeight = static_cast<uint32_t>(globals::game::graphicsState->screenHeight);

		if (a_upscalingTexture) {
			winrt::com_ptr<ID3D11Texture2D> tex;
			if (SUCCEEDED(a_upscalingTexture->QueryInterface(IID_PPV_ARGS(tex.put()))) && tex) {
				D3D11_TEXTURE2D_DESC desc{};
				tex->GetDesc(&desc);
				if (desc.Width > 0 && desc.Height > 0) {
					displayWidth = desc.Width;
					displayHeight = desc.Height;
				}
			}
		}

		if (displayWidth == 0 || displayHeight == 0)
			return false;

		const float2 displaySize{ static_cast<float>(displayWidth), static_cast<float>(displayHeight) };
		const auto renderSize = Util::ConvertToDynamic(displaySize);

		a_outDisplayWidth = displayWidth;
		a_outDisplayHeight = displayHeight;
		a_outRenderWidth = std::clamp(static_cast<uint32_t>(std::lround(renderSize.x)), 1u, displayWidth);
		a_outRenderHeight = std::clamp(static_cast<uint32_t>(std::lround(renderSize.y)), 1u, displayHeight);
		return true;
	}

	bool CopyTexture2DRegionSafe(
		ID3D11DeviceContext* a_ctx,
		ID3D11Resource* a_dst,
		ID3D11Resource* a_src,
		uint32_t a_width,
		uint32_t a_height)
	{
		if (!a_ctx || !a_dst || !a_src || a_width == 0 || a_height == 0)
			return false;

		winrt::com_ptr<ID3D11Texture2D> dstTex;
		winrt::com_ptr<ID3D11Texture2D> srcTex;
		if (FAILED(a_dst->QueryInterface(IID_PPV_ARGS(dstTex.put()))) || !dstTex ||
			FAILED(a_src->QueryInterface(IID_PPV_ARGS(srcTex.put()))) || !srcTex) {
			return false;
		}

		D3D11_TEXTURE2D_DESC dstDesc{};
		D3D11_TEXTURE2D_DESC srcDesc{};
		dstTex->GetDesc(&dstDesc);
		srcTex->GetDesc(&srcDesc);

		const uint32_t copyW = std::min({ a_width, dstDesc.Width, srcDesc.Width });
		const uint32_t copyH = std::min({ a_height, dstDesc.Height, srcDesc.Height });
		if (copyW == 0 || copyH == 0)
			return false;

		if (copyW == dstDesc.Width && copyH == dstDesc.Height &&
			dstDesc.Width == srcDesc.Width && dstDesc.Height == srcDesc.Height &&
			dstDesc.MipLevels == srcDesc.MipLevels && dstDesc.ArraySize == srcDesc.ArraySize &&
			dstDesc.Format == srcDesc.Format) {
			a_ctx->CopyResource(a_dst, a_src);
			return true;
		}

		const D3D11_BOX srcBox{ 0u, 0u, 0u, copyW, copyH, 1u };
		a_ctx->CopySubresourceRegion(a_dst, 0u, 0u, 0u, 0u, a_src, 0u, &srcBox);
		return true;
	}

	class ScopedDepthCopyStateGuard
	{
	public:
		explicit ScopedDepthCopyStateGuard(ID3D11DeviceContext* a_ctx) :
			ctx(a_ctx)
		{
			if (!ctx)
				return;

			ID3D11RenderTargetView* rawRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawRTVs, savedDSV.put());
			for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
				savedRTVs[i].attach(rawRTVs[i]);

			ctx->OMGetBlendState(savedBlendState.put(), savedBlendFactor, &savedSampleMask);
			ctx->RSGetState(savedRasterizerState.put());
			savedNumViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
			ctx->RSGetViewports(&savedNumViewports, savedViewports);

			ctx->IAGetInputLayout(savedInputLayout.put());
			ctx->IAGetIndexBuffer(savedIndexBuffer.put(), &savedIndexFormat, &savedIndexOffset);
			ctx->IAGetPrimitiveTopology(&savedTopology);

			ctx->VSGetShader(savedVS.put(), nullptr, nullptr);
			ctx->PSGetShader(savedPS.put(), nullptr, nullptr);
			ctx->GSGetShader(savedGS.put(), nullptr, nullptr);
			ctx->HSGetShader(savedHS.put(), nullptr, nullptr);
			ctx->DSGetShader(savedDS.put(), nullptr, nullptr);
			ctx->PSGetShaderResources(0u, 1u, savedPSSRV0.put());
		}

		~ScopedDepthCopyStateGuard()
		{
			if (!ctx)
				return;

			ID3D11ShaderResourceView* nullSRV = nullptr;
			ctx->PSSetShaderResources(0u, 1u, &nullSRV);
			ctx->OMSetRenderTargets(0u, nullptr, nullptr);

			ID3D11RenderTargetView* rawRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
				rawRTVs[i] = savedRTVs[i].get();
			ctx->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawRTVs, savedDSV.get());
			ctx->OMSetBlendState(savedBlendState.get(), savedBlendFactor, savedSampleMask);
			ctx->RSSetState(savedRasterizerState.get());
			ctx->RSSetViewports(savedNumViewports, savedNumViewports > 0u ? savedViewports : nullptr);

			ctx->IASetInputLayout(savedInputLayout.get());
			ctx->IASetIndexBuffer(savedIndexBuffer.get(), savedIndexFormat, savedIndexOffset);
			ctx->IASetPrimitiveTopology(savedTopology);

			ctx->VSSetShader(savedVS.get(), nullptr, 0u);
			ctx->PSSetShader(savedPS.get(), nullptr, 0u);
			ctx->GSSetShader(savedGS.get(), nullptr, 0u);
			ctx->HSSetShader(savedHS.get(), nullptr, 0u);
			ctx->DSSetShader(savedDS.get(), nullptr, 0u);

			ID3D11ShaderResourceView* psSRV0 = savedPSSRV0.get();
			ctx->PSSetShaderResources(0u, 1u, &psSRV0);
		}

		ScopedDepthCopyStateGuard(const ScopedDepthCopyStateGuard&) = delete;
		ScopedDepthCopyStateGuard& operator=(const ScopedDepthCopyStateGuard&) = delete;

	private:
		ID3D11DeviceContext* ctx = nullptr;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> savedRTVs{};
		winrt::com_ptr<ID3D11DepthStencilView> savedDSV;
		winrt::com_ptr<ID3D11BlendState> savedBlendState;
		FLOAT savedBlendFactor[4]{};
		UINT savedSampleMask = 0xFFFFFFFFu;
		winrt::com_ptr<ID3D11RasterizerState> savedRasterizerState;
		UINT savedNumViewports = 0u;
		D3D11_VIEWPORT savedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		winrt::com_ptr<ID3D11InputLayout> savedInputLayout;
		winrt::com_ptr<ID3D11Buffer> savedIndexBuffer;
		DXGI_FORMAT savedIndexFormat = DXGI_FORMAT_UNKNOWN;
		UINT savedIndexOffset = 0u;
		D3D11_PRIMITIVE_TOPOLOGY savedTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		winrt::com_ptr<ID3D11VertexShader> savedVS;
		winrt::com_ptr<ID3D11PixelShader> savedPS;
		winrt::com_ptr<ID3D11GeometryShader> savedGS;
		winrt::com_ptr<ID3D11HullShader> savedHS;
		winrt::com_ptr<ID3D11DomainShader> savedDS;
		winrt::com_ptr<ID3D11ShaderResourceView> savedPSSRV0;
	};
}

void XeSS::LoadXeSS()
{
	const std::wstring pluginDirW(XeSS::PluginDir);

	const std::wstring dx12Path = pluginDirW + L"\\libxess.dll";
	dx12Module = LoadLibraryW(dx12Path.c_str());
	if (dx12Module) {
		g_dx12.GetVersion = reinterpret_cast<DX12Exports::PFN_GetVersion>(GetProcAddress(dx12Module, "xessGetVersion"));
		g_dx12.GetIntelXeFXVersion = reinterpret_cast<DX12Exports::PFN_GetIntelXeFXVersion>(GetProcAddress(dx12Module, "xessGetIntelXeFXVersion"));
		g_dx12.GetOptimalInputResolution = reinterpret_cast<DX12Exports::PFN_GetOptimalInputResolution>(GetProcAddress(dx12Module, "xessGetOptimalInputResolution"));
		g_dx12.DestroyContext = reinterpret_cast<DX12Exports::PFN_DestroyContext>(GetProcAddress(dx12Module, "xessDestroyContext"));
		g_dx12.SetVelocityScale = reinterpret_cast<DX12Exports::PFN_SetVelocityScale>(GetProcAddress(dx12Module, "xessSetVelocityScale"));
		g_dx12.SetExposureMultiplier = reinterpret_cast<DX12Exports::PFN_SetExposureMultiplier>(GetProcAddress(dx12Module, "xessSetExposureMultiplier"));
		g_dx12.SetLoggingCallback = reinterpret_cast<DX12Exports::PFN_SetLoggingCallback>(GetProcAddress(dx12Module, "xessSetLoggingCallback"));
		g_dx12.IsOptimalDriver = reinterpret_cast<DX12Exports::PFN_IsOptimalDriver>(GetProcAddress(dx12Module, "xessIsOptimalDriver"));
		g_dx12.D3D12CreateContext = reinterpret_cast<DX12Exports::PFN_D3D12CreateContext>(GetProcAddress(dx12Module, "xessD3D12CreateContext"));
		g_dx12.D3D12Init = reinterpret_cast<DX12Exports::PFN_D3D12Init>(GetProcAddress(dx12Module, "xessD3D12Init"));
		g_dx12.D3D12Execute = reinterpret_cast<DX12Exports::PFN_D3D12Execute>(GetProcAddress(dx12Module, "xessD3D12Execute"));
		featureDX12 = g_dx12.IsValid();
		if (featureDX12) {
			Version ver{};
			if (g_dx12.GetVersion(&ver) == Result::Success) {
				sdkVersionString = std::format("{}.{}.{}", ver.major, ver.minor, ver.patch);
				logger::info("[XeSS] Loaded libxess.dll (XeSS SR {})", sdkVersionString);
			} else {
				logger::info("[XeSS] Loaded libxess.dll");
			}
		} else {
			logger::error("[XeSS] libxess.dll loaded but missing required xessD3D12 exports");
		}
	}

	const std::wstring dx11Path = pluginDirW + L"\\libxess_dx11.dll";
	dx11Module = LoadLibraryW(dx11Path.c_str());
	if (dx11Module) {
		g_dx11.GetVersion = reinterpret_cast<DX11Exports::PFN_GetVersion>(GetProcAddress(dx11Module, "xessGetVersion"));
		g_dx11.GetIntelXeFXVersion = reinterpret_cast<DX11Exports::PFN_GetIntelXeFXVersion>(GetProcAddress(dx11Module, "xessGetIntelXeFXVersion"));
		g_dx11.GetOptimalInputResolution = reinterpret_cast<DX11Exports::PFN_GetOptimalInputResolution>(GetProcAddress(dx11Module, "xessGetOptimalInputResolution"));
		g_dx11.DestroyContext = reinterpret_cast<DX11Exports::PFN_DestroyContext>(GetProcAddress(dx11Module, "xessDestroyContext"));
		g_dx11.SetVelocityScale = reinterpret_cast<DX11Exports::PFN_SetVelocityScale>(GetProcAddress(dx11Module, "xessSetVelocityScale"));
		g_dx11.SetExposureMultiplier = reinterpret_cast<DX11Exports::PFN_SetExposureMultiplier>(GetProcAddress(dx11Module, "xessSetExposureMultiplier"));
		g_dx11.SetLoggingCallback = reinterpret_cast<DX11Exports::PFN_SetLoggingCallback>(GetProcAddress(dx11Module, "xessSetLoggingCallback"));
		g_dx11.IsOptimalDriver = reinterpret_cast<DX11Exports::PFN_IsOptimalDriver>(GetProcAddress(dx11Module, "xessIsOptimalDriver"));
		g_dx11.D3D11CreateContext = reinterpret_cast<DX11Exports::PFN_D3D11CreateContext>(GetProcAddress(dx11Module, "xessD3D11CreateContext"));
		g_dx11.D3D11Init = reinterpret_cast<DX11Exports::PFN_D3D11Init>(GetProcAddress(dx11Module, "xessD3D11Init"));
		g_dx11.D3D11Execute = reinterpret_cast<DX11Exports::PFN_D3D11Execute>(GetProcAddress(dx11Module, "xessD3D11Execute"));
		featureDX11 = g_dx11.IsValid();
		if (featureDX11) {
			Version ver{};
			if (sdkVersionString.empty() && g_dx11.GetVersion(&ver) == Result::Success) {
				sdkVersionString = std::format("{}.{}.{}", ver.major, ver.minor, ver.patch);
			}
			logger::info("[XeSS] Loaded libxess_dx11.dll (optional native DX11 Intel Arc backend)");
		} else {
			logger::warn("[XeSS] libxess_dx11.dll loaded but missing required xessD3D11 exports");
		}
	}

	std::filesystem::path pluginDir = std::filesystem::path(XeSS::PluginDir);
	XeSS::dllVersions = Util::EnumerateDllVersions(pluginDir);
	for (const auto& [name, versionStr] : XeSS::dllVersions)
		logger::info("[XeSS] {} version: {}", name, versionStr);

	if (!IsAvailable()) {
		fallbackReason = "libxess.dll not installed in Data\\Shaders\\Upscaling\\XeSS\\";
		logger::info("[XeSS] Not installed in Data\\Shaders\\Upscaling\\XeSS\\ (run tools/fetch_xess_sdk.py to install)");
	}
}

void XeSS::CreateResources()
{
	dx12Faulted = false;
	dx11Faulted = false;
	runtimeFaulted = false;
	dispatchErrorLogged.Reset();
	if (!IsAvailable()) {
		fallbackReason = "libxess.dll not installed in Data\\Shaders\\Upscaling\\XeSS\\";
	} else {
		fallbackReason.clear();
	}
}

void XeSS::DestroyDX12Context()
{
	if (dx12Context) {
		auto* bridge = DX12Bridge::GetSingleton();
		if (bridge && bridge->IsReady() && !globals::game::quitGame.load(std::memory_order_relaxed)) {
			const uint64_t val = bridge->SignalQueue();
			if (val > 0)
				bridge->WaitForFenceOnCPU(val, 2000);
		}

		Result rc = Result::Success;
		if (!SafeDX12Destroy(dx12Context, &rc) || rc != Result::Success) {
			logger::warn("[XeSS] Failed to destroy DX12 context cleanly ({})", ResultToString(rc));
		}
		dx12Context = nullptr;
	}
	dx12ContextInitialized = false;
	ReleaseDX12SharedTextures();
	depthCopiedInEncode = false;
}

void XeSS::DestroyDX11Context()
{
	if (dx11Context) {
		if (globals::d3d::context && !globals::game::quitGame.load(std::memory_order_relaxed))
			globals::d3d::context->Flush();

		Result rc = Result::Success;
		if (!SafeDX11Destroy(dx11Context, &rc) || rc != Result::Success) {
			logger::warn("[XeSS] Failed to destroy DX11 context cleanly ({})", ResultToString(rc));
		}
		dx11Context = nullptr;
	}
	dx11ContextInitialized = false;
	ReleaseDX11ScratchTextures();
}

void XeSS::DestroyResources()
{
	DestroyDX12Context();
	DestroyDX11Context();

	activePath = ActivePath::kNone;
	activeQualityMode = UINT32_MAX;
	activeRenderWidth = 0;
	activeRenderHeight = 0;
	activeDisplayWidth = 0;
	activeDisplayHeight = 0;
	minInputRes = {};
	maxInputRes = {};
	resetPending = false;
	xefxVersionString.clear();
	oldDriverWarning = false;
	dispatchErrorLogged.Reset();
}

void XeSS::NotifyBackendModeChanged()
{
	dx12Faulted = false;
	dx11Faulted = false;
	runtimeFaulted = false;
	fallbackReason.clear();
	DestroyDX12Context();
	DestroyDX11Context();
	activePath = ActivePath::kNone;
	activeQualityMode = UINT32_MAX;
	resetPending = true;
	dispatchErrorLogged.Reset();
}

bool XeSS::QueryOptimalInputResolution(
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	uint32_t a_qualityMode,
	uint32_t& a_outRenderWidth,
	uint32_t& a_outRenderHeight)
{
	if (a_displayWidth == 0 || a_displayHeight == 0)
		return false;

	const Extent2D outputRes{ a_displayWidth, a_displayHeight };
	const QualitySetting quality = MapQualityMode(a_qualityMode);

	Extent2D opt{}, mn{}, mx{};
	bool queried = false;
	if (dx12Context && g_dx12.GetOptimalInputResolution) {
		if (g_dx12.GetOptimalInputResolution(dx12Context, &outputRes, quality, &opt, &mn, &mx) == Result::Success && opt.x > 0 && opt.y > 0)
			queried = true;
	} else if (dx11Context && g_dx11.GetOptimalInputResolution) {
		if (g_dx11.GetOptimalInputResolution(dx11Context, &outputRes, quality, &opt, &mn, &mx) == Result::Success && opt.x > 0 && opt.y > 0)
			queried = true;
	}

	if (queried) {
		a_outRenderWidth = std::clamp(opt.x, 1u, a_displayWidth);
		a_outRenderHeight = std::clamp(opt.y, 1u, a_displayHeight);
		return true;
	}

	const Extent2D fallback = ComputeFallbackInputResolution(a_displayWidth, a_displayHeight, a_qualityMode);
	a_outRenderWidth = fallback.x;
	a_outRenderHeight = fallback.y;
	return fallback.x > 0 && fallback.y > 0;
}

bool XeSS::EnsureDX12SharedTextures(
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	DXGI_FORMAT a_colorFormat,
	DXGI_FORMAT a_motionVectorFormat)
{
	if (a_renderWidth == 0 || a_renderHeight == 0 || a_displayWidth == 0 || a_displayHeight == 0)
		return false;

	const DXGI_FORMAT colorFmt = ResolveConcreteDXGIFormat(a_colorFormat);
	const DXGI_FORMAT mvFmt = ResolveConcreteDXGIFormat(a_motionVectorFormat);

	if (sharedColorIn.IsValid() && sharedColorOut.IsValid() && sharedDepth.IsValid() &&
		sharedMotionVectors.IsValid() && sharedReactiveMask.IsValid() &&
		sharedRenderWidth == a_renderWidth && sharedRenderHeight == a_renderHeight &&
		sharedDisplayWidth == a_displayWidth && sharedDisplayHeight == a_displayHeight &&
		sharedColorFormat == colorFmt && sharedMotionVectorFormat == mvFmt) {
		return true;
	}

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady())
		return false;

	const bool hadExisting = sharedColorIn.IsValid() || sharedColorOut.IsValid() || sharedDepth.IsValid() ||
	                         sharedMotionVectors.IsValid() || sharedReactiveMask.IsValid();
	if (hadExisting && !globals::game::quitGame.load(std::memory_order_relaxed)) {
		const uint64_t val = bridge->SignalQueue();
		if (val > 0)
			bridge->WaitForFenceOnCPU(val, 2000);
	}

	ReleaseDX12SharedTextures();

	D3D11_TEXTURE2D_DESC desc{};
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.SampleDesc.Count = 1;
	desc.SampleDesc.Quality = 0;
	desc.Usage = D3D11_USAGE_DEFAULT;

	// Render-resolution HDR/LDR color input
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = colorFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedColorIn.Create(desc, "XeSS::DX12ColorIn")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Display-resolution color output (UAV required for XeSS compute write)
	desc.Width = a_displayWidth;
	desc.Height = a_displayHeight;
	desc.Format = colorFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (!sharedColorOut.Create(desc, "XeSS::DX12ColorOut")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Single-plane R32_FLOAT shared depth (never share multi-plane typeless depth-stencil across DX11/DX12)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = DXGI_FORMAT_R32_FLOAT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
	if (!sharedDepth.Create(desc, "XeSS::DX12DepthR32F")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Render-resolution motion vectors (R16G16_FLOAT)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = mvFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedMotionVectors.Create(desc, "XeSS::DX12MotionVectors")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Render-resolution responsive pixel mask (R8_UNORM)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = DXGI_FORMAT_R8_UNORM;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedReactiveMask.Create(desc, "XeSS::DX12ResponsiveMask")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	sharedRenderWidth = a_renderWidth;
	sharedRenderHeight = a_renderHeight;
	sharedDisplayWidth = a_displayWidth;
	sharedDisplayHeight = a_displayHeight;
	sharedColorFormat = colorFmt;
	sharedMotionVectorFormat = mvFmt;
	depthCopiedInEncode = false;

	logger::info("[XeSS] Created DX12 shared textures (Render: {}x{}, Display: {}x{}, ColorFmt={}, MVFmt={})",
		a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight,
		static_cast<uint32_t>(colorFmt), static_cast<uint32_t>(mvFmt));
	return true;
}

void XeSS::ReleaseDX12SharedTextures()
{
	sharedColorIn.Reset();
	sharedColorOut.Reset();
	sharedDepth.Reset();
	sharedMotionVectors.Reset();
	sharedReactiveMask.Reset();

	sharedRenderWidth = 0;
	sharedRenderHeight = 0;
	sharedDisplayWidth = 0;
	sharedDisplayHeight = 0;
	sharedColorFormat = DXGI_FORMAT_UNKNOWN;
	sharedMotionVectorFormat = DXGI_FORMAT_UNKNOWN;
	depthCopiedInEncode = false;
}

bool XeSS::EnsureDX11ScratchTextures(
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	DXGI_FORMAT a_colorFormat)
{
	const DXGI_FORMAT colorFmt = ResolveConcreteDXGIFormat(a_colorFormat);
	if (dx11ColorIn && dx11ColorOut && dx11DepthR32F && dx11DepthRTV &&
		dx11RenderWidth == a_renderWidth && dx11RenderHeight == a_renderHeight &&
		dx11DisplayWidth == a_displayWidth && dx11DisplayHeight == a_displayHeight &&
		dx11ColorFormat == colorFmt) {
		return true;
	}

	auto* device = globals::d3d::device;
	if (!device)
		return false;

	ReleaseDX11ScratchTextures();

	D3D11_TEXTURE2D_DESC desc{};
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;

	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = colorFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, dx11ColorIn.put()))) {
		ReleaseDX11ScratchTextures();
		return false;
	}
	Util::SetResourceName(dx11ColorIn.get(), "XeSS::DX11ColorIn");

	desc.Width = a_displayWidth;
	desc.Height = a_displayHeight;
	desc.Format = colorFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, dx11ColorOut.put()))) {
		ReleaseDX11ScratchTextures();
		return false;
	}
	Util::SetResourceName(dx11ColorOut.get(), "XeSS::DX11ColorOut");

	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = DXGI_FORMAT_R32_FLOAT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, dx11DepthR32F.put()))) {
		ReleaseDX11ScratchTextures();
		return false;
	}
	Util::SetResourceName(dx11DepthR32F.get(), "XeSS::DX11DepthR32F");

	D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
	rtvDesc.Format = DXGI_FORMAT_R32_FLOAT;
	rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
	if (FAILED(device->CreateRenderTargetView(dx11DepthR32F.get(), &rtvDesc, dx11DepthRTV.put()))) {
		ReleaseDX11ScratchTextures();
		return false;
	}

	dx11RenderWidth = a_renderWidth;
	dx11RenderHeight = a_renderHeight;
	dx11DisplayWidth = a_displayWidth;
	dx11DisplayHeight = a_displayHeight;
	dx11ColorFormat = colorFmt;
	return true;
}

void XeSS::ReleaseDX11ScratchTextures()
{
	dx11ColorIn = nullptr;
	dx11ColorOut = nullptr;
	dx11DepthR32F = nullptr;
	dx11DepthRTV = nullptr;
	dx11RenderWidth = 0;
	dx11RenderHeight = 0;
	dx11DisplayWidth = 0;
	dx11DisplayHeight = 0;
	dx11ColorFormat = DXGI_FORMAT_UNKNOWN;
}

bool XeSS::TryInitDX12(
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	uint32_t a_qualityMode,
	bool a_reverseZ,
	bool a_ldrColor)
{
	if (!featureDX12 || dx12Faulted)
		return false;

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady() || !bridge->GetDevice()) {
		fallbackReason = "DX12Bridge is unavailable";
		return false;
	}

	if (!dx12Context) {
		ContextHandle ctx = nullptr;
		Result rc = Result::ErrorUnknown;
		if (!SafeDX12CreateContext(bridge->GetDevice(), &ctx, &rc) || rc != Result::Success || !ctx) {
			fallbackReason = std::format("xessD3D12CreateContext failed ({})", ResultToString(rc));
			logger::warn("[XeSS] {}", fallbackReason);
			dx12Faulted = true;
			return false;
		}
		dx12Context = ctx;

		if (g_dx12.SetLoggingCallback)
			g_dx12.SetLoggingCallback(dx12Context, LoggingLevel::Warning, XeSSLogCallback);

		oldDriverWarning = false;
		if (g_dx12.IsOptimalDriver) {
			const Result drvRc = g_dx12.IsOptimalDriver(dx12Context);
			if (drvRc == Result::WarningOldDriver) {
				oldDriverWarning = true;
				logger::warn("[XeSS] Driver may be outdated for optimal XeSS performance/quality");
			}
		}

		xefxVersionString.clear();
		if (g_dx12.GetIntelXeFXVersion) {
			Version xefx{};
			if (g_dx12.GetIntelXeFXVersion(dx12Context, &xefx) == Result::Success &&
				(xefx.major != 0 || xefx.minor != 0 || xefx.patch != 0)) {
				xefxVersionString = std::format("{}.{}.{}", xefx.major, xefx.minor, xefx.patch);
			}
		}
	} else if (dx12ContextInitialized && !globals::game::quitGame.load(std::memory_order_relaxed)) {
		// Wait for any in-flight DX12 XeSS execution before re-initializing the context.
		const uint64_t val = bridge->SignalQueue();
		if (val > 0)
			bridge->WaitForFenceOnCPU(val, 2000);
	}

	const Extent2D outputRes{ a_displayWidth, a_displayHeight };
	const QualitySetting quality = MapQualityMode(a_qualityMode);

	D3D12InitParams initParams{};
	initParams.outputResolution = outputRes;
	initParams.qualitySetting = quality;
	initParams.initFlags = BuildInitFlags(a_reverseZ, a_ldrColor, /*a_useResponsiveMask=*/true);

	Result rc = Result::ErrorUnknown;
	if (!SafeDX12Init(dx12Context, &initParams, &rc) || rc != Result::Success) {
		fallbackReason = std::format("xessD3D12Init failed ({})", ResultToString(rc));
		logger::error("[XeSS] {}", fallbackReason);
		dx12Faulted = true;
		DestroyDX12Context();
		return false;
	}

	// Skyrim kMOTION_VECTOR stores backward UV delta (prev_uv - curr_uv, +X right, +Y down).
	// With XESS_INIT_FLAG_USE_NDC_VELOCITY, scale (+2.0, -2.0) maps UV deltas into NDC deltas
	// independent of render resolution rounding.
	if (g_dx12.SetVelocityScale)
		g_dx12.SetVelocityScale(dx12Context, 2.0f, -2.0f);

	minInputRes = {};
	maxInputRes = {};
	if (g_dx12.GetOptimalInputResolution) {
		Extent2D opt{};
		g_dx12.GetOptimalInputResolution(dx12Context, &outputRes, quality, &opt, &minInputRes, &maxInputRes);
	}

	dx12ContextInitialized = true;
	activePath = !xefxVersionString.empty() ? ActivePath::kDX12XMX : ActivePath::kDX12DP4a;
	activeDisplayWidth = a_displayWidth;
	activeDisplayHeight = a_displayHeight;
	activeQualityMode = a_qualityMode;
	activeReverseZ = a_reverseZ;
	activeLdrColor = a_ldrColor;
	resetPending = true;
	fallbackReason.clear();

	logger::info("[XeSS] Initialized DX12 {} context (SDK={}, XeFX={}, Display={}x{}, Quality={}, ReverseZ={}, LDR={})",
		activePath == ActivePath::kDX12XMX ? "XMX" : "DP4a",
		sdkVersionString.empty() ? "unknown" : sdkVersionString,
		xefxVersionString.empty() ? "none" : xefxVersionString,
		a_displayWidth, a_displayHeight, a_qualityMode, a_reverseZ, a_ldrColor);
	return true;
}

bool XeSS::TryInitDX11(
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	uint32_t a_qualityMode,
	bool a_reverseZ,
	bool a_ldrColor)
{
	if (!featureDX11 || dx11Faulted || !globals::d3d::device)
		return false;

	if (!dx11Context) {
		ContextHandle ctx = nullptr;
		Result rc = Result::ErrorUnknown;
		if (!SafeDX11CreateContext(globals::d3d::device, &ctx, &rc) || rc != Result::Success || !ctx) {
			if (fallbackReason.empty())
				fallbackReason = std::format("xessD3D11CreateContext failed ({}; DX11 XeSS requires Intel Arc)", ResultToString(rc));
			logger::info("[XeSS] Native DX11 context unavailable ({})", ResultToString(rc));
			dx11Faulted = true;
			return false;
		}
		dx11Context = ctx;

		if (g_dx11.SetLoggingCallback)
			g_dx11.SetLoggingCallback(dx11Context, LoggingLevel::Warning, XeSSLogCallback);
	} else if (dx11ContextInitialized && globals::d3d::context && !globals::game::quitGame.load(std::memory_order_relaxed)) {
		globals::d3d::context->Flush();
	}

	const Extent2D outputRes{ a_displayWidth, a_displayHeight };
	const QualitySetting quality = MapQualityMode(a_qualityMode);

	D3D11InitParams initParams{};
	initParams.outputResolution = outputRes;
	initParams.qualitySetting = quality;
	initParams.initFlags = BuildInitFlags(a_reverseZ, a_ldrColor, /*a_useResponsiveMask=*/true);

	Result rc = Result::ErrorUnknown;
	if (!SafeDX11Init(dx11Context, &initParams, &rc) || rc != Result::Success) {
		fallbackReason = std::format("xessD3D11Init failed ({})", ResultToString(rc));
		logger::error("[XeSS] {}", fallbackReason);
		dx11Faulted = true;
		DestroyDX11Context();
		return false;
	}

	if (g_dx11.SetVelocityScale)
		g_dx11.SetVelocityScale(dx11Context, 2.0f, -2.0f);

	minInputRes = {};
	maxInputRes = {};
	if (g_dx11.GetOptimalInputResolution) {
		Extent2D opt{};
		g_dx11.GetOptimalInputResolution(dx11Context, &outputRes, quality, &opt, &minInputRes, &maxInputRes);
	}

	dx11ContextInitialized = true;
	activePath = ActivePath::kDX11;
	activeDisplayWidth = a_displayWidth;
	activeDisplayHeight = a_displayHeight;
	activeQualityMode = a_qualityMode;
	activeReverseZ = a_reverseZ;
	activeLdrColor = a_ldrColor;
	resetPending = true;
	fallbackReason.clear();

	logger::info("[XeSS] Initialized native DX11 context (SDK={}, Display={}x{}, Quality={}, ReverseZ={}, LDR={})",
		sdkVersionString.empty() ? "unknown" : sdkVersionString,
		a_displayWidth, a_displayHeight, a_qualityMode, a_reverseZ, a_ldrColor);
	return true;
}

bool XeSS::EnsureContext(
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	uint32_t a_qualityMode,
	bool a_reverseZ,
	bool a_ldrColor)
{
	if (a_displayWidth == 0 || a_displayHeight == 0 || a_renderWidth == 0 || a_renderHeight == 0)
		return false;

	const auto& upscalingSettings = globals::features::upscaling.settings;
	const auto requestedMode = static_cast<BackendMode>(std::min(upscalingSettings.xessBackendMode, 2u));

	const bool matchesCurrent = (activePath != ActivePath::kNone) &&
	                            (activeBackendMode == requestedMode) &&
	                            (activeDisplayWidth == a_displayWidth) &&
	                            (activeDisplayHeight == a_displayHeight) &&
	                            (activeQualityMode == a_qualityMode) &&
	                            (activeReverseZ == a_reverseZ) &&
	                            (activeLdrColor == a_ldrColor);

	if (matchesCurrent) {
		activeRenderWidth = a_renderWidth;
		activeRenderHeight = a_renderHeight;
		if (IsDX12Active() && dx12Context && dx12ContextInitialized)
			return true;
		if (activePath == ActivePath::kDX11 && dx11Context && dx11ContextInitialized)
			return true;
	}

	activeBackendMode = requestedMode;

	// Re-init in place if the same backend is already created (quality preset re-init is cheap in XeSS).
	if (requestedMode == BackendMode::kAuto || requestedMode == BackendMode::kDX12) {
		DestroyDX11Context();
		if (TryInitDX12(a_displayWidth, a_displayHeight, a_qualityMode, a_reverseZ, a_ldrColor)) {
			activeRenderWidth = a_renderWidth;
			activeRenderHeight = a_renderHeight;
			return true;
		}
		if (requestedMode == BackendMode::kDX12) {
			activePath = ActivePath::kNone;
			runtimeFaulted = true;
			return false;
		}
	}

	if (requestedMode == BackendMode::kAuto || requestedMode == BackendMode::kDX11) {
		DestroyDX12Context();
		if (TryInitDX11(a_displayWidth, a_displayHeight, a_qualityMode, a_reverseZ, a_ldrColor)) {
			activeRenderWidth = a_renderWidth;
			activeRenderHeight = a_renderHeight;
			return true;
		}
	}

	activePath = ActivePath::kNone;
	runtimeFaulted = true;
	if (fallbackReason.empty())
		fallbackReason = "No compatible XeSS backend could initialize on this GPU";
	return false;
}

void XeSS::PrepareForEncode(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_motionVectors)
{
	depthCopiedInEncode = false;

	uint32_t renderWidth = 0;
	uint32_t renderHeight = 0;
	uint32_t displayWidth = 0;
	uint32_t displayHeight = 0;
	if (!ResolveUpscaleDimensions(a_upscalingTexture, renderWidth, renderHeight, displayWidth, displayHeight))
		return;

	const DXGI_FORMAT colorFmt = QueryTexture2DFormat(a_upscalingTexture, DXGI_FORMAT_R16G16B16A16_FLOAT);
	const DXGI_FORMAT mvFmt = QueryTexture2DFormat(a_motionVectors, DXGI_FORMAT_R16G16_FLOAT);
	const bool reverseZ = globals::features::reverseZ.IsActive();
	const bool ldrColor = IsLDRColorFormat(colorFmt);
	const uint32_t qualityMode = globals::features::upscaling.settings.qualityMode;

	if (!EnsureContext(renderWidth, renderHeight, displayWidth, displayHeight, qualityMode, reverseZ, ldrColor))
		return;

	if (minInputRes.x > 0 && maxInputRes.x >= minInputRes.x)
		renderWidth = std::clamp(renderWidth, minInputRes.x, maxInputRes.x);
	if (minInputRes.y > 0 && maxInputRes.y >= minInputRes.y)
		renderHeight = std::clamp(renderHeight, minInputRes.y, maxInputRes.y);
	activeRenderWidth = renderWidth;
	activeRenderHeight = renderHeight;

	if (IsDX12Active()) {
		if (!EnsureDX12SharedTextures(renderWidth, renderHeight, displayWidth, displayHeight, colorFmt, mvFmt)) {
			logger::warn("[XeSS] Failed to allocate DX12 shared textures");
			dx12Faulted = true;
			fallbackReason = "Failed to create DX12 shared interop textures";
			DestroyDX12Context();
			activePath = ActivePath::kNone;
			if (!TryInitDX11(displayWidth, displayHeight, qualityMode, reverseZ, ldrColor))
				runtimeFaulted = true;
		}
	}
}

ID3D11UnorderedAccessView* XeSS::GetSharedDepthUAV() const
{
	if (!IsDX12Active() || !sharedDepth.IsValid())
		return nullptr;
	return sharedDepth.GetUAV();
}

bool XeSS::CopyDepthToRTV(ID3D11ShaderResourceView* a_depthSRV, ID3D11RenderTargetView* a_dstRTV, uint32_t a_renderWidth, uint32_t a_renderHeight)
{
	auto& upscaling = globals::features::upscaling;
	auto* context = globals::d3d::context;
	auto* vs = upscaling.GetUpscaleVS();
	auto* ps = upscaling.GetCopyDepthToSharedBufferPS();

	if (!context || !a_depthSRV || !a_dstRTV || !vs || !ps || !upscaling.upscaleRasterizerState || !upscaling.upscaleBlendState)
		return false;

	ScopedDepthCopyStateGuard stateGuard(context);

	ID3D11RenderTargetView* rtvs[1] = { a_dstRTV };
	context->OMSetRenderTargets(1, rtvs, nullptr);

	D3D11_VIEWPORT viewport{};
	viewport.TopLeftX = 0.0f;
	viewport.TopLeftY = 0.0f;
	viewport.Width = static_cast<float>(a_renderWidth);
	viewport.Height = static_cast<float>(a_renderHeight);
	viewport.MinDepth = 0.0f;
	viewport.MaxDepth = 1.0f;
	context->RSSetViewports(1, &viewport);

	context->IASetInputLayout(nullptr);
	context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	context->VSSetShader(vs, nullptr, 0);
	context->GSSetShader(nullptr, nullptr, 0);
	context->HSSetShader(nullptr, nullptr, 0);
	context->DSSetShader(nullptr, nullptr, 0);
	context->RSSetState(upscaling.upscaleRasterizerState.get());
	context->OMSetBlendState(upscaling.upscaleBlendState.get(), nullptr, 0xffffffff);

	ID3D11ShaderResourceView* srvs[1] = { a_depthSRV };
	context->PSSetShaderResources(0, 1, srvs);

	context->PSSetShader(ps, nullptr, 0);
	context->Draw(3, 0);
	return true;
}

bool XeSS::UpscaleDX12(
	ID3D11Resource* a_upscalingTexture,
	ID3D11Resource* a_outputTarget,
	ID3D11Resource* a_reactiveMask,
	ID3D11Resource* a_motionVectors,
	ID3D11ShaderResourceView* a_depthSRV,
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight)
{
	auto* bridge = DX12Bridge::GetSingleton();
	auto* context = globals::d3d::context;
	if (!bridge || !bridge->IsReady() || !context || !dx12Context || !dx12ContextInitialized)
		return false;

	const DXGI_FORMAT colorFmt = QueryTexture2DFormat(a_upscalingTexture, DXGI_FORMAT_R16G16B16A16_FLOAT);
	const DXGI_FORMAT mvFmt = QueryTexture2DFormat(a_motionVectors, DXGI_FORMAT_R16G16_FLOAT);

	if (!EnsureDX12SharedTextures(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, colorFmt, mvFmt)) {
		fallbackReason = "Failed to allocate DX12 shared XeSS textures";
		return false;
	}

	if (!CopyTexture2DRegionSafe(context, sharedColorIn.GetResource11(), a_upscalingTexture, a_renderWidth, a_renderHeight) ||
		!CopyTexture2DRegionSafe(context, sharedMotionVectors.GetResource11(), a_motionVectors, a_renderWidth, a_renderHeight)) {
		fallbackReason = "Failed to copy color/motion inputs to DX12 shared textures";
		return false;
	}

	const bool hasReactive = a_reactiveMask && CopyTexture2DRegionSafe(context, sharedReactiveMask.GetResource11(), a_reactiveMask, a_renderWidth, a_renderHeight);

	const bool copiedInEncode = depthCopiedInEncode;
	depthCopiedInEncode = false;
	if (!copiedInEncode && !CopyDepthToRTV(a_depthSRV, sharedDepth.GetRTV(), a_renderWidth, a_renderHeight)) {
		fallbackReason = "Failed to copy depth to shared R32_FLOAT texture";
		return false;
	}

	auto& upscaling = globals::features::upscaling;
	const auto jitter = upscaling.jitter;
	const float preExposure = (globals::state->preExposure > 0.0f) ? globals::state->preExposure : 1.0f;
	const bool resetHistory = globals::state->ShouldResetHistory() || resetPending;

	if (g_dx12.SetExposureMultiplier)
		g_dx12.SetExposureMultiplier(dx12Context, activeLdrColor ? 1.0f : (1.0f / preExposure));

	bool dispatchSehOk = false;
	Result dispatchRc = Result::ErrorUnknown;

	const bool passOk = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			sharedColorIn.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sharedDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sharedMotionVectors.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasReactive)
				sharedReactiveMask.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sharedColorOut.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			D3D12ExecuteParams execParams{};
			execParams.pColorTexture = sharedColorIn.GetResource12();
			execParams.pVelocityTexture = sharedMotionVectors.GetResource12();
			execParams.pDepthTexture = sharedDepth.GetResource12();
			execParams.pExposureScaleTexture = nullptr;
			execParams.pResponsivePixelMaskTexture = hasReactive ? sharedReactiveMask.GetResource12() : nullptr;
			execParams.pOutputTexture = sharedColorOut.GetResource12();
			execParams.jitterOffsetX = -jitter.x;
			execParams.jitterOffsetY = -jitter.y;
			execParams.exposureScale = 1.0f;
			execParams.resetHistory = resetHistory ? 1u : 0u;
			execParams.inputWidth = a_renderWidth;
			execParams.inputHeight = a_renderHeight;

			dispatchSehOk = SafeDX12Execute(dx12Context, a_cmdList, &execParams, &dispatchRc);

			sharedColorIn.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			sharedDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			sharedMotionVectors.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasReactive)
				sharedReactiveMask.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			sharedColorOut.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/false);

	if (!passOk || !dispatchSehOk || dispatchRc != Result::Success) {
		if (dispatchErrorLogged.First()) {
			logger::error("[XeSS] DX12 dispatch failed (passOk={}, sehOk={}, rc={})",
				passOk, dispatchSehOk, ResultToString(dispatchRc));
		}
		dx12Faulted = true;
		fallbackReason = !passOk        ? "DX12Bridge::ExecuteComputePass failed" :
		                 !dispatchSehOk ? "XeSS DX12 dispatch raised an exception" :
		                                  std::format("xessD3D12Execute failed ({})", ResultToString(dispatchRc));
		DestroyDX12Context();
		activePath = ActivePath::kNone;
		return false;
	}

	resetPending = false;

	ID3D11Resource* finalDest = a_outputTarget ? a_outputTarget : a_upscalingTexture;
	if (!CopyTexture2DRegionSafe(context, finalDest, sharedColorOut.GetResource11(), a_displayWidth, a_displayHeight)) {
		fallbackReason = "Failed to copy DX12 XeSS output back to D3D11 target";
		return false;
	}

	return true;
}

bool XeSS::UpscaleDX11(
	ID3D11Resource* a_upscalingTexture,
	ID3D11Resource* a_outputTarget,
	ID3D11Resource* a_reactiveMask,
	ID3D11Resource* a_motionVectors,
	ID3D11ShaderResourceView* a_depthSRV,
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight)
{
	auto* context = globals::d3d::context;
	if (!context || !dx11Context || !dx11ContextInitialized)
		return false;

	const DXGI_FORMAT colorFmt = QueryTexture2DFormat(a_upscalingTexture, DXGI_FORMAT_R16G16B16A16_FLOAT);
	if (!EnsureDX11ScratchTextures(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, colorFmt)) {
		fallbackReason = "Failed to allocate DX11 scratch textures for XeSS";
		return false;
	}

	if (!CopyTexture2DRegionSafe(context, dx11ColorIn.get(), a_upscalingTexture, a_renderWidth, a_renderHeight)) {
		fallbackReason = "Failed to copy color input for DX11 XeSS";
		return false;
	}

	if (!CopyDepthToRTV(a_depthSRV, dx11DepthRTV.get(), a_renderWidth, a_renderHeight)) {
		fallbackReason = "Failed to copy depth for DX11 XeSS";
		return false;
	}

	auto& upscaling = globals::features::upscaling;
	const auto jitter = upscaling.jitter;
	const float preExposure = (globals::state->preExposure > 0.0f) ? globals::state->preExposure : 1.0f;
	const bool resetHistory = globals::state->ShouldResetHistory() || resetPending;

	if (g_dx11.SetExposureMultiplier)
		g_dx11.SetExposureMultiplier(dx11Context, activeLdrColor ? 1.0f : (1.0f / preExposure));

	ID3D11Resource* outRes = a_outputTarget ? a_outputTarget : dx11ColorOut.get();

	D3D11ExecuteParams execParams{};
	execParams.pColorTexture = dx11ColorIn.get();
	execParams.pVelocityTexture = a_motionVectors;
	execParams.pDepthTexture = dx11DepthR32F.get();
	execParams.pExposureScaleTexture = nullptr;
	execParams.pResponsivePixelMaskTexture = a_reactiveMask;
	execParams.pOutputTexture = outRes;
	execParams.jitterOffsetX = -jitter.x;
	execParams.jitterOffsetY = -jitter.y;
	execParams.exposureScale = 1.0f;
	execParams.resetHistory = resetHistory ? 1u : 0u;
	execParams.inputWidth = a_renderWidth;
	execParams.inputHeight = a_renderHeight;

	Result dispatchRc = Result::ErrorUnknown;
	const bool sehOk = SafeDX11Execute(dx11Context, &execParams, &dispatchRc);
	if (!sehOk || dispatchRc != Result::Success) {
		if (dispatchErrorLogged.First()) {
			logger::error("[XeSS] DX11 dispatch failed (sehOk={}, rc={})", sehOk, ResultToString(dispatchRc));
		}
		dx11Faulted = true;
		fallbackReason = !sehOk ? "XeSS DX11 dispatch raised an exception" :
		                          std::format("xessD3D11Execute failed ({})", ResultToString(dispatchRc));
		DestroyDX11Context();
		activePath = ActivePath::kNone;
		return false;
	}

	resetPending = false;

	if (!a_outputTarget) {
		if (!CopyTexture2DRegionSafe(context, a_upscalingTexture, dx11ColorOut.get(), a_displayWidth, a_displayHeight)) {
			fallbackReason = "Failed to copy DX11 XeSS output back to kMAIN";
			return false;
		}
	}

	return true;
}

bool XeSS::Upscale(
	ID3D11Resource* a_upscalingTexture,
	ID3D11Resource* a_outputTarget,
	ID3D11Resource* a_reactiveMask,
	ID3D11Resource* a_motionVectors)
{
	auto* renderer = globals::game::renderer;
	auto* state = globals::state;
	if (!renderer || !state || !globals::game::graphicsState)
		return false;

	auto& depthTexture = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	uint32_t renderWidth = 0;
	uint32_t renderHeight = 0;
	uint32_t displayWidth = 0;
	uint32_t displayHeight = 0;
	if (!ResolveUpscaleDimensions(a_upscalingTexture, renderWidth, renderHeight, displayWidth, displayHeight))
		return false;

	const DXGI_FORMAT colorFmt = QueryTexture2DFormat(a_upscalingTexture, DXGI_FORMAT_R16G16B16A16_FLOAT);
	const bool reverseZ = globals::features::reverseZ.IsActive();
	const bool ldrColor = IsLDRColorFormat(colorFmt);
	const uint32_t qualityMode = globals::features::upscaling.settings.qualityMode;

	if (!EnsureContext(renderWidth, renderHeight, displayWidth, displayHeight, qualityMode, reverseZ, ldrColor))
		return false;

	if (minInputRes.x > 0 && maxInputRes.x >= minInputRes.x)
		renderWidth = std::clamp(renderWidth, minInputRes.x, maxInputRes.x);
	if (minInputRes.y > 0 && maxInputRes.y >= minInputRes.y)
		renderHeight = std::clamp(renderHeight, minInputRes.y, maxInputRes.y);
	activeRenderWidth = renderWidth;
	activeRenderHeight = renderHeight;

	if (state->frameAnnotations)
		state->BeginPerfEvent(IsDX12Active() ? "XeSS DX12 Dispatch" : "XeSS DX11 Dispatch");

	bool ok = false;
	if (IsDX12Active()) {
		ok = UpscaleDX12(
			a_upscalingTexture,
			a_outputTarget,
			a_reactiveMask,
			a_motionVectors,
			depthTexture.depthSRV,
			renderWidth,
			renderHeight,
			displayWidth,
			displayHeight);
		if (!ok) {
			const auto requestedMode = static_cast<BackendMode>(std::min(globals::features::upscaling.settings.xessBackendMode, 2u));
			if (requestedMode == BackendMode::kAuto &&
				TryInitDX11(displayWidth, displayHeight, qualityMode, reverseZ, ldrColor)) {
				ok = UpscaleDX11(
					a_upscalingTexture,
					a_outputTarget,
					a_reactiveMask,
					a_motionVectors,
					depthTexture.depthSRV,
					renderWidth,
					renderHeight,
					displayWidth,
					displayHeight);
			}
		}
	} else if (activePath == ActivePath::kDX11) {
		ok = UpscaleDX11(
			a_upscalingTexture,
			a_outputTarget,
			a_reactiveMask,
			a_motionVectors,
			depthTexture.depthSRV,
			renderWidth,
			renderHeight,
			displayWidth,
			displayHeight);
	}

	if (!ok)
		runtimeFaulted = true;

	if (state->frameAnnotations)
		state->EndPerfEvent();

	return ok;
}
