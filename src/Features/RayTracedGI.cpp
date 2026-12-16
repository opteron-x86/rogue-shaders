#include "RayTracedGI.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <format>
#include <shared_mutex>

#include "../DX12/DX12Bridge.h"
#include "../DX12/DX12RayTracing.h"
#include "../DX12/DX12ShaderCache.h"
#include "../DX12/DX12SharedResource.h"
#include "../DX12/UniversalDenoiser.h"
#include "../I18n/I18n.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "HiZPyramid.h"
#include "LightLimitFix.h"
#include "LinearLighting.h"
#include "PhysicalSky.h"
#include "RadianceCascadesGI.h"
#include "ScreenSpaceGI.h"
#include "Skylighting.h"
#include "State.h"
#include "StreamLOD.h"
#include "Util.h"
#include "Utils/ColorSpace.h"
#include "Utils/DebugSection.h"

#define I18N_KEY_PREFIX "feature.ray_traced_gi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RayTracedGI::Settings,
	Enabled,
	PreferDXR,
	HalfResolutionTrace,
	EnableSpecularGI,
	EnableVanillaSSAO,
	UseExternalDenoiser,
	RaysPerPixel,
	MaxRaySteps,
	MaxRayDistance,
	NormalBias,
	Thickness,
	SharcEnabled,
	SharcVoxelSize,
	SharcSceneScale,
	SharcAccumulation,
	SharcBounceWeight,
	SharcMaxAgeFrames,
	SharcUpdateStride,
	RestirEnabled,
	EnableHistogramStratification,
	RestirSpatialRadius,
	RestirHistogramBuckets,
	RestirTemporalHistoryMax,
	RestirDirectWeight,
	RestirBounceInjectWeight,
	UseWorldSceneProxy,
	UseSkylighting,
	RTMemoryBudgetMB,
	GIStrength,
	GISaturation,
	AOPower,
	SpecularStrength,
	SkyRadianceWeight,
	InteriorFallbackWeight,
	DepthFadeRange,
	TemporalBlend,
	BilateralDepthSigma,
	DenoiserTier,
	DenoiserTemporalAlpha,
	DenoiserAtrousIterations)

namespace
{
	constexpr uint32_t kFlagEnableSpecularGI = 1u << 0;
	constexpr uint32_t kFlagEnableSkylighting = 1u << 1;
	constexpr uint32_t kFlagEnablePhysicalSky = 1u << 2;
	constexpr uint32_t kFlagEnableWorldProxy = 1u << 3;
	constexpr uint32_t kFlagUseDXR = 1u << 4;
	constexpr uint32_t kFlagResetHistory = 1u << 5;
	constexpr uint32_t kFlagResetSharc = 1u << 6;
	constexpr uint32_t kFlagHistogramStrat = 1u << 7;
	constexpr uint32_t kFlagHasNRC = 1u << 8;
	constexpr uint32_t kFlagHalfRes = 1u << 9;
	constexpr uint32_t kFlagReverseZ = 1u << 10;
	constexpr uint32_t kFlagEnableDynCube = 1u << 11;
	constexpr uint32_t kFlagUpsampleOnly = 1u << 12;

	constexpr uint32_t kLightFlagDirectional = 1u << 0;
	constexpr uint32_t kLightFlagInverseSquare = 1u << 1;
	constexpr uint32_t kLightFlagArea = 1u << 2;

	void ClampFloatSetting(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	constexpr uint32_t Align256(size_t a_bytes) noexcept
	{
		return static_cast<uint32_t>((a_bytes + 255u) & ~size_t{ 255u });
	}

	struct TextureKey
	{
		uint32_t width = 0u;
		uint32_t height = 0u;
		uint32_t mipLevels = 0u;
		DXGI_FORMAT resourceFormat = DXGI_FORMAT_UNKNOWN;
		DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;

		bool operator==(const TextureKey&) const = default;
	};

	bool ExtractTexture2DFromSRV(
		ID3D11ShaderResourceView* a_srv,
		winrt::com_ptr<ID3D11Texture2D>& a_outTex,
		D3D11_TEXTURE2D_DESC& a_outDesc,
		DXGI_FORMAT& a_outSrvFormat)
	{
		if (!a_srv)
			return false;

		winrt::com_ptr<ID3D11Resource> res;
		a_srv->GetResource(res.put());
		if (!res)
			return false;

		if (FAILED(res->QueryInterface(IID_PPV_ARGS(a_outTex.put()))) || !a_outTex)
			return false;

		a_outTex->GetDesc(&a_outDesc);
		if (a_outDesc.Width == 0u || a_outDesc.Height == 0u || a_outDesc.ArraySize != 1u || a_outDesc.SampleDesc.Count > 1u)
			return false;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		a_srv->GetDesc(&srvDesc);
		a_outSrvFormat = (srvDesc.Format != DXGI_FORMAT_UNKNOWN) ? srvDesc.Format : a_outDesc.Format;
		return true;
	}

	DXGI_FORMAT ResolveConcreteFormat(DXGI_FORMAT a_resourceFmt, DXGI_FORMAT a_srvFmt) noexcept
	{
		if (a_srvFmt != DXGI_FORMAT_UNKNOWN)
			return a_srvFmt;
		switch (a_resourceFmt) {
		case DXGI_FORMAT_R32_TYPELESS:
			return DXGI_FORMAT_R32_FLOAT;
		case DXGI_FORMAT_R16_TYPELESS:
			return DXGI_FORMAT_R16_UNORM;
		case DXGI_FORMAT_R16G16_TYPELESS:
			return DXGI_FORMAT_R16G16_FLOAT;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			return DXGI_FORMAT_R16G16B16A16_FLOAT;
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			return DXGI_FORMAT_R10G10B10A2_UNORM;
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			return DXGI_FORMAT_R8G8B8A8_UNORM;
		case DXGI_FORMAT_R32G32_TYPELESS:
			return DXGI_FORMAT_R32G32_FLOAT;
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return DXGI_FORMAT_R32G32B32A32_FLOAT;
		default:
			return a_resourceFmt;
		}
	}

	void CopyTexture2DMip0Safe(
		ID3D11DeviceContext* a_ctx,
		ID3D11Texture2D* a_dst,
		ID3D11Texture2D* a_src,
		const D3D11_TEXTURE2D_DESC& a_srcDesc)
	{
		if (!a_ctx || !a_dst || !a_src)
			return;
		D3D11_TEXTURE2D_DESC dstDesc{};
		a_dst->GetDesc(&dstDesc);
		if (dstDesc.Width == a_srcDesc.Width &&
			dstDesc.Height == a_srcDesc.Height &&
			dstDesc.MipLevels == a_srcDesc.MipLevels &&
			dstDesc.ArraySize == a_srcDesc.ArraySize &&
			dstDesc.Format == a_srcDesc.Format) {
			a_ctx->CopyResource(a_dst, a_src);
			return;
		}
		const UINT copyW = std::min(dstDesc.Width, a_srcDesc.Width);
		const UINT copyH = std::min(dstDesc.Height, a_srcDesc.Height);
		if (copyW == 0u || copyH == 0u)
			return;
		D3D11_BOX srcBox{ 0u, 0u, 0u, copyW, copyH, 1u };
		a_ctx->CopySubresourceRegion(a_dst, 0u, 0u, 0u, 0u, a_src, 0u, &srcBox);
	}

	void TransitionBuf12(
		ID3D12GraphicsCommandList* a_cmdList,
		ID3D12Resource* a_res,
		D3D12_RESOURCE_STATES& a_state,
		D3D12_RESOURCE_STATES a_target)
	{
		if (!a_cmdList || !a_res || a_state == a_target)
			return;
		const D3D12_RESOURCE_BARRIER b = CD3DX12_RESOURCE_BARRIER::Transition(a_res, a_state, a_target);
		a_cmdList->ResourceBarrier(1u, &b);
		a_state = a_target;
	}
}  // namespace

struct RayTracedGI::DX12PipelineResources
{
	// Verify byte-exact PerFrameCB layout parity with RayTracedGI/RayTracedGI_SM66.hlsli.
	static_assert(offsetof(globals::FrameBuffer, CameraView) == 0u);
	static_assert(offsetof(globals::FrameBuffer, CameraProj) == 4u * 16u);
	static_assert(offsetof(globals::FrameBuffer, CameraViewInverse) == 28u * 16u);
	static_assert(offsetof(globals::FrameBuffer, CameraViewProjInverse) == 32u * 16u);

	static constexpr uint32_t kFrameRing = 3u;
	// t0 (SceneTLAS) is bound as an inline Root SRV; t1..t11 live in the SRV descriptor table.
	static constexpr uint32_t kSrvTableCount = 11u;
	static constexpr uint32_t kUavCount = 10u;
	static constexpr uint32_t kSliceStride = kSrvTableCount + kUavCount;  // 21 descriptors per slice
	static constexpr uint32_t kSlicesPerFrame = 2u;                       // Slice 0: Update/ReSTIR/ResolveCache, Slice 1: GIResolve
	static constexpr uint32_t kTotalDescriptors = kFrameRing * kSlicesPerFrame * kSliceStride;

	winrt::com_ptr<ID3D12RootSignature> rootSignature;
	winrt::com_ptr<ID3D12PipelineState> sharcUpdatePSO;
	winrt::com_ptr<ID3D12PipelineState> sharcResolvePSO;
	winrt::com_ptr<ID3D12PipelineState> restirDIPSO;
	winrt::com_ptr<ID3D12PipelineState> resolveGIPSO;
	winrt::com_ptr<ID3D12DescriptorHeap> descHeap;
	UINT descStride = 0u;

	// Triple-buffered CB ring (2 CB pairs per frame: normal + optional SharcReset pre-pass)
	winrt::com_ptr<ID3D12Resource> cbUploadRing;
	uint8_t* cbMapped = nullptr;
	uint32_t cbOffsetB1 = 0u;
	uint32_t cbOffsetB1Reset = 0u;
	uint32_t cbOffsetB12 = 0u;
	uint32_t cbSlotStride = 0u;
	uint32_t frameRingIdx = 0u;

	// Triple-buffered ActiveLights upload ring
	std::array<winrt::com_ptr<ID3D12Resource>, kFrameRing> lightsUploadRing{};
	std::array<RTLight*, kFrameRing> lightsMapped{};

	// Persistent SHaRC spatial-hash buffers (1,048,576 entries = 32 MB total)
	winrt::com_ptr<ID3D12Resource> sharcKeysBuf;      // 8 MB (uint2)
	winrt::com_ptr<ID3D12Resource> sharcAccumBuf;     // 16 MB (uint4)
	winrt::com_ptr<ID3D12Resource> sharcResolvedBuf;  // 8 MB (uint2)
	winrt::com_ptr<ID3D12Resource> sharcStatsBuf;     // 16 B (4 x uint)
	D3D12_RESOURCE_STATES sharcStatsState = D3D12_RESOURCE_STATE_COMMON;
	winrt::com_ptr<ID3D12Resource> sharcStatsZeroUpload;
	std::array<winrt::com_ptr<ID3D12Resource>, kFrameRing> sharcStatsReadback{};
	std::array<bool, kFrameRing> sharcStatsReadbackValid{};

	// Double-buffered ReSTIR DI reservoirs at TraceDim
	std::array<winrt::com_ptr<ID3D12Resource>, 2> reservoirBuf{};
	std::array<D3D12_RESOURCE_STATES, 2> reservoirState{ D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
	uint32_t reservoirPixelCapacity = 0u;
	uint32_t reservoirHistIdx = 0u;

	// Zero-initialized 1x1 black texture bound on unused/optional SRV slots (t5 HiZ placeholder, t6 MV fallback, t10 NRC fallback)
	winrt::com_ptr<ID3D12Resource> dummyBlackTex;
	winrt::com_ptr<ID3D12Resource> dummyBlackUpload;
	bool dummyBlackCleared = false;

	// Shared D3D11 <-> D3D12 textures (always single-plane concrete formats; never typeless multi-plane depth)
	DX12SharedTexture depthR32Tex;
	DX12SharedTexture normalRoughnessTex;
	DX12SharedTexture albedoTex;
	DX12SharedTexture radianceTex;
	DX12SharedTexture motionVectorTex;
	DX12SharedTexture prevDepthTex;
	DX12SharedTexture nrcTex;
	DX12SharedTexture terrainHeightTex;

	DX12SharedTexture outRestirDirectTex;
	DX12SharedTexture outAoTex;
	DX12SharedTexture outIlYTex;
	DX12SharedTexture outIlCoCgTex;
	DX12SharedTexture outSpecularTex;

	TextureKey depthKey{};
	TextureKey normalKey{};
	TextureKey albedoKey{};
	TextureKey radianceKey{};
	TextureKey mvKey{};
	TextureKey prevDepthKey{};
	TextureKey nrcKey{};
	TextureKey terrainKey{};
	TextureKey outRestirKey{};
	TextureKey outAoKey{};
	TextureKey outIlYKey{};
	TextureKey outIlCoCgKey{};
	TextureKey outSpecKey{};

	uint64_t lastTerrainRevisionCopied = 0u;
	bool terrainHeightCopied = false;
	bool pipelineAttempted = false;
	bool pipelineReady = false;
	bool sharcInitialized = false;
	bool interopFailed = false;
	uint32_t lastInteropFailFullW = 0u;
	uint32_t lastInteropFailFullH = 0u;
	uint32_t lastInteropFailTraceW = 0u;
	uint32_t lastInteropFailTraceH = 0u;
	std::string lastPipelineError;
	std::string lastInteropError;

	~DX12PipelineResources()
	{
		Reset(false);
	}

	void Reset(bool a_waitForGpu)
	{
		if (a_waitForGpu && !globals::game::quitGame.load(std::memory_order_relaxed)) {
			if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
				const uint64_t val = bridge->SignalQueue();
				if (val > 0u)
					bridge->WaitForFenceOnCPU(val, 2000u);
			}
		}

		if (cbUploadRing && cbMapped)
			cbUploadRing->Unmap(0u, nullptr);
		cbMapped = nullptr;
		cbUploadRing = nullptr;

		for (uint32_t i = 0u; i < kFrameRing; ++i) {
			if (lightsUploadRing[i] && lightsMapped[i])
				lightsUploadRing[i]->Unmap(0u, nullptr);
			lightsMapped[i] = nullptr;
			lightsUploadRing[i] = nullptr;
			sharcStatsReadback[i] = nullptr;
			sharcStatsReadbackValid[i] = false;
		}

		sharcStatsZeroUpload = nullptr;
		sharcStatsBuf = nullptr;
		sharcResolvedBuf = nullptr;
		sharcAccumBuf = nullptr;
		sharcKeysBuf = nullptr;
		sharcStatsState = D3D12_RESOURCE_STATE_COMMON;

		reservoirBuf[0] = nullptr;
		reservoirBuf[1] = nullptr;
		reservoirState = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
		reservoirPixelCapacity = 0u;
		reservoirHistIdx = 0u;

		dummyBlackUpload = nullptr;
		dummyBlackTex = nullptr;
		dummyBlackCleared = false;

		depthR32Tex.Reset();
		normalRoughnessTex.Reset();
		albedoTex.Reset();
		radianceTex.Reset();
		motionVectorTex.Reset();
		prevDepthTex.Reset();
		nrcTex.Reset();
		terrainHeightTex.Reset();

		outRestirDirectTex.Reset();
		outAoTex.Reset();
		outIlYTex.Reset();
		outIlCoCgTex.Reset();
		outSpecularTex.Reset();

		depthKey = {};
		normalKey = {};
		albedoKey = {};
		radianceKey = {};
		mvKey = {};
		prevDepthKey = {};
		nrcKey = {};
		terrainKey = {};
		outRestirKey = {};
		outAoKey = {};
		outIlYKey = {};
		outIlCoCgKey = {};
		outSpecKey = {};

		descHeap = nullptr;
		resolveGIPSO = nullptr;
		restirDIPSO = nullptr;
		sharcResolvePSO = nullptr;
		sharcUpdatePSO = nullptr;
		rootSignature = nullptr;

		lastTerrainRevisionCopied = 0u;
		terrainHeightCopied = false;
		pipelineAttempted = false;
		pipelineReady = false;
		sharcInitialized = false;
		interopFailed = false;
		lastInteropFailFullW = 0u;
		lastInteropFailFullH = 0u;
		lastInteropFailTraceW = 0u;
		lastInteropFailTraceH = 0u;
		lastPipelineError.clear();
		lastInteropError.clear();
	}

	bool CreateDefaultBuffer(ID3D12Device* a_device, winrt::com_ptr<ID3D12Resource>& a_out, uint64_t a_bytes, D3D12_RESOURCE_STATES a_initState, const wchar_t* a_name)
	{
		const CD3DX12_HEAP_PROPERTIES heapProps(D3D12_HEAP_TYPE_DEFAULT);
		const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(a_bytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
		const HRESULT hr = a_device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, a_initState, nullptr, IID_PPV_ARGS(a_out.put()));
		if (FAILED(hr) || !a_out) {
			a_out = nullptr;
			return false;
		}
		a_out->SetName(a_name);
		return true;
	}

	bool EnsurePipeline(ID3D12Device* a_device)
	{
		if (pipelineReady)
			return true;
		if (!a_device) {
			lastPipelineError = "Null D3D12 device";
			return false;
		}

		auto* shaderCache = DX12ShaderCache::GetSingleton();
		if (!shaderCache || !shaderCache->EnsureInitialized()) {
			lastPipelineError = "Runtime DXC (dxcompiler.dll) unavailable";
			return false;
		}

		if (pipelineAttempted)
			return false;
		pipelineAttempted = true;
		lastPipelineError.clear();

		// Unified root signature shared across SharcUpdate, SharcResolve, RestirDI, and RayTracedGIResolve:
		// b1 (RayTracedGICB), b12 (PerFrameCB), inline root SRV t0 (SceneTLAS GPU VA),
		// descriptor table t1..t11 (11 Texture2D/StructuredBuffer SRVs), descriptor table u0..u9 (10 UAVs),
		// s0..s1 (Point/Linear Clamp).
		CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvTableCount, 1u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
		CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kUavCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

		std::array<CD3DX12_ROOT_PARAMETER1, 5> params{};
		params[0].InitAsConstantBufferView(1u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
		params[1].InitAsConstantBufferView(12u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
		params[2].InitAsShaderResourceView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE, D3D12_SHADER_VISIBILITY_ALL);
		params[3].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
		params[4].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

		std::array<CD3DX12_STATIC_SAMPLER_DESC, 2> samplers{};
		samplers[0].Init(0u, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		samplers[1].Init(1u, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

		CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.Init_1_1(static_cast<UINT>(params.size()), params.data(), static_cast<UINT>(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE);

		winrt::com_ptr<ID3DBlob> sigBlob;
		winrt::com_ptr<ID3DBlob> errBlob;
		HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, sigBlob.put(), errBlob.put());
		if (FAILED(hr) || !sigBlob) {
			lastPipelineError = std::format("Root signature serialization failed (0x{:08X})", static_cast<uint32_t>(hr));
			logger::warn("[RayTracedGI] Root signature serialization failed (HRESULT: 0x{:08X}); using software hybrid fallback", static_cast<uint32_t>(hr));
			return false;
		}

		hr = a_device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(rootSignature.put()));
		if (FAILED(hr) || !rootSignature) {
			lastPipelineError = std::format("CreateRootSignature failed (0x{:08X})", static_cast<uint32_t>(hr));
			logger::warn("[RayTracedGI] CreateRootSignature failed (HRESULT: 0x{:08X}); using software hybrid fallback", static_cast<uint32_t>(hr));
			return false;
		}
		rootSignature->SetName(L"RayTracedGI::DX12RootSignature");

		// Collect active color-space / common defines (ENABLE_ACESCG, etc.)
		std::vector<DX12ShaderDefine> defines;
		for (auto* feature : Feature::GetFeatureList()) {
			if (!feature || !feature->loaded)
				continue;
			for (const auto& [name, value] : feature->GetCommonShaderDefines()) {
				if (std::ranges::none_of(defines, [&](const DX12ShaderDefine& d) { return d.name == name; }))
					defines.push_back({ std::string(name), std::string(value) });
			}
		}

		auto compilePso = [&](const wchar_t* a_path, const char* a_label, const wchar_t* a_psoName, winrt::com_ptr<ID3D12PipelineState>& a_out) -> bool {
			const DX12ShaderBlob blob = shaderCache->CompileFromFile(a_path, "main", "cs_6_6", defines);
			if (!blob.IsValid()) {
				lastPipelineError = std::format("{} DXC compile failed", a_label);
				return false;
			}
			a_out = shaderCache->CreateComputePipelineState(rootSignature.get(), blob, a_psoName, a_device);
			if (!a_out) {
				lastPipelineError = std::format("{} CreateComputePipelineState failed", a_label);
				return false;
			}
			return true;
		};

		if (!compilePso(L"Data\\Shaders\\RayTracedGI\\SharcUpdate_SM66.cs.hlsl", "SharcUpdate_SM66", L"RayTracedGI::SharcUpdatePSO", sharcUpdatePSO) ||
			!compilePso(L"Data\\Shaders\\RayTracedGI\\SharcResolve_SM66.cs.hlsl", "SharcResolve_SM66", L"RayTracedGI::SharcResolvePSO", sharcResolvePSO) ||
			!compilePso(L"Data\\Shaders\\RayTracedGI\\RestirDI_SM66.cs.hlsl", "RestirDI_SM66", L"RayTracedGI::RestirDIPSO", restirDIPSO) ||
			!compilePso(L"Data\\Shaders\\RayTracedGI\\RayTracedGIResolve_SM66.cs.hlsl", "RayTracedGIResolve_SM66", L"RayTracedGI::ResolveGIPSO", resolveGIPSO)) {
			logger::warn("[RayTracedGI] DX12 SM 6.6 shader/PSO init failed ({}); using DX11 software hybrid fallback", lastPipelineError);
			sharcUpdatePSO = nullptr;
			sharcResolvePSO = nullptr;
			restirDIPSO = nullptr;
			resolveGIPSO = nullptr;
			rootSignature = nullptr;
			return false;
		}

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.NumDescriptors = kTotalDescriptors;
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descHeap.put()));
		if (FAILED(hr) || !descHeap) {
			const std::string err = std::format("CreateDescriptorHeap failed (0x{:08X})", static_cast<uint32_t>(hr));
			Reset(false);
			pipelineAttempted = true;
			lastPipelineError = err;
			return false;
		}
		descHeap->SetName(L"RayTracedGI::DX12DescriptorHeap");
		descStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		// CB upload ring
		cbOffsetB1 = 0u;
		cbOffsetB1Reset = cbOffsetB1 + Align256(sizeof(RayTracedGICB));
		cbOffsetB12 = cbOffsetB1Reset + Align256(sizeof(RayTracedGICB));
		cbSlotStride = cbOffsetB12 + Align256(sizeof(globals::FrameBuffer));

		const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
		const CD3DX12_HEAP_PROPERTIES readbackHeap(D3D12_HEAP_TYPE_READBACK);
		const D3D12_RANGE emptyRead{ 0u, 0u };

		auto failInit = [&](std::string a_reason) {
			Reset(false);
			pipelineAttempted = true;
			lastPipelineError = std::move(a_reason);
			logger::warn("[RayTracedGI] DX12 pipeline resource allocation failed ({}); using DX11 software hybrid fallback", lastPipelineError);
			return false;
		};

		{
			const CD3DX12_RESOURCE_DESC cbDesc = CD3DX12_RESOURCE_DESC::Buffer(static_cast<UINT64>(cbSlotStride) * kFrameRing);
			if (FAILED(a_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &cbDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(cbUploadRing.put()))) || !cbUploadRing)
				return failInit("CB upload ring allocation failed");
			cbUploadRing->SetName(L"RayTracedGI::DX12CbUploadRing");
			void* ptr = nullptr;
			if (FAILED(cbUploadRing->Map(0u, &emptyRead, &ptr)) || !ptr)
				return failInit("CB upload ring Map failed");
			cbMapped = static_cast<uint8_t*>(ptr);
		}

		// ActiveLights upload ring + SHaRC telemetry readback ring
		const uint64_t lightsBytes = static_cast<uint64_t>(kMaxActiveLights) * sizeof(RTLight);
		for (uint32_t i = 0u; i < kFrameRing; ++i) {
			const CD3DX12_RESOURCE_DESC lDesc = CD3DX12_RESOURCE_DESC::Buffer(lightsBytes);
			if (FAILED(a_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &lDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(lightsUploadRing[i].put()))) || !lightsUploadRing[i])
				return failInit("ActiveLights upload ring allocation failed");
			lightsUploadRing[i]->SetName(std::format(L"RayTracedGI::ActiveLightsUpload[{}]", i).c_str());
			void* ptr = nullptr;
			if (FAILED(lightsUploadRing[i]->Map(0u, &emptyRead, &ptr)) || !ptr)
				return failInit("ActiveLights upload ring Map failed");
			lightsMapped[i] = static_cast<RTLight*>(ptr);

			const CD3DX12_RESOURCE_DESC rbDesc = CD3DX12_RESOURCE_DESC::Buffer(16ull);
			if (FAILED(a_device->CreateCommittedResource(&readbackHeap, D3D12_HEAP_FLAG_NONE, &rbDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(sharcStatsReadback[i].put()))) || !sharcStatsReadback[i])
				return failInit("SHaRC stats readback allocation failed");
			sharcStatsReadback[i]->SetName(std::format(L"RayTracedGI::SharcStatsReadback[{}]", i).c_str());
			sharcStatsReadbackValid[i] = false;
		}

		// Persistent 1,048,576-entry SHaRC spatial hash buffers (32 MB total)
		if (!CreateDefaultBuffer(a_device, sharcKeysBuf, static_cast<uint64_t>(kSharcCapacity) * 8ull, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RayTracedGI::SharcKeys") ||
			!CreateDefaultBuffer(a_device, sharcAccumBuf, static_cast<uint64_t>(kSharcCapacity) * 16ull, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RayTracedGI::SharcAccum") ||
			!CreateDefaultBuffer(a_device, sharcResolvedBuf, static_cast<uint64_t>(kSharcCapacity) * 8ull, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"RayTracedGI::SharcResolved") ||
			!CreateDefaultBuffer(a_device, sharcStatsBuf, 16ull, D3D12_RESOURCE_STATE_COMMON, L"RayTracedGI::SharcStats"))
			return failInit("SHaRC GPU hash buffer allocation failed");
		sharcStatsState = D3D12_RESOURCE_STATE_COMMON;

		{
			const CD3DX12_RESOURCE_DESC zeroDesc = CD3DX12_RESOURCE_DESC::Buffer(16ull);
			if (FAILED(a_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &zeroDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(sharcStatsZeroUpload.put()))) || !sharcStatsZeroUpload)
				return failInit("SHaRC zero upload buffer allocation failed");
			sharcStatsZeroUpload->SetName(L"RayTracedGI::SharcStatsZeroUpload");
			void* ptr = nullptr;
			if (SUCCEEDED(sharcStatsZeroUpload->Map(0u, &emptyRead, &ptr)) && ptr) {
				std::memset(ptr, 0, 16u);
				sharcStatsZeroUpload->Unmap(0u, nullptr);
			}
		}

		// Zero-initialized 1x1 black texture for optional SRV slots (t5/t6/t10)
		{
			const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
			const CD3DX12_RESOURCE_DESC texDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16B16A16_FLOAT, 1u, 1u, 1u, 1u);
			if (FAILED(a_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(dummyBlackTex.put()))) || !dummyBlackTex)
				return failInit("Dummy black texture allocation failed");
			dummyBlackTex->SetName(L"RayTracedGI::DummyBlackTex");

			const CD3DX12_RESOURCE_DESC upDesc = CD3DX12_RESOURCE_DESC::Buffer(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
			if (FAILED(a_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(dummyBlackUpload.put()))) || !dummyBlackUpload)
				return failInit("Dummy black upload buffer allocation failed");
			dummyBlackUpload->SetName(L"RayTracedGI::DummyBlackUpload");
			void* ptr = nullptr;
			if (SUCCEEDED(dummyBlackUpload->Map(0u, &emptyRead, &ptr)) && ptr) {
				std::memset(ptr, 0, D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
				dummyBlackUpload->Unmap(0u, nullptr);
			}
			dummyBlackCleared = false;
		}

		pipelineReady = true;
		sharcInitialized = false;
		lastPipelineError.clear();
		logger::info("[RayTracedGI] DX12 SM 6.6 Inline Ray Tracing + SHaRC (1M entries) + Histogram-Stratified ReSTIR DI pipeline ready");
		return true;
	}

	bool EnsureReservoirs(ID3D12Device* a_device, uint32_t a_traceW, uint32_t a_traceH, bool& a_outRecreated)
	{
		a_outRecreated = false;
		const uint32_t needed = std::max(1u, a_traceW * a_traceH);
		if (reservoirBuf[0] && reservoirBuf[1] && reservoirPixelCapacity == needed)
			return true;

		if (reservoirBuf[0] || reservoirBuf[1]) {
			if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
				const uint64_t val = bridge->SignalQueue();
				if (val > 0u)
					bridge->WaitForFenceOnCPU(val, 2000u);
			}
		}

		const uint64_t bytes = static_cast<uint64_t>(needed) * sizeof(RestirReservoir);
		if (!CreateDefaultBuffer(a_device, reservoirBuf[0], bytes, D3D12_RESOURCE_STATE_COMMON, L"RayTracedGI::RestirReservoirs[0]") ||
			!CreateDefaultBuffer(a_device, reservoirBuf[1], bytes, D3D12_RESOURCE_STATE_COMMON, L"RayTracedGI::RestirReservoirs[1]")) {
			reservoirBuf[0] = nullptr;
			reservoirBuf[1] = nullptr;
			reservoirPixelCapacity = 0u;
			lastInteropError = "ReSTIR reservoir buffer allocation failed";
			return false;
		}
		reservoirState = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
		reservoirPixelCapacity = needed;
		reservoirHistIdx = 0u;
		a_outRecreated = true;
		return true;
	}

	bool EnsureSharedTexture(
		DX12SharedTexture& a_tex,
		TextureKey& a_cachedKey,
		const D3D11_TEXTURE2D_DESC& a_srcDesc,
		DXGI_FORMAT a_srvFormat,
		UINT a_bindFlags,
		const char* a_name,
		bool* a_outRecreated = nullptr)
	{
		if (a_outRecreated)
			*a_outRecreated = false;
		const DXGI_FORMAT concreteFmt = ResolveConcreteFormat(a_srcDesc.Format, a_srvFormat);
		const TextureKey wanted{
			.width = a_srcDesc.Width,
			.height = a_srcDesc.Height,
			.mipLevels = 1u,
			.resourceFormat = concreteFmt,
			.srvFormat = concreteFmt
		};
		if (a_tex.IsValid() && a_cachedKey == wanted)
			return true;

		if (a_tex.IsValid()) {
			if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
				const uint64_t val = bridge->SignalQueue();
				if (val > 0u)
					bridge->WaitForFenceOnCPU(val, 2000u);
			}
		}

		D3D11_TEXTURE2D_DESC sharedDesc{};
		sharedDesc.Width = wanted.width;
		sharedDesc.Height = wanted.height;
		sharedDesc.MipLevels = 1u;
		sharedDesc.ArraySize = 1u;
		sharedDesc.Format = concreteFmt;
		sharedDesc.SampleDesc = { 1u, 0u };
		sharedDesc.Usage = D3D11_USAGE_DEFAULT;
		sharedDesc.BindFlags = a_bindFlags;

		if (!a_tex.Create(sharedDesc, a_name)) {
			lastInteropError = std::format("DX11<->DX12 shared texture failed: {} ({}x{}, fmt={})",
				a_name ? a_name : "unknown", wanted.width, wanted.height, static_cast<uint32_t>(concreteFmt));
			return false;
		}

		a_cachedKey = wanted;
		if (a_outRecreated)
			*a_outRecreated = true;
		return true;
	}

	void WriteDescriptorSlice(
		ID3D12Device* a_device,
		uint32_t a_baseSlot,
		ID3D12Resource* a_instInfoRes,
		uint32_t a_instInfoCount,
		ID3D12Resource* a_lightsRes,
		ID3D12Resource* a_inputReservoirRes,
		ID3D12Resource* a_outputReservoirRes,
		bool a_hasMotionVectors,
		bool a_hasNrc)
	{
		const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = descHeap->GetCPUDescriptorHandleForHeapStart();
		auto slotHandle = [&](uint32_t a_offset) {
			return CD3DX12_CPU_DESCRIPTOR_HANDLE(cpuStart, static_cast<INT>(a_baseSlot + a_offset), descStride);
		};

		auto createSrv2D = [&](uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_fmt, uint32_t a_mips) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = a_fmt;
			srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Texture2D.MostDetailedMip = 0u;
			srv.Texture2D.MipLevels = std::max(1u, a_mips);
			a_device->CreateShaderResourceView(a_res, &srv, slotHandle(a_slot));
		};

		auto createStructuredSrv = [&](uint32_t a_slot, ID3D12Resource* a_res, uint32_t a_numElements, uint32_t a_stride) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
			srv.Format = DXGI_FORMAT_UNKNOWN;
			srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srv.Buffer.FirstElement = 0u;
			srv.Buffer.NumElements = std::max(1u, a_numElements);
			srv.Buffer.StructureByteStride = a_stride;
			a_device->CreateShaderResourceView(a_res, &srv, slotHandle(a_slot));
		};

		// SRV table registers t1..t11 (t0 SceneTLAS is bound via inline Root SRV):
		// slot 0 -> t1 (DepthTexture), slot 1 -> t2 (NormalRoughness), slot 2 -> t3 (Albedo),
		// slot 3 -> t4 (Radiance), slot 4 -> t5 (HiZ placeholder), slot 5 -> t6 (MotionVectors)
		createSrv2D(0u, depthR32Tex.GetResource12(), depthKey.srvFormat, depthKey.mipLevels);
		createSrv2D(1u, normalRoughnessTex.GetResource12(), normalKey.srvFormat, normalKey.mipLevels);
		createSrv2D(2u, albedoTex.GetResource12(), albedoKey.srvFormat, albedoKey.mipLevels);
		createSrv2D(3u, radianceTex.GetResource12(), radianceKey.srvFormat, radianceKey.mipLevels);
		createSrv2D(4u, dummyBlackTex.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 1u);
		if (a_hasMotionVectors && motionVectorTex.IsValid()) {
			createSrv2D(5u, motionVectorTex.GetResource12(), mvKey.srvFormat, mvKey.mipLevels);
		} else {
			createSrv2D(5u, dummyBlackTex.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 1u);
		}

		// slot 6 -> t7 (InstanceInfo), slot 7 -> t8 (ActiveLights), slot 8 -> t9 (InputReservoirs)
		createStructuredSrv(6u, a_instInfoRes, std::max(1u, a_instInfoCount), sizeof(DX12RayTracing::RTInstanceInfo));
		createStructuredSrv(7u, a_lightsRes, kMaxActiveLights, sizeof(RTLight));
		createStructuredSrv(8u, a_inputReservoirRes, reservoirPixelCapacity, sizeof(RestirReservoir));

		// slot 9 -> t10 (Optional Online NRC), slot 10 -> t11 (Previous Frame Linear Depth)
		if (a_hasNrc && nrcTex.IsValid()) {
			createSrv2D(9u, nrcTex.GetResource12(), nrcKey.srvFormat, nrcKey.mipLevels);
		} else {
			createSrv2D(9u, dummyBlackTex.get(), DXGI_FORMAT_R16G16B16A16_FLOAT, 1u);
		}
		createSrv2D(10u, prevDepthTex.GetResource12(), prevDepthKey.srvFormat, prevDepthKey.mipLevels);

		// u0..u4: Structured Buffer UAVs
		auto createStructuredUav = [&](uint32_t a_slot, ID3D12Resource* a_res, uint32_t a_numElements, uint32_t a_stride) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = DXGI_FORMAT_UNKNOWN;
			uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			uav.Buffer.FirstElement = 0u;
			uav.Buffer.NumElements = std::max(1u, a_numElements);
			uav.Buffer.StructureByteStride = a_stride;
			a_device->CreateUnorderedAccessView(a_res, nullptr, &uav, slotHandle(kSrvTableCount + a_slot));
		};

		createStructuredUav(0u, sharcKeysBuf.get(), kSharcCapacity, 8u);
		createStructuredUav(1u, sharcAccumBuf.get(), kSharcCapacity, 16u);
		createStructuredUav(2u, sharcResolvedBuf.get(), kSharcCapacity, 8u);
		createStructuredUav(3u, sharcStatsBuf.get(), 4u, 4u);
		createStructuredUav(4u, a_outputReservoirRes, reservoirPixelCapacity, sizeof(RestirReservoir));

		// u5..u9: Output 2D Texture UAVs
		auto createUav2D = [&](uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_fmt) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = a_fmt;
			uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			uav.Texture2D.MipSlice = 0u;
			a_device->CreateUnorderedAccessView(a_res, nullptr, &uav, slotHandle(kSrvTableCount + a_slot));
		};

		createUav2D(5u, outRestirDirectTex.GetResource12(), outRestirKey.resourceFormat);
		createUav2D(6u, outAoTex.GetResource12(), outAoKey.resourceFormat);
		createUav2D(7u, outIlYTex.GetResource12(), outIlYKey.resourceFormat);
		createUav2D(8u, outIlCoCgTex.GetResource12(), outIlCoCgKey.resourceFormat);
		createUav2D(9u, outSpecularTex.GetResource12(), outSpecKey.resourceFormat);
	}
};

RayTracedGI::RayTracedGI()
{
	s_instance = this;
}

RayTracedGI::~RayTracedGI()
{
	if (s_instance == this)
		s_instance = nullptr;
	ReleaseDX12Resources(false);
}

void RayTracedGI::SetNRCRadianceSRV(ID3D11ShaderResourceView* a_srv, float a_blendStrength)
{
	explicitNrcSRV = a_srv;
	explicitNrcBlend = std::isfinite(a_blendStrength) ? std::clamp(a_blendStrength, 0.0f, 1.0f) : 0.0f;
}

bool RayTracedGI::IsInMenu() const
{
	return !globals::features::radianceCascadesGI.loaded;
}

void RayTracedGI::RestoreDefaultSettings()
{
	settings = {};
	settings.Enabled = false;
	recompileFlag = true;
	queuedResetHistory = true;
	queuedResetSharc = true;
	outputReady = false;
}

void RayTracedGI::DrawSettings()
{
	static bool showAdvanced = false;

	if (!ShadersOK())
		Util::Text::Error("%s", T(TKEY("shader_compile_error"), "Compute shaders failed to compile!"));

	const bool otherGIEnabled =
		(globals::features::radianceCascadesGI.loaded && globals::features::radianceCascadesGI.settings.Enabled) ||
		(globals::features::screenSpaceGI.loaded && globals::features::screenSpaceGI.settings.Enabled);
	if (IsInMenu() && settings.Enabled && otherGIEnabled) {
		Util::Text::WrappedInfo("%s", T(TKEY("mutual_exclusion_notice"), "Ray Traced GI takes precedence over Radiance Cascades GI and Screen Space GI while enabled. Toggle Enabled off to compare GI backends live without restarting."));
	}

	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));
	ImGui::Checkbox(T(TKEY("show_advanced"), "Show Advanced Options"), &showAdvanced);

	const bool showEnabled = IsInMenu() || SceneWidgetInterceptor::IsArmed();
	if (ImGui::BeginTable("##RTGIToggles", showEnabled ? 4 : 3)) {
		if (showEnabled) {
			ImGui::TableNextColumn();
			if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
				queuedResetHistory = true;
				queuedResetSharc = true;
				outputReady = false;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable DX12 Inline Ray Traced GI with SHaRC spatial-hash caching and ReSTIR DI."));
			}
		}

		ImGui::TableNextColumn();
		{
			auto guard = Util::DisableGuard(!settings.Enabled || REL::Module::IsVR());
			if (ImGui::Checkbox(T(TKEY("prefer_dxr"), "Prefer DXR 1.1 Inline RT"), &settings.PreferDXR)) {
				queuedResetHistory = true;
				queuedResetSharc = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("prefer_dxr_tooltip"), "Use hardware DXR 1.1 RayQuery + SHaRC + ReSTIR DI via DX12Bridge when supported. Disable to compare live against the software hybrid fallback."));
			}
		}

		ImGui::TableNextColumn();
		{
			auto guard = Util::DisableGuard(!settings.Enabled);
			ImGui::Checkbox(T(TKEY("specular_gi"), "Glossy Specular GI"), &settings.EnableSpecularGI);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("specular_gi_tooltip"), "Trace an additional GGX-importance-sampled reflection ray for glossy specular indirect lighting."));
			}
		}

		ImGui::TableNextColumn();
		{
			ImGui::Checkbox(T(TKEY("vanilla_ssao"), "Vanilla SSAO"), &settings.EnableVanillaSSAO);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("vanilla_ssao_tooltip"), "Keep Skyrim's built-in SSAO active. Usually disabled to avoid double-darkening."));
			}
		}

		ImGui::EndTable();
	}

	if (settings.Enabled) {
		const char* backendLabel = dxrActiveThisFrame ?
		                               T(TKEY("backend_dxr11"), "DXR 1.1 Inline RT (SHaRC + ReSTIR DI)") :
		                               T(TKEY("backend_software"), "Software Hybrid Fallback (DX11 SM 5.0)");
		ImGui::Text(T(TKEY("active_backend_status"), "Active Backend: %s"), backendLabel);

		if (!dxrActiveThisFrame && !dxrFallbackReason.empty()) {
			Util::Text::WrappedWarning(T(TKEY("dxr_fallback_reason"), "DXR Fallback Reason: %s"), dxrFallbackReason.c_str());
		}

		const char* denoiserLabel = externalDenoiserUsedThisFrame ?
		                                T(TKEY("denoiser_external"), "Universal Denoiser (Connected)") :
		                                T(TKEY("denoiser_builtin"), "Built-In Spatio-Temporal Filter");
		ImGui::Text(T(TKEY("active_denoiser_status"), "Active Denoiser: %s"), denoiserLabel);

		if (nrcActiveThisFrame) {
			ImGui::Text("%s", T(TKEY("nrc_connected"), "Online Neural Radiance Cache: Connected"));
		}
	}

	ImGui::SeparatorText(T(TKEY("quality_presets"), "Quality & Ray Tracing"));

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		if (!SceneWidgetInterceptor::IsArmed() && ImGui::BeginTable("##RTGIPresets", 4)) {
			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_performance"), "Performance"), { -1, 0 })) {
				settings.HalfResolutionTrace = true;
				settings.RaysPerPixel = 1u;
				settings.MaxRaySteps = 8u;
				settings.MaxRayDistance = 1600.0f;
				settings.SharcEnabled = true;
				settings.SharcUpdateStride = 6u;
				settings.RestirEnabled = true;
				settings.EnableHistogramStratification = true;
				settings.EnableSpecularGI = false;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_performance_tooltip"), "Half-resolution trace, 1 ray/pixel, sparse SHaRC updates, diffuse GI only."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_balanced"), "Balanced"), { -1, 0 })) {
				settings.HalfResolutionTrace = true;
				settings.RaysPerPixel = 1u;
				settings.MaxRaySteps = 10u;
				settings.MaxRayDistance = 2400.0f;
				settings.SharcEnabled = true;
				settings.SharcUpdateStride = 4u;
				settings.RestirEnabled = true;
				settings.EnableHistogramStratification = true;
				settings.EnableSpecularGI = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_balanced_tooltip"), "Half-resolution trace, 1 diffuse + 1 specular ray/pixel, SHaRC + Histogram-Stratified ReSTIR DI."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_high"), "High"), { -1, 0 })) {
				settings.HalfResolutionTrace = false;
				settings.RaysPerPixel = 1u;
				settings.MaxRaySteps = 12u;
				settings.MaxRayDistance = 3200.0f;
				settings.SharcEnabled = true;
				settings.SharcUpdateStride = 4u;
				settings.RestirEnabled = true;
				settings.EnableHistogramStratification = true;
				settings.EnableSpecularGI = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_high_tooltip"), "Full-resolution trace, 1 diffuse + 1 specular ray/pixel with full SHaRC multi-bounce."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_ultra"), "Ultra"), { -1, 0 })) {
				settings.HalfResolutionTrace = false;
				settings.RaysPerPixel = 2u;
				settings.MaxRaySteps = 16u;
				settings.MaxRayDistance = 4800.0f;
				settings.SharcEnabled = true;
				settings.SharcUpdateStride = 3u;
				settings.RestirEnabled = true;
				settings.EnableHistogramStratification = true;
				settings.EnableSpecularGI = true;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_ultra_tooltip"), "Full-resolution trace, 2 diffuse + 1 specular ray/pixel, dense SHaRC updates and long world range."));
			}

			ImGui::EndTable();
		}

		int resMode = settings.HalfResolutionTrace ? 0 : 1;
		const char* resItems[2] = {
			T(TKEY("trace_res_half"), "Half Resolution (Faster)"),
			T(TKEY("trace_res_full"), "Full Resolution (Sharper)")
		};
		if (ImGui::Combo(T(TKEY("trace_resolution"), "Trace Resolution"), &resMode, resItems, 2)) {
			settings.HalfResolutionTrace = (resMode == 0);
			queuedResetHistory = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("trace_resolution_tooltip"), "Select half-resolution tracing with depth-aware upsampling or native full-resolution ray tracing."));
		}

		ImGui::SliderInt(T(TKEY("rays_per_pixel"), "Diffuse Rays / Pixel"), reinterpret_cast<int*>(&settings.RaysPerPixel), 1, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("rays_per_pixel_tooltip"), "Number of primary cosine-weighted hemisphere diffuse rays traced per trace pixel."));
		}

		ImGui::SliderFloat(T(TKEY("max_ray_distance"), "Max Ray Distance"), &settings.MaxRayDistance, 512.0f, 8192.0f, "%.0f units");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			std::vector<std::string> lines = {
				T(TKEY("max_ray_distance_tooltip"), "Maximum world-space trace length against the acceleration structure."),
				Util::Units::FormatDistance(settings.MaxRayDistance)
			};
			Util::DrawMultiLineTooltip(lines);
		}

		if (showAdvanced) {
			ImGui::SliderInt(T(TKEY("max_ray_steps"), "Contact Hi-Z Steps"), reinterpret_cast<int*>(&settings.MaxRaySteps), 4, 24, "%d", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T(TKEY("normal_bias"), "Ray Normal Bias"), &settings.NormalBias, 0.25f, 12.0f, "%.2f units");
			ImGui::SliderFloat(T(TKEY("thickness"), "Contact Thickness"), &settings.Thickness, 4.0f, 128.0f, "%.1f units");
			ImGui::Checkbox(T(TKEY("use_world_proxy"), "Use Dynamic LOD World Geometry"), &settings.UseWorldSceneProxy);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("use_world_proxy_tooltip"), "Build DXR BLAS/TLAS geometry from Dynamic LOD terrain heightfields, static meshes, and coarse world proxies."));
			}
			ImGui::SliderInt(T(TKEY("rt_memory_budget"), "RT Acceleration Memory Budget"), reinterpret_cast<int*>(&settings.RTMemoryBudgetMB),
				static_cast<int>(DX12RayTracing::kMinBudgetMB), static_cast<int>(DX12RayTracing::kMaxBudgetMB), "%d MB", ImGuiSliderFlags_AlwaysClamp);
		}
	}

	ImGui::SeparatorText(T(TKEY("sharc_section"), "Spatial-Hash Radiance Cache (SHaRC)"));

	{
		auto sharcGuard = Util::DisableGuard(!settings.Enabled);

		if (ImGui::Checkbox(T(TKEY("sharc_enabled"), "Enable SHaRC Multi-Bounce Cache"), &settings.SharcEnabled)) {
			queuedResetSharc = true;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("sharc_enabled_tooltip"), "Maintain a persistent 1M-entry world-space spatial-hash radiance cache for noise-free multi-bounce indirect lighting."));
		}

		{
			auto sharcSubGuard = Util::DisableGuard(!settings.SharcEnabled);
			ImGui::SliderFloat(T(TKEY("sharc_bounce_weight"), "Multi-Bounce Strength"), &settings.SharcBounceWeight, 0.0f, 2.0f, "%.2f");
			ImGui::SliderFloat(T(TKEY("sharc_voxel_size"), "SHaRC Base Voxel Size"), &settings.SharcVoxelSize, 8.0f, 128.0f, "%.1f units");
			ImGui::SliderFloat(T(TKEY("sharc_accumulation"), "SHaRC Accumulation Frames"), &settings.SharcAccumulation, 4.0f, 128.0f, "%.0f");

			if (showAdvanced) {
				ImGui::SliderFloat(T(TKEY("sharc_scene_scale"), "SHaRC LOD Scale Distance"), &settings.SharcSceneScale, 128.0f, 2048.0f, "%.0f units");
				ImGui::SliderInt(T(TKEY("sharc_max_age"), "SHaRC Eviction Age (Frames)"), reinterpret_cast<int*>(&settings.SharcMaxAgeFrames), 15, 240, "%d", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderInt(T(TKEY("sharc_update_stride"), "SHaRC Sparse Update Stride"), reinterpret_cast<int*>(&settings.SharcUpdateStride), 2, 8, "%d px", ImGuiSliderFlags_AlwaysClamp);
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("restir_section"), "ReSTIR DI (Histogram Stratification)"));

	{
		auto restirGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("restir_enabled"), "Enable ReSTIR DI"), &settings.RestirEnabled);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("restir_enabled_tooltip"), "Spatio-temporal reservoir resampling over active lights and sun/moon with inline ray-traced visibility and SHaRC bounce injection."));
		}

		{
			auto restirSubGuard = Util::DisableGuard(!settings.RestirEnabled);
			ImGui::Checkbox(T(TKEY("histogram_stratification"), "Histogram Stratification"), &settings.EnableHistogramStratification);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("histogram_stratification_tooltip"), "Stratify candidate light weights into target-PDF histogram buckets to reduce ReSTIR reservoir variance."));
			}

			ImGui::SliderInt(T(TKEY("restir_spatial_radius"), "Spatial Reuse Radius"), reinterpret_cast<int*>(&settings.RestirSpatialRadius), 2, 32, "%d px", ImGuiSliderFlags_AlwaysClamp);
			ImGui::SliderFloat(T(TKEY("restir_bounce_inject"), "Light Bounce Injection to SHaRC"), &settings.RestirBounceInjectWeight, 0.0f, 2.0f, "%.2f");

			if (showAdvanced) {
				ImGui::SliderInt(T(TKEY("restir_histogram_buckets"), "Histogram Buckets"), reinterpret_cast<int*>(&settings.RestirHistogramBuckets), 2, 8, "%d", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderInt(T(TKEY("restir_temporal_max"), "Temporal History Cap (M)"), reinterpret_cast<int*>(&settings.RestirTemporalHistoryMax), 1, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
				ImGui::SliderFloat(T(TKEY("restir_direct_weight"), "ReSTIR Shadowed Fill Strength"), &settings.RestirDirectWeight, 0.0f, 1.5f, "%.2f");
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("visual_section"), "Visual & Filtering"));

	{
		auto visGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SliderFloat(T(TKEY("gi_strength"), "GI Strength"), &settings.GIStrength, 0.0f, 4.0f, "%.2f");
		Util::PercentageSlider(T(TKEY("gi_saturation"), "GI Saturation"), &settings.GISaturation);
		ImGui::SliderFloat(T(TKEY("ao_power"), "AO Power"), &settings.AOPower, 0.0f, 4.0f, "%.2f");
		{
			auto specGuard = Util::DisableGuard(!settings.EnableSpecularGI);
			ImGui::SliderFloat(T(TKEY("specular_strength"), "Specular GI Strength"), &settings.SpecularStrength, 0.0f, 2.0f, "%.2f");
		}
		ImGui::SliderFloat(T(TKEY("sky_radiance_weight"), "Sky Radiance Fill"), &settings.SkyRadianceWeight, 0.0f, 2.0f, "%.2f");

		if (denoiserCallback) {
			ImGui::Checkbox(T(TKEY("use_external_denoiser"), "Use Universal Denoiser"), &settings.UseExternalDenoiser);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("use_external_denoiser_tooltip"), "Route noisy Ray Traced GI outputs through the connected Universal Denoiser stack instead of the built-in filter."));
			}
			if (settings.UseExternalDenoiser) {
				auto selectedTier = static_cast<DenoiserTier>(std::min(settings.DenoiserTier, 4u));
				UniversalDenoiser::GetSingleton()->DrawControlsUI(selectedTier, settings.DenoiserTemporalAlpha, settings.DenoiserAtrousIterations);
				settings.DenoiserTier = static_cast<uint32_t>(selectedTier);
			}
		}

		if (showAdvanced) {
			ImGui::SliderFloat(T(TKEY("temporal_blend"), "Built-In Temporal Stabilization"), &settings.TemporalBlend, 0.0f, 0.9f, "%.2f");
			ImGui::SliderFloat(T(TKEY("bilateral_depth_sigma"), "Bilateral Depth Sensitivity"), &settings.BilateralDepthSigma, 1.0f, 40.0f, "%.1f");
			ImGui::SliderFloat(T(TKEY("interior_fallback_weight"), "Interior Environment Fallback"), &settings.InteriorFallbackWeight, 0.0f, 1.5f, "%.2f");
			ImGui::SliderFloat2(T(TKEY("depth_fade_range"), "Depth Fade Range"), &settings.DepthFadeRange.x, 5e3f, 8e4f, "%.0f units");
		}
	}
}

void RayTracedGI::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Inspect DXR 1.1 BLAS/TLAS geometry, persistent SHaRC spatial-hash occupancy, ReSTIR DI lighting, and unified t10-t13 GI outputs."));

	const char* backendLabel = dxrActiveThisFrame ?
	                               T(TKEY("backend_dxr11"), "DXR 1.1 Inline RT (SHaRC + ReSTIR DI)") :
	                               T(TKEY("backend_software"), "Software Hybrid Fallback (DX11 SM 5.0)");
	ImGui::Text(T(TKEY("debug_backend"), "Compute Path: %s"), backendLabel);

	if (!dxrActiveThisFrame && !dxrFallbackReason.empty()) {
		Util::Text::WrappedWarning(T(TKEY("dxr_fallback_reason"), "DXR Fallback Reason: %s"), dxrFallbackReason.c_str());
	}

	const auto rtStats = DX12RayTracing::GetSingleton()->GetStats();
	const double usedMB = static_cast<double>(rtStats.blasBytes + rtStats.tlasBytes + rtStats.scratchBytes + rtStats.geometryBytes) / (1024.0 * 1024.0);
	const double budgetMB = static_cast<double>(rtStats.budgetBytes) / (1024.0 * 1024.0);

	ImGui::Text(T(TKEY("debug_blas_tlas"), "BLAS: %u (%u Dynamic LOD static) | TLAS Instances: %u (%u coarse proxies)"),
		rtStats.blasCount, rtStats.staticBlasCount, rtStats.instanceCount, rtStats.proxySphereInstances);
	const char* worldModeLabel = rtStats.inInterior ?
	                                 T(TKEY("debug_world_interior"), "Interior") :
	                                 (rtStats.worldProxyValid ?
											 T(TKEY("debug_world_exterior_proxy"), "Exterior + Dynamic LOD Proxy") :
											 T(TKEY("debug_world_exterior_cached"), "Exterior (Cached Proxy)"));
	ImGui::Text(T(TKEY("debug_tlas_breakdown"), "TLAS Breakdown — Near-Field: %u | Terrain: %u | Static: %u | Coarse: %u | Scene: %s"),
		rtStats.nearFieldInstances, rtStats.terrainInstances, rtStats.staticInstances, rtStats.proxySphereInstances, worldModeLabel);
	ImGui::Text(T(TKEY("debug_triangles"), "Triangles — Near-Field: %u | Dynamic LOD Terrain: %u | Static: %u"),
		rtStats.nearFieldTriangles, rtStats.terrainTriangles, rtStats.staticTriangles);
	ImGui::Text(T(TKEY("debug_rt_vram"), "Acceleration Memory: %.2f / %.0f MB | TLAS Builds: %llu"),
		usedMB, budgetMB, static_cast<unsigned long long>(rtStats.totalBuilds));

	const double occupancyPct = (static_cast<double>(sharcStats.occupied) * 100.0) / static_cast<double>(kSharcCapacity);
	ImGui::Text(T(TKEY("debug_sharc_stats"), "SHaRC Occupancy: %u / %u (%.2f%%) | Updated: %u | Evicted: %u | Collisions: %u"),
		sharcStats.occupied, kSharcCapacity, occupancyPct, sharcStats.updated, sharcStats.evicted, sharcStats.collisions);

	ImGui::Text(T(TKEY("debug_restir_lights"), "ReSTIR Active Lights: %u | Trace Resolution: %ux%u | Full: %ux%u"),
		activeLightCountThisFrame, traceWidth, traceHeight, fullWidth, fullHeight);

	if (Util::Button(T(TKEY("reset_sharc_cache"), "Reset SHaRC Cache"))) {
		QueueSharcReset();
		queuedResetHistory = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("reset_sharc_cache_tooltip"), "Clear all 1,048,576 spatial-hash radiance cache slots and reset temporal reservoirs immediately."));
	}

	static float debugRescale = 0.3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.05f, 1.0f, "%.2f");

	BUFFER_VIEWER_NODE(texRadiance, debugRescale)
	BUFFER_VIEWER_NODE(texRestirDirect, debugRescale)
	BUFFER_VIEWER_NODE(texAo[historyIdx], debugRescale)
	BUFFER_VIEWER_NODE(texIlY[historyIdx], debugRescale)
	BUFFER_VIEWER_NODE(texIlCoCg[historyIdx], debugRescale)
	if (settings.EnableSpecularGI)
		BUFFER_VIEWER_NODE(texSpecular[historyIdx], debugRescale)
}

void RayTracedGI::LoadSettings(json& o_json)
{
	const Settings defaults{};
	settings = o_json;

	settings.RaysPerPixel = std::clamp(settings.RaysPerPixel, 1u, 4u);
	settings.MaxRaySteps = std::clamp(settings.MaxRaySteps, 4u, 24u);
	settings.SharcMaxAgeFrames = std::clamp(settings.SharcMaxAgeFrames, 15u, 240u);
	settings.SharcUpdateStride = std::clamp(settings.SharcUpdateStride, 2u, 8u);
	settings.RestirSpatialRadius = std::clamp(settings.RestirSpatialRadius, 2u, 32u);
	settings.RestirHistogramBuckets = std::clamp(settings.RestirHistogramBuckets, 2u, 8u);
	settings.RestirTemporalHistoryMax = std::clamp(settings.RestirTemporalHistoryMax, 1u, 32u);
	settings.RTMemoryBudgetMB = std::clamp(settings.RTMemoryBudgetMB, DX12RayTracing::kMinBudgetMB, DX12RayTracing::kMaxBudgetMB);

	ClampFloatSetting(settings.MaxRayDistance, 512.0f, 8192.0f, defaults.MaxRayDistance);
	ClampFloatSetting(settings.NormalBias, 0.25f, 12.0f, defaults.NormalBias);
	ClampFloatSetting(settings.Thickness, 4.0f, 128.0f, defaults.Thickness);
	ClampFloatSetting(settings.SharcVoxelSize, 8.0f, 128.0f, defaults.SharcVoxelSize);
	ClampFloatSetting(settings.SharcSceneScale, 128.0f, 2048.0f, defaults.SharcSceneScale);
	ClampFloatSetting(settings.SharcAccumulation, 4.0f, 128.0f, defaults.SharcAccumulation);
	ClampFloatSetting(settings.SharcBounceWeight, 0.0f, 2.0f, defaults.SharcBounceWeight);
	ClampFloatSetting(settings.RestirDirectWeight, 0.0f, 1.5f, defaults.RestirDirectWeight);
	ClampFloatSetting(settings.RestirBounceInjectWeight, 0.0f, 2.0f, defaults.RestirBounceInjectWeight);
	ClampFloatSetting(settings.GIStrength, 0.0f, 4.0f, defaults.GIStrength);
	ClampFloatSetting(settings.GISaturation, 0.0f, 2.0f, defaults.GISaturation);
	ClampFloatSetting(settings.AOPower, 0.0f, 4.0f, defaults.AOPower);
	ClampFloatSetting(settings.SpecularStrength, 0.0f, 2.0f, defaults.SpecularStrength);
	ClampFloatSetting(settings.SkyRadianceWeight, 0.0f, 2.0f, defaults.SkyRadianceWeight);
	ClampFloatSetting(settings.InteriorFallbackWeight, 0.0f, 1.5f, defaults.InteriorFallbackWeight);
	ClampFloatSetting(settings.DepthFadeRange.x, 1e3f, 8e4f, defaults.DepthFadeRange.x);
	ClampFloatSetting(settings.DepthFadeRange.y, settings.DepthFadeRange.x + 1e3f, 1e5f, defaults.DepthFadeRange.y);
	ClampFloatSetting(settings.TemporalBlend, 0.0f, 0.9f, defaults.TemporalBlend);
	ClampFloatSetting(settings.BilateralDepthSigma, 1.0f, 40.0f, defaults.BilateralDepthSigma);
	settings.DenoiserTier = std::min(settings.DenoiserTier, 4u);
	ClampFloatSetting(settings.DenoiserTemporalAlpha, 0.02f, 1.0f, defaults.DenoiserTemporalAlpha);
	settings.DenoiserAtrousIterations = std::clamp(settings.DenoiserAtrousIterations, 0u, 5u);

	queuedResetHistory = true;
	queuedResetSharc = true;
}

void RayTracedGI::SaveSettings(json& o_json)
{
	o_json = settings;
}

RE::BSEventNotifyControl RayTracedGI::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME && !a_event->opening) {
		if (auto* self = RayTracedGI::GetSingleton()) {
			self->queuedResetHistory = true;
			self->queuedResetSharc = true;
		}
	}
	return RE::BSEventNotifyControl::kContinue;
}

bool RayTracedGI::MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = globals::game::ui;
	if (!ui) {
		logger::error("[RayTracedGI] UI event source not found");
		return false;
	}
	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);
	return true;
}

void RayTracedGI::PostPostLoad()
{
	MenuOpenCloseEventHandler::Register();
}

void RayTracedGI::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device)
		return;

	if (!DX12Bridge::GetSingleton()->IsReady() && globals::d3d::context)
		DX12Bridge::GetSingleton()->InitializeFromD3D11(device, globals::d3d::context);

	rtgiCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<RayTracedGICB>(), "RayTracedGI::CB");

	// Dynamic structured buffer for DX11 software fallback ReSTIR active lights
	{
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = kMaxActiveLights * static_cast<UINT>(sizeof(RTLight));
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = static_cast<UINT>(sizeof(RTLight));

		activeLightsBuf = eastl::make_unique<Buffer>(bd, nullptr, "RayTracedGI::ActiveLights");
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0u;
		srvDesc.Buffer.NumElements = kMaxActiveLights;
		activeLightsBuf->CreateSRV(srvDesc);
	}

	{
		D3D11_SAMPLER_DESC samplerDesc{
			.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0.0f,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, pointClampSampler.put()));
		Util::SetResourceName(pointClampSampler.get(), "RayTracedGI::PointClampSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "RayTracedGI::LinearClampSampler");

		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, skyWrapLinearSampler.put()));
		Util::SetResourceName(skyWrapLinearSampler.get(), "RayTracedGI::SkyWrapLinearSampler");
	}

	CompileComputeShaders();
}

void RayTracedGI::ClearShaderCache()
{
	queuedResetHistory = true;
	queuedResetSharc = true;
	outputReady = false;
	prepareInputsCS = nullptr;
	fallbackTraceCS = nullptr;
	stabilizeCS = nullptr;
	ReleaseDX12Resources(true);
	DX12RayTracing::GetSingleton()->ClearShaderCache();
	CompileComputeShaders();
}

void RayTracedGI::CompileComputeShaders()
{
	std::vector<std::pair<const char*, const char*>> fallbackDefines;
	if (globals::features::skylighting.loaded)
		fallbackDefines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::physicalSky.loaded)
		fallbackDefines.push_back({ "PHYSICAL_SKY", "" });
	if (globals::features::dynamicCubemaps.loaded)
		fallbackDefines.push_back({ "DYNAMIC_CUBEMAPS", "" });

	auto compile = [](const wchar_t* a_relPath, const std::vector<std::pair<const char*, const char*>>& a_defines, winrt::com_ptr<ID3D11ComputeShader>& a_out) {
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_relPath, a_defines, "cs_5_0")))
			a_out.attach(raw);
	};

	compile(L"Data\\Shaders\\RayTracedGI\\PrepareInputs.cs.hlsl", {}, prepareInputsCS);
	compile(L"Data\\Shaders\\RayTracedGI\\RayTracedGIFallback.cs.hlsl", fallbackDefines, fallbackTraceCS);
	compile(L"Data\\Shaders\\RayTracedGI\\TemporalStabilize.cs.hlsl", {}, stabilizeCS);

	recompileFlag = false;
}

bool RayTracedGI::ShadersOK() const
{
	return prepareInputsCS && fallbackTraceCS && stabilizeCS;
}

bool RayTracedGI::EnsureWorkingTextures(uint32_t a_fullW, uint32_t a_fullH, uint32_t a_traceW, uint32_t a_traceH)
{
	if (a_fullW == 0u || a_fullH == 0u || a_traceW == 0u || a_traceH == 0u)
		return false;

	auto makeTex2D = [](uint32_t a_w, uint32_t a_h, DXGI_FORMAT a_fmt, const char* a_name) {
		D3D11_TEXTURE2D_DESC desc{
			.Width = a_w,
			.Height = a_h,
			.MipLevels = 1u,
			.ArraySize = 1u,
			.Format = a_fmt,
			.SampleDesc = { 1u, 0u },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0u,
			.MiscFlags = 0u
		};
		auto tex = eastl::make_unique<Texture2D>(desc, a_name);
		tex->CreateSRV({ .Format = a_fmt, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0u, .MipLevels = 1u } });
		tex->CreateUAV({ .Format = a_fmt, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0u } });
		return tex;
	};

	try {
		if (!texRadiance || !texDepthR32Fallback || !texAo[0] || !texAo[1] || !texIlY[0] || !texIlY[1] ||
			!texIlCoCg[0] || !texIlCoCg[1] || !texSpecular[0] || !texSpecular[1] ||
			!texPrevDepth[0] || !texPrevDepth[1] || !texUpsampledAo || !texUpsampledIlY ||
			!texUpsampledIlCoCg || !texUpsampledSpecular ||
			fullWidth != a_fullW || fullHeight != a_fullH) {
			fullWidth = a_fullW;
			fullHeight = a_fullH;

			texRadiance = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R11G11B10_FLOAT, "RayTracedGI::LinearRadiance");
			texDepthR32Fallback = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R32_FLOAT, "RayTracedGI::DepthR32F");

			texAo[0] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R8_UNORM, "RayTracedGI::AO[0]");
			texAo[1] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R8_UNORM, "RayTracedGI::AO[1]");
			texUpsampledAo = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R8_UNORM, "RayTracedGI::UpsampledAO");

			texIlY[0] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::IlY[0]");
			texIlY[1] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::IlY[1]");
			texUpsampledIlY = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::UpsampledIlY");

			texIlCoCg[0] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16_FLOAT, "RayTracedGI::IlCoCg[0]");
			texIlCoCg[1] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16_FLOAT, "RayTracedGI::IlCoCg[1]");
			texUpsampledIlCoCg = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16_FLOAT, "RayTracedGI::UpsampledIlCoCg");

			texSpecular[0] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::Specular[0]");
			texSpecular[1] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::Specular[1]");
			texUpsampledSpecular = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::UpsampledSpecular");

			texPrevDepth[0] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16_FLOAT, "RayTracedGI::PrevDepth[0]");
			texPrevDepth[1] = makeTex2D(a_fullW, a_fullH, DXGI_FORMAT_R16_FLOAT, "RayTracedGI::PrevDepth[1]");

			historyIdx = 0u;
			queuedResetHistory = true;
			outputReady = false;
		}

		if (!texRawAo || !texRawIlY || !texRawIlCoCg || !texRawSpecular || !texRestirDirect ||
			traceWidth != a_traceW || traceHeight != a_traceH) {
			traceWidth = a_traceW;
			traceHeight = a_traceH;

			texRawAo = makeTex2D(a_traceW, a_traceH, DXGI_FORMAT_R8_UNORM, "RayTracedGI::RawAO");
			texRawIlY = makeTex2D(a_traceW, a_traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::RawIlY");
			texRawIlCoCg = makeTex2D(a_traceW, a_traceH, DXGI_FORMAT_R16G16_FLOAT, "RayTracedGI::RawIlCoCg");
			texRawSpecular = makeTex2D(a_traceW, a_traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::RawSpecular");
			texRestirDirect = makeTex2D(a_traceW, a_traceH, DXGI_FORMAT_R16G16B16A16_FLOAT, "RayTracedGI::RestirDirect");

			queuedResetHistory = true;
		}
		return true;
	} catch (...) {
		logger::error("[RayTracedGI] Failed to allocate working textures");
		ReleaseWorkingTextures();
		return false;
	}
}

void RayTracedGI::ReleaseWorkingTextures()
{
	texRadiance = nullptr;
	texDepthR32Fallback = nullptr;
	texRestirDirect = nullptr;

	texRawAo = nullptr;
	texRawIlY = nullptr;
	texRawIlCoCg = nullptr;
	texRawSpecular = nullptr;

	texUpsampledAo = nullptr;
	texUpsampledIlY = nullptr;
	texUpsampledIlCoCg = nullptr;
	texUpsampledSpecular = nullptr;

	for (uint32_t i = 0u; i < 2u; ++i) {
		texAo[i] = nullptr;
		texIlY[i] = nullptr;
		texIlCoCg[i] = nullptr;
		texSpecular[i] = nullptr;
		texPrevDepth[i] = nullptr;
	}

	fullWidth = 0u;
	fullHeight = 0u;
	traceWidth = 0u;
	traceHeight = 0u;
	outputReady = false;
	queuedResetHistory = true;
	ReleaseDX12Resources(true);
}

void RayTracedGI::ReleaseDX12Resources(bool a_waitForGpu)
{
	if (dx12Res) {
		dx12Res->Reset(a_waitForGpu);
		dx12Res.reset();
	}
}

void RayTracedGI::ClearInactiveOutputs()
{
	outputReady = false;
	queuedResetHistory = true;
	queuedResetSharc = true;
	dxrActiveThisFrame = false;
	dxrFallbackReason = "Inactive GI backend";
	externalDenoiserUsedThisFrame = false;
	nrcActiveThisFrame = false;
	activeLightCountThisFrame = 0u;

	if (texAo[0])
		ReleaseWorkingTextures();
}

GIOutputs RayTracedGI::GetGIOutputs() const
{
	GIOutputs outputs{};
	if (!outputReady || !IsGIActive() || GetActiveGIBackend() != this || globals::state->IsFlatWorldMapOpen())
		return outputs;

	if (!texAo[historyIdx] || !texIlY[historyIdx] || !texIlCoCg[historyIdx])
		return outputs;

	outputs.ao = texAo[historyIdx]->srv.get();
	outputs.ilYSh = texIlY[historyIdx]->srv.get();
	outputs.ilCoCg = texIlCoCg[historyIdx]->srv.get();
	outputs.specular = (settings.EnableSpecularGI && texSpecular[historyIdx]) ? texSpecular[historyIdx]->srv.get() : nullptr;
	outputs.valid = true;
	return outputs;
}

uint32_t RayTracedGI::GatherActiveLights(const float4& a_camPosAbs, const SharedDataCB& a_sharedData, std::vector<RTLight>& a_outLights)
{
	a_outLights.clear();
	a_outLights.reserve(kMaxActiveLights);

	// Slot 0: Directional sun / moon when outdoors and lit
	const float3 dirLightRgb{
		std::max(0.0f, a_sharedData.DirLightColor.x),
		std::max(0.0f, a_sharedData.DirLightColor.y),
		std::max(0.0f, a_sharedData.DirLightColor.z)
	};
	const float dirLightSum = dirLightRgb.x + dirLightRgb.y + dirLightRgb.z;
	if (a_sharedData.InInterior == 0u && dirLightSum > 1e-4f) {
		RTLight sun{};
		sun.positionWS = float3{ a_sharedData.DirLightDirection.x, a_sharedData.DirLightDirection.y, a_sharedData.DirLightDirection.z };
		sun.radius = 1e6f;
		sun.color = dirLightRgb;
		sun.emitterRadius = 0.012f;  // Angular sun disk radius (~0.7 deg)
		sun.invRadius = 0.0f;
		sun.fadeZone = 0.0f;
		sun.sizeBias = 1.0f;
		sun.flags = kLightFlagDirectional;
		a_outLights.push_back(sun);
	}

	struct ScoredLocalLight
	{
		RTLight light;
		float score;
	};
	std::vector<ScoredLocalLight> localCandidates;
	localCandidates.reserve(128u);

	auto& llf = globals::features::lightLimitFix;

	auto pushLocalLight = [&](const float3& a_absPos, const float3& a_color, float a_radius, float a_emitterRadius, uint32_t a_flags) {
		if (a_radius <= 4.0f)
			return;
		const float lum = 0.2126f * a_color.x + 0.7152f * a_color.y + 0.0722f * a_color.z;
		if (!std::isfinite(lum) || lum <= 1e-4f)
			return;

		const float3 relPos{
			a_absPos.x - a_camPosAbs.x,
			a_absPos.y - a_camPosAbs.y,
			a_absPos.z - a_camPosAbs.z
		};
		const float distSq = relPos.x * relPos.x + relPos.y * relPos.y + relPos.z * relPos.z;
		if (distSq > (a_radius + 4096.0f) * (a_radius + 4096.0f))
			return;

		RTLight l{};
		l.positionWS = relPos;
		l.radius = a_radius;
		l.color = a_color;
		l.emitterRadius = std::clamp(a_emitterRadius, 2.0f, std::min(a_radius * 0.2f, 36.0f));
		l.invRadius = 1.0f / a_radius;
		l.fadeZone = 1.0f / std::max(a_radius * 0.25f, 16.0f);
		l.sizeBias = l.emitterRadius * l.emitterRadius;
		l.flags = a_flags;

		const float score = (lum * a_radius) / std::max(std::sqrt(distSq), 32.0f);
		localCandidates.push_back({ l, score });
	};

	// Gather active Skyrim scene lights (exact same ShadowSceneNode lists consumed by LightLimitFix)
	if (globals::game::smState) {
		if (auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0]) {
			auto ingestBSLight = [&](const RE::NiPointer<RE::BSLight>& a_entry) {
				auto* bsLight = a_entry.get();
				if (!bsLight || bsLight->lodDimmer <= 1e-4f)
					return;
				auto* niLight = bsLight->light.get();
				if (!niLight || niLight->GetAppCulled() || (llf.loaded && llf.SkipAuxiliaryLight(bsLight, false)))
					return;
				const auto& rd = niLight->GetLightRuntimeData();
				const float fade = rd.fade * bsLight->lodDimmer;
				if (fade <= 1e-4f || rd.radius.x <= 4.0f)
					return;
				const float3 col{
					std::max(0.0f, rd.diffuse.red * fade),
					std::max(0.0f, rd.diffuse.green * fade),
					std::max(0.0f, rd.diffuse.blue * fade)
				};
				const float3 absPos{ niLight->world.translate.x, niLight->world.translate.y, niLight->world.translate.z };
				pushLocalLight(absPos, col, rd.radius.x, rd.radius.x * 0.05f, 0u);
			};

			for (const auto& entry : shadowSceneNode->GetRuntimeData().activeLights)
				ingestBSLight(entry);
			for (const auto& entry : shadowSceneNode->GetRuntimeData().activeShadowLights)
				ingestBSLight(entry);
		}
	}

	// Gather active LightLimitFix particle lights (torches, spell effects, campfires)
	if (llf.loaded) {
		{
			std::shared_lock lock(llf.particleLightsMutex);
			for (const auto& pl : llf.currentParticleLights) {
				const float3 col{
					std::max(0.0f, pl.color.red * pl.color.alpha),
					std::max(0.0f, pl.color.green * pl.color.alpha),
					std::max(0.0f, pl.color.blue * pl.color.alpha)
				};
				pushLocalLight({ pl.position.x, pl.position.y, pl.position.z }, col, pl.radius, pl.radius * 0.08f, kLightFlagInverseSquare);
			}
		}

		// Gather Tier-2 LTC area light emitters
		for (const auto& al : llf.trackedAreaLights) {
			const float3 col{
				std::max(0.0f, al.color.x * al.intensity),
				std::max(0.0f, al.color.y * al.intensity),
				std::max(0.0f, al.color.z * al.intensity)
			};
			pushLocalLight({ al.worldCenter.x, al.worldCenter.y, al.worldCenter.z }, col, al.maxDistance, std::max(al.boundingRadius * 0.35f, al.tubeRadius), kLightFlagArea);
		}
	}

	const uint32_t room = static_cast<uint32_t>(kMaxActiveLights - a_outLights.size());
	const uint32_t take = std::min(room, static_cast<uint32_t>(localCandidates.size()));
	if (take > 0u) {
		std::partial_sort(
			localCandidates.begin(),
			localCandidates.begin() + take,
			localCandidates.end(),
			[](const ScoredLocalLight& a, const ScoredLocalLight& b) { return a.score > b.score; });
		for (uint32_t i = 0u; i < take; ++i)
			a_outLights.push_back(localCandidates[i].light);
	}

	return static_cast<uint32_t>(a_outLights.size());
}

bool RayTracedGI::TryExecuteDX12RayTracedPasses(
	const RayTracedGICB& a_cbData,
	const std::vector<RTLight>& a_lights,
	ID3D11ShaderResourceView* a_normalRoughnessSRV,
	ID3D11ShaderResourceView* a_albedoSRV,
	ID3D11ShaderResourceView* a_motionVectorSRV,
	ID3D11ShaderResourceView* a_prevDepthSRV,
	ID3D11ShaderResourceView* a_nrcSRV,
	const streamlod::WorldSceneProxySnapshot& a_worldProxy)
{
	if (!settings.PreferDXR) {
		dxrFallbackReason = "Prefer DXR 1.1 Inline RT disabled in settings";
		return false;
	}
	if (REL::Module::IsVR()) {
		dxrFallbackReason = "VR mode uses DX11 software hybrid path";
		return false;
	}

	auto* ctx11 = globals::d3d::context;
	auto* dev11 = globals::d3d::device;
	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge) {
		dxrFallbackReason = "DX12Bridge singleton unavailable";
		return false;
	}
	if (!bridge->IsReady() && dev11 && ctx11)
		bridge->InitializeFromD3D11(dev11, ctx11);
	if (!bridge->IsReady()) {
		dxrFallbackReason = "DX12Bridge failed to initialize from D3D11 device";
		return false;
	}

	const auto& caps = bridge->GetCapabilities();
	if (!caps.dxr11 || !caps.sm66) {
		dxrFallbackReason = std::format("GPU lacks required DX12 features (DXR 1.1={}, SM 6.6={})", caps.dxr11, caps.sm66);
		return false;
	}

	auto* rt = DX12RayTracing::GetSingleton();
	if (!rt || !rt->Initialize()) {
		const std::string rtErr = rt ? rt->GetLastError() : std::string();
		dxrFallbackReason = !rtErr.empty() ? ("DX12RayTracing init failed: " + rtErr) : "DX12RayTracing initialization failed";
		return false;
	}

	ID3D12Device* dev12 = bridge->GetDevice();
	if (!dev12 || !ctx11) {
		dxrFallbackReason = "Null D3D12 device or D3D11 context";
		return false;
	}

	if (!dx12Res)
		dx12Res = std::make_unique<DX12PipelineResources>();

	if (dx12Res->interopFailed &&
		(dx12Res->lastInteropFailFullW != fullWidth || dx12Res->lastInteropFailFullH != fullHeight ||
			dx12Res->lastInteropFailTraceW != traceWidth || dx12Res->lastInteropFailTraceH != traceHeight)) {
		dx12Res->interopFailed = false;
		dx12Res->lastInteropError.clear();
	}

	if (dx12Res->interopFailed) {
		dxrFallbackReason = !dx12Res->lastInteropError.empty() ? dx12Res->lastInteropError : "DX11<->DX12 shared texture interop unavailable";
		return false;
	}
	if (!dx12Res->EnsurePipeline(dev12)) {
		dxrFallbackReason = !dx12Res->lastPipelineError.empty() ? dx12Res->lastPipelineError : "DX12 SM 6.6 RTGI pipeline initialization failed";
		return false;
	}

	bool reservoirsRecreated = false;
	if (!dx12Res->EnsureReservoirs(dev12, traceWidth, traceHeight, reservoirsRecreated)) {
		dx12Res->interopFailed = true;
		dx12Res->lastInteropFailFullW = fullWidth;
		dx12Res->lastInteropFailFullH = fullHeight;
		dx12Res->lastInteropFailTraceW = traceWidth;
		dx12Res->lastInteropFailTraceH = traceHeight;
		dxrFallbackReason = !dx12Res->lastInteropError.empty() ? dx12Res->lastInteropError : "ReSTIR reservoir buffer allocation failed";
		return false;
	}

	// Extract D3D11 backing textures for interop (only concrete single-plane resources; depth always comes from texDepthR32Fallback)
	winrt::com_ptr<ID3D11Texture2D> srcNormal, srcAlbedo, srcMv, srcPrevDepth, srcNrc, srcTerrainH;
	D3D11_TEXTURE2D_DESC normalDesc{}, albedoDesc{}, mvDesc{}, prevDepthDesc{}, nrcDesc{}, terrainHDesc{};
	DXGI_FORMAT normalFmt = DXGI_FORMAT_UNKNOWN, albedoFmt = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT mvFmt = DXGI_FORMAT_UNKNOWN, prevDepthFmt = DXGI_FORMAT_UNKNOWN, nrcFmt = DXGI_FORMAT_UNKNOWN, terrainHFmt = DXGI_FORMAT_UNKNOWN;

	if (!ExtractTexture2DFromSRV(a_normalRoughnessSRV, srcNormal, normalDesc, normalFmt)) {
		dxrFallbackReason = "Failed to extract D3D11 NormalRoughness texture from SRV";
		return false;
	}
	if (!ExtractTexture2DFromSRV(a_albedoSRV, srcAlbedo, albedoDesc, albedoFmt)) {
		dxrFallbackReason = "Failed to extract D3D11 Albedo texture from SRV";
		return false;
	}
	if (!ExtractTexture2DFromSRV(a_prevDepthSRV, srcPrevDepth, prevDepthDesc, prevDepthFmt)) {
		dxrFallbackReason = "Failed to extract D3D11 PrevDepth texture from SRV";
		return false;
	}

	D3D11_TEXTURE2D_DESC radDesc{}, restirDesc{}, aoDesc{}, yDesc{}, cDesc{}, sDesc{};
	texRadiance->resource->GetDesc(&radDesc);
	texRestirDirect->resource->GetDesc(&restirDesc);
	texRawAo->resource->GetDesc(&aoDesc);
	texRawIlY->resource->GetDesc(&yDesc);
	texRawIlCoCg->resource->GetDesc(&cDesc);
	texRawSpecular->resource->GetDesc(&sDesc);

	D3D11_TEXTURE2D_DESC depthDesc{};
	depthDesc.Width = fullWidth;
	depthDesc.Height = fullHeight;
	depthDesc.MipLevels = 1u;
	depthDesc.ArraySize = 1u;
	depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthDesc.SampleDesc = { 1u, 0u };
	depthDesc.Usage = D3D11_USAGE_DEFAULT;

	if (!dx12Res->EnsureSharedTexture(dx12Res->depthR32Tex, dx12Res->depthKey, depthDesc, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12DepthR32F") ||
		!dx12Res->EnsureSharedTexture(dx12Res->normalRoughnessTex, dx12Res->normalKey, normalDesc, normalFmt, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12NormalRoughness") ||
		!dx12Res->EnsureSharedTexture(dx12Res->albedoTex, dx12Res->albedoKey, albedoDesc, albedoFmt, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12Albedo") ||
		!dx12Res->EnsureSharedTexture(dx12Res->radianceTex, dx12Res->radianceKey, radDesc, radDesc.Format, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12Radiance") ||
		!dx12Res->EnsureSharedTexture(dx12Res->prevDepthTex, dx12Res->prevDepthKey, prevDepthDesc, prevDepthFmt, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12PrevDepth") ||
		!dx12Res->EnsureSharedTexture(dx12Res->outRestirDirectTex, dx12Res->outRestirKey, restirDesc, restirDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RayTracedGI::DX12OutRestir") ||
		!dx12Res->EnsureSharedTexture(dx12Res->outAoTex, dx12Res->outAoKey, aoDesc, aoDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RayTracedGI::DX12OutAO") ||
		!dx12Res->EnsureSharedTexture(dx12Res->outIlYTex, dx12Res->outIlYKey, yDesc, yDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RayTracedGI::DX12OutIlY") ||
		!dx12Res->EnsureSharedTexture(dx12Res->outIlCoCgTex, dx12Res->outIlCoCgKey, cDesc, cDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RayTracedGI::DX12OutIlCoCg") ||
		!dx12Res->EnsureSharedTexture(dx12Res->outSpecularTex, dx12Res->outSpecKey, sDesc, sDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RayTracedGI::DX12OutSpecular")) {
		dx12Res->interopFailed = true;
		dx12Res->lastInteropFailFullW = fullWidth;
		dx12Res->lastInteropFailFullH = fullHeight;
		dx12Res->lastInteropFailTraceW = traceWidth;
		dx12Res->lastInteropFailTraceH = traceHeight;
		dxrFallbackReason = !dx12Res->lastInteropError.empty() ? dx12Res->lastInteropError : "DX11<->DX12 shared texture creation failed";
		logger::warn("[RayTracedGI] Shared DX11<->DX12 texture interop unavailable ({}); falling back to DX11 software hybrid path", dxrFallbackReason);
		return false;
	}

	// Optional motion vectors shared texture (falls back to dummyBlackTex + kFlagResetHistory if unavailable)
	bool hasMvShared = false;
	if (a_motionVectorSRV && ExtractTexture2DFromSRV(a_motionVectorSRV, srcMv, mvDesc, mvFmt)) {
		if (dx12Res->EnsureSharedTexture(dx12Res->motionVectorTex, dx12Res->mvKey, mvDesc, mvFmt, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12MotionVectors")) {
			CopyTexture2DMip0Safe(ctx11, dx12Res->motionVectorTex.GetResource11(), srcMv.get(), mvDesc);
			hasMvShared = true;
		}
	}

	// Optional Online NRC shared texture
	bool hasNrcShared = false;
	if (a_nrcSRV && ExtractTexture2DFromSRV(a_nrcSRV, srcNrc, nrcDesc, nrcFmt)) {
		if (dx12Res->EnsureSharedTexture(dx12Res->nrcTex, dx12Res->nrcKey, nrcDesc, nrcFmt, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12NRCRadiance")) {
			CopyTexture2DMip0Safe(ctx11, dx12Res->nrcTex.GetResource11(), srcNrc.get(), nrcDesc);
			hasNrcShared = true;
		}
	}

	// Optional Dynamic LOD terrain heightmap shared texture (copied on creation or terrain revision change)
	bool hasTerrainShared = false;
	if (settings.UseWorldSceneProxy && a_worldProxy.valid && a_worldProxy.terrainHeightSRV &&
		ExtractTexture2DFromSRV(a_worldProxy.terrainHeightSRV, srcTerrainH, terrainHDesc, terrainHFmt)) {
		bool terrainRecreated = false;
		if (dx12Res->EnsureSharedTexture(dx12Res->terrainHeightTex, dx12Res->terrainKey, terrainHDesc, terrainHFmt, D3D11_BIND_SHADER_RESOURCE, "RayTracedGI::DX12TerrainHeight", &terrainRecreated)) {
			if (terrainRecreated || !dx12Res->terrainHeightCopied || dx12Res->lastTerrainRevisionCopied != a_worldProxy.terrainRevision) {
				CopyTexture2DMip0Safe(ctx11, dx12Res->terrainHeightTex.GetResource11(), srcTerrainH.get(), terrainHDesc);
				dx12Res->lastTerrainRevisionCopied = a_worldProxy.terrainRevision;
				dx12Res->terrainHeightCopied = true;
			}
			hasTerrainShared = true;
		}
	}

	// Copy per-frame D3D11 input textures into shared interop textures before DX11->DX12 fence
	CopyTexture2DMip0Safe(ctx11, dx12Res->depthR32Tex.GetResource11(), texDepthR32Fallback->resource.get(), depthDesc);
	CopyTexture2DMip0Safe(ctx11, dx12Res->normalRoughnessTex.GetResource11(), srcNormal.get(), normalDesc);
	CopyTexture2DMip0Safe(ctx11, dx12Res->albedoTex.GetResource11(), srcAlbedo.get(), albedoDesc);
	CopyTexture2DMip0Safe(ctx11, dx12Res->radianceTex.GetResource11(), texRadiance->resource.get(), radDesc);
	CopyTexture2DMip0Safe(ctx11, dx12Res->prevDepthTex.GetResource11(), srcPrevDepth.get(), prevDepthDesc);

	// Stage budgeted Dynamic LOD static mesh & coarse primitive updates on D3D11 side BEFORE DX12 command recording
	DX12RayTracing::FrameSceneInput rtInput{};
	rtInput.d3d11Context = ctx11;
	rtInput.depthR32Resource12 = dx12Res->depthR32Tex.GetResource12();
	rtInput.depthWidth = fullWidth;
	rtInput.depthHeight = fullHeight;
	rtInput.frameDim = a_cbData.FrameDim;
	rtInput.cameraPosAbs = a_cbData.CameraPosAbsAndTime;
	rtInput.cameraData = a_cbData.CameraData;
	rtInput.cameraViewProjInverse = globals::game::frameBufferCached.GetCameraViewProjInverse();
	rtInput.reverseZ = (a_cbData.Flags & kFlagReverseZ) != 0u;
	rtInput.useWorldSceneProxy = settings.UseWorldSceneProxy;
	rtInput.isInterior = (a_cbData.DirLightColorAndInterior.w > 0.5f);
	rtInput.frameIndex = a_cbData.FrameIndex;
	rtInput.memoryBudgetMB = settings.RTMemoryBudgetMB;
	rtInput.worldProxy = a_worldProxy.valid && !rtInput.isInterior ?
	                         globals::features::streamLOD.GetRayTracingSceneProxy() :
	                         a_worldProxy;
	rtInput.terrainHeightResource12 = hasTerrainShared ? dx12Res->terrainHeightTex.GetResource12() : nullptr;
	rtInput.terrainHeightWidth = hasTerrainShared ? terrainHDesc.Width : 0u;
	rtInput.terrainHeightHeight = hasTerrainShared ? terrainHDesc.Height : 0u;

	rt->PrepareStageFromD3D11(rtInput);

	const uint32_t ring = dx12Res->frameRingIdx;
	dx12Res->frameRingIdx = (dx12Res->frameRingIdx + 1u) % DX12PipelineResources::kFrameRing;

	// Async non-blocking readback of SHaRC telemetry from (ring) completed 3 frames ago
	if (dx12Res->sharcStatsReadbackValid[ring] && dx12Res->sharcStatsReadback[ring]) {
		const D3D12_RANGE readRange{ 0u, 16u };
		void* ptr = nullptr;
		if (SUCCEEDED(dx12Res->sharcStatsReadback[ring]->Map(0u, &readRange, &ptr)) && ptr) {
			const auto* vals = static_cast<const uint32_t*>(ptr);
			sharcStats.occupied = vals[0];
			sharcStats.updated = vals[1];
			sharcStats.evicted = vals[2];
			sharcStats.collisions = vals[3];
			const D3D12_RANGE emptyWrite{ 0u, 0u };
			dx12Res->sharcStatsReadback[ring]->Unmap(0u, &emptyWrite);
		}
	}

	// Upload active lights into current ring slot
	if (!a_lights.empty()) {
		const size_t count = std::min<size_t>(a_lights.size(), kMaxActiveLights);
		std::memcpy(dx12Res->lightsMapped[ring], a_lights.data(), count * sizeof(RTLight));
	}

	const bool needSharcReset = queuedResetSharc.exchange(false, std::memory_order_relaxed) || !dx12Res->sharcInitialized;
	const uint32_t prevResIdx = dx12Res->reservoirHistIdx;
	const uint32_t currResIdx = prevResIdx ^ 1u;
	bool tlasBuiltOk = false;

	const bool ok = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			// One-time GPU zero-initialization of 1x1 dummyBlackTex
			if (!dx12Res->dummyBlackCleared && dx12Res->dummyBlackTex && dx12Res->dummyBlackUpload) {
				D3D12_TEXTURE_COPY_LOCATION dstLoc{};
				dstLoc.pResource = dx12Res->dummyBlackTex.get();
				dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
				dstLoc.SubresourceIndex = 0u;

				D3D12_TEXTURE_COPY_LOCATION srcLoc{};
				srcLoc.pResource = dx12Res->dummyBlackUpload.get();
				srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
				srcLoc.PlacedFootprint.Offset = 0ull;
				srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
				srcLoc.PlacedFootprint.Footprint.Width = 1u;
				srcLoc.PlacedFootprint.Footprint.Height = 1u;
				srcLoc.PlacedFootprint.Footprint.Depth = 1u;
				srcLoc.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;

				a_cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
				const D3D12_RESOURCE_BARRIER toSrv = CD3DX12_RESOURCE_BARRIER::Transition(
					dx12Res->dummyBlackTex.get(),
					D3D12_RESOURCE_STATE_COPY_DEST,
					D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_cmdList->ResourceBarrier(1u, &toSrv);
				dx12Res->dummyBlackCleared = true;
			}

			// Transition shared input textures to NON_PIXEL_SHADER_RESOURCE
			dx12Res->depthR32Tex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Res->normalRoughnessTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Res->albedoTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Res->radianceTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasMvShared)
				dx12Res->motionVectorTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Res->prevDepthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasNrcShared)
				dx12Res->nrcTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (hasTerrainShared)
				dx12Res->terrainHeightTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

			// 1. Build Near-Field + Terrain + Static BLASes + camera-relative TLAS (with UAV barriers)
			tlasBuiltOk = rt->RecordBuildAccelerationStructures(a_cmdList, rtInput);
			const D3D12_GPU_VIRTUAL_ADDRESS tlasAddr = tlasBuiltOk ? rt->GetTLASGPUAddress() : 0ull;
			if (!tlasBuiltOk || tlasAddr == 0ull) {
				tlasBuiltOk = false;
				// Never dispatch DXR RayQuery shaders with a null TLAS VA; cleanly return shared inputs to COMMON
				dx12Res->depthR32Tex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12Res->normalRoughnessTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12Res->albedoTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12Res->radianceTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				if (hasMvShared)
					dx12Res->motionVectorTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12Res->prevDepthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				if (hasNrcShared)
					dx12Res->nrcTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				if (hasTerrainShared)
					dx12Res->terrainHeightTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				return;
			}

			// Prepare CB with live TLAS instance count & DXR active flag
			RayTracedGICB cb = a_cbData;
			cb.InstanceCount = rt->GetInstanceInfoCount();
			cb.Flags |= kFlagUseDXR;
			if (reservoirsRecreated || !hasMvShared)
				cb.Flags |= kFlagResetHistory;
			if (hasNrcShared && cb.NrcBlendStrength > 1e-4f)
				cb.Flags |= kFlagHasNRC;
			else
				cb.Flags &= ~kFlagHasNRC;
			cb.Flags &= ~kFlagResetSharc;

			RayTracedGICB cbReset = cb;
			cbReset.Flags |= kFlagResetSharc;

			const uint64_t cbSlotOffset = static_cast<uint64_t>(ring) * dx12Res->cbSlotStride;
			uint8_t* cbDst = dx12Res->cbMapped + cbSlotOffset;
			std::memcpy(cbDst + dx12Res->cbOffsetB1, &cb, sizeof(RayTracedGICB));
			std::memcpy(cbDst + dx12Res->cbOffsetB1Reset, &cbReset, sizeof(RayTracedGICB));
			std::memcpy(cbDst + dx12Res->cbOffsetB12, &globals::game::frameBufferCached.data, sizeof(globals::FrameBuffer));

			const D3D12_GPU_VIRTUAL_ADDRESS cbBaseAddr = dx12Res->cbUploadRing->GetGPUVirtualAddress() + cbSlotOffset;
			ID3D12Resource* instInfoRes = rt->GetInstanceInfoResource();
			if (!instInfoRes)
				instInfoRes = dx12Res->lightsUploadRing[ring].get();

			// Write Phase A (prevRes->SRV, currRes->UAV) and Phase B (currRes->SRV, prevRes->UAV) descriptor slices
			const uint32_t sliceA = (ring * DX12PipelineResources::kSlicesPerFrame + 0u) * DX12PipelineResources::kSliceStride;
			const uint32_t sliceB = (ring * DX12PipelineResources::kSlicesPerFrame + 1u) * DX12PipelineResources::kSliceStride;

			dx12Res->WriteDescriptorSlice(dev12, sliceA, instInfoRes, cb.InstanceCount, dx12Res->lightsUploadRing[ring].get(), dx12Res->reservoirBuf[prevResIdx].get(), dx12Res->reservoirBuf[currResIdx].get(), hasMvShared, hasNrcShared);
			dx12Res->WriteDescriptorSlice(dev12, sliceB, instInfoRes, cb.InstanceCount, dx12Res->lightsUploadRing[ring].get(), dx12Res->reservoirBuf[currResIdx].get(), dx12Res->reservoirBuf[prevResIdx].get(), hasMvShared, hasNrcShared);

			// Transition outputs and buffers for compute passes
			dx12Res->outRestirDirectTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12Res->outAoTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12Res->outIlYTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12Res->outIlCoCgTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12Res->outSpecularTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			TransitionBuf12(a_cmdList, dx12Res->reservoirBuf[prevResIdx].get(), dx12Res->reservoirState[prevResIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			TransitionBuf12(a_cmdList, dx12Res->reservoirBuf[currResIdx].get(), dx12Res->reservoirState[currResIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			// Zero SHaRC stats buffer for this frame's atomic counters
			TransitionBuf12(a_cmdList, dx12Res->sharcStatsBuf.get(), dx12Res->sharcStatsState, D3D12_RESOURCE_STATE_COPY_DEST);
			a_cmdList->CopyBufferRegion(dx12Res->sharcStatsBuf.get(), 0u, dx12Res->sharcStatsZeroUpload.get(), 0u, 16u);
			TransitionBuf12(a_cmdList, dx12Res->sharcStatsBuf.get(), dx12Res->sharcStatsState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			ID3D12DescriptorHeap* heaps[] = { dx12Res->descHeap.get() };
			a_cmdList->SetDescriptorHeaps(1u, heaps);
			a_cmdList->SetComputeRootSignature(dx12Res->rootSignature.get());

			const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = dx12Res->descHeap->GetGPUDescriptorHandleForHeapStart();
			auto bindSlice = [&](uint32_t a_sliceBase, D3D12_GPU_VIRTUAL_ADDRESS a_b1Addr) {
				a_cmdList->SetComputeRootConstantBufferView(0u, a_b1Addr);
				a_cmdList->SetComputeRootConstantBufferView(1u, cbBaseAddr + dx12Res->cbOffsetB12);
				a_cmdList->SetComputeRootShaderResourceView(2u, tlasAddr);
				a_cmdList->SetComputeRootDescriptorTable(3u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(a_sliceBase), dx12Res->descStride));
				a_cmdList->SetComputeRootDescriptorTable(4u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(a_sliceBase + DX12PipelineResources::kSrvTableCount), dx12Res->descStride));
			};

			const uint32_t sharcGroups = (kSharcCapacity + 63u) / 64u;
			const uint32_t traceGroupsX = (traceWidth + 7u) / 8u;
			const uint32_t traceGroupsY = (traceHeight + 7u) / 8u;

			// Optional clean wipe of all 1,048,576 SHaRC hash slots on first frame or explicit Reset
			if (needSharcReset) {
				a_cmdList->SetPipelineState(dx12Res->sharcResolvePSO.get());
				bindSlice(sliceA, cbBaseAddr + dx12Res->cbOffsetB1Reset);
				a_cmdList->Dispatch(sharcGroups, 1u, 1u);
				const D3D12_RESOURCE_BARRIER uavB = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
				a_cmdList->ResourceBarrier(1u, &uavB);
				dx12Res->sharcInitialized = true;
			}

			// Pass 1A: Sparse World-Space RayQuery SHaRC Update
			if (cb.SharcEnabled != 0u) {
				const uint32_t stride = std::max(cb.SharcUpdateStride, 2u);
				const uint32_t gridW = (traceWidth + stride - 1u) / stride;
				const uint32_t gridH = (traceHeight + stride - 1u) / stride;
				a_cmdList->SetPipelineState(dx12Res->sharcUpdatePSO.get());
				bindSlice(sliceA, cbBaseAddr + dx12Res->cbOffsetB1);
				a_cmdList->Dispatch((gridW + 7u) / 8u, (gridH + 7u) / 8u, 1u);
			}

			// Pass 2: Histogram-Stratified ReSTIR DI + Inline RayQuery Visibility + SHaRC Bounce Injection
			a_cmdList->SetPipelineState(dx12Res->restirDIPSO.get());
			bindSlice(sliceA, cbBaseAddr + dx12Res->cbOffsetB1);
			a_cmdList->Dispatch(traceGroupsX, traceGroupsY, 1u);

			// Barrier after SharcUpdate + RestirDI writes before SharcResolve reads SharcAccum
			{
				const D3D12_RESOURCE_BARRIER uavB = CD3DX12_RESOURCE_BARRIER::UAV(nullptr);
				a_cmdList->ResourceBarrier(1u, &uavB);
			}

			// Pass 1B: SHaRC EMA Resolve, Frame-Age Eviction, and Wave-Aggregated Occupancy Telemetry
			if (cb.SharcEnabled != 0u) {
				a_cmdList->SetPipelineState(dx12Res->sharcResolvePSO.get());
				bindSlice(sliceA, cbBaseAddr + dx12Res->cbOffsetB1);
				a_cmdList->Dispatch(sharcGroups, 1u, 1u);

				const D3D12_RESOURCE_BARRIER uavB = CD3DX12_RESOURCE_BARRIER::UAV(dx12Res->sharcResolvedBuf.get());
				a_cmdList->ResourceBarrier(1u, &uavB);
			}

			// Transition CurrReservoirs UAV -> SRV for Pass 3 spatial neighbor resampling
			TransitionBuf12(a_cmdList, dx12Res->reservoirBuf[currResIdx].get(), dx12Res->reservoirState[currResIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			TransitionBuf12(a_cmdList, dx12Res->reservoirBuf[prevResIdx].get(), dx12Res->reservoirState[prevResIdx], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			// Pass 3: Primary Diffuse Hemisphere + GGX Specular RayQuery + SHaRC Multi-Bounce Lookup -> t10..t13
			a_cmdList->SetPipelineState(dx12Res->resolveGIPSO.get());
			bindSlice(sliceB, cbBaseAddr + dx12Res->cbOffsetB1);
			a_cmdList->Dispatch(traceGroupsX, traceGroupsY, 1u);

			// Copy SHaRC telemetry stats to non-blocking readback ring
			TransitionBuf12(a_cmdList, dx12Res->sharcStatsBuf.get(), dx12Res->sharcStatsState, D3D12_RESOURCE_STATE_COPY_SOURCE);
			a_cmdList->CopyBufferRegion(dx12Res->sharcStatsReadback[ring].get(), 0u, dx12Res->sharcStatsBuf.get(), 0u, 16u);

			// Transition all shared interop textures back to COMMON before handing back to D3D11
			dx12Res->depthR32Tex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->normalRoughnessTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->albedoTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->radianceTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasMvShared)
				dx12Res->motionVectorTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->prevDepthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasNrcShared)
				dx12Res->nrcTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (hasTerrainShared)
				dx12Res->terrainHeightTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);

			dx12Res->outRestirDirectTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->outAoTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->outIlYTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->outIlCoCgTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Res->outSpecularTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/false);

	if (!ok) {
		rt->InvalidateTLAS(rtInput.frameIndex);
		dxrFallbackReason = "DX12Bridge::ExecuteComputePass failed (fence/queue sync)";
		return false;
	}
	if (!tlasBuiltOk) {
		const std::string rtErr = rt->GetLastError();
		dxrFallbackReason = !rtErr.empty() ? ("TLAS build failed: " + rtErr) : "TLAS build returned 0 instances or null GPU VA";
		return false;
	}

	dx12Res->sharcStatsReadbackValid[ring] = true;
	dx12Res->reservoirHistIdx = currResIdx;

	// Copy shared DX12 outputs into D3D11 trace-res textures
	ctx11->CopyResource(texRestirDirect->resource.get(), dx12Res->outRestirDirectTex.GetResource11());
	ctx11->CopyResource(texRawAo->resource.get(), dx12Res->outAoTex.GetResource11());
	ctx11->CopyResource(texRawIlY->resource.get(), dx12Res->outIlYTex.GetResource11());
	ctx11->CopyResource(texRawIlCoCg->resource.get(), dx12Res->outIlCoCgTex.GetResource11());
	ctx11->CopyResource(texRawSpecular->resource.get(), dx12Res->outSpecularTex.GetResource11());

	dxrFallbackReason.clear();
	return true;
}

void RayTracedGI::DrawRayTracedGI()
{
	outputReady = false;
	dxrActiveThisFrame = false;
	externalDenoiserUsedThisFrame = false;
	nrcActiveThisFrame = false;

	if (auto* imageSpaceManager = globals::game::imageSpaceManager) {
		if (auto* ssaoBlur = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH)
			ssaoBlur->enableSAO = settings.EnableVanillaSSAO;
	}

	if (recompileFlag)
		ClearShaderCache();

	if (!IsGIActive() || globals::state->IsFlatWorldMapOpen()) {
		dxrFallbackReason = globals::state->IsFlatWorldMapOpen() ? "Flat world map open" : "Ray Traced GI inactive";
		queuedResetHistory = true;
		if (!settings.Enabled && texAo[0])
			ReleaseWorkingTextures();
		return;
	}

	auto* device = globals::d3d::device;
	auto* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	if (!device || !context || !renderer || !rtgiCB || !globals::state || !globals::state->sharedDataCB || !globals::state->featureDataCB) {
		dxrFallbackReason = "Core D3D11 or engine render state unavailable";
		return;
	}

	auto rts = renderer->GetRuntimeData().renderTargets;
	auto mainTarget = rts[globals::deferred->forwardRenderTargets[0]];
	auto albedo = rts[ALBEDO];
	auto normalRoughness = rts[NORMALROUGHNESS];
	auto motionVectors = rts[RE::RENDER_TARGET::kMOTION_VECTOR];
	if (!mainTarget.texture || !mainTarget.SRV || !normalRoughness.SRV || !albedo.SRV) {
		dxrFallbackReason = "Required G-buffer render target SRVs unavailable";
		return;
	}

	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	if (!depthSRV) {
		dxrFallbackReason = "Scene depth SRV unavailable";
		return;
	}

	D3D11_TEXTURE2D_DESC mainDesc{};
	mainTarget.texture->GetDesc(&mainDesc);
	const uint32_t reqFullW = mainDesc.Width;
	const uint32_t reqFullH = mainDesc.Height;
	const uint32_t reqTraceW = settings.HalfResolutionTrace ? std::max(1u, (reqFullW + 1u) / 2u) : reqFullW;
	const uint32_t reqTraceH = settings.HalfResolutionTrace ? std::max(1u, (reqFullH + 1u) / 2u) : reqFullH;

	if (!EnsureWorkingTextures(reqFullW, reqFullH, reqTraceW, reqTraceH)) {
		dxrFallbackReason = "Failed to allocate D3D11 working textures";
		return;
	}

	const bool hiZReady = globals::hiZPyramid && globals::hiZPyramid->Build(device, context, true);
	ID3D11ShaderResourceView* hiZSRV = hiZReady ? globals::hiZPyramid->GetSRV() : nullptr;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("RayTracedGI");

	const uint32_t frame = globals::state->frameCount;
	bool resetHistory = queuedResetHistory.exchange(false);
	if (globals::state->ShouldResetHistory() || frame != lastDrawnFrame + 1u || !motionVectors.SRV)
		resetHistory = true;
	lastDrawnFrame = frame;

	const float2 texRes{ static_cast<float>(fullWidth), static_cast<float>(fullHeight) };
	float2 dynRes = Util::ConvertToDynamic(texRes);
	dynRes.x = std::max(1.0f, std::floor(dynRes.x));
	dynRes.y = std::max(1.0f, std::floor(dynRes.y));
	const uint32_t activeW = static_cast<uint32_t>(dynRes.x);
	const uint32_t activeH = static_cast<uint32_t>(dynRes.y);
	const uint32_t activeTraceW = settings.HalfResolutionTrace ? std::max(1u, (activeW + 1u) / 2u) : activeW;
	const uint32_t activeTraceH = settings.HalfResolutionTrace ? std::max(1u, (activeH + 1u) / 2u) : activeH;

	const SharedDataCB& sharedData = globals::state->GetSharedData();
	const float4 camPosAbs = globals::game::frameBufferCached.GetCameraPosAdjust();
	if (!hasPrevCameraPos) {
		prevCameraPosAbs = camPosAbs;
		hasPrevCameraPos = true;
	}

	// Query Dynamic LOD WorldSceneProxy snapshot
	streamlod::WorldSceneProxySnapshot worldProxy{};
	if (settings.UseWorldSceneProxy && globals::features::streamLOD.loaded)
		worldProxy = globals::features::streamLOD.GetWorldSceneProxy();

	// Resolve optional Online NRC radiance SRV & blend weight (Milestone 3.3 hook)
	ID3D11ShaderResourceView* nrcSRV = explicitNrcSRV;
	float nrcBlend = explicitNrcBlend;
	if (nrcRadianceProvider) {
		const auto [provSrv, provBlend] = nrcRadianceProvider();
		if (provSrv && provBlend > 1e-4f) {
			nrcSRV = provSrv;
			nrcBlend = std::clamp(provBlend, 0.0f, 1.0f);
		}
	}
	nrcActiveThisFrame = (nrcSRV != nullptr && nrcBlend > 1e-4f);

	// Gather active scene lights for ReSTIR DI (Sun/Moon + LightLimitFix + Particle + LTC Area Lights)
	activeLightCountThisFrame = GatherActiveLights(camPosAbs, sharedData, activeLightsCPU);
	if (activeLightCountThisFrame > 0u && activeLightsBuf && activeLightsBuf->resource) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(activeLightsBuf->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData) {
			std::memcpy(mapped.pData, activeLightsCPU.data(), activeLightCountThisFrame * sizeof(RTLight));
			context->Unmap(activeLightsBuf->resource.get(), 0u);
		}
	}

	const auto& skylighting = globals::features::skylighting;
	const auto& physSky = globals::features::physicalSky;
	const auto& dynamicCubemaps = globals::features::dynamicCubemaps;
	const bool skylightingReady = settings.UseSkylighting && skylighting.loaded && skylighting.texProbeArray && skylighting.texProbeCoverage && skylighting.texZenithOcclusion;
	const bool physSkyReady = physSky.loaded && physSky.IsRendering() && physSky.texSvLut;
	const bool dynCubeReady = dynamicCubemaps.loaded && dynamicCubemaps.envTexture && dynamicCubemaps.envReflectionsTexture;
	const bool reverseZ = globals::features::reverseZ.loaded;

	uint32_t flags = 0u;
	if (settings.EnableSpecularGI)
		flags |= kFlagEnableSpecularGI;
	if (skylightingReady)
		flags |= kFlagEnableSkylighting;
	if (physSkyReady)
		flags |= kFlagEnablePhysicalSky;
	if (worldProxy.valid)
		flags |= kFlagEnableWorldProxy;
	if (resetHistory)
		flags |= kFlagResetHistory;
	if (settings.EnableHistogramStratification)
		flags |= kFlagHistogramStrat;
	if (nrcActiveThisFrame)
		flags |= kFlagHasNRC;
	if (settings.HalfResolutionTrace)
		flags |= kFlagHalfRes;
	if (reverseZ)
		flags |= kFlagReverseZ;
	if (dynCubeReady)
		flags |= kFlagEnableDynCube;

	RayTracedGICB cbData{};
	cbData.PrevViewProjUnjittered = globals::game::frameBufferCached.GetCameraPreviousViewProjUnjittered();
	cbData.CameraPosAbsAndTime = float4{ camPosAbs.x, camPosAbs.y, camPosAbs.z, sharedData.Timer };
	cbData.PrevCameraPosAbsAndPad = float4{ prevCameraPosAbs.x, prevCameraPosAbs.y, prevCameraPosAbs.z, 0.0f };
	cbData.CameraData = sharedData.CameraData;
	cbData.DirLightDirAndScale = float4{ sharedData.DirLightDirection.x, sharedData.DirLightDirection.y, sharedData.DirLightDirection.z, (sharedData.InInterior == 0u) ? 1.0f : 0.0f };
	cbData.DirLightColorAndInterior = float4{ sharedData.DirLightColor.x, sharedData.DirLightColor.y, sharedData.DirLightColor.z, (sharedData.InInterior != 0u) ? 1.0f : 0.0f };
	cbData.AmbientSH_R = sharedData.AmbientSHR;
	cbData.AmbientSH_G = sharedData.AmbientSHG;
	cbData.AmbientSH_B = sharedData.AmbientSHB;
	cbData.TexDim = texRes;
	cbData.RcpTexDim = float2{ 1.0f / texRes.x, 1.0f / texRes.y };
	cbData.FrameDim = dynRes;
	cbData.RcpFrameDim = float2{ 1.0f / dynRes.x, 1.0f / dynRes.y };
	cbData.TraceDim = float2{ static_cast<float>(activeTraceW), static_cast<float>(activeTraceH) };
	cbData.RcpTraceDim = float2{ 1.0f / static_cast<float>(activeTraceW), 1.0f / static_cast<float>(activeTraceH) };
	cbData.HiZTexDim = DirectX::XMUINT2{ hiZReady ? globals::hiZPyramid->GetPaddedWidth() : 0u, hiZReady ? globals::hiZPyramid->GetPaddedHeight() : 0u };
	cbData.HiZMipCount = hiZReady ? (globals::hiZPyramid->GetMipCount() + 2u) : 1u;
	cbData.FrameIndex = frame;
	cbData.RaysPerPixel = settings.RaysPerPixel;
	cbData.MaxRaySteps = settings.MaxRaySteps;
	cbData.ActiveLightCount = activeLightCountThisFrame;
	cbData.InstanceCount = worldProxy.valid ? worldProxy.proxyPrimitiveCount : 0u;
	cbData.SharcEnabled = settings.SharcEnabled ? 1u : 0u;
	cbData.SharcHashCapacity = kSharcCapacity;
	cbData.SharcMaxAgeFrames = settings.SharcMaxAgeFrames;
	cbData.SharcUpdateStride = settings.SharcUpdateStride;
	cbData.SharcVoxelSize = settings.SharcVoxelSize;
	cbData.SharcSceneScale = settings.SharcSceneScale;
	cbData.SharcAccumulation = settings.SharcAccumulation;
	cbData.SharcBounceWeight = settings.SharcBounceWeight;
	cbData.RestirEnabled = settings.RestirEnabled ? 1u : 0u;
	cbData.RestirSpatialRadius = settings.RestirSpatialRadius;
	cbData.RestirHistogramBuckets = settings.RestirHistogramBuckets;
	cbData.RestirTemporalHistoryMax = settings.RestirTemporalHistoryMax;
	cbData.RestirDirectWeight = settings.RestirDirectWeight;
	cbData.RestirBounceInjectWeight = settings.RestirBounceInjectWeight;
	cbData.MaxRayDistance = settings.MaxRayDistance;
	cbData.NormalBias = settings.NormalBias;
	cbData.GIStrength = settings.GIStrength;
	cbData.GISaturation = settings.GISaturation;
	cbData.AOPower = settings.AOPower;
	cbData.SpecularStrength = settings.SpecularStrength;
	cbData.DepthFadeStart = settings.DepthFadeRange.x;
	cbData.DepthFadeEnd = std::max(settings.DepthFadeRange.y, settings.DepthFadeRange.x + 1.0f);
	cbData.DepthFadeScaleConst = 1.0f / (cbData.DepthFadeEnd - cbData.DepthFadeStart);
	cbData.Thickness = settings.Thickness;
	cbData.TerrainOriginAndScale = worldProxy.terrainOriginAndScale;
	cbData.TerrainHeightMinMax = worldProxy.terrainHeightMinMax;
	cbData.SkyRadianceWeight = settings.SkyRadianceWeight;
	cbData.NrcBlendStrength = nrcActiveThisFrame ? nrcBlend : 0.0f;
	cbData.Flags = flags;
	cbData.TemporalBlend = settings.TemporalBlend;
	cbData.BilateralDepthSigma = settings.BilateralDepthSigma;
	cbData.InteriorFallbackWeight = settings.InteriorFallbackWeight;

	const uint32_t prevHistIdx = historyIdx;
	const uint32_t currHistIdx = historyIdx ^ 1u;

	auto* cbPtr = rtgiCB->CB();
	ID3D11Buffer* sharedBuffers[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
	auto* perFrameBuf = *globals::game::perFrame;
	std::array<ID3D11SamplerState*, 3> samplers = { pointClampSampler.get(), linearClampSampler.get(), skyWrapLinearSampler.get() };

	auto resetViews = [&]() {
		ID3D11ShaderResourceView* nullSRVs[12] = {};
		ID3D11UnorderedAccessView* nullUAVs[6] = {};
		context->CSSetShaderResources(0, 12, nullSRVs);
		context->CSSetShaderResources(16, 3, nullSRVs);
		context->CSSetShaderResources(21, 2, nullSRVs);
		context->CSSetShaderResources(25, 3, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 6, nullUAVs, nullptr);
	};

	context->CSSetConstantBuffers(1, 1, &cbPtr);
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	context->CSSetConstantBuffers(12, 1, &perFrameBuf);
	context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());

	// Step 1: Prepare linear HDR scene radiance, single-plane R32_FLOAT native depth, and linear depth history
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI - PrepareInputs");
		globals::profiler->BeginPass("RayTracedGI::PrepareInputs");
		rtgiCB->Update(cbData);
		resetViews();

		std::array<ID3D11ShaderResourceView*, 2> srvs = { mainTarget.SRV, depthSRV };
		std::array<ID3D11UnorderedAccessView*, 3> uavs = {
			texRadiance->uav.get(),
			texDepthR32Fallback->uav.get(),
			texPrevDepth[currHistIdx]->uav.get()
		};
		context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
		context->CSSetShader(prepareInputsCS.get(), nullptr, 0);
		context->Dispatch((fullWidth + 7u) / 8u, (fullHeight + 7u) / 8u, 1u);
		resetViews();
		globals::profiler->EndPass();
	}

	// Step 2: Execute DX12 DXR 1.1 (RayQuery + SHaRC + Histogram-Stratified ReSTIR DI) or fall back cleanly to DX11 SM 5.0
	bool dxrExecuted = false;
	if (settings.PreferDXR) {
		TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI - DX12 DXR + SHaRC + ReSTIR");
		globals::profiler->BeginPass("RayTracedGI::DX12RayTracing");
		dxrExecuted = TryExecuteDX12RayTracedPasses(
			cbData,
			activeLightsCPU,
			normalRoughness.SRV,
			albedo.SRV,
			motionVectors.SRV,
			texPrevDepth[prevHistIdx]->srv.get(),
			nrcSRV,
			worldProxy);
		globals::profiler->EndPass();
	} else {
		dxrFallbackReason = "Prefer DXR 1.1 Inline RT disabled in settings";
	}
	dxrActiveThisFrame = dxrExecuted;

	if (!dxrExecuted) {
		TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI - Software Hybrid Fallback");
		globals::profiler->BeginPass("RayTracedGI::SoftwareFallback");

		// Restore D3D11 compute state in case DX12Bridge ran
		context->CSSetConstantBuffers(1, 1, &cbPtr);
		context->CSSetConstantBuffers(5, 2, sharedBuffers);
		context->CSSetConstantBuffers(12, 1, &perFrameBuf);
		context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
		rtgiCB->Update(cbData);
		resetViews();

		std::array<ID3D11ShaderResourceView*, 9> fbSrvs = {
			depthSRV,                                                          // t0
			normalRoughness.SRV,                                               // t1
			albedo.SRV,                                                        // t2
			texRadiance->srv.get(),                                            // t3
			hiZSRV,                                                            // t4
			activeLightsBuf ? activeLightsBuf->srv.get() : nullptr,            // t5
			nrcSRV,                                                            // t6
			nullptr,                                                           // t7
			skylightingReady ? skylighting.texProbeArray->srv.get() : nullptr  // t8
		};
		std::array<ID3D11ShaderResourceView*, 3> skySrvs = {
			physSkyReady ? physSky.texSvLut->srv.get() : nullptr,
			dynCubeReady ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr,
			dynCubeReady ? dynamicCubemaps.envTexture->srv.get() : nullptr
		};
		std::array<ID3D11ShaderResourceView*, 2> skyCovSrvs = {
			skylightingReady ? skylighting.texProbeCoverage->srv.get() : nullptr,
			skylightingReady ? skylighting.texZenithOcclusion->srv.get() : nullptr
		};
		std::array<ID3D11ShaderResourceView*, 3> proxySrvs = {
			worldProxy.valid ? worldProxy.terrainHeightSRV : nullptr,
			worldProxy.valid ? worldProxy.terrainAlbedoSRV : nullptr,
			worldProxy.valid ? worldProxy.proxyBoundsSRV : nullptr
		};
		std::array<ID3D11UnorderedAccessView*, 5> fbUavs = {
			texRawAo->uav.get(),
			texRawIlY->uav.get(),
			texRawIlCoCg->uav.get(),
			texRawSpecular->uav.get(),
			texRestirDirect->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(fbSrvs.size()), fbSrvs.data());
		context->CSSetShaderResources(16, static_cast<UINT>(skySrvs.size()), skySrvs.data());
		context->CSSetShaderResources(21, static_cast<UINT>(skyCovSrvs.size()), skyCovSrvs.data());
		context->CSSetShaderResources(25, static_cast<UINT>(proxySrvs.size()), proxySrvs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(fbUavs.size()), fbUavs.data(), nullptr);
		context->CSSetShader(fallbackTraceCS.get(), nullptr, 0);
		context->Dispatch((activeTraceW + 7u) / 8u, (activeTraceH + 7u) / 8u, 1u);
		resetViews();
		globals::profiler->EndPass();
	}

	// Step 3: External UniversalDenoiser hook (Milestone 3.2) OR built-in bilateral + temporal stabilization
	bool denoisedExternally = false;
	if (denoiserCallback && settings.UseExternalDenoiser && motionVectors.SRV) {
		ID3D11ShaderResourceView* noisyAoSRV = texRawAo->srv.get();
		ID3D11ShaderResourceView* noisyYSRV = texRawIlY->srv.get();
		ID3D11ShaderResourceView* noisyCoCgSRV = texRawIlCoCg->srv.get();
		ID3D11ShaderResourceView* noisySpecSRV = texRawSpecular->srv.get();

		// If traced at half-resolution, run depth/normal bilateral upsample to full-res before handing to external denoiser
		if (settings.HalfResolutionTrace) {
			TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI - Bilateral Upsample");
			RayTracedGICB upCb = cbData;
			upCb.Flags |= kFlagUpsampleOnly;
			rtgiCB->Update(upCb);
			context->CSSetConstantBuffers(1, 1, &cbPtr);
			context->CSSetConstantBuffers(5, 2, sharedBuffers);
			context->CSSetConstantBuffers(12, 1, &perFrameBuf);
			context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
			resetViews();

			std::array<ID3D11ShaderResourceView*, 6> upSrvs = {
				depthSRV, normalRoughness.SRV,
				texRawAo->srv.get(), texRawIlY->srv.get(), texRawIlCoCg->srv.get(), texRawSpecular->srv.get()
			};
			std::array<ID3D11UnorderedAccessView*, 4> upUavs = {
				texUpsampledAo->uav.get(), texUpsampledIlY->uav.get(), texUpsampledIlCoCg->uav.get(), texUpsampledSpecular->uav.get()
			};
			context->CSSetShaderResources(0, static_cast<UINT>(upSrvs.size()), upSrvs.data());
			context->CSSetUnorderedAccessViews(0, static_cast<UINT>(upUavs.size()), upUavs.data(), nullptr);
			context->CSSetShader(stabilizeCS.get(), nullptr, 0);
			context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);
			resetViews();

			noisyAoSRV = texUpsampledAo->srv.get();
			noisyYSRV = texUpsampledIlY->srv.get();
			noisyCoCgSRV = texUpsampledIlCoCg->srv.get();
			noisySpecSRV = texUpsampledSpecular->srv.get();
		}

		DenoiserDispatchInput denInput{};
		denInput.noisyAO = noisyAoSRV;
		denInput.noisyIlY = noisyYSRV;
		denInput.noisyIlCoCg = noisyCoCgSRV;
		denInput.noisySpecular = noisySpecSRV;
		denInput.depthR32SRV = texDepthR32Fallback->srv.get();
		denInput.normalRoughnessSRV = normalRoughness.SRV;
		denInput.motionVectorSRV = motionVectors.SRV;
		denInput.outAOUAV = texAo[currHistIdx]->uav.get();
		denInput.outIlYUAV = texIlY[currHistIdx]->uav.get();
		denInput.outIlCoCgUAV = texIlCoCg[currHistIdx]->uav.get();
		denInput.outSpecularUAV = texSpecular[currHistIdx]->uav.get();
		denInput.width = activeW;
		denInput.height = activeH;
		denInput.frameIndex = frame;
		denInput.reverseZ = reverseZ;
		denInput.resetHistory = resetHistory;
		denInput.temporalAlpha = std::clamp(settings.DenoiserTemporalAlpha, 0.02f, 1.0f);
		denInput.atrousIterations = std::clamp(settings.DenoiserAtrousIterations, 0u, 5u);

		TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI - UniversalDenoiser");
		globals::profiler->BeginPass("RayTracedGI::ExternalDenoiser");
		denoisedExternally = denoiserCallback(denInput);
		globals::profiler->EndPass();
	}
	externalDenoiserUsedThisFrame = denoisedExternally;

	if (!denoisedExternally) {
		TracyD3D11Zone(globals::state->tracyCtx, "RayTracedGI - TemporalStabilize");
		globals::profiler->BeginPass("RayTracedGI::TemporalStabilize");

		context->CSSetConstantBuffers(1, 1, &cbPtr);
		context->CSSetConstantBuffers(5, 2, sharedBuffers);
		context->CSSetConstantBuffers(12, 1, &perFrameBuf);
		context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
		rtgiCB->Update(cbData);
		resetViews();

		std::array<ID3D11ShaderResourceView*, 12> stabSrvs = {
			depthSRV,                             // t0
			normalRoughness.SRV,                  // t1
			texRawAo->srv.get(),                  // t2
			texRawIlY->srv.get(),                 // t3
			texRawIlCoCg->srv.get(),              // t4
			texRawSpecular->srv.get(),            // t5
			motionVectors.SRV,                    // t6
			texAo[prevHistIdx]->srv.get(),        // t7
			texIlY[prevHistIdx]->srv.get(),       // t8
			texIlCoCg[prevHistIdx]->srv.get(),    // t9
			texSpecular[prevHistIdx]->srv.get(),  // t10
			texPrevDepth[prevHistIdx]->srv.get()  // t11
		};
		std::array<ID3D11UnorderedAccessView*, 4> stabUavs = {
			texAo[currHistIdx]->uav.get(),
			texIlY[currHistIdx]->uav.get(),
			texIlCoCg[currHistIdx]->uav.get(),
			texSpecular[currHistIdx]->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(stabSrvs.size()), stabSrvs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(stabUavs.size()), stabUavs.data(), nullptr);
		context->CSSetShader(stabilizeCS.get(), nullptr, 0);
		context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);
		resetViews();
		globals::profiler->EndPass();
	}

	historyIdx = currHistIdx;
	prevCameraPosAbs = camPosAbs;

	// Restore compute pipeline state cleanly
	resetViews();
	ID3D11Buffer* nullCB = nullptr;
	context->CSSetConstantBuffers(1, 1, &nullCB);
	samplers.fill(nullptr);
	context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());
	context->CSSetShader(nullptr, nullptr, 0);

	outputReady = true;
	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

#undef I18N_KEY_PREFIX
