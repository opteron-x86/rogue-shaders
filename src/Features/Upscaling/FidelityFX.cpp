#include "FidelityFX.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <format>
#include <optional>

#include "../../DX12/DX12Bridge.h"
#include "../../ShaderCache.h"
#include "../../State.h"
#include "../../Utils/FileSystem.h"
#include "../HDRDisplay.h"
#include "../ReverseZ.h"
#include "../Upscaling.h"
#include "DX12SwapChain.h"

ffxFunctions ffxModule{};

std::vector<std::pair<std::string, std::string>> FidelityFX::dllVersions = {};

namespace
{
	void FfxMessageCallback(uint32_t a_type, const wchar_t* a_message)
	{
		if (!a_message)
			return;
		const std::string utf8 = stl::utf16_to_utf8(a_message).value_or("(non-UTF16 FFX message)");
		if (a_type == FFX_API_MESSAGE_TYPE_ERROR) {
			logger::error("[FidelityFX:DX12] {}", utf8);
		} else {
			logger::warn("[FidelityFX:DX12] {}", utf8);
		}
	}

	// MSVC requires the SEH frame to be separate from the RAII lock.
	template <class F>
	bool InvokeFfxSEH(const F& a_call, ffxReturnCode_t* a_outRc)
	{
		__try {
			*a_outRc = a_call();
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = FFX_API_RETURN_ERROR_RUNTIME_ERROR;
			return false;
		}
	}

	bool SafeFfxCreateContext(ffxContext* a_ctx, ffxCreateContextDescHeader* a_desc, ffxReturnCode_t* a_outRc)
	{
		std::scoped_lock lock(FidelityFX::loaderMutex);
		return InvokeFfxSEH([&] { return ffxModule.CreateContext(a_ctx, a_desc, nullptr); }, a_outRc);
	}

	bool SafeFfxDestroyContext(ffxContext* a_ctx, ffxReturnCode_t* a_outRc)
	{
		std::scoped_lock lock(FidelityFX::loaderMutex);
		return InvokeFfxSEH([&] { return ffxModule.DestroyContext(a_ctx, nullptr); }, a_outRc);
	}

	bool SafeFfxQuery(ffxContext* a_ctx, ffxQueryDescHeader* a_desc, ffxReturnCode_t* a_outRc)
	{
		std::scoped_lock lock(FidelityFX::loaderMutex);
		return InvokeFfxSEH([&] { return ffxModule.Query(a_ctx, a_desc); }, a_outRc);
	}

	bool SafeFfxDispatch(ffxContext* a_ctx, const ffxDispatchDescHeader* a_desc, ffxReturnCode_t* a_outRc)
	{
		std::scoped_lock lock(FidelityFX::loaderMutex);
		return InvokeFfxSEH([&] { return ffxModule.Dispatch(a_ctx, a_desc); }, a_outRc);
	}

	bool SafeFsr3DispatchDX11(FfxFsr3Context* a_ctx, const FfxFsr3DispatchUpscaleDescription* a_desc, FfxErrorCode* a_outRc)
	{
		__try {
			*a_outRc = ffxFsr3ContextDispatchUpscale(a_ctx, a_desc);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			*a_outRc = FFX_ERROR_BACKEND_API_ERROR;
			return false;
		}
	}

	const char* FfxReturnCodeToString(ffxReturnCode_t a_rc) noexcept
	{
		switch (a_rc) {
		case FFX_API_RETURN_OK:
			return "OK";
		case FFX_API_RETURN_ERROR:
			return "ERROR";
		case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE:
			return "UNKNOWN_DESCTYPE";
		case FFX_API_RETURN_ERROR_RUNTIME_ERROR:
			return "RUNTIME_ERROR";
		case FFX_API_RETURN_NO_PROVIDER:
			return "NO_PROVIDER";
		case FFX_API_RETURN_ERROR_MEMORY:
			return "ERROR_MEMORY";
		case FFX_API_RETURN_ERROR_PARAMETER:
			return "ERROR_PARAMETER";
		case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE:
			return "PROVIDER_NO_SUPPORT_NEW_DESCTYPE";
		default:
			return "UNKNOWN";
		}
	}

	void ParseVersionTuple(const std::string& a_name, uint32_t& a_major, uint32_t& a_minor, uint32_t& a_patch)
	{
		a_major = 0;
		a_minor = 0;
		a_patch = 0;

		size_t i = 0;
		while (i < a_name.size() && !std::isdigit(static_cast<unsigned char>(a_name[i])))
			++i;

		auto readPart = [&](uint32_t& out) -> bool {
			if (i >= a_name.size() || !std::isdigit(static_cast<unsigned char>(a_name[i])))
				return false;
			uint32_t value = 0;
			while (i < a_name.size() && std::isdigit(static_cast<unsigned char>(a_name[i]))) {
				value = value * 10u + static_cast<uint32_t>(a_name[i] - '0');
				++i;
			}
			out = value;
			return true;
		};

		if (!readPart(a_major))
			return;
		if (i < a_name.size() && a_name[i] == '.') {
			++i;
			if (!readPart(a_minor))
				return;
		}
		if (i < a_name.size() && a_name[i] == '.') {
			++i;
			readPart(a_patch);
		}
	}

	bool IsHigherVersion(const FidelityFX::VersionEntry& a_lhs, const FidelityFX::VersionEntry& a_rhs) noexcept
	{
		if (a_lhs.major != a_rhs.major)
			return a_lhs.major > a_rhs.major;
		if (a_lhs.minor != a_rhs.minor)
			return a_lhs.minor > a_rhs.minor;
		if (a_lhs.patch != a_rhs.patch)
			return a_lhs.patch > a_rhs.patch;
		return a_lhs.isDriverProvided && !a_rhs.isDriverProvided;
	}

	const FidelityFX::VersionEntry* FindHighestVersionInRange(
		const std::vector<FidelityFX::VersionEntry>& a_versions,
		uint32_t a_minMajor,
		uint32_t a_maxMajor) noexcept
	{
		const FidelityFX::VersionEntry* best = nullptr;
		for (const auto& entry : a_versions) {
			if (entry.major < a_minMajor || entry.major > a_maxMajor)
				continue;
			if (!best || IsHigherVersion(entry, *best))
				best = &entry;
		}
		return best;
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
		a_outRenderWidth = std::clamp(static_cast<uint32_t>(renderSize.x), 1u, displayWidth);
		a_outRenderHeight = std::clamp(static_cast<uint32_t>(renderSize.y), 1u, displayHeight);
		return true;
	}

	/** @brief RAII saver/restorer for all D3D11 pipeline state modified by CopyDepthToSharedR32F. */
	class ScopedDepthCopyStateGuard
	{
	public:
		explicit ScopedDepthCopyStateGuard(ID3D11DeviceContext* a_ctx) :
			ctx(a_ctx)
		{
			if (!ctx) {
				return;
			}

			ID3D11RenderTargetView* rawRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			ctx->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawRTVs, savedDSV.put());
			for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				savedRTVs[i].attach(rawRTVs[i]);
			}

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
			if (!ctx) {
				return;
			}

			// Unbind temporary depth SRV and shared-depth RTV first so sharedDepth is detached
			// before DX12 reads it and restored RTVs/DSV/SRVs cannot hit D3D11 read-write hazards.
			ID3D11ShaderResourceView* nullSRV = nullptr;
			ctx->PSSetShaderResources(0u, 1u, &nullSRV);
			ctx->OMSetRenderTargets(0u, nullptr, nullptr);

			// Restore OM render targets/DSV before RS state and viewports so ReverseZ's
			// OMSetRenderTargets hook updates g_reverseTargetBound before RSSetState/RSSetViewports remap.
			ID3D11RenderTargetView* rawRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
			for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
				rawRTVs[i] = savedRTVs[i].get();
			}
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

	bool CreateDX12UpscaleContextChain(
		ID3D12Device* a_device,
		const ffxCreateContextDescUpscale& a_createDesc,
		bool a_useOverride,
		uint64_t a_overrideVersionId,
		ffx::Context& a_outContext,
		ffxReturnCode_t& a_outRc)
	{
		a_outContext = nullptr;
		a_outRc = FFX_API_RETURN_ERROR;

		auto attempt = [&](bool a_includeVersionStruct) -> bool {
			ffxCreateContextDescUpscale createDesc = a_createDesc;
			createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
			createDesc.header.pNext = nullptr;

			ffxCreateBackendDX12Desc backendDesc{};
			backendDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
			backendDesc.header.pNext = nullptr;
			backendDesc.device = a_device;

			ffxCreateContextDescUpscaleVersion versionDesc{};
			versionDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
			versionDesc.header.pNext = nullptr;
			versionDesc.version = FFX_UPSCALER_VERSION;

			ffxOverrideVersion overrideDesc{};
			overrideDesc.header.type = FFX_API_DESC_HEADER_TYPE_OVERRIDE_VERSION;
			overrideDesc.header.pNext = nullptr;
			overrideDesc.versionId = a_overrideVersionId;

			ffxApiHeader* tail = &createDesc.header;
			tail->pNext = &backendDesc.header;
			tail = tail->pNext;

			if (a_includeVersionStruct) {
				tail->pNext = &versionDesc.header;
				tail = tail->pNext;
			}
			if (a_useOverride) {
				tail->pNext = &overrideDesc.header;
				tail = tail->pNext;
			}
			tail->pNext = nullptr;

			ffxContext ctx = nullptr;
			ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
			const bool sehOk = SafeFfxCreateContext(&ctx, &createDesc.header, &rc);
			a_outRc = rc;
			if (!sehOk)
				return false;
			if (rc == FFX_API_RETURN_OK && ctx != nullptr) {
				a_outContext = ctx;
				return true;
			}
			return false;
		};

		// FidelityFX SDK 2.1+ requires ffxCreateContextDescUpscaleVersion; fall back cleanly for SDK 2.0 DLLs.
		if (attempt(true))
			return true;

		if (a_outRc == FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE || a_outRc == FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE) {
			logger::info("[FidelityFX] Upscaler provider returned {}; retrying context creation without SDK 2.1+ version header", FfxReturnCodeToString(a_outRc));
			return attempt(false);
		}

		return false;
	}

	// ffxFsr3ContextCreate() returns on the first error without releasing what it already created
	// through the backend (its effect context, display-resolution textures and compiled pipelines).
	// CreateDX11FSRContext() routes backend-context and pipeline creation through these recorders
	// so a failed create can be unwound. The SDK keeps its own copy of the interface, so the
	// recorders stay installed after creation and must keep forwarding when no create is running.
	struct DX11CreateRecorder
	{
		std::optional<FfxUInt32> effectContextId;
		std::vector<FfxPipelineState*> pipelines;
	};

	// DX11 backend entry points; identical for every interface ffxGetInterfaceDX11() returns.
	FfxCreateBackendContextFunc g_dx11CreateBackendContext = nullptr;
	FfxCreatePipelineFunc g_dx11CreatePipeline = nullptr;
	// Set only while CreateDX11FSRContext() runs ffxFsr3ContextCreate() on the render thread.
	DX11CreateRecorder* g_dx11CreateRecorder = nullptr;

	FfxErrorCode RecordDX11CreateBackendContext(FfxInterface* a_interface, FfxUInt32* a_effectContextId)
	{
		const FfxErrorCode rc = g_dx11CreateBackendContext(a_interface, a_effectContextId);
		if (rc == FFX_OK && a_effectContextId && g_dx11CreateRecorder)
			g_dx11CreateRecorder->effectContextId = *a_effectContextId;
		return rc;
	}

	FfxErrorCode RecordDX11CreatePipeline(FfxInterface* a_interface, FfxEffect a_effect, FfxPass a_pass, uint32_t a_permutationOptions,
		const FfxPipelineDescription* a_description, FfxUInt32 a_effectContextId, FfxPipelineState* a_outPipeline)
	{
		const FfxErrorCode rc = g_dx11CreatePipeline(a_interface, a_effect, a_pass, a_permutationOptions, a_description, a_effectContextId, a_outPipeline);
		if (rc == FFX_OK && a_outPipeline && g_dx11CreateRecorder)
			g_dx11CreateRecorder->pipelines.push_back(a_outPipeline);
		return rc;
	}

	/** Releases what a failed ffxFsr3ContextCreate() left behind, using the recorded backend calls. */
	void UnwindFailedDX11Create(FfxInterface& a_interface, const DX11CreateRecorder& a_recorder)
	{
		// Failed before the backend context existed: the backend allocated nothing.
		if (!a_recorder.effectContextId)
			return;
		const FfxUInt32 effectContextId = *a_recorder.effectContextId;
		for (auto* pipeline : a_recorder.pipelines)
			a_interface.fpDestroyPipeline(&a_interface, pipeline, effectContextId);
		// Releases every resource registered to the effect context, then the backend's device references.
		a_interface.fpDestroyBackendContext(&a_interface, effectContextId);
	}

	std::atomic<uint64_t> warmupGeneration{ 0 };

	bool WarmupCancelled(uint64_t a_ticket)
	{
		return warmupGeneration.load() != a_ticket || globals::game::quitGame.load();
	}

	void CancelPipelineWarmup()
	{
		// Invalidate queued work before waiting for any active private context.
		++warmupGeneration;
		std::scoped_lock lock(FidelityFX::loaderMutex);
	}

	// Under vkd3d-proton the ML backend can compile its pipelines inside the
	// first dispatch. Record one small dispatch on a private context and list.
	// The list is never submitted. No game resources, fences or temporal state
	// are accessed here, and the list is released before its context.
	bool PrepareMLPipelines(ID3D12Device* device, uint64_t version, bool reverseZ, float sharpness, UINT width, UINT height, uint64_t a_ticket)
	{
		if (WarmupCancelled(a_ticket))
			return false;

		// Keep this private context's entire lifetime exclusive, including scope-exit destruction.
		std::scoped_lock lock(FidelityFX::loaderMutex);
		if (WarmupCancelled(a_ticket))
			return false;

		constexpr UINT side = 256;
		ffxCreateContextDescUpscale create{};
		create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
		create.maxRenderSize = { width, height };
		create.maxUpscaleSize = { width, height };
		create.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
		if (reverseZ)
			create.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;

		ffx::Context context = nullptr;
		ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
		if (!CreateDX12UpscaleContextChain(device, create, version != 0, version, context, rc))
			return false;
		const SKSE::stl::scope_exit destroy([&]() noexcept { SafeFfxDestroyContext(&context, &rc); });

		if (WarmupCancelled(a_ticket))
			return false;

		auto texture = [device](DXGI_FORMAT format, bool output = false) {
			winrt::com_ptr<ID3D12Resource> resource;
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);
			const auto desc = CD3DX12_RESOURCE_DESC::Tex2D(format, side, side, 1, 1, 1, 0,
				output ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
			const auto state = output ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(resource.put()))))
				resource = nullptr;
			return resource;
		};
		auto color = texture(DXGI_FORMAT_R16G16B16A16_FLOAT);
		auto depth = texture(DXGI_FORMAT_R32_FLOAT);
		auto motion = texture(DXGI_FORMAT_R16G16_FLOAT);
		auto reactive = texture(DXGI_FORMAT_R8_UNORM);
		auto transparency = texture(DXGI_FORMAT_R8_UNORM);
		auto output = texture(DXGI_FORMAT_R16G16B16A16_FLOAT, true);
		if (!color || !depth || !motion || !reactive || !transparency || !output)
			return false;

		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> list;
		if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(allocator.put()))) ||
			FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.get(), nullptr, IID_PPV_ARGS(list.put()))))
			return false;

		ffx::DispatchDescUpscale dispatch{};
		dispatch.commandList = list.get();
		dispatch.color = ffxApiGetUpscaleResourceDX12(color.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.depth = ffxApiGetUpscaleResourceDX12(depth.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.motionVectors = ffxApiGetUpscaleResourceDX12(motion.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.exposure = ffxApiGetUpscaleResourceDX12(nullptr);
		dispatch.reactive = ffxApiGetUpscaleResourceDX12(reactive.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.transparencyAndComposition = ffxApiGetUpscaleResourceDX12(transparency.get(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
		dispatch.output = ffxApiGetUpscaleResourceDX12(output.get(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
		dispatch.motionVectorScale = { float(side), float(side) };
		dispatch.renderSize = { side, side };
		dispatch.upscaleSize = { side, side };
		dispatch.enableSharpening = sharpness > 1e-4f;
		dispatch.sharpness = sharpness;
		dispatch.frameTimeDelta = 16.67f;
		dispatch.preExposure = 1.f;
		dispatch.reset = true;
		dispatch.cameraNear = 1.f;
		dispatch.cameraFar = 100000.f;
		dispatch.cameraFovAngleVertical = 1.f;
		dispatch.viewSpaceToMetersFactor = 0.01428222656f;
		if (WarmupCancelled(a_ticket))
			return false;
		const bool recorded = SafeFfxDispatch(&context, &dispatch.header, &rc);
		return SUCCEEDED(list->Close()) && recorded && rc == FFX_API_RETURN_OK;
	}
}  // namespace

FidelityFX::~FidelityFX()
{
	// Static destruction can run under the Windows loader lock. The worker
	// owns its device and private context and never captures this instance.
	++warmupGeneration;
}

void FidelityFX::LoadFFX()
{
	CancelPipelineWarmup();

	// Pre-load effect DLLs from Data\Shaders\Upscaling\FidelityFX\ so amd_fidelityfx_loader_dx12.dll
	// reuses our exact plugin-directory modules under MO2/USVFS and Proton/Wine.
	const std::wstring pluginDirW(FidelityFX::PluginDir);

	const std::wstring framegenDllName = L"amd_fidelityfx_framegeneration_dx12.dll";
	const std::wstring framegenPath = pluginDirW + L"\\" + framegenDllName;
	featureFSR3FG = LoadLibraryW(framegenPath.c_str()) != nullptr;

	const std::wstring upscalerDllName = L"amd_fidelityfx_upscaler_dx12.dll";
	const std::wstring upscalerPath = pluginDirW + L"\\" + upscalerDllName;
	upscalerModule = LoadLibraryW(upscalerPath.c_str());
	featureDX12Upscaler = (upscalerModule != nullptr);

	const std::wstring loaderDllName = L"amd_fidelityfx_loader_dx12.dll";
	const std::wstring pluginLoaderPath = pluginDirW + L"\\" + loaderDllName;
	module = LoadLibraryW(pluginLoaderPath.c_str());

	// Cache all DLL versions in the FidelityFX directory
	std::filesystem::path pluginDir = std::filesystem::path(FidelityFX::PluginDir);
	FidelityFX::dllVersions = Util::EnumerateDllVersions(pluginDir);
	for (const auto& [name, versionStr] : FidelityFX::dllVersions)
		logger::info("[FidelityFX] {} version: {}", name, versionStr);

	hasLoaderFunctions = false;
	if (module) {
		logger::info("[FidelityFX] Loader DLL loaded successfully from plugin directory");

		{
			std::scoped_lock lock(loaderMutex);
			ffxLoadFunctions(&ffxModule, module);
			hasLoaderFunctions = (ffxModule.CreateContext != nullptr) &&
			                     (ffxModule.DestroyContext != nullptr) &&
			                     (ffxModule.Configure != nullptr) &&
			                     (ffxModule.Query != nullptr) &&
			                     (ffxModule.Dispatch != nullptr);
		}

		if (!hasLoaderFunctions) {
			logger::error("[FidelityFX] Loader DLL is missing one or more core FFX API exports");
		}

		if (featureFSR3FG) {
			logger::info("[FidelityFX] Frame generation DLL found and available");
		} else {
			logger::warn("[FidelityFX] Frame generation DLL not found - FSR3 frame generation disabled");
		}

		if (featureDX12Upscaler) {
			logger::info("[FidelityFX] DX12 upscaler DLL (amd_fidelityfx_upscaler_dx12.dll) loaded - native DX12 FSR 4.x/3.1 available");
		} else {
			logger::info("[FidelityFX] amd_fidelityfx_upscaler_dx12.dll not found in plugin directory - FSR upscaling will use DX11 FSR 3.1 fallback");
		}
	} else {
		logger::error("[FidelityFX] Failed to load {} from plugin directory",
			stl::utf16_to_utf8(loaderDllName).value_or("loader DLL"));
	}
}

void FidelityFX::SetupFrameGeneration()
{
	if (!hasLoaderFunctions) {
		logger::critical("[FidelityFX] Cannot set up frame generation: FFX loader functions unavailable");
		return;
	}

	auto& swapChain = globals::features::upscaling.dx12SwapChain;

	ffx::CreateContextDescFrameGeneration createFg{};
	createFg.displaySize = { swapChain.swapChainDesc.Width, swapChain.swapChainDesc.Height };
	createFg.maxRenderSize = createFg.displaySize;
	createFg.flags = FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
	if (globals::features::reverseZ.IsActive())
		createFg.flags |= FFX_FRAMEGENERATION_ENABLE_DEPTH_INVERTED;
	createFg.backBufferFormat = ffxApiGetSurfaceFormatDX12(swapChain.swapChainDesc.Format);

	ffx::CreateBackendDX12Desc backendDesc{};
	backendDesc.device = swapChain.d3d12Device.get();

	std::scoped_lock lock(loaderMutex);
	if (ffx::CreateContext(frameGenContext, nullptr, createFg, backendDesc) != ffx::ReturnCode::Ok)
		logger::critical("[FidelityFX] Failed to create frame generation context!");
}

/**
 * @brief Presents the current frame, optionally performing frame generation using FidelityFX.
 *
 * Configures and dispatches FidelityFX frame generation for the current swap chain frame if enabled. Sets up frame pacing, prepares resources, and issues dispatches for both frame generation parameters and camera information. Increments the internal frame ID after each call.
 *
 * @param a_useFrameGeneration If true, enables frame generation and dispatches the necessary workloads; otherwise, presents without frame generation.
 */
void FidelityFX::Present(bool a_useFrameGeneration, bool a_isHDR)
{
	if (!hasLoaderFunctions)
		return;

	auto& upscaling = globals::features::upscaling;
	auto& swapChain = globals::features::upscaling.dx12SwapChain;

	// Cache peak nits first since we need HDR feature access
	auto* hdr = globals::features::hdrDisplay.loaded ? &globals::features::hdrDisplay : nullptr;
	float peakNits = hdr ? static_cast<float>(hdr->settings.hdrPeakNits) : 1000.0f;

	// Clamp peak nits to safe range [1.0f, 10000.0f] to prevent invalid values
	peakNits = std::clamp(peakNits, 1.0f, 10000.0f);

	// Detect if HDR parameters changed - if so, we need to reset FG history
	// because frames in the history were encoded with different parameters
	bool hdrParamsChanged = (a_isHDR != prevHDRActive) ||
	                        (a_isHDR && std::abs(peakNits - prevPeakNits) > 1.0f);

	// Update tracking for next frame
	prevHDRActive = a_isHDR;
	prevPeakNits = peakNits;

	// Store HDR state atomically for the callback to access (may be read from async thread)
	// Use seq_cst for both to ensure the callback sees both values consistently
	hdrPeakNits.store(peakNits, std::memory_order_seq_cst);
	isHDRActive.store(a_isHDR, std::memory_order_seq_cst);
	if (hdrParamsChanged || globals::state->ShouldResetHistory())
		needsReset.store(true, std::memory_order_seq_cst);

	ffx::ConfigureDescFrameGeneration configParameters{};

	if (a_useFrameGeneration) {
		configParameters.frameGenerationEnabled = true;

		configParameters.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* params, void* pUserCtx) -> ffxReturnCode_t {
			// Tell FidelityFX the color space so it can properly interpolate. Fixes pixel smearing that occured with HDR on.
			// PQ requires decoding to linear for correct motion interpolation
			// Read atomically with seq_cst since this callback may run on async thread
			bool hdrActive = FidelityFX::isHDRActive.load(std::memory_order_seq_cst);
			if (hdrActive) {
				params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ;
				// Set luminance range for PQ decoding (0 to peak nits)
				params->minMaxLuminance[0] = 0.0f;
				params->minMaxLuminance[1] = FidelityFX::hdrPeakNits.load(std::memory_order_seq_cst);
			} else {
				params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
			}
			// Force reset when HDR parameters changed to clear internal buffers
			if (FidelityFX::needsReset.exchange(false, std::memory_order_seq_cst)) {
				params->reset = true;
			}
			std::scoped_lock lock(FidelityFX::loaderMutex);
			return ffxModule.Dispatch(reinterpret_cast<ffxContext*>(pUserCtx), &params->header);
		};

		configParameters.frameGenerationCallbackUserContext = &frameGenContext;

	} else {
		configParameters.frameGenerationEnabled = false;

		configParameters.frameGenerationCallbackUserContext = nullptr;
		configParameters.frameGenerationCallback = nullptr;
	}

	configParameters.HUDLessColor = FfxApiResource({});

	configParameters.presentCallback = nullptr;
	configParameters.presentCallbackUserContext = nullptr;

	static uint64_t frameID = 0;

	// If HDR parameters changed, skip a frame ID to force FidelityFX to reset its history
	// This prevents interpolation artifacts when frames were encoded with different parameters
	// Per FidelityFX docs: "Any non-exactly-one difference will reset the frame generation logic"
	if ((hdrParamsChanged || globals::state->ShouldResetHistory()) && a_useFrameGeneration) {
		frameID += 2;  // Skip one ID to trigger reset
	}

	configParameters.frameID = frameID;
	configParameters.swapChain = swapChain.swapChain;
	configParameters.onlyPresentGenerated = false;
	configParameters.flags = 0;
	configParameters.allowAsyncWorkloads = true;

	auto renderSize = float2{ (float)globals::game::graphicsState->screenWidth, (float)globals::game::graphicsState->screenHeight } * upscaling.resolutionScale;

	configParameters.generationRect.left = (swapChain.swapChainDesc.Width - swapChain.swapChainDesc.Width) / 2;
	configParameters.generationRect.top = (swapChain.swapChainDesc.Height - swapChain.swapChainDesc.Height) / 2;
	configParameters.generationRect.width = swapChain.swapChainDesc.Width;
	configParameters.generationRect.height = swapChain.swapChainDesc.Height;

	if (std::scoped_lock lock(loaderMutex); ffx::Configure(frameGenContext, configParameters) != ffx::ReturnCode::Ok) {
		logger::critical("[FidelityFX] Failed to configure frame generation!");
	}

	// Register UI buffer with FidelityFX only when FG is active
	// When paused, UI is composited in HDROutputCS to avoid flickering from inconsistent FidelityFX compositing
	ffx::ConfigureDescFrameGenerationSwapChainRegisterUiResourceDX12 uiConfig{};
	if (a_useFrameGeneration) {
		uiConfig.uiResource = ffxApiGetResourceDX12(swapChain.uiBufferWrapped->resource.get());
		// Use both premultiplied alpha and double buffering for consistent blending
		uiConfig.flags = FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_USE_PREMUL_ALPHA |
		                 FFX_FRAMEGENERATION_UI_COMPOSITION_FLAG_ENABLE_INTERNAL_UI_DOUBLE_BUFFERING;
	} else {
		// No UI resource when FG is disabled - backbuffer already has UI composited
		uiConfig.uiResource = FfxApiResource({});
		uiConfig.flags = 0;
	}

	if (std::scoped_lock lock(loaderMutex); ffx::Configure(swapChainContext, uiConfig) != ffx::ReturnCode::Ok) {
		logger::critical("[FidelityFX] Failed to configure UI composition!");
	}

	if (a_useFrameGeneration) {
		ffx::DispatchDescFrameGenerationPrepare dispatchParameters{};

		dispatchParameters.commandList = swapChain.commandLists[swapChain.frameIndex].get();

		dispatchParameters.motionVectorScale.x = renderSize.x;
		dispatchParameters.motionVectorScale.y = renderSize.y;
		dispatchParameters.renderSize.width = static_cast<uint32_t>(renderSize.x);
		dispatchParameters.renderSize.height = static_cast<uint32_t>(renderSize.y);

		dispatchParameters.jitterOffset.x = -upscaling.jitter.x;
		dispatchParameters.jitterOffset.y = -upscaling.jitter.y;

		dispatchParameters.frameTimeDelta = RE::GetSecondsSinceLastFrame() * 1000.f;

		dispatchParameters.cameraFar = *globals::game::cameraFar;
		dispatchParameters.cameraNear = *globals::game::cameraNear;

		dispatchParameters.cameraFovAngleVertical = Util::GetVerticalFOVRad();
		dispatchParameters.viewSpaceToMetersFactor = 0.01428222656f;

		dispatchParameters.frameID = frameID;

		dispatchParameters.depth = ffxApiGetResourceDX12(swapChain.depthBufferShared12->resource.get());
		dispatchParameters.motionVectors = ffxApiGetResourceDX12(swapChain.motionVectorBufferShared12->resource.get());

		ffx::DispatchDescFrameGenerationPrepareCameraInfo cameraConfig{};

		auto viewMatrix = globals::game::frameBufferCached.GetCameraViewInverse().Transpose();

		cameraConfig.cameraRight[0] = viewMatrix._11;
		cameraConfig.cameraRight[1] = viewMatrix._12;
		cameraConfig.cameraRight[2] = viewMatrix._13;

		cameraConfig.cameraUp[0] = viewMatrix._21;
		cameraConfig.cameraUp[1] = viewMatrix._22;
		cameraConfig.cameraUp[2] = viewMatrix._23;

		cameraConfig.cameraForward[0] = viewMatrix._31;
		cameraConfig.cameraForward[1] = viewMatrix._32;
		cameraConfig.cameraForward[2] = viewMatrix._33;

		cameraConfig.cameraPosition[0] = globals::game::frameBufferCached.GetCameraPosAdjust().x;
		cameraConfig.cameraPosition[1] = globals::game::frameBufferCached.GetCameraPosAdjust().y;
		cameraConfig.cameraPosition[2] = globals::game::frameBufferCached.GetCameraPosAdjust().z;

		if (std::scoped_lock lock(loaderMutex); ffx::Dispatch(frameGenContext, dispatchParameters, cameraConfig) != ffx::ReturnCode::Ok) {
			logger::critical("[FidelityFX] Failed to dispatch frame generation!");
		}
	}

	frameID++;

	// Set isFrameGenActive based on whether FSR3 frame generation is enabled
	isFrameGenActive = a_useFrameGeneration;
}

void FidelityFX::QueryDX12UpscaleVersions()
{
	auto* bridge = DX12Bridge::GetSingleton();
	ID3D12Device* device12 = (bridge && bridge->IsReady()) ? bridge->GetDevice() : nullptr;

	if (!hasLoaderFunctions || !featureDX12Upscaler || !device12) {
		return;
	}

	if (dx12VersionsQueried && queriedDevice12 == device12) {
		return;
	}

	availableDX12Versions.clear();
	queriedDevice12 = device12;
	dx12VersionsQueried = true;

	ffx::QueryDescGetVersions versionQuery{};
	versionQuery.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	versionQuery.device = device12;

	uint64_t versionCount = 0;
	versionQuery.outputCount = &versionCount;
	versionQuery.versionIds = nullptr;
	versionQuery.versionNames = nullptr;

	ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
	if (!SafeFfxQuery(nullptr, &versionQuery.header, &rc) || rc != FFX_API_RETURN_OK) {
		logger::warn("[FidelityFX] ffxQuery(GetVersions count) failed ({}: {})", static_cast<uint32_t>(rc), FfxReturnCodeToString(rc));
		return;
	}

	if (versionCount == 0) {
		logger::warn("[FidelityFX] amd_fidelityfx_upscaler_dx12.dll reported 0 upscale providers on this GPU");
		return;
	}

	std::vector<uint64_t> ids(static_cast<size_t>(versionCount), 0);
	std::vector<const char*> names(static_cast<size_t>(versionCount), nullptr);
	versionQuery.outputCount = &versionCount;
	versionQuery.versionIds = ids.data();
	versionQuery.versionNames = names.data();

	if (!SafeFfxQuery(nullptr, &versionQuery.header, &rc) || rc != FFX_API_RETURN_OK) {
		logger::warn("[FidelityFX] ffxQuery(GetVersions list) failed ({}: {})", static_cast<uint32_t>(rc), FfxReturnCodeToString(rc));
		return;
	}

	const size_t returned = std::min(static_cast<size_t>(versionCount), ids.size());
	availableDX12Versions.reserve(returned);
	for (size_t i = 0; i < returned; ++i) {
		VersionEntry entry{};
		entry.id = ids[i];
		entry.name = (names[i] && names[i][0] != '\0') ? std::string(names[i]) : std::format("0x{:016X}", entry.id);
		entry.isDriverProvided = (entry.name.find('*') != std::string::npos) || ((entry.id & 0x80000000ull) != 0);
		ParseVersionTuple(entry.name, entry.major, entry.minor, entry.patch);
		logger::info("[FidelityFX] Enumerated DX12 upscaler provider [{}]: {} (id=0x{:016X}, parsed={}.{}.{}, driver={})",
			i, entry.name, entry.id, entry.major, entry.minor, entry.patch, entry.isDriverProvided);
		availableDX12Versions.push_back(std::move(entry));
	}
}

bool FidelityFX::HasFSR4Provider() const
{
	return FindHighestVersionInRange(availableDX12Versions, 4u, 99u) != nullptr;
}

void FidelityFX::QueuePipelineWarmup()
{
	const auto ticket = warmupGeneration.load();
	const auto& settings = globals::features::upscaling.settings;
	const auto mode = static_cast<BackendMode>(settings.fsrBackendMode);
	auto* bridge = DX12Bridge::GetSingleton();
	auto* cache = globals::shaderCache;
	if (!cache || globals::game::quitGame.load() || !GetModuleHandleW(L"winevulkan.dll") || !hasLoaderFunctions || !featureDX12Upscaler ||
		!bridge || !bridge->IsReady() || !bridge->GetDevice() || !cache->IsAsync() || cache->backgroundCompilation ||
		(mode != BackendMode::kFSR4DX12 && mode != BackendMode::kAuto))
		return;

	auto* ml = FindHighestVersionInRange(availableDX12Versions, 4u, 99u);
	if (!ml)
		return;
	// The provider specializes its ML pipelines for the maximum dimensions.
	const auto* graphics = globals::game::graphicsState;
	if (!graphics || graphics->screenWidth < 256 || graphics->screenHeight < 256)
		return;
	const auto width = static_cast<UINT>(graphics->screenWidth);
	const auto height = static_cast<UINT>(graphics->screenHeight);
	const auto reverseZ = globals::features::reverseZ.IsActive();
	const auto version = mode == BackendMode::kAuto ? 0ull : ml->id;
	const auto sharpness = std::clamp(settings.sharpnessFSR, 0.f, 1.f);
	winrt::com_ptr<ID3D12Device> device;
	device.copy_from(bridge->GetDevice());
	cache->EnqueueShaderWork([device, version, reverseZ, sharpness, width, height, ticket] {
		const auto start = std::chrono::steady_clock::now();
		const bool ok = PrepareMLPipelines(device.get(), version, reverseZ, sharpness, width, height, ticket);
		if (WarmupCancelled(ticket))
			return;
		const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		logger::info("[FidelityFX] FSR pipeline warmup {}x{} {} in {:.1f} ms", width, height, ok ? "recorded" : "skipped", ms);
	});
}

void FidelityFX::NotifyBackendModeChanged()
{
	dx12RuntimeFaulted = false;
	DestroyFSRResources();
}

bool FidelityFX::TryCreateDX12Context(
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	bool a_reverseZ,
	BackendMode a_mode)
{
	dx12FallbackReason.clear();

	if (a_mode == BackendMode::kFSR31DX11) {
		dx12FallbackReason = "User selected FSR 3.1 (DX11 Legacy)";
		return false;
	}

	if (dx12RuntimeFaulted) {
		dx12FallbackReason = "DX12 FSR previously faulted at runtime (switched to DX11 fallback)";
		return false;
	}

	if (!module || !hasLoaderFunctions) {
		dx12FallbackReason = "amd_fidelityfx_loader_dx12.dll not loaded";
		return false;
	}

	if (!featureDX12Upscaler) {
		dx12FallbackReason = "amd_fidelityfx_upscaler_dx12.dll not found in Data\\Shaders\\Upscaling\\FidelityFX\\";
		return false;
	}

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady() || !bridge->GetDevice()) {
		dx12FallbackReason = "DX12Bridge is unavailable";
		return false;
	}

	ID3D12Device* device12 = bridge->GetDevice();
	QueryDX12UpscaleVersions();

	ffxCreateContextDescUpscale createDesc{};
	createDesc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	createDesc.maxRenderSize = { a_renderWidth, a_renderHeight };
	createDesc.maxUpscaleSize = { a_displayWidth, a_displayHeight };
	createDesc.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
	if (a_reverseZ) {
		createDesc.flags |= FFX_UPSCALE_ENABLE_DEPTH_INVERTED;
	}
	createDesc.fpMessage = &FfxMessageCallback;

	const VersionEntry* bestFSR4 = FindHighestVersionInRange(availableDX12Versions, 4u, 99u);
	const VersionEntry* bestFSR31 = FindHighestVersionInRange(availableDX12Versions, 3u, 3u);

	ffx::Context createdCtx = nullptr;
	ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
	const VersionEntry* selectedEntry = nullptr;
	std::string partialFallbackNote;

	if (a_mode == BackendMode::kAuto) {
		// No OverrideVersion lets AMD FFX loader pick the highest supported implementation
		// automatically (including driver-provided FSR 4.x and RDNA 3 INT8).
		if (!CreateDX12UpscaleContextChain(device12, createDesc, false, 0, createdCtx, rc)) {
			logger::warn("[FidelityFX] DX12 Auto context creation failed ({}: {}); trying explicit DX12 fallback",
				static_cast<uint32_t>(rc), FfxReturnCodeToString(rc));
			if (bestFSR4 && CreateDX12UpscaleContextChain(device12, createDesc, true, bestFSR4->id, createdCtx, rc)) {
				selectedEntry = bestFSR4;
			} else if (bestFSR31 && CreateDX12UpscaleContextChain(device12, createDesc, true, bestFSR31->id, createdCtx, rc)) {
				selectedEntry = bestFSR31;
				partialFallbackNote = "DX12 FSR 4.x context creation failed; fell back to DX12 FSR 3.1";
			}
		}
	} else if (a_mode == BackendMode::kFSR4DX12) {
		if (bestFSR4) {
			if (CreateDX12UpscaleContextChain(device12, createDesc, true, bestFSR4->id, createdCtx, rc)) {
				selectedEntry = bestFSR4;
			} else {
				logger::warn("[FidelityFX] Requested DX12 FSR 4.x ({}) failed ({}: {}); attempting DX12 FSR 3.1 fallback",
					bestFSR4->name, static_cast<uint32_t>(rc), FfxReturnCodeToString(rc));
				if (bestFSR31 && CreateDX12UpscaleContextChain(device12, createDesc, true, bestFSR31->id, createdCtx, rc)) {
					selectedEntry = bestFSR31;
					partialFallbackNote = std::format("FSR 4.x ({}) failed ({}); fell back to DX12 FSR 3.1",
						bestFSR4->name, FfxReturnCodeToString(rc));
				} else {
					dx12FallbackReason = std::format("FSR 4.x ({}) context creation failed ({})",
						bestFSR4->name, FfxReturnCodeToString(rc));
					return false;
				}
			}
		} else {
			logger::warn("[FidelityFX] FSR 4.x (DX12 ML) requested, but no FSR 4.x provider was enumerated on this GPU/DLL");
			if (bestFSR31 && CreateDX12UpscaleContextChain(device12, createDesc, true, bestFSR31->id, createdCtx, rc)) {
				selectedEntry = bestFSR31;
				partialFallbackNote = "FSR 4.x unsupported on this GPU/DLL; fell back to DX12 FSR 3.1";
			} else {
				dx12FallbackReason = "No FSR 4.x provider supported on this GPU/DLL";
				return false;
			}
		}
	} else if (a_mode == BackendMode::kFSR31DX12) {
		if (bestFSR31) {
			if (CreateDX12UpscaleContextChain(device12, createDesc, true, bestFSR31->id, createdCtx, rc)) {
				selectedEntry = bestFSR31;
			} else {
				dx12FallbackReason = std::format("DX12 FSR 3.1 ({}) context creation failed ({})",
					bestFSR31->name, FfxReturnCodeToString(rc));
				return false;
			}
		} else {
			dx12FallbackReason = "No DX12 FSR 3.1 provider enumerated by upscaler DLL";
			return false;
		}
	}

	if (!createdCtx) {
		dx12FallbackReason = std::format("DX12 upscale context creation failed ({}: {})",
			static_cast<uint32_t>(rc), FfxReturnCodeToString(rc));
		return false;
	}

	dx12UpscaleContext = createdCtx;
	dx12ResetPending = true;
	dx12FallbackReason = std::move(partialFallbackNote);

	// Query the exact provider version bound to the created context.
	activeVersionId = selectedEntry ? selectedEntry->id : 0;
	activeVersionString = selectedEntry ? selectedEntry->name : "DX12";

	ffx::QueryGetProviderVersion providerVer{};
	ffxReturnCode_t verRc = FFX_API_RETURN_ERROR;
	if (SafeFfxQuery(&dx12UpscaleContext, &providerVer.header, &verRc) && verRc == FFX_API_RETURN_OK) {
		if (providerVer.versionId != 0)
			activeVersionId = providerVer.versionId;
		if (providerVer.versionName && providerVer.versionName[0] != '\0')
			activeVersionString = providerVer.versionName;
	}

	uint32_t activeMajor = 0;
	uint32_t activeMinor = 0;
	uint32_t activePatch = 0;
	ParseVersionTuple(activeVersionString, activeMajor, activeMinor, activePatch);

	activeFSRPath = (activeMajor >= 4u) ? ActiveFSRPath::kDX12FSR4 : ActiveFSRPath::kDX12FSR31;
	activeBackendMode = a_mode;
	activeRenderWidth = a_renderWidth;
	activeRenderHeight = a_renderHeight;
	activeDisplayWidth = a_displayWidth;
	activeDisplayHeight = a_displayHeight;
	activeReverseZ = a_reverseZ;

	logger::info("[FidelityFX] Created native DX12 {} context (Version: {}, id=0x{:016X}, Display: {}x{}, Render: {}x{}, ReverseZ={})",
		activeFSRPath == ActiveFSRPath::kDX12FSR4 ? "FSR 4.x ML" : "FSR 3.1",
		activeVersionString,
		activeVersionId,
		a_displayWidth,
		a_displayHeight,
		a_renderWidth,
		a_renderHeight,
		a_reverseZ);

	return true;
}

bool FidelityFX::CreateDX11FSRContext(
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	bool a_reverseZ)
{
	DestroyDX11FSRContext();

	const bool hdr = globals::features::hdrDisplay.loaded;
	if (dx11CreateFailure.valid &&
		dx11CreateFailure.renderWidth == a_renderWidth && dx11CreateFailure.renderHeight == a_renderHeight &&
		dx11CreateFailure.displayWidth == a_displayWidth && dx11CreateFailure.displayHeight == a_displayHeight &&
		dx11CreateFailure.reverseZ == a_reverseZ && dx11CreateFailure.hdr == hdr) {
		return false;
	}

	auto fsrDevice = ffxGetDeviceDX11_Fsr31(globals::d3d::device);

	const uint32_t numContexts = 1;
	const size_t scratchBufferSize = ffxGetScratchMemorySizeDX11(numContexts);
	fsrScratchBuffer = calloc(scratchBufferSize, 1);
	if (!fsrScratchBuffer) {
		logger::critical("[FidelityFX] Failed to allocate DX11 FSR3 scratch buffer memory!");
		return false;
	}

	FfxInterface fsrInterface{};
	if (ffxGetInterfaceDX11(&fsrInterface, fsrDevice, fsrScratchBuffer, scratchBufferSize, numContexts) != FFX_OK) {
		logger::critical("[FidelityFX] Failed to initialize DX11 FSR3 backend interface!");
		free(fsrScratchBuffer);
		fsrScratchBuffer = nullptr;
		return false;
	}

	FfxFsr3ContextDescription contextDescription{};
	contextDescription.maxRenderSize.width = a_renderWidth;
	contextDescription.maxRenderSize.height = a_renderHeight;
	contextDescription.maxUpscaleSize.width = a_displayWidth;
	contextDescription.maxUpscaleSize.height = a_displayHeight;
	contextDescription.displaySize.width = a_displayWidth;
	contextDescription.displaySize.height = a_displayHeight;
	// FSR upscales kMAIN before the tonemap, so its input is HDR radiance whatever the display mode
	contextDescription.flags = FFX_FSR3_ENABLE_UPSCALING_ONLY | FFX_FSR3_ENABLE_AUTO_EXPOSURE | FFX_FSR3_ENABLE_HIGH_DYNAMIC_RANGE;
	if (a_reverseZ)
		contextDescription.flags |= FFX_FSR3_ENABLE_DEPTH_INVERTED;
	contextDescription.backBufferFormat = hdr ? FFX_SURFACE_FORMAT_R10G10B10A2_UNORM : FFX_SURFACE_FORMAT_R8G8B8A8_UNORM;

	g_dx11CreateBackendContext = fsrInterface.fpCreateBackendContext;
	g_dx11CreatePipeline = fsrInterface.fpCreatePipeline;
	fsrInterface.fpCreateBackendContext = &RecordDX11CreateBackendContext;
	fsrInterface.fpCreatePipeline = &RecordDX11CreatePipeline;
	contextDescription.backendInterfaceUpscaling = fsrInterface;

	DX11CreateRecorder recorder;
	g_dx11CreateRecorder = &recorder;
	const FfxErrorCode createResult = ffxFsr3ContextCreate(&fsrContext[0], &contextDescription);
	g_dx11CreateRecorder = nullptr;

	if (createResult != FFX_OK) {
		UnwindFailedDX11Create(fsrInterface, recorder);
		free(fsrScratchBuffer);
		fsrScratchBuffer = nullptr;
		// FfxFsr3Context is 2 MiB (FFX_FSR3_CONTEXT_SIZE uint32_t); zero in place so MSVC does not
		// materialize a 2 MiB temporary on the stack and overflow Skyrim's 1 MiB render-thread stack.
		std::memset(&fsrContext[0], 0, sizeof(fsrContext[0]));
		dx11CreateFailure = { true, a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, a_reverseZ, hdr };
		logger::critical("[FidelityFX] Failed to initialize DX11 FSR3 context (FfxErrorCode 0x{:08X}, Display: {}x{}, Render: {}x{}); not retrying this configuration",
			static_cast<uint32_t>(createResult), a_displayWidth, a_displayHeight, a_renderWidth, a_renderHeight);
		return false;
	}

	// A temporary DX11 dispatch while depth shaders compile must preserve
	// the DX12 provider and dimensions for the next frame.
	if (IsDX12UpscalingActive())
		return true;

	activeFSRPath = ActiveFSRPath::kDX11FSR31;
	activeVersionId = 0;
	activeVersionString = "3.1 (DX11 Legacy)";
	activeRenderWidth = a_renderWidth;
	activeRenderHeight = a_renderHeight;
	activeDisplayWidth = a_displayWidth;
	activeDisplayHeight = a_displayHeight;
	activeReverseZ = a_reverseZ;

	logger::info("[FidelityFX] Created DX11 FSR 3.1 legacy context (Display: {}x{}, Render: {}x{}, ReverseZ={})",
		a_displayWidth, a_displayHeight, a_renderWidth, a_renderHeight, a_reverseZ);
	return true;
}

void FidelityFX::DestroyDX12FSRContext()
{
	CancelPipelineWarmup();
	if (dx12UpscaleContext) {
		auto* bridge = DX12Bridge::GetSingleton();
		if (bridge && bridge->IsReady() && !globals::game::quitGame.load(std::memory_order_relaxed)) {
			const uint64_t val = bridge->SignalQueue();
			if (val > 0)
				bridge->WaitForFenceOnCPU(val, 2000);
		}

		if (hasLoaderFunctions) {
			ffxReturnCode_t rc = FFX_API_RETURN_OK;
			if (!SafeFfxDestroyContext(&dx12UpscaleContext, &rc) || rc != FFX_API_RETURN_OK) {
				logger::warn("[FidelityFX] Failed to destroy DX12 FSR context cleanly ({}: {})",
					static_cast<uint32_t>(rc), FfxReturnCodeToString(rc));
			}
		}
		dx12UpscaleContext = nullptr;
	}

	ReleaseDX12SharedTextures();
	dx12ResetPending = false;
	depthCopiedInEncode = false;
}

void FidelityFX::DestroyDX11FSRContext()
{
	if (fsrScratchBuffer) {
		if (ffxFsr3ContextDestroy(&fsrContext[0]) != FFX_OK)
			logger::critical("[FidelityFX] Failed to destroy DX11 FSR3 context!");
		free(fsrScratchBuffer);
		fsrScratchBuffer = nullptr;
	}
}

bool FidelityFX::EnsureDX12SharedTextures(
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
		sharedMotionVectors.IsValid() && sharedReactiveMask.IsValid() && sharedTransparencyMask.IsValid() &&
		sharedRenderWidth == a_renderWidth && sharedRenderHeight == a_renderHeight &&
		sharedDisplayWidth == a_displayWidth && sharedDisplayHeight == a_displayHeight &&
		sharedColorFormat == colorFmt && sharedMotionVectorFormat == mvFmt) {
		return true;
	}

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady())
		return false;

	const bool hadExistingTextures = sharedColorIn.IsValid() || sharedColorOut.IsValid() || sharedDepth.IsValid() ||
	                                 sharedMotionVectors.IsValid() || sharedReactiveMask.IsValid() || sharedTransparencyMask.IsValid();
	if (hadExistingTextures && !globals::game::quitGame.load(std::memory_order_relaxed)) {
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

	// Render-resolution HDR color input (separate from output so FSR 4 never aliases input/output)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = colorFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedColorIn.Create(desc, "FidelityFX::DX12ColorIn")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Display-resolution HDR color output (UAV required for FSR compute write)
	desc.Width = a_displayWidth;
	desc.Height = a_displayHeight;
	desc.Format = colorFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (!sharedColorOut.Create(desc, "FidelityFX::DX12ColorOut")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Plain single-plane R32_FLOAT shared depth copy (never share multi-plane typeless depth-stencil across DX11/DX12)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = DXGI_FORMAT_R32_FLOAT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET;
	if (!sharedDepth.Create(desc, "FidelityFX::DX12DepthR32F")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Render-resolution 2D motion vectors
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = mvFmt;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedMotionVectors.Create(desc, "FidelityFX::DX12MotionVectors")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Render-resolution reactive mask (R8_UNORM)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = DXGI_FORMAT_R8_UNORM;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedReactiveMask.Create(desc, "FidelityFX::DX12ReactiveMask")) {
		ReleaseDX12SharedTextures();
		return false;
	}

	// Render-resolution transparency & composition mask (R8_UNORM)
	desc.Width = a_renderWidth;
	desc.Height = a_renderHeight;
	desc.Format = DXGI_FORMAT_R8_UNORM;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	if (!sharedTransparencyMask.Create(desc, "FidelityFX::DX12TransparencyMask")) {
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

	logger::info("[FidelityFX] Created DX12 shared FSR textures (Render: {}x{}, Display: {}x{}, ColorFmt={}, MVFmt={})",
		a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight,
		static_cast<uint32_t>(colorFmt), static_cast<uint32_t>(mvFmt));
	return true;
}

void FidelityFX::ReleaseDX12SharedTextures()
{
	sharedColorIn.Reset();
	sharedColorOut.Reset();
	sharedDepth.Reset();
	sharedMotionVectors.Reset();
	sharedReactiveMask.Reset();
	sharedTransparencyMask.Reset();

	sharedRenderWidth = 0;
	sharedRenderHeight = 0;
	sharedDisplayWidth = 0;
	sharedDisplayHeight = 0;
	sharedColorFormat = DXGI_FORMAT_UNKNOWN;
	sharedMotionVectorFormat = DXGI_FORMAT_UNKNOWN;
	depthCopiedInEncode = false;
}

bool FidelityFX::EnsureFSRContext(
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	uint32_t a_displayWidth,
	uint32_t a_displayHeight,
	bool a_reverseZ)
{
	if (a_displayWidth == 0 || a_displayHeight == 0 || a_renderWidth == 0 || a_renderHeight == 0)
		return false;

	a_renderWidth = std::min(a_renderWidth, a_displayWidth);
	a_renderHeight = std::min(a_renderHeight, a_displayHeight);

	const auto& upscalingSettings = globals::features::upscaling.settings;
	const auto requestedMode = static_cast<BackendMode>(std::min(upscalingSettings.fsrBackendMode, 3u));

	// Promote from DX11 fallback to DX12 if DX12Bridge became ready after initial CreateFSRResources()
	const bool canPromoteToDX12 = (activeFSRPath == ActiveFSRPath::kDX11FSR31) &&
	                              (requestedMode != BackendMode::kFSR31DX11) &&
	                              !dx12RuntimeFaulted &&
	                              featureDX12Upscaler &&
	                              hasLoaderFunctions &&
	                              DX12Bridge::GetSingleton()->IsReady() &&
	                              (dx12FallbackReason == "DX12Bridge is unavailable");

	const bool matchesCurrent = (activeFSRPath != ActiveFSRPath::kNone) &&
	                            (activeBackendMode == requestedMode) &&
	                            (activeRenderWidth == a_renderWidth) &&
	                            (activeRenderHeight == a_renderHeight) &&
	                            (activeDisplayWidth == a_displayWidth) &&
	                            (activeDisplayHeight == a_displayHeight) &&
	                            (activeReverseZ == a_reverseZ) &&
	                            !canPromoteToDX12;

	if (matchesCurrent) {
		if (IsDX12UpscalingActive() && dx12UpscaleContext != nullptr)
			return true;
		if (activeFSRPath == ActiveFSRPath::kDX11FSR31 && fsrScratchBuffer != nullptr)
			return true;
	}

	DestroyDX12FSRContext();
	DestroyDX11FSRContext();
	activeFSRPath = ActiveFSRPath::kNone;
	activeVersionId = 0;
	activeVersionString.clear();

	if (TryCreateDX12Context(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, a_reverseZ, requestedMode)) {
		return true;
	}

	// Automatic crash-free fallback to the built-in DX11 FSR 3.1 path
	activeBackendMode = requestedMode;
	if (CreateDX11FSRContext(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, a_reverseZ)) {
		if (!dx12FallbackReason.empty() && requestedMode != BackendMode::kFSR31DX11) {
			logger::info("[FidelityFX] Active fallback to DX11 FSR 3.1 ({})", dx12FallbackReason);
		}
		return true;
	}

	// DX11 FSR 3.1 was selected explicitly but cannot be created on this device: use the closest
	// DX12 provider. activeBackendMode keeps the requested mode so the next frame's matchesCurrent
	// check holds instead of recreating the context.
	if (requestedMode == BackendMode::kFSR31DX11 &&
		(TryCreateDX12Context(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, a_reverseZ, BackendMode::kFSR31DX12) ||
			TryCreateDX12Context(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, a_reverseZ, BackendMode::kAuto))) {
		activeBackendMode = requestedMode;
		logger::warn("[FidelityFX] FSR 3.1 (DX11 Legacy) is unavailable on this device; using DX12 {} instead", activeVersionString);
		return true;
	}

	return false;
}

void FidelityFX::CreateFSRResources()
{
	// Probe available DX12 upscaler provider versions eagerly so UI/Debug panels list them
	// before the first rendered frame, while deferring heavy FSR context allocation until
	// PrepareForEncode() / Upscale() once dynamic resolution scaling and real kMAIN dims
	// are active (eliminating premature display-resolution ML context creation and frame-1
	// WaitForFenceOnCPU destroy/rebuild stalls).
	dx12RuntimeFaulted = false;
	dx12DispatchErrorLogged.Reset();
	QueryDX12UpscaleVersions();
}

void FidelityFX::DestroyFSRResources()
{
	DestroyDX12FSRContext();
	DestroyDX11FSRContext();

	activeFSRPath = ActiveFSRPath::kNone;
	activeVersionId = 0;
	activeVersionString.clear();
	activeRenderWidth = 0;
	activeRenderHeight = 0;
	activeDisplayWidth = 0;
	activeDisplayHeight = 0;
	dx11CreateFailure = {};

	// Reset crash logging flags when resources are destroyed
	fsrDispatchCrashLogged.Reset();
	dx12DispatchErrorLogged.Reset();
}

void FidelityFX::PrepareForEncode(ID3D11Resource* a_upscalingTexture, ID3D11Resource* a_motionVectors)
{
	depthCopiedInEncode = false;

	uint32_t renderWidth = 0;
	uint32_t renderHeight = 0;
	uint32_t displayWidth = 0;
	uint32_t displayHeight = 0;
	if (!ResolveUpscaleDimensions(a_upscalingTexture, renderWidth, renderHeight, displayWidth, displayHeight))
		return;

	if (!EnsureFSRContext(renderWidth, renderHeight, displayWidth, displayHeight, globals::features::reverseZ.IsActive()))
		return;

	if (IsDX12UpscalingActive()) {
		const DXGI_FORMAT colorFmt = QueryTexture2DFormat(a_upscalingTexture, DXGI_FORMAT_R16G16B16A16_FLOAT);
		const DXGI_FORMAT mvFmt = QueryTexture2DFormat(a_motionVectors, DXGI_FORMAT_R16G16_FLOAT);
		if (!EnsureDX12SharedTextures(renderWidth, renderHeight, displayWidth, displayHeight, colorFmt, mvFmt)) {
			logger::warn("[FidelityFX] Failed to allocate DX12 shared FSR textures; falling back to DX11 FSR 3.1");
			dx12RuntimeFaulted = true;
			dx12FallbackReason = "Failed to create DX12 shared interop textures";
			DestroyDX12FSRContext();
			activeFSRPath = ActiveFSRPath::kNone;
			activeVersionId = 0;
			activeVersionString.clear();
			CreateDX11FSRContext(renderWidth, renderHeight, displayWidth, displayHeight, globals::features::reverseZ.IsActive());
		}
	}
}

ID3D11UnorderedAccessView* FidelityFX::GetSharedDepthUAV() const
{
	if (!IsDX12UpscalingActive() || !sharedDepth.IsValid())
		return nullptr;
	return sharedDepth.GetUAV();
}

bool FidelityFX::QueryJitterPhaseCount(uint32_t a_renderWidth, uint32_t a_displayWidth, int32_t& a_outPhaseCount) const
{
	if (!IsDX12UpscalingActive() || !dx12UpscaleContext || !hasLoaderFunctions || a_renderWidth == 0 || a_displayWidth == 0)
		return false;

	ffx::QueryDescUpscaleGetJitterPhaseCount query{};
	query.renderWidth = a_renderWidth;
	query.displayWidth = a_displayWidth;
	query.pOutPhaseCount = &a_outPhaseCount;

	ffxContext ctx = dx12UpscaleContext;
	ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
	if (!SafeFfxQuery(&ctx, &query.header, &rc) || rc != FFX_API_RETURN_OK || a_outPhaseCount <= 0)
		return false;

	return true;
}

bool FidelityFX::QueryJitterOffset(int32_t a_index, int32_t a_phaseCount, float& a_outX, float& a_outY) const
{
	if (!IsDX12UpscalingActive() || !dx12UpscaleContext || !hasLoaderFunctions || a_phaseCount <= 0)
		return false;

	ffx::QueryDescUpscaleGetJitterOffset query{};
	query.index = a_index;
	query.phaseCount = a_phaseCount;
	query.pOutX = &a_outX;
	query.pOutY = &a_outY;

	ffxContext ctx = dx12UpscaleContext;
	ffxReturnCode_t rc = FFX_API_RETURN_ERROR;
	if (!SafeFfxQuery(&ctx, &query.header, &rc) || rc != FFX_API_RETURN_OK)
		return false;

	return std::isfinite(a_outX) && std::isfinite(a_outY);
}

bool FidelityFX::CopyDepthToSharedR32F(ID3D11ShaderResourceView* a_depthSRV, uint32_t a_renderWidth, uint32_t a_renderHeight, bool& a_shadersPending)
{
	auto& upscaling = globals::features::upscaling;
	auto* context = globals::d3d::context;
	auto* vs = upscaling.GetUpscaleVS();
	auto* ps = upscaling.GetCopyDepthToSharedBufferPS();
	auto* rtv = sharedDepth.GetRTV();

	if (!context || !a_depthSRV || !rtv || !upscaling.upscaleRasterizerState || !upscaling.upscaleBlendState)
		return false;
	if (!vs || !ps) {
		a_shadersPending = true;
		return false;
	}

	ScopedDepthCopyStateGuard stateGuard(context);

	ID3D11RenderTargetView* rtvs[1] = { rtv };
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

bool FidelityFX::UpscaleDX12(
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
	bool& a_shadersPending)
{
	a_shadersPending = false;
	auto* bridge = DX12Bridge::GetSingleton();
	auto* context = globals::d3d::context;
	if (!bridge || !bridge->IsReady() || !context || !dx12UpscaleContext || !hasLoaderFunctions)
		return false;

	const DXGI_FORMAT colorFmt = QueryTexture2DFormat(a_upscalingTexture, DXGI_FORMAT_R16G16B16A16_FLOAT);
	const DXGI_FORMAT mvFmt = QueryTexture2DFormat(a_motionVectors, DXGI_FORMAT_R16G16_FLOAT);

	if (!EnsureDX12SharedTextures(a_renderWidth, a_renderHeight, a_displayWidth, a_displayHeight, colorFmt, mvFmt)) {
		dx12FallbackReason = "Failed to allocate DX12 shared FSR textures";
		return false;
	}

	// Copy D3D11 render-resolution inputs into NT-shared textures before D3D11 -> D3D12 fence signal.
	if (!CopyTexture2DRegionSafe(context, sharedColorIn.GetResource11(), a_upscalingTexture, a_renderWidth, a_renderHeight) ||
		!CopyTexture2DRegionSafe(context, sharedMotionVectors.GetResource11(), a_motionVectors, a_renderWidth, a_renderHeight)) {
		dx12FallbackReason = "Failed to copy color/motion inputs to DX12 shared textures";
		return false;
	}

	const bool hasReactive = a_reactiveMask && CopyTexture2DRegionSafe(context, sharedReactiveMask.GetResource11(), a_reactiveMask, a_renderWidth, a_renderHeight);
	const bool hasTC = a_transparencyCompositionMask && CopyTexture2DRegionSafe(context, sharedTransparencyMask.GetResource11(), a_transparencyCompositionMask, a_renderWidth, a_renderHeight);

	// Populate plain single-plane R32_FLOAT shared depth if EncodeTexturesCS did not already write it.
	const bool copiedInEncode = depthCopiedInEncode;
	depthCopiedInEncode = false;
	if (!copiedInEncode && !CopyDepthToSharedR32F(a_depthSRV, a_renderWidth, a_renderHeight, a_shadersPending)) {
		if (!a_shadersPending)
			dx12FallbackReason = "Failed to copy depth to shared R32_FLOAT texture";
		return false;
	}

	auto& upscaling = globals::features::upscaling;
	const auto jitter = upscaling.jitter;
	const float preExposure = (globals::state->preExposure > 0.0f) ? globals::state->preExposure : 1.0f;
	const float frameTimeMs = std::max((*globals::game::deltaTime) * 1000.0f, 0.1f);
	const bool resetHistory = globals::state->ShouldResetHistory() || dx12ResetPending;
	const float clampedSharpness = std::clamp(a_sharpness, 0.0f, 1.0f);

	bool dispatchSehOk = false;
	ffxReturnCode_t dispatchRc = FFX_API_RETURN_ERROR;

	const bool passOk = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			sharedColorIn.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sharedDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sharedMotionVectors.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasReactive)
				sharedReactiveMask.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasTC)
				sharedTransparencyMask.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			sharedColorOut.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			ffx::DispatchDescUpscale dispatchDesc{};
			dispatchDesc.commandList = a_cmdList;
			dispatchDesc.color = ffxApiGetUpscaleResourceDX12(sharedColorIn.GetResource12(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchDesc.depth = ffxApiGetUpscaleResourceDX12(sharedDepth.GetResource12(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchDesc.motionVectors = ffxApiGetUpscaleResourceDX12(sharedMotionVectors.GetResource12(), FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchDesc.exposure = ffxApiGetUpscaleResourceDX12(nullptr);
			dispatchDesc.reactive = ffxApiGetUpscaleResourceDX12(hasReactive ? sharedReactiveMask.GetResource12() : nullptr, FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchDesc.transparencyAndComposition = ffxApiGetUpscaleResourceDX12(hasTC ? sharedTransparencyMask.GetResource12() : nullptr, FFX_API_RESOURCE_STATE_COMPUTE_READ);
			dispatchDesc.output = ffxApiGetUpscaleResourceDX12(sharedColorOut.GetResource12(), FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);

			dispatchDesc.jitterOffset.x = -jitter.x;
			dispatchDesc.jitterOffset.y = -jitter.y;
			dispatchDesc.motionVectorScale.x = static_cast<float>(a_renderWidth);
			dispatchDesc.motionVectorScale.y = static_cast<float>(a_renderHeight);
			dispatchDesc.renderSize = { a_renderWidth, a_renderHeight };
			dispatchDesc.upscaleSize = { a_displayWidth, a_displayHeight };
			dispatchDesc.enableSharpening = (clampedSharpness > 1e-4f);
			dispatchDesc.sharpness = clampedSharpness;
			dispatchDesc.frameTimeDelta = frameTimeMs;
			dispatchDesc.preExposure = preExposure;
			dispatchDesc.reset = resetHistory;
			dispatchDesc.cameraNear = *globals::game::cameraNear;
			dispatchDesc.cameraFar = *globals::game::cameraFar;
			dispatchDesc.cameraFovAngleVertical = Util::GetVerticalFOVRad();
			dispatchDesc.viewSpaceToMetersFactor = 0.01428222656f;
			dispatchDesc.flags = 0;

			dispatchSehOk = SafeFfxDispatch(&dx12UpscaleContext, &dispatchDesc.header, &dispatchRc);

			// Return all shared interop textures to COMMON before SignalD3D12ToD3D11() hands control back to D3D11.
			sharedColorIn.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			sharedDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			sharedMotionVectors.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasReactive)
				sharedReactiveMask.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasTC)
				sharedTransparencyMask.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			sharedColorOut.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/false);

	if (!passOk || !dispatchSehOk || dispatchRc != FFX_API_RETURN_OK) {
		if (dx12DispatchErrorLogged.First()) {
			logger::error("[FidelityFX] DX12 FSR dispatch failed (passOk={}, sehOk={}, rc={}: {}) - falling back to DX11 FSR 3.1",
				passOk, dispatchSehOk, static_cast<uint32_t>(dispatchRc), FfxReturnCodeToString(dispatchRc));
		}
		dx12FallbackReason = !passOk        ? "DX12Bridge::ExecuteComputePass failed" :
		                     !dispatchSehOk ? "DX12 FSR dispatch raised an exception" :
		                                      std::format("DX12 FSR dispatch returned {}", FfxReturnCodeToString(dispatchRc));
		return false;
	}

	dx12ResetPending = false;

	// Copy upscaled HDR output back into Skyrim's kMAIN (GPU-ordered after DX12Bridge::SignalD3D12ToD3D11).
	if (!CopyTexture2DRegionSafe(context, a_upscalingTexture, sharedColorOut.GetResource11(), a_displayWidth, a_displayHeight)) {
		dx12FallbackReason = "Failed to copy DX12 FSR output back to kMAIN";
		return false;
	}

	return true;
}

FfxResource ffxGetResource(ID3D11Resource* dx11Resource,
	[[maybe_unused]] wchar_t const* ffxResName,
	FfxResourceStates state = FFX_RESOURCE_STATE_PIXEL_COMPUTE_READ)
{
	FfxResource resource = {};
	resource.resource = reinterpret_cast<void*>(const_cast<ID3D11Resource*>(dx11Resource));
	resource.state = state;
	resource.description = GetFfxResourceDescriptionDX11(dx11Resource);

#ifdef _DEBUG
	if (ffxResName) {
		wcscpy_s(resource.name, ffxResName);
	}
#endif

	return resource;
}

void FidelityFX::UpscaleDX11(
	ID3D11Resource* a_upscalingTexture,
	ID3D11Resource* a_reactiveMask,
	ID3D11Resource* a_transparencyCompositionMask,
	ID3D11Resource* a_motionVectors,
	ID3D11Resource* a_depthResource,
	uint32_t a_renderWidth,
	uint32_t a_renderHeight,
	float a_sharpness)
{
	if (!fsrScratchBuffer)
		return;

	auto* context = globals::d3d::context;
	auto& upscaling = globals::features::upscaling;
	const auto jitter = upscaling.jitter;

	FfxFsr3DispatchUpscaleDescription dispatchParameters{};
	dispatchParameters.commandList = ffxGetCommandListDX11(context);
	dispatchParameters.color = ffxGetResource(a_upscalingTexture, L"FSR3_Input_OutputColor");
	dispatchParameters.depth = ffxGetResource(a_depthResource, L"FSR3_InputDepth");
	dispatchParameters.motionVectors = ffxGetResource(a_motionVectors, L"FSR3_InputMotionVectors");
	dispatchParameters.exposure = ffxGetResource(nullptr, L"FSR3_InputExposure");
	dispatchParameters.upscaleOutput = ffxGetResource(a_upscalingTexture, L"FSR3_OutputColor");
	dispatchParameters.reactive = ffxGetResource(a_reactiveMask, L"FSR3_InputReactiveMap");
	dispatchParameters.transparencyAndComposition = ffxGetResource(a_transparencyCompositionMask, L"FSR3_TransparencyAndCompositionMap");

	dispatchParameters.motionVectorScale.x = static_cast<float>(a_renderWidth);
	dispatchParameters.motionVectorScale.y = static_cast<float>(a_renderHeight);
	dispatchParameters.renderSize.width = a_renderWidth;
	dispatchParameters.renderSize.height = a_renderHeight;

	dispatchParameters.jitterOffset.x = -jitter.x;
	dispatchParameters.jitterOffset.y = -jitter.y;

	dispatchParameters.frameTimeDelta = (*globals::game::deltaTime) * 1000.f;
	dispatchParameters.cameraFar = *globals::game::cameraFar;
	dispatchParameters.cameraNear = *globals::game::cameraNear;
	dispatchParameters.enableSharpening = true;
	dispatchParameters.sharpness = a_sharpness;
	dispatchParameters.cameraFovAngleVertical = Util::GetVerticalFOVRad();
	dispatchParameters.viewSpaceToMetersFactor = 0.01428222656f;
	dispatchParameters.reset = globals::state->ShouldResetHistory();
	dispatchParameters.preExposure = globals::state->preExposure;
	dispatchParameters.flags = 0;

	FfxErrorCode rc = FFX_OK;
	if (!SafeFsr3DispatchDX11(&fsrContext[0], &dispatchParameters, &rc)) {
		if (fsrDispatchCrashLogged.First())
			logger::critical("[FidelityFX] FSR3 DX11 dispatch crashed - this may be caused by RenderDoc capture interfering with FSR operations. Try disabling RenderDoc capture.");
	} else if (rc != FFX_OK) {
		logger::critical("[FidelityFX] Failed to dispatch DX11 FSR3 upscaling (error {})!", static_cast<int>(rc));
	}
}

void FidelityFX::Upscale(
	ID3D11Resource* a_upscalingTexture,
	ID3D11Resource* a_reactiveMask,
	ID3D11Resource* a_transparencyCompositionMask,
	ID3D11Resource* a_motionVectors,
	float a_sharpness)
{
	auto* renderer = globals::game::renderer;
	auto* state = globals::state;
	if (!renderer || !state || !globals::game::graphicsState)
		return;

	auto& depthTexture = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	uint32_t renderWidth = 0;
	uint32_t renderHeight = 0;
	uint32_t displayWidth = 0;
	uint32_t displayHeight = 0;
	if (!ResolveUpscaleDimensions(a_upscalingTexture, renderWidth, renderHeight, displayWidth, displayHeight))
		return;

	const bool reverseZ = globals::features::reverseZ.IsActive();
	if (!EnsureFSRContext(renderWidth, renderHeight, displayWidth, displayHeight, reverseZ))
		return;

	if (state->frameAnnotations)
		state->BeginPerfEvent(IsDX12UpscalingActive() ? "FSR DX12 Dispatch" : "FSR DX11 Dispatch");

	if (IsDX12UpscalingActive()) {
		bool shadersPending = false;
		if (!UpscaleDX12(
				a_upscalingTexture,
				a_reactiveMask,
				a_transparencyCompositionMask,
				a_motionVectors,
				depthTexture.depthSRV,
				renderWidth,
				renderHeight,
				displayWidth,
				displayHeight,
				a_sharpness,
				shadersPending)) {
			if (shadersPending) {
				dx12ResetPending = true;
			} else {
				dx12RuntimeFaulted = true;
				DestroyDX12FSRContext();
				activeFSRPath = ActiveFSRPath::kNone;
				activeVersionId = 0;
				activeVersionString.clear();
			}
			if ((shadersPending && fsrScratchBuffer) || CreateDX11FSRContext(renderWidth, renderHeight, displayWidth, displayHeight, reverseZ)) {
				UpscaleDX11(
					a_upscalingTexture,
					a_reactiveMask,
					a_transparencyCompositionMask,
					a_motionVectors,
					depthTexture.texture,
					renderWidth,
					renderHeight,
					a_sharpness);
			}
		} else if (fsrScratchBuffer) {
			DestroyDX11FSRContext();
		}
	} else {
		UpscaleDX11(
			a_upscalingTexture,
			a_reactiveMask,
			a_transparencyCompositionMask,
			a_motionVectors,
			depthTexture.texture,
			renderWidth,
			renderHeight,
			a_sharpness);
	}

	if (state->frameAnnotations)
		state->EndPerfEvent();
}
