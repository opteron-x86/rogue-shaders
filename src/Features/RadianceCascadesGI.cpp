#include "RadianceCascadesGI.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>

#include "../DX12/DX12Bridge.h"
#include "../DX12/DX12ShaderCache.h"
#include "../DX12/DX12SharedResource.h"
#include "../I18n/I18n.h"
#include "AdaptiveVRS.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "Features/RemoteControl/DevFlags.h"
#include "HiZPyramid.h"
#include "PhysicalSky.h"
#include "ScreenSpaceGI.h"
#include "Skylighting.h"
#include "State.h"
#include "StreamLOD.h"
#include "Util.h"
#include "Utils/DebugSection.h"

#define I18N_KEY_PREFIX "feature.radiance_cascades_gi."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RadianceCascadesGI::Settings,
	Enabled,
	EnableSpecularGI,
	EnableVanillaSSAO,
	PreferDX12Compute,
	CascadeCount,
	BaseProbeSpacing,
	NearFieldCascades,
	RaySteps,
	BaseIntervalLength,
	Thickness,
	NormalBias,
	DepthFadeRange,
	UseSkylighting,
	UseWorldSceneProxy,
	SkylightingWeight,
	WorldProxyWeight,
	SkyRadianceWeight,
	InteriorFallbackWeight,
	GIStrength,
	GISaturation,
	AOPower,
	SpecularStrength,
	EnableBilateralFilter,
	BilateralDepthSigma,
	BilateralNormalPower,
	TemporalBlend)

namespace
{
	void ClampFloatSetting(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	constexpr uint32_t Align256(size_t a_bytes)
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
}

struct RadianceCascadesGI::DX12CascadeResources
{
	// Verify byte-exact CB layout parity with DX12/RadianceCascadeTrace_SM66.cs.hlsl.
	static_assert(offsetof(SharedDataCB, CameraData) == 33u * 16u);
	static_assert(offsetof(globals::FrameBuffer, CameraView) == 0u);
	static_assert(offsetof(globals::FrameBuffer, CameraProj) == 4u * 16u);
	static_assert(offsetof(globals::FrameBuffer, CameraViewInverse) == 28u * 16u);
	static_assert(offsetof(globals::FrameBuffer, CameraViewProjInverse) == 32u * 16u);

	static constexpr uint32_t kCbRingSlots = 12u;
	static constexpr uint32_t kUavBaseSlot = 5u;      // t0..t3 + optional t4 (VRS mask) live in slots 0..4
	static constexpr uint32_t kDescriptorCount = 7u;  // slots 0..4 SRVs + slots 5..6 UAVs (u0..u1)

	winrt::com_ptr<ID3D12RootSignature> rootSignature;
	winrt::com_ptr<ID3D12PipelineState> tracePSO;
	winrt::com_ptr<ID3D12DescriptorHeap> descriptorHeap;
	UINT descriptorStride = 0u;

	winrt::com_ptr<ID3D12Resource> cbUploadRing;
	uint8_t* cbMapped = nullptr;
	uint32_t cbOffsetB1 = 0u;
	uint32_t cbOffsetB5 = 0u;
	uint32_t cbOffsetB12 = 0u;
	uint32_t cbSlotStride = 0u;
	uint32_t cbRingIndex = 0u;

	DX12SharedTexture depthTex;
	DX12SharedTexture normalRoughnessTex;
	DX12SharedTexture hiZTex;
	DX12SharedTexture radiancePyramidTex;
	DX12SharedTexture vrsMaskTex;
	DX12SharedTexture outAtlasTex;
	DX12SharedTexture outProbeDepthTex;
	// 1x1 zero-initialized R8_UINT texture kept permanently in NON_PIXEL_SHADER_RESOURCE
	// so t4 safely reads 0 (kRate1x1) whenever Adaptive VRS has no valid mask for this frame.
	winrt::com_ptr<ID3D12Resource> vrsFallbackTex;

	TextureKey depthKey{};
	TextureKey normalKey{};
	TextureKey hiZKey{};
	TextureKey radianceKey{};
	TextureKey vrsMaskKey{};
	TextureKey outAtlasKey{};
	TextureKey outProbeDepthKey{};

	uint32_t depthSyncedFrame = UINT32_MAX;
	uint32_t lastInputsSyncedFrame = UINT32_MAX;
	uint32_t lastVrsSyncedFrame = UINT32_MAX;
	bool pipelineAttempted = false;
	bool pipelineReady = false;
	bool interopFailed = false;
	bool vrsTraceEnabled = false;
	bool vrsFp16Enabled = true;
	bool vrsInteropFailed = false;
	bool vrsMaskBoundInHeap = false;
	bool descriptorsDirty = true;

	~DX12CascadeResources()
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

		if (cbUploadRing && cbMapped) {
			cbUploadRing->Unmap(0u, nullptr);
		}
		cbMapped = nullptr;
		cbUploadRing = nullptr;
		cbSlotStride = 0u;
		cbRingIndex = 0u;

		depthTex.Reset();
		normalRoughnessTex.Reset();
		hiZTex.Reset();
		radiancePyramidTex.Reset();
		vrsMaskTex.Reset();
		outAtlasTex.Reset();
		outProbeDepthTex.Reset();
		vrsFallbackTex = nullptr;

		depthKey = {};
		normalKey = {};
		hiZKey = {};
		radianceKey = {};
		vrsMaskKey = {};
		outAtlasKey = {};
		outProbeDepthKey = {};

		descriptorHeap = nullptr;
		tracePSO = nullptr;
		rootSignature = nullptr;
		descriptorStride = 0u;
		depthSyncedFrame = UINT32_MAX;
		lastInputsSyncedFrame = UINT32_MAX;
		lastVrsSyncedFrame = UINT32_MAX;
		pipelineAttempted = false;
		pipelineReady = false;
		interopFailed = false;
		vrsTraceEnabled = false;
		vrsFp16Enabled = true;
		vrsInteropFailed = false;
		vrsMaskBoundInHeap = false;
		descriptorsDirty = true;
	}

	bool EnsurePipeline(ID3D12Device* a_device, bool a_enableVrsTrace, bool a_enableFp16FastPath)
	{
		if (pipelineReady && vrsTraceEnabled == a_enableVrsTrace && vrsFp16Enabled == a_enableFp16FastPath)
			return true;
		if (pipelineReady || (pipelineAttempted && (vrsTraceEnabled != a_enableVrsTrace || vrsFp16Enabled != a_enableFp16FastPath)))
			Reset(true);
		if (pipelineAttempted)
			return false;
		pipelineAttempted = true;
		vrsTraceEnabled = a_enableVrsTrace;
		vrsFp16Enabled = a_enableFp16FastPath;

		if (!a_device)
			return false;

		// Build root signature matching RadianceCascadeTrace_SM66.cs.hlsl (b1/b5/b12, t0..t3 [+ t4 when ADAPTIVE_VRS], u0..u1, s0..s1).
		const UINT srvCount = a_enableVrsTrace ? 5u : 4u;
		CD3DX12_DESCRIPTOR_RANGE1 srvRangeNear(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, srvCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
		CD3DX12_DESCRIPTOR_RANGE1 uavRangeOut(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

		std::array<CD3DX12_ROOT_PARAMETER1, 5> params{};
		params[0].InitAsConstantBufferView(1u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
		params[1].InitAsConstantBufferView(5u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
		params[2].InitAsConstantBufferView(12u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
		params[3].InitAsDescriptorTable(1u, &srvRangeNear, D3D12_SHADER_VISIBILITY_ALL);
		params[4].InitAsDescriptorTable(1u, &uavRangeOut, D3D12_SHADER_VISIBILITY_ALL);

		std::array<CD3DX12_STATIC_SAMPLER_DESC, 2> samplers{};
		samplers[0].Init(0u, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
		samplers[1].Init(1u, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

		CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.Init_1_1(
			static_cast<UINT>(params.size()),
			params.data(),
			static_cast<UINT>(samplers.size()),
			samplers.data(),
			D3D12_ROOT_SIGNATURE_FLAG_NONE);

		winrt::com_ptr<ID3DBlob> serializedSig;
		winrt::com_ptr<ID3DBlob> errorBlob;
		HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, serializedSig.put(), errorBlob.put());
		if (FAILED(hr) || !serializedSig) {
			logger::warn("[RadianceCascadesGI] Failed to serialize DX12 root signature (HRESULT: 0x{:08X}); falling back to DX11", static_cast<uint32_t>(hr));
			return false;
		}

		hr = a_device->CreateRootSignature(0u, serializedSig->GetBufferPointer(), serializedSig->GetBufferSize(), IID_PPV_ARGS(rootSignature.put()));
		if (FAILED(hr) || !rootSignature) {
			logger::warn("[RadianceCascadesGI] CreateRootSignature failed (HRESULT: 0x{:08X}); falling back to DX11", static_cast<uint32_t>(hr));
			return false;
		}
		rootSignature->SetName(L"RadianceCascadesGI::DX12RootSignature");

		// Collect active common feature defines (REVERSE_Z, ENABLE_LL, ENABLE_ACESCG, etc.) matching Util::CompileShader.
		std::vector<DX12ShaderDefine> defines;
		for (auto* feature : Feature::GetFeatureList()) {
			if (!feature || !feature->loaded)
				continue;
			for (const auto& [name, value] : feature->GetCommonShaderDefines()) {
				if (std::ranges::none_of(defines, [&](const DX12ShaderDefine& d) { return d.name == name; })) {
					defines.push_back({ std::string(name), std::string(value) });
				}
			}
		}
		if (a_enableVrsTrace) {
			if (std::ranges::none_of(defines, [](const DX12ShaderDefine& d) { return d.name == "ADAPTIVE_VRS"; })) {
				defines.push_back({ "ADAPTIVE_VRS", "" });
			}
			if (!a_enableFp16FastPath &&
				std::ranges::none_of(defines, [](const DX12ShaderDefine& d) { return d.name == "ADAPTIVE_VRS_DISABLE_FP16"; })) {
				defines.push_back({ "ADAPTIVE_VRS_DISABLE_FP16", "" });
			}
		}

		auto* shaderCache = DX12ShaderCache::GetSingleton();
		const DX12ShaderBlob dxilBlob = shaderCache->CompileFromFile(
			L"Data\\Shaders\\RadianceCascadesGI\\DX12\\RadianceCascadeTrace_SM66.cs.hlsl",
			"main",
			"cs_6_6",
			defines);
		if (!dxilBlob.IsValid()) {
			logger::info("[RadianceCascadesGI] DX12 SM 6.6 wave-ops shader unavailable (dxcompiler.dll absent or compile failed); using DX11 SM 5.0 compute path");
			rootSignature = nullptr;
			return false;
		}

		tracePSO = shaderCache->CreateComputePipelineState(rootSignature.get(), dxilBlob, L"RadianceCascadesGI::DX12TraceSM66PSO", a_device);
		if (!tracePSO) {
			rootSignature = nullptr;
			return false;
		}

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.NumDescriptors = kDescriptorCount;
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptorHeap.put()));
		if (FAILED(hr) || !descriptorHeap) {
			tracePSO = nullptr;
			rootSignature = nullptr;
			return false;
		}
		descriptorHeap->SetName(L"RadianceCascadesGI::DX12DescriptorHeap");
		descriptorStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		if (a_enableVrsTrace) {
			const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
			const CD3DX12_RESOURCE_DESC fallbackDesc = CD3DX12_RESOURCE_DESC::Tex2D(
				DXGI_FORMAT_R8_UINT, 1u, 1u, 1u, 1u);
			hr = a_device->CreateCommittedResource(
				&defaultHeap,
				D3D12_HEAP_FLAG_NONE,
				&fallbackDesc,
				D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
				nullptr,
				IID_PPV_ARGS(vrsFallbackTex.put()));
			if (SUCCEEDED(hr) && vrsFallbackTex) {
				vrsFallbackTex->SetName(L"RadianceCascadesGI::DX12VrsFallback1x1");
			} else {
				vrsFallbackTex = nullptr;
				logger::warn("[RadianceCascadesGI] Failed to create 1x1 DX12 VRS fallback texture (HRESULT: 0x{:08X}); using null SRV when VRS mask is inactive",
					static_cast<uint32_t>(hr));
			}
		}

		pipelineReady = true;
		descriptorsDirty = true;
		vrsMaskBoundInHeap = false;
		logger::info("[RadianceCascadesGI] DX12 SM 6.6 wave-ops near-field trace pipeline ready (cache={}, vrs={}, fp16={})",
			dxilBlob.fromDiskCache ? "disk" : "compiled",
			a_enableVrsTrace ? "on" : "off",
			a_enableFp16FastPath ? "on" : "off");
		return true;
	}

	bool EnsureCbRing(ID3D12Device* a_device)
	{
		if (cbUploadRing && cbMapped)
			return true;

		cbOffsetB1 = 0u;
		cbOffsetB5 = cbOffsetB1 + Align256(sizeof(RadianceCascadesCB));
		cbOffsetB12 = cbOffsetB5 + Align256(sizeof(SharedDataCB));
		cbSlotStride = cbOffsetB12 + Align256(sizeof(globals::FrameBuffer));
		cbRingIndex = 0u;

		const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
		const CD3DX12_RESOURCE_DESC bufDesc = CD3DX12_RESOURCE_DESC::Buffer(static_cast<UINT64>(cbSlotStride) * kCbRingSlots);
		HRESULT hr = a_device->CreateCommittedResource(
			&uploadHeap,
			D3D12_HEAP_FLAG_NONE,
			&bufDesc,
			D3D12_RESOURCE_STATE_GENERIC_READ,
			nullptr,
			IID_PPV_ARGS(cbUploadRing.put()));
		if (FAILED(hr) || !cbUploadRing) {
			cbUploadRing = nullptr;
			return false;
		}
		cbUploadRing->SetName(L"RadianceCascadesGI::DX12CbUploadRing");

		const D3D12_RANGE emptyRead{ 0u, 0u };
		void* mappedPtr = nullptr;
		hr = cbUploadRing->Map(0u, &emptyRead, &mappedPtr);
		if (FAILED(hr) || !mappedPtr) {
			cbUploadRing = nullptr;
			return false;
		}
		cbMapped = static_cast<uint8_t*>(mappedPtr);
		return true;
	}

	bool EnsureSharedTexture(
		DX12SharedTexture& a_tex,
		TextureKey& a_cachedKey,
		const D3D11_TEXTURE2D_DESC& a_srcDesc,
		DXGI_FORMAT a_srvFormat,
		UINT a_bindFlags,
		const char* a_name)
	{
		const TextureKey wanted{
			.width = a_srcDesc.Width,
			.height = a_srcDesc.Height,
			.mipLevels = std::max(1u, a_srcDesc.MipLevels),
			.resourceFormat = a_srcDesc.Format,
			.srvFormat = a_srvFormat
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
		sharedDesc.MipLevels = wanted.mipLevels;
		sharedDesc.ArraySize = 1u;
		sharedDesc.Format = wanted.resourceFormat;
		sharedDesc.SampleDesc = { 1u, 0u };
		sharedDesc.Usage = D3D11_USAGE_DEFAULT;
		sharedDesc.BindFlags = a_bindFlags;
		sharedDesc.CPUAccessFlags = 0u;
		sharedDesc.MiscFlags = 0u;

		if (!a_tex.Create(sharedDesc, a_name))
			return false;

		a_cachedKey = wanted;
		descriptorsDirty = true;
		lastInputsSyncedFrame = UINT32_MAX;
		lastVrsSyncedFrame = UINT32_MAX;
		return true;
	}

	void PopulateDescriptors(ID3D12Device* a_device, bool a_bindLiveVrsMask)
	{
		const bool wantVrsLive = vrsTraceEnabled && a_bindLiveVrsMask && vrsMaskTex.IsValid();
		if (vrsTraceEnabled && wantVrsLive != vrsMaskBoundInHeap) {
			if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
				const uint64_t val = bridge->SignalQueue();
				if (val > 0u)
					bridge->WaitForFenceOnCPU(val, 2000u);
			}
			descriptorsDirty = true;
		}

		if (!descriptorsDirty || !descriptorHeap)
			return;

		const D3D12_CPU_DESCRIPTOR_HANDLE baseHandle = descriptorHeap->GetCPUDescriptorHandleForHeapStart();
		auto slotHandle = [&](uint32_t a_slot) {
			return CD3DX12_CPU_DESCRIPTOR_HANDLE(baseHandle, static_cast<INT>(a_slot), descriptorStride);
		};

		auto createSrv2D = [&](uint32_t a_slot, ID3D12Resource* a_res, const TextureKey& a_key) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_key.srvFormat;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Texture2D.MostDetailedMip = 0u;
			srvDesc.Texture2D.MipLevels = a_key.mipLevels;
			srvDesc.Texture2D.PlaneSlice = 0u;
			srvDesc.Texture2D.ResourceMinLODClamp = 0.0f;
			a_device->CreateShaderResourceView(a_res, &srvDesc, slotHandle(a_slot));
		};

		// t0..t3: near-field inputs (all single-plane non-typeless standard formats)
		createSrv2D(0u, depthTex.GetResource12(), depthKey);
		createSrv2D(1u, normalRoughnessTex.GetResource12(), normalKey);
		createSrv2D(2u, hiZTex.GetResource12(), hiZKey);
		createSrv2D(3u, radiancePyramidTex.GetResource12(), radianceKey);

		// Optional t4: Adaptive VRS R8_UINT shading-rate mask (or 1x1 zeroed fallback so inactive frames stay full 1x1 rate)
		if (vrsTraceEnabled) {
			if (wantVrsLive) {
				createSrv2D(4u, vrsMaskTex.GetResource12(), vrsMaskKey);
				vrsMaskBoundInHeap = true;
			} else {
				D3D12_SHADER_RESOURCE_VIEW_DESC fallbackSrv{};
				fallbackSrv.Format = DXGI_FORMAT_R8_UINT;
				fallbackSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				fallbackSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				fallbackSrv.Texture2D.MostDetailedMip = 0u;
				fallbackSrv.Texture2D.MipLevels = 1u;
				fallbackSrv.Texture2D.PlaneSlice = 0u;
				fallbackSrv.Texture2D.ResourceMinLODClamp = 0.0f;
				a_device->CreateShaderResourceView(vrsFallbackTex.get(), &fallbackSrv, slotHandle(4u));
				vrsMaskBoundInHeap = false;
			}
		}

		// u0..u1: cascade outputs
		auto createUav2D = [&](uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_fmt) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_fmt;
			uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0u;
			uavDesc.Texture2D.PlaneSlice = 0u;
			a_device->CreateUnorderedAccessView(a_res, nullptr, &uavDesc, slotHandle(a_slot));
		};
		createUav2D(kUavBaseSlot, outAtlasTex.GetResource12(), outAtlasKey.resourceFormat);
		createUav2D(kUavBaseSlot + 1u, outProbeDepthTex.GetResource12(), outProbeDepthKey.resourceFormat);

		descriptorsDirty = false;
	}
};

RadianceCascadesGI::RadianceCascadesGI() = default;

RadianceCascadesGI::~RadianceCascadesGI()
{
	ReleaseDX12Resources(false);
}

void RadianceCascadesGI::RestoreDefaultSettings()
{
	settings = {};
	recompileFlag = true;
	queuedResetHistory = true;
	outputReady = false;
}

void RadianceCascadesGI::DrawSettings()
{
	static bool showAdvanced = false;

	if (!ShadersOK())
		Util::Text::Error("%s", T(TKEY("shader_compile_error"), "Compute shaders failed to compile!"));

	if (settings.Enabled && globals::features::screenSpaceGI.loaded && globals::features::screenSpaceGI.settings.Enabled) {
		Util::Text::WrappedInfo("%s", T(TKEY("mutual_exclusion_notice"), "Radiance Cascades GI takes precedence over Screen Space GI while enabled. Toggle Enabled off to compare live against Screen Space GI without restarting."));
	}

	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced"), "Show Advanced Options"), &showAdvanced);

	if (ImGui::BeginTable("##RCGIToggles", 4)) {
		ImGui::TableNextColumn();
		if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
			queuedResetHistory = true;
			outputReady = false;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable 3D Hybrid Radiance Cascades GI. Automatically pauses Screen Space GI when active."));
		}

		ImGui::TableNextColumn();
		{
			auto guard = Util::DisableGuard(!settings.Enabled);
			ImGui::Checkbox(T(TKEY("specular_gi"), "Glossy Specular GI"), &settings.EnableSpecularGI);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("specular_gi_tooltip"), "Extract directional glossy specular radiance from Cascade 0 probes into the deferred specular composite."));
			}
		}

		ImGui::TableNextColumn();
		{
			ImGui::Checkbox(T(TKEY("vanilla_ssao"), "Vanilla SSAO"), &settings.EnableVanillaSSAO);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("vanilla_ssao_tooltip"), "Keep Skyrim's built-in SSAO active. Usually disabled to avoid double-darkening."));
			}
		}

		ImGui::TableNextColumn();
		{
			auto guard = Util::DisableGuard(!settings.Enabled || REL::Module::IsVR());
			if (ImGui::Checkbox(T(TKEY("prefer_dx12"), "Prefer DX12 SM 6.6 Trace"), &settings.PreferDX12Compute)) {
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("prefer_dx12_tooltip"), "Use wave-intrinsic SM 6.6 compute acceleration via DX12Bridge for near-field cascades when available, switching live to DX11 SM 5.0 without restarting."));
			}
		}

		ImGui::EndTable();
	}

	if (settings.Enabled) {
		const char* backendLabel = dx12ActiveThisFrame ?
		                               T(TKEY("backend_dx12"), "DX12 SM 6.6 (Wave Ops)") :
		                               T(TKEY("backend_dx11"), "DX11 SM 5.0 (Compute)");
		ImGui::Text(T(TKEY("active_trace_backend"), "Active Trace Backend: %s"), backendLabel);
	}

	ImGui::SeparatorText(T(TKEY("quality_performance"), "Quality / Performance"));

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		if (!SceneWidgetInterceptor::IsArmed() && ImGui::BeginTable("##RCGIPresets", 4)) {
			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_performance"), "Performance"), { -1, 0 })) {
				settings.CascadeCount = 4u;
				settings.BaseProbeSpacing = 6u;
				settings.NearFieldCascades = 2u;
				settings.RaySteps = 8u;
				settings.EnableSpecularGI = false;
				settings.EnableBilateralFilter = true;
				settings.TemporalBlend = 0.55f;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_performance_tooltip"), "4 cascades, 6 px probe spacing, 8 steps per cascade. Lowest GPU cost."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_balanced"), "Balanced"), { -1, 0 })) {
				settings.CascadeCount = 5u;
				settings.BaseProbeSpacing = 4u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 12u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				settings.TemporalBlend = 0.55f;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_balanced_tooltip"), "5 cascades, 4 px probe spacing, 12 steps per cascade with glossy specular GI."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_high"), "High"), { -1, 0 })) {
				settings.CascadeCount = 5u;
				settings.BaseProbeSpacing = 4u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 16u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				settings.TemporalBlend = 0.55f;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_high_tooltip"), "5 cascades, 4 px probe spacing, 16 steps per cascade for crisp local bounce."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_ultra"), "Ultra"), { -1, 0 })) {
				settings.CascadeCount = 6u;
				settings.BaseProbeSpacing = 4u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 20u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				settings.TemporalBlend = 0.55f;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_ultra_tooltip"), "6 cascades, 4 px probe spacing, 20 steps per cascade out to distant mountains."));
			}

			ImGui::EndTable();
		}

		ImGui::SliderInt(T(TKEY("cascade_count"), "Cascade Count"), reinterpret_cast<int*>(&settings.CascadeCount), static_cast<int>(kMinCascades), static_cast<int>(kMaxCascades), "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("cascade_count_tooltip"), "Total number of radiance cascades (4-6). Higher counts extend indirect bounce further into the world."));
		}

		ImGui::SliderInt(T(TKEY("base_probe_spacing"), "Base Probe Spacing"), reinterpret_cast<int*>(&settings.BaseProbeSpacing), 4, 16, "%d px", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("base_probe_spacing_tooltip"), "Screen-space pixel spacing between Cascade 0 probes. Smaller values increase contact sharpness at higher GPU cost."));
		}

		ImGui::SliderInt(T(TKEY("ray_steps"), "Ray March Steps"), reinterpret_cast<int*>(&settings.RaySteps), 4, 32, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("ray_steps_tooltip"), "Maximum ray march steps evaluated per cascade interval."));
		}

		if (showAdvanced) {
			ImGui::SliderInt(T(TKEY("near_field_cascades"), "Near-Field Cascades"), reinterpret_cast<int*>(&settings.NearFieldCascades), 1, 3, "%d", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("near_field_cascades_tooltip"), "Number of near-field cascades traced via screen-space Hi-Z before handing off to world-space tracing."));
			}

			ImGui::SliderFloat(T(TKEY("base_interval_length"), "Base Interval Length"), &settings.BaseIntervalLength, 16.0f, 128.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> lines = {
					T(TKEY("base_interval_length_tooltip"), "Cascade 0 ray length; each higher cascade grows by 4x to partition near-to-far space seamlessly."),
					Util::Units::FormatDistance(settings.BaseIntervalLength)
				};
				Util::DrawMultiLineTooltip(lines);
			}

			ImGui::SliderFloat(T(TKEY("thickness"), "Surface Thickness"), &settings.Thickness, 4.0f, 128.0f, "%.1f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> lines = {
					T(TKEY("thickness_tooltip"), "Assumed screen-space thickness of near-field occluders for disocclusion rejection."),
					Util::Units::FormatDistance(settings.Thickness)
				};
				Util::DrawMultiLineTooltip(lines);
			}

			ImGui::SliderFloat(T(TKEY("normal_bias"), "Normal Bias"), &settings.NormalBias, 0.25f, 12.0f, "%.2f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("normal_bias_tooltip"), "Offsets probe origins along the surface normal to prevent self-intersection acne."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("world_field"), "World-Space Far Field"));

	{
		auto worldGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("use_skylighting"), "Use Skylighting 3D Volume"), &settings.UseSkylighting);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_skylighting_tooltip"), "Sample Skylighting's 256x256x128 3D sky-visibility volume in far-field cascades for off-screen overhangs and architecture."));
		}

		{
			auto skyVolGuard = Util::DisableGuard(!settings.UseSkylighting || !globals::features::skylighting.loaded);
			ImGui::SliderFloat(T(TKEY("skylighting_weight"), "Skylighting Occlusion Weight"), &settings.SkylightingWeight, 0.0f, 1.5f, "%.2f");
		}

		ImGui::Checkbox(T(TKEY("use_world_proxy"), "Use Dynamic LOD World Scene Proxy"), &settings.UseWorldSceneProxy);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("use_world_proxy_tooltip"), "Trace distant terrain heightfield and coarse mountain/building/tree proxies from Dynamic LOD when available."));
		}

		{
			auto proxyGuard = Util::DisableGuard(!settings.UseWorldSceneProxy);
			ImGui::SliderFloat(T(TKEY("world_proxy_weight"), "World Proxy Bounce Weight"), &settings.WorldProxyWeight, 0.0f, 2.0f, "%.2f");
		}

		ImGui::SliderFloat(T(TKEY("sky_radiance_weight"), "Sky Radiance Fill"), &settings.SkyRadianceWeight, 0.0f, 2.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("sky_radiance_weight_tooltip"), "Weight for directional Physical Sky / Dynamic Cubemap radiance on escaping far-field rays. Kept subtle by default so primary IBL/ambient is not double-counted."));
		}

		if (showAdvanced) {
			ImGui::SliderFloat(T(TKEY("interior_fallback_weight"), "Interior Environment Fallback"), &settings.InteriorFallbackWeight, 0.0f, 1.5f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("interior_fallback_weight_tooltip"), "Weight for interior Dynamic Cubemap / ambient fallback when rays exit the screen in interior cells."));
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("visual"), "Visual"));

	{
		auto visualGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::SliderFloat(T(TKEY("gi_strength"), "GI Strength"), &settings.GIStrength, 0.0f, 4.0f, "%.2f");
		Util::PercentageSlider(T(TKEY("gi_saturation"), "GI Saturation"), &settings.GISaturation);
		ImGui::SliderFloat(T(TKEY("ao_power"), "AO Power"), &settings.AOPower, 0.0f, 4.0f, "%.2f");

		{
			auto specGuard = Util::DisableGuard(!settings.EnableSpecularGI);
			ImGui::SliderFloat(T(TKEY("specular_strength"), "Specular GI Strength"), &settings.SpecularStrength, 0.0f, 2.0f, "%.2f");
		}

		if (showAdvanced) {
			ImGui::SliderFloat2(T(TKEY("depth_fade_range"), "Depth Fade Range"), &settings.DepthFadeRange.x, 5e3f, 8e4f, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				std::vector<std::string> lines = {
					T(TKEY("depth_fade_range_tooltip"), "View distance range over which Radiance Cascades GI fades smoothly to zero."),
					"Near: " + Util::Units::FormatDistance(settings.DepthFadeRange.x),
					"Far: " + Util::Units::FormatDistance(settings.DepthFadeRange.y)
				};
				Util::DrawMultiLineTooltip(lines);
			}
		}
	}

	ImGui::SeparatorText(T(TKEY("filtering"), "Resolve & Filtering"));

	{
		auto filterGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Checkbox(T(TKEY("bilateral_filter"), "Light-Touch Bilateral Filter"), &settings.EnableBilateralFilter);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("bilateral_filter_tooltip"), "Edge-preserving 3x3 depth and normal bilateral pass that softens probe grid transitions across flat surfaces."));
		}

		ImGui::SliderFloat(T(TKEY("temporal_blend"), "Temporal Stabilization"), &settings.TemporalBlend, 0.0f, 0.85f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("temporal_blend_tooltip"), "Motion-reprojected, variance-clamped temporal stabilization that eliminates foliage shimmer without ghosting (0 = single-frame only)."));
		}

		if (showAdvanced) {
			auto biGuard = Util::DisableGuard(!settings.EnableBilateralFilter);
			ImGui::SliderFloat(T(TKEY("bilateral_depth_sigma"), "Bilateral Depth Sensitivity"), &settings.BilateralDepthSigma, 1.0f, 40.0f, "%.1f");
			ImGui::SliderFloat(T(TKEY("bilateral_normal_power"), "Bilateral Normal Sharpness"), &settings.BilateralNormalPower, 1.0f, 64.0f, "%.1f");
		}
	}
}

void RadianceCascadesGI::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Inspect direction-first cascade atlases, prefiltered scene radiance, directional AO, and L1 SH outputs."));

	const char* backendLabel = dx12ActiveThisFrame ?
	                               T(TKEY("backend_dx12"), "DX12 SM 6.6 (Wave Ops)") :
	                               T(TKEY("backend_dx11"), "DX11 SM 5.0 (Compute)");
	ImGui::Text(T(TKEY("debug_compute_backend"), "Compute Path: %s"), backendLabel);
	ImGui::Text(T(TKEY("debug_atlas_dims"), "Cascade Atlas: %ux%u | C0 Probes: %ux%u | Cascades: %u"),
		allocatedAtlasWidth, allocatedAtlasHeight, allocatedProbeWidth, allocatedProbeHeight, settings.CascadeCount);
	ImGui::Text(T(TKEY("debug_world_proxy"), "Dynamic LOD World Proxy: %s (%u primitives)"),
		worldProxyActiveThisFrame ? T(TKEY("active"), "Active") : T(TKEY("inactive"), "Inactive"),
		worldProxyCountThisFrame);

	const int maxCascade = std::max(0, static_cast<int>(settings.CascadeCount) - 1);
	debugCascadeIndex = std::clamp(debugCascadeIndex, 0, maxCascade);
	ImGui::SliderInt(T(TKEY("debug_inspect_cascade"), "Inspect Cascade Level"), &debugCascadeIndex, 0, maxCascade, "%d", ImGuiSliderFlags_AlwaysClamp);

	static float debugRescale = 0.3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.05f, 1.0f, "%.2f");

	BUFFER_VIEWER_NODE(texRadiancePyramid, debugRescale)
	BUFFER_VIEWER_NODE(texCascadeTrace, debugRescale)
	BUFFER_VIEWER_NODE(texCascadeMerged[finalMergedIdx], debugRescale)
	BUFFER_VIEWER_NODE(texDebugCascade, debugRescale)
	BUFFER_VIEWER_NODE(texProbeDepth[finalMergedIdx], debugRescale)
	BUFFER_VIEWER_NODE(texAo[historyIdx], debugRescale)
	BUFFER_VIEWER_NODE(texIlY[historyIdx], debugRescale)
	BUFFER_VIEWER_NODE(texIlCoCg[historyIdx], debugRescale)
	if (settings.EnableSpecularGI)
		BUFFER_VIEWER_NODE(texSpecular[historyIdx], debugRescale)
}

void RadianceCascadesGI::LoadSettings(json& o_json)
{
	const Settings defaults{};
	settings = o_json;

	settings.CascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	settings.BaseProbeSpacing = std::clamp(settings.BaseProbeSpacing, 4u, 16u);
	settings.NearFieldCascades = std::clamp(settings.NearFieldCascades, 1u, std::min(3u, settings.CascadeCount));
	settings.RaySteps = std::clamp(settings.RaySteps, 4u, 32u);

	ClampFloatSetting(settings.BaseIntervalLength, 16.0f, 128.0f, defaults.BaseIntervalLength);
	ClampFloatSetting(settings.Thickness, 4.0f, 128.0f, defaults.Thickness);
	ClampFloatSetting(settings.NormalBias, 0.25f, 12.0f, defaults.NormalBias);
	ClampFloatSetting(settings.DepthFadeRange.x, 1e3f, 8e4f, defaults.DepthFadeRange.x);
	ClampFloatSetting(settings.DepthFadeRange.y, settings.DepthFadeRange.x + 1e3f, 1e5f, defaults.DepthFadeRange.y);
	ClampFloatSetting(settings.SkylightingWeight, 0.0f, 1.5f, defaults.SkylightingWeight);
	ClampFloatSetting(settings.WorldProxyWeight, 0.0f, 2.0f, defaults.WorldProxyWeight);
	ClampFloatSetting(settings.SkyRadianceWeight, 0.0f, 2.0f, defaults.SkyRadianceWeight);
	ClampFloatSetting(settings.InteriorFallbackWeight, 0.0f, 1.5f, defaults.InteriorFallbackWeight);
	ClampFloatSetting(settings.GIStrength, 0.0f, 4.0f, defaults.GIStrength);
	ClampFloatSetting(settings.GISaturation, 0.0f, 2.0f, defaults.GISaturation);
	ClampFloatSetting(settings.AOPower, 0.0f, 4.0f, defaults.AOPower);
	ClampFloatSetting(settings.SpecularStrength, 0.0f, 2.0f, defaults.SpecularStrength);
	ClampFloatSetting(settings.BilateralDepthSigma, 1.0f, 40.0f, defaults.BilateralDepthSigma);
	ClampFloatSetting(settings.BilateralNormalPower, 1.0f, 64.0f, defaults.BilateralNormalPower);
	ClampFloatSetting(settings.TemporalBlend, 0.0f, 0.85f, defaults.TemporalBlend);

	queuedResetHistory = true;
}

void RadianceCascadesGI::SaveSettings(json& o_json)
{
	o_json = settings;
}

RE::BSEventNotifyControl RadianceCascadesGI::MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME && !a_event->opening)
		globals::features::radianceCascadesGI.queuedResetHistory = true;

	return RE::BSEventNotifyControl::kContinue;
}

bool RadianceCascadesGI::MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = globals::game::ui;
	if (!ui) {
		logger::error("[RadianceCascadesGI] UI event source not found");
		return false;
	}

	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);
	return true;
}

void RadianceCascadesGI::PostPostLoad()
{
	MenuOpenCloseEventHandler::Register();
}

RadianceCascadesGI::CascadeDims RadianceCascadesGI::ComputeCascadeDims(uint32_t a_cascadeIdx, uint32_t a_activeW, uint32_t a_activeH) const
{
	const uint32_t spacing = std::max(1u, settings.BaseProbeSpacing) << a_cascadeIdx;
	const uint32_t probeW = std::max(1u, (a_activeW + spacing - 1u) / spacing);
	const uint32_t probeH = std::max(1u, (a_activeH + spacing - 1u) / spacing);
	const uint32_t angularRes = kBaseAngularRes << a_cascadeIdx;
	return CascadeDims{
		.probeW = probeW,
		.probeH = probeH,
		.angularRes = angularRes,
		.atlasW = probeW * angularRes,
		.atlasH = probeH * angularRes,
	};
}

bool RadianceCascadesGI::EnsureCascadeAtlases(uint32_t a_fullW, uint32_t a_fullH)
{
	uint32_t reqAtlasW = 1u;
	uint32_t reqAtlasH = 1u;
	const uint32_t cascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	for (uint32_t c = 0u; c < cascadeCount; ++c) {
		const auto dims = ComputeCascadeDims(c, a_fullW, a_fullH);
		reqAtlasW = std::max(reqAtlasW, dims.atlasW);
		reqAtlasH = std::max(reqAtlasH, dims.atlasH);
	}
	const auto c0Dims = ComputeCascadeDims(0u, a_fullW, a_fullH);

	if (texCascadeTrace && texCascadeMerged[0] && texCascadeMerged[1] &&
		texProbeDepth[0] && texProbeDepth[1] && texDebugCascade &&
		allocatedAtlasWidth == reqAtlasW && allocatedAtlasHeight == reqAtlasH &&
		allocatedProbeWidth == c0Dims.probeW && allocatedProbeHeight == c0Dims.probeH) {
		return true;
	}

	try {
		D3D11_TEXTURE2D_DESC atlasDesc{
			.Width = reqAtlasW,
			.Height = reqAtlasH,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC atlasSrvDesc{
			.Format = atlasDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC atlasUavDesc{
			.Format = atlasDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		auto newTrace = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::CascadeTrace");
		newTrace->CreateSRV(atlasSrvDesc);
		newTrace->CreateUAV(atlasUavDesc);

		auto newMerged0 = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::CascadeMerged[0]");
		newMerged0->CreateSRV(atlasSrvDesc);
		newMerged0->CreateUAV(atlasUavDesc);

		auto newMerged1 = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::CascadeMerged[1]");
		newMerged1->CreateSRV(atlasSrvDesc);
		newMerged1->CreateUAV(atlasUavDesc);

		auto newDebug = eastl::make_unique<Texture2D>(atlasDesc, "RadianceCascadesGI::DebugCascade");
		newDebug->CreateSRV(atlasSrvDesc);
		newDebug->CreateUAV(atlasUavDesc);

		D3D11_TEXTURE2D_DESC probeDesc = atlasDesc;
		probeDesc.Width = c0Dims.probeW;
		probeDesc.Height = c0Dims.probeH;
		probeDesc.Format = DXGI_FORMAT_R32_FLOAT;
		D3D11_SHADER_RESOURCE_VIEW_DESC probeSrvDesc = atlasSrvDesc;
		probeSrvDesc.Format = probeDesc.Format;
		D3D11_UNORDERED_ACCESS_VIEW_DESC probeUavDesc = atlasUavDesc;
		probeUavDesc.Format = probeDesc.Format;

		auto newProbeDepth0 = eastl::make_unique<Texture2D>(probeDesc, "RadianceCascadesGI::ProbeDepth[0]");
		newProbeDepth0->CreateSRV(probeSrvDesc);
		newProbeDepth0->CreateUAV(probeUavDesc);

		auto newProbeDepth1 = eastl::make_unique<Texture2D>(probeDesc, "RadianceCascadesGI::ProbeDepth[1]");
		newProbeDepth1->CreateSRV(probeSrvDesc);
		newProbeDepth1->CreateUAV(probeUavDesc);

		texCascadeTrace = std::move(newTrace);
		texCascadeMerged[0] = std::move(newMerged0);
		texCascadeMerged[1] = std::move(newMerged1);
		texDebugCascade = std::move(newDebug);
		texProbeDepth[0] = std::move(newProbeDepth0);
		texProbeDepth[1] = std::move(newProbeDepth1);

		allocatedAtlasWidth = reqAtlasW;
		allocatedAtlasHeight = reqAtlasH;
		allocatedProbeWidth = c0Dims.probeW;
		allocatedProbeHeight = c0Dims.probeH;
		logger::debug("[RadianceCascadesGI] Allocated direction-first cascade atlases {}x{} (C0 probes {}x{})",
			reqAtlasW, reqAtlasH, c0Dims.probeW, c0Dims.probeH);
		return true;
	} catch (...) {
		logger::error("[RadianceCascadesGI] Failed to allocate cascade atlas textures");
		return false;
	}
}

bool RadianceCascadesGI::EnsureWorkingTextures(uint32_t a_fullW, uint32_t a_fullH)
{
	if (a_fullW == 0u || a_fullH == 0u)
		return false;

	auto device = globals::d3d::device;
	if (!device)
		return false;

	if (!texRadiancePyramid || !texAo[0] || !texAo[1] || !texIlY[0] || !texIlY[1] ||
		!texIlCoCg[0] || !texIlCoCg[1] || !texSpecular[0] || !texSpecular[1] ||
		!texPrevDepth[0] || !texPrevDepth[1] || !texAoFiltered || !texIlYFiltered ||
		!texIlCoCgFiltered || !texSpecularFiltered ||
		fullWidth != a_fullW || fullHeight != a_fullH) {
		try {
			fullWidth = a_fullW;
			fullHeight = a_fullH;

			// Prefiltered half-res 5-mip linear scene radiance pyramid
			const uint32_t pyrW = std::max(1u, (a_fullW + 1u) / 2u);
			const uint32_t pyrH = std::max(1u, (a_fullH + 1u) / 2u);
			const uint32_t mipCount = Util::MipChainLength(pyrW, pyrH, kRadiancePyramidMips);

			D3D11_TEXTURE2D_DESC pyrDesc{
				.Width = pyrW,
				.Height = pyrH,
				.MipLevels = mipCount,
				.ArraySize = 1,
				.Format = DXGI_FORMAT_R11G11B10_FLOAT,
				.SampleDesc = { 1, 0 },
				.Usage = D3D11_USAGE_DEFAULT,
				.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
				.CPUAccessFlags = 0,
				.MiscFlags = 0
			};
			texRadiancePyramid = eastl::make_unique<Texture2D>(pyrDesc, "RadianceCascadesGI::RadiancePyramid");
			texRadiancePyramid->CreateSRV({ .Format = pyrDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = 0, .MipLevels = mipCount } });

			for (uint32_t i = 0u; i < kRadiancePyramidMips; ++i)
				uavRadiancePyramid[i] = nullptr;
			for (uint32_t i = 0u; i < mipCount; ++i) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC mipUavDesc{
					.Format = pyrDesc.Format,
					.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MipSlice = i }
				};
				DX::ThrowIfFailed(device->CreateUnorderedAccessView(texRadiancePyramid->resource.get(), &mipUavDesc, uavRadiancePyramid[i].put()));
				Util::SetResourceName(uavRadiancePyramid[i].get(), "RadianceCascadesGI::RadiancePyramid UAV mip%u", i);
			}

			auto makeFullRes = [&](DXGI_FORMAT a_fmt, const char* a_name) {
				D3D11_TEXTURE2D_DESC desc{
					.Width = a_fullW,
					.Height = a_fullH,
					.MipLevels = 1,
					.ArraySize = 1,
					.Format = a_fmt,
					.SampleDesc = { 1, 0 },
					.Usage = D3D11_USAGE_DEFAULT,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
					.CPUAccessFlags = 0,
					.MiscFlags = 0
				};
				auto tex = eastl::make_unique<Texture2D>(desc, a_name);
				tex->CreateSRV({ .Format = a_fmt,
					.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
				tex->CreateUAV({ .Format = a_fmt,
					.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MipSlice = 0 } });
				return tex;
			};

			// Outputs matching DeferredCompositeCS t10-t13 contract:
			// AO (R8_UNORM), L1 SH Y (R16G16B16A16_FLOAT), CoCg (R16G16_FLOAT), Glossy Specular (R16G16B16A16_FLOAT)
			texAo[0] = makeFullRes(DXGI_FORMAT_R8_UNORM, "RadianceCascadesGI::AO[0]");
			texAo[1] = makeFullRes(DXGI_FORMAT_R8_UNORM, "RadianceCascadesGI::AO[1]");
			texAoFiltered = makeFullRes(DXGI_FORMAT_R8_UNORM, "RadianceCascadesGI::AOFiltered");

			texIlY[0] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::IlY[0]");
			texIlY[1] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::IlY[1]");
			texIlYFiltered = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::IlYFiltered");

			texIlCoCg[0] = makeFullRes(DXGI_FORMAT_R16G16_FLOAT, "RadianceCascadesGI::IlCoCg[0]");
			texIlCoCg[1] = makeFullRes(DXGI_FORMAT_R16G16_FLOAT, "RadianceCascadesGI::IlCoCg[1]");
			texIlCoCgFiltered = makeFullRes(DXGI_FORMAT_R16G16_FLOAT, "RadianceCascadesGI::IlCoCgFiltered");

			texSpecular[0] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::Specular[0]");
			texSpecular[1] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::Specular[1]");
			texSpecularFiltered = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::SpecularFiltered");

			texPrevDepth[0] = makeFullRes(DXGI_FORMAT_R16_FLOAT, "RadianceCascadesGI::PrevDepth[0]");
			texPrevDepth[1] = makeFullRes(DXGI_FORMAT_R16_FLOAT, "RadianceCascadesGI::PrevDepth[1]");

			historyIdx = 0u;
			queuedResetHistory = true;
			outputReady = false;
		} catch (...) {
			logger::error("[RadianceCascadesGI] Failed to allocate full-res GI output textures");
			ReleaseWorkingTextures();
			return false;
		}
	}

	return EnsureCascadeAtlases(a_fullW, a_fullH);
}

void RadianceCascadesGI::ReleaseWorkingTextures()
{
	texRadiancePyramid = nullptr;
	for (auto& uav : uavRadiancePyramid)
		uav = nullptr;

	texCascadeTrace = nullptr;
	texCascadeMerged[0] = nullptr;
	texCascadeMerged[1] = nullptr;
	texProbeDepth[0] = nullptr;
	texProbeDepth[1] = nullptr;
	texDebugCascade = nullptr;

	texAo[0] = nullptr;
	texAo[1] = nullptr;
	texIlY[0] = nullptr;
	texIlY[1] = nullptr;
	texIlCoCg[0] = nullptr;
	texIlCoCg[1] = nullptr;
	texSpecular[0] = nullptr;
	texSpecular[1] = nullptr;
	texPrevDepth[0] = nullptr;
	texPrevDepth[1] = nullptr;

	texAoFiltered = nullptr;
	texIlYFiltered = nullptr;
	texIlCoCgFiltered = nullptr;
	texSpecularFiltered = nullptr;

	allocatedAtlasWidth = 0u;
	allocatedAtlasHeight = 0u;
	allocatedProbeWidth = 0u;
	allocatedProbeHeight = 0u;
	outputReady = false;
	queuedResetHistory = true;
	ReleaseDX12Resources(true);
}

void RadianceCascadesGI::ReleaseDX12Resources(bool a_waitForGpu)
{
	if (dx12Resources) {
		dx12Resources->Reset(a_waitForGpu);
		dx12Resources.reset();
	}
}

void RadianceCascadesGI::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	if (!DX12Bridge::GetSingleton()->IsReady() && device && globals::d3d::context) {
		DX12Bridge::GetSingleton()->InitializeFromD3D11(device, globals::d3d::context);
	}

	logger::debug("[RadianceCascadesGI] Creating constant buffer and samplers");
	cascadeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<RadianceCascadesCB>(), "RadianceCascadesGI::CB");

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
		Util::SetResourceName(pointClampSampler.get(), "RadianceCascadesGI::PointClampSampler");

		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "RadianceCascadesGI::LinearClampSampler");

		// PhysicalSky sky-view LUT wraps azimuth (U) and clamps zenith (V)
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, skyWrapLinearSampler.put()));
		Util::SetResourceName(skyWrapLinearSampler.get(), "RadianceCascadesGI::SkyWrapLinearSampler");
	}

	if (renderer) {
		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		if (mainTex.texture) {
			D3D11_TEXTURE2D_DESC mainDesc{};
			mainTex.texture->GetDesc(&mainDesc);
			fullWidth = mainDesc.Width;
			fullHeight = mainDesc.Height;
			if (settings.Enabled)
				EnsureWorkingTextures(fullWidth, fullHeight);
		}
	}

	CompileComputeShaders();
}

void RadianceCascadesGI::ClearShaderCache()
{
	queuedResetHistory = true;
	outputReady = false;
	prepareRadianceCS = nullptr;
	traceCascadeCS = nullptr;
	mergeCascadeCS = nullptr;
	resolveGICS = nullptr;
	bilateralFilterCS = nullptr;
	ReleaseDX12Resources(true);
	CompileComputeShaders();
}

void RadianceCascadesGI::CompileComputeShaders()
{
	std::vector<std::pair<const char*, const char*>> traceDefines;
	if (globals::features::skylighting.loaded)
		traceDefines.push_back({ "SKYLIGHTING", "" });
	if (globals::features::physicalSky.loaded)
		traceDefines.push_back({ "PHYSICAL_SKY", "" });
	if (globals::features::dynamicCubemaps.loaded)
		traceDefines.push_back({ "DYNAMIC_CUBEMAPS", "" });
	// Candidate: let DX11 and DX12 traces read the Adaptive VRS mask. Mirrors the define rules in Deferred.cpp.
	vrsTraceCompiled = globals::features::adaptiveVRS.loaded && DEV_FLAG("rcgi.vrsTrace");
	vrsTraceFp16Compiled = !vrsTraceCompiled || globals::features::adaptiveVRS.settings.EnableFP16FastPath;
	if (vrsTraceCompiled) {
		traceDefines.push_back({ "ADAPTIVE_VRS", "" });
		if (!vrsTraceFp16Compiled)
			traceDefines.push_back({ "ADAPTIVE_VRS_DISABLE_FP16", "" });
	}

	auto compile = [](const wchar_t* a_relPath, const std::vector<std::pair<const char*, const char*>>& a_defines, winrt::com_ptr<ID3D11ComputeShader>& a_out) {
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_relPath, a_defines, "cs_5_0")))
			a_out.attach(raw);
	};

	compile(L"Data\\Shaders\\RadianceCascadesGI\\PrepareRadiance.cs.hlsl", {}, prepareRadianceCS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\TraceCascade.cs.hlsl", traceDefines, traceCascadeCS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\MergeCascade.cs.hlsl", {}, mergeCascadeCS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\ResolveGI.cs.hlsl", {}, resolveGICS);
	compile(L"Data\\Shaders\\RadianceCascadesGI\\BilateralFilter.cs.hlsl", {}, bilateralFilterCS);

	recompileFlag = false;
}

bool RadianceCascadesGI::ShadersOK() const
{
	return prepareRadianceCS && traceCascadeCS && mergeCascadeCS && resolveGICS && bilateralFilterCS;
}

RadianceCascadesGI::WorldSceneProxyBindings RadianceCascadesGI::QueryWorldSceneProxy() const
{
	if (!settings.UseWorldSceneProxy)
		return {};

	if (worldSceneProxyProvider)
		return worldSceneProxyProvider();

	if (globals::features::streamLOD.loaded) {
		const auto snap = globals::features::streamLOD.GetWorldSceneProxy();
		return WorldSceneProxyBindings{
			.valid = snap.valid,
			.terrainHeightSRV = snap.terrainHeightSRV,
			.terrainAlbedoSRV = snap.terrainAlbedoSRV,
			.terrainOriginAndScale = snap.terrainOriginAndScale,
			.terrainHeightMinMax = snap.terrainHeightMinMax,
			.proxyBoundsSRV = snap.proxyBoundsSRV,
			.proxyPrimitiveCount = snap.proxyPrimitiveCount
		};
	}

	return {};
}

bool RadianceCascadesGI::PrepareDX12DepthInterop(uint32_t a_width, uint32_t a_height)
{
	if (!settings.PreferDX12Compute || REL::Module::IsVR() || a_width == 0u || a_height == 0u)
		return false;

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady() || !bridge->GetCapabilities().sm66)
		return false;

	ID3D12Device* dev12 = bridge->GetDevice();
	if (!dev12)
		return false;

	if (!dx12Resources)
		dx12Resources = std::make_unique<DX12CascadeResources>();

	if (dx12Resources->interopFailed || !dx12Resources->EnsurePipeline(dev12, vrsTraceCompiled, vrsTraceFp16Compiled))
		return false;

	// Use a plain single-plane R32_FLOAT shared texture populated directly by PrepareRadiance
	// so DX11<->DX12 interop avoids typeless multi-plane depth-stencil shared-handle hazards.
	D3D11_TEXTURE2D_DESC depthCopyDesc{};
	depthCopyDesc.Width = a_width;
	depthCopyDesc.Height = a_height;
	depthCopyDesc.MipLevels = 1u;
	depthCopyDesc.ArraySize = 1u;
	depthCopyDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthCopyDesc.SampleDesc = { 1u, 0u };
	depthCopyDesc.Usage = D3D11_USAGE_DEFAULT;

	if (!dx12Resources->EnsureSharedTexture(
			dx12Resources->depthTex,
			dx12Resources->depthKey,
			depthCopyDesc,
			DXGI_FORMAT_R32_FLOAT,
			D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			"RadianceCascadesGI::DX12DepthR32F")) {
		logger::info("[RadianceCascadesGI] Shared D3D11/DX12 R32_FLOAT depth texture unavailable; using DX11 SM 5.0 compute path");
		dx12Resources->interopFailed = true;
		return false;
	}

	return dx12Resources->depthTex.GetUAV() != nullptr;
}

bool RadianceCascadesGI::TryExecuteDX12CascadeTrace(const DX12TraceDispatchDesc& a_desc)
{
	if (!settings.PreferDX12Compute || REL::Module::IsVR() || !a_desc.cbData)
		return false;

	// Run wave-coherent SM 6.6 tracing on near-field cascades (0..NearFieldCascades-1, non-outermost);
	// mid/far cascades stay on native DX11 SM 5.0 where Skylighting/PhysicalSky/WorldSceneProxy live.
	if (a_desc.cascadeIndex >= a_desc.cbData->NearFieldCascades ||
		a_desc.cascadeIndex + 1u >= a_desc.cbData->CascadeCount)
		return false;

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady() || !bridge->GetCapabilities().sm66)
		return false;

	ID3D12Device* dev12 = bridge->GetDevice();
	auto* ctx11 = globals::d3d::context;
	if (!dev12 || !ctx11 || !globals::state)
		return false;

	if (!a_desc.normalRoughnessSRV || !a_desc.hiZSRV || !a_desc.radiancePyramidSRV ||
		!a_desc.outCascadeAtlasTex || !a_desc.outProbeDepthTex)
		return false;

	if (!dx12Resources || dx12Resources->interopFailed || !dx12Resources->EnsurePipeline(dev12, vrsTraceCompiled, vrsTraceFp16Compiled))
		return false;

	// Require this frame's R32_FLOAT depth copy written by PrepareRadiance.
	if (!dx12Resources->depthTex.IsValid() || dx12Resources->depthSyncedFrame != a_desc.cbData->FrameIndex)
		return false;

	winrt::com_ptr<ID3D11Texture2D> srcNormalTex;
	winrt::com_ptr<ID3D11Texture2D> srcHiZTex;
	winrt::com_ptr<ID3D11Texture2D> srcRadTex;
	D3D11_TEXTURE2D_DESC normalDesc{};
	D3D11_TEXTURE2D_DESC hiZDesc{};
	D3D11_TEXTURE2D_DESC radDesc{};
	DXGI_FORMAT normalSrvFmt = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT hiZSrvFmt = DXGI_FORMAT_UNKNOWN;
	DXGI_FORMAT radSrvFmt = DXGI_FORMAT_UNKNOWN;

	if (!ExtractTexture2DFromSRV(a_desc.normalRoughnessSRV, srcNormalTex, normalDesc, normalSrvFmt) ||
		!ExtractTexture2DFromSRV(a_desc.hiZSRV, srcHiZTex, hiZDesc, hiZSrvFmt) ||
		!ExtractTexture2DFromSRV(a_desc.radiancePyramidSRV, srcRadTex, radDesc, radSrvFmt)) {
		return false;
	}

	D3D11_TEXTURE2D_DESC outAtlasDesc{};
	D3D11_TEXTURE2D_DESC outProbeDesc{};
	a_desc.outCascadeAtlasTex->GetDesc(&outAtlasDesc);
	a_desc.outProbeDepthTex->GetDesc(&outProbeDesc);

	if (!dx12Resources->EnsureCbRing(dev12)) {
		dx12Resources->interopFailed = true;
		return false;
	}

	if (!dx12Resources->EnsureSharedTexture(dx12Resources->normalRoughnessTex, dx12Resources->normalKey, normalDesc, normalSrvFmt, D3D11_BIND_SHADER_RESOURCE, "RadianceCascadesGI::DX12NormalRoughness") ||
		!dx12Resources->EnsureSharedTexture(dx12Resources->hiZTex, dx12Resources->hiZKey, hiZDesc, hiZSrvFmt, D3D11_BIND_SHADER_RESOURCE, "RadianceCascadesGI::DX12HiZ") ||
		!dx12Resources->EnsureSharedTexture(dx12Resources->radiancePyramidTex, dx12Resources->radianceKey, radDesc, radSrvFmt, D3D11_BIND_SHADER_RESOURCE, "RadianceCascadesGI::DX12RadiancePyramid") ||
		!dx12Resources->EnsureSharedTexture(dx12Resources->outAtlasTex, dx12Resources->outAtlasKey, outAtlasDesc, outAtlasDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RadianceCascadesGI::DX12OutAtlas") ||
		!dx12Resources->EnsureSharedTexture(dx12Resources->outProbeDepthTex, dx12Resources->outProbeDepthKey, outProbeDesc, outProbeDesc.Format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "RadianceCascadesGI::DX12OutProbeDepth")) {
		logger::info("[RadianceCascadesGI] Shared D3D11/DX12 texture interop unavailable for active surface formats; using DX11 SM 5.0 compute path");
		dx12Resources->interopFailed = true;
		return false;
	}

	// Optionally share/copy Adaptive VRS's R8_UINT shading-rate mask for coarse higher-cascade step scaling.
	// If R8_UINT shared interop is unavailable on a driver, stay on DX12 at full 1x1 rate via vrsFallbackTex.
	bool vrsMaskReady = false;
	winrt::com_ptr<ID3D11Texture2D> srcVrsTex;
	if (dx12Resources->vrsTraceEnabled && a_desc.vrsMaskSRV && !dx12Resources->vrsInteropFailed) {
		D3D11_TEXTURE2D_DESC vrsDesc{};
		DXGI_FORMAT vrsSrvFmt = DXGI_FORMAT_UNKNOWN;
		if (ExtractTexture2DFromSRV(a_desc.vrsMaskSRV, srcVrsTex, vrsDesc, vrsSrvFmt)) {
			if (dx12Resources->EnsureSharedTexture(
					dx12Resources->vrsMaskTex,
					dx12Resources->vrsMaskKey,
					vrsDesc,
					vrsSrvFmt,
					D3D11_BIND_SHADER_RESOURCE,
					"RadianceCascadesGI::DX12AdaptiveVRSMask")) {
				vrsMaskReady = true;
			} else {
				logger::info("[RadianceCascadesGI] Shared D3D11/DX12 R8_UINT VRS mask unavailable; DX12 trace will run at full 1x1 rate");
				dx12Resources->vrsInteropFailed = true;
			}
		}
	}

	dx12Resources->PopulateDescriptors(dev12, vrsMaskReady);

	// Copy the remaining 3 D3D11 input textures into shared interop textures once per frame
	// (depthTex was already written directly by PrepareRadiance).
	if (dx12Resources->lastInputsSyncedFrame != a_desc.cbData->FrameIndex) {
		ctx11->CopyResource(dx12Resources->normalRoughnessTex.GetResource11(), srcNormalTex.get());
		ctx11->CopyResource(dx12Resources->hiZTex.GetResource11(), srcHiZTex.get());
		ctx11->CopyResource(dx12Resources->radiancePyramidTex.GetResource11(), srcRadTex.get());
		dx12Resources->lastInputsSyncedFrame = a_desc.cbData->FrameIndex;
	}
	if (vrsMaskReady && dx12Resources->lastVrsSyncedFrame != a_desc.cbData->FrameIndex) {
		ctx11->CopyResource(dx12Resources->vrsMaskTex.GetResource11(), srcVrsTex.get());
		dx12Resources->lastVrsSyncedFrame = a_desc.cbData->FrameIndex;
	}

	// Upload constant buffers (b1, b5, b12) into the next persistently-mapped ring slot.
	const uint32_t ringSlot = dx12Resources->cbRingIndex;
	dx12Resources->cbRingIndex = (dx12Resources->cbRingIndex + 1u) % DX12CascadeResources::kCbRingSlots;
	const uint64_t slotByteOffset = static_cast<uint64_t>(ringSlot) * dx12Resources->cbSlotStride;
	uint8_t* dst = dx12Resources->cbMapped + slotByteOffset;

	const SharedDataCB& sharedData = globals::state->GetSharedData();
	std::memcpy(dst + dx12Resources->cbOffsetB1, a_desc.cbData, sizeof(RadianceCascadesCB));
	std::memcpy(dst + dx12Resources->cbOffsetB5, &sharedData, sizeof(SharedDataCB));
	std::memcpy(dst + dx12Resources->cbOffsetB12, &globals::game::frameBufferCached.data, sizeof(globals::FrameBuffer));

	const D3D12_GPU_VIRTUAL_ADDRESS baseGpuAddr = dx12Resources->cbUploadRing->GetGPUVirtualAddress() + slotByteOffset;
	const uint32_t dispatchX = (a_desc.probeGridX * a_desc.angularRes + 7u) / 8u;
	const uint32_t dispatchY = (a_desc.probeGridY * a_desc.angularRes + 7u) / 8u;

	const bool ok = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			dx12Resources->depthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->normalRoughnessTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->hiZTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->radiancePyramidTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			if (vrsMaskReady)
				dx12Resources->vrsMaskTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->outAtlasTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			dx12Resources->outProbeDepthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			ID3D12DescriptorHeap* heaps[] = { dx12Resources->descriptorHeap.get() };
			a_cmdList->SetDescriptorHeaps(1u, heaps);
			a_cmdList->SetComputeRootSignature(dx12Resources->rootSignature.get());
			a_cmdList->SetPipelineState(dx12Resources->tracePSO.get());

			a_cmdList->SetComputeRootConstantBufferView(0u, baseGpuAddr + dx12Resources->cbOffsetB1);
			a_cmdList->SetComputeRootConstantBufferView(1u, baseGpuAddr + dx12Resources->cbOffsetB5);
			a_cmdList->SetComputeRootConstantBufferView(2u, baseGpuAddr + dx12Resources->cbOffsetB12);

			const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = dx12Resources->descriptorHeap->GetGPUDescriptorHandleForHeapStart();
			a_cmdList->SetComputeRootDescriptorTable(3u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, 0, dx12Resources->descriptorStride));
			a_cmdList->SetComputeRootDescriptorTable(4u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, DX12CascadeResources::kUavBaseSlot, dx12Resources->descriptorStride));

			a_cmdList->Dispatch(dispatchX, dispatchY, 1u);

			// Return all shared textures to COMMON before handing back to D3D11.
			dx12Resources->depthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Resources->normalRoughnessTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Resources->hiZTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Resources->radiancePyramidTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			if (vrsMaskReady)
				dx12Resources->vrsMaskTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Resources->outAtlasTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Resources->outProbeDepthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/false);

	if (!ok)
		return false;

	ctx11->CopyResource(a_desc.outCascadeAtlasTex, dx12Resources->outAtlasTex.GetResource11());
	ctx11->CopyResource(a_desc.outProbeDepthTex, dx12Resources->outProbeDepthTex.GetResource11());
	return true;
}

void RadianceCascadesGI::ClearInactiveOutputs()
{
	outputReady = false;
	queuedResetHistory = true;
	dx12ActiveThisFrame = false;
	worldProxyActiveThisFrame = false;
	worldProxyCountThisFrame = 0u;

	if (texAo[0])
		ReleaseWorkingTextures();
}

GIOutputs RadianceCascadesGI::GetGIOutputs() const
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

void RadianceCascadesGI::DrawRadianceCascades()
{
	outputReady = false;
	dx12ActiveThisFrame = false;

	auto* imageSpaceManager = globals::game::imageSpaceManager;
	if (imageSpaceManager) {
		if (auto* ssaoBlur = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH)
			ssaoBlur->enableSAO = settings.EnableVanillaSSAO;
	}

	const bool wantVrsTrace = globals::features::adaptiveVRS.loaded && DEV_FLAG("rcgi.vrsTrace");
	const bool wantVrsFp16 = !wantVrsTrace || globals::features::adaptiveVRS.settings.EnableFP16FastPath;
	if (vrsTraceCompiled != wantVrsTrace || vrsTraceFp16Compiled != wantVrsFp16)
		recompileFlag = true;
	if (recompileFlag)
		ClearShaderCache();

	if (!IsGIActive() || globals::state->IsFlatWorldMapOpen()) {
		queuedResetHistory = true;
		if (!settings.Enabled && texAo[0])
			ReleaseWorkingTextures();
		return;
	}

	auto* device = globals::d3d::device;
	auto* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	if (!device || !context || !renderer || !cascadeCB || !globals::state || !globals::state->sharedDataCB || !globals::state->featureDataCB)
		return;

	auto rts = renderer->GetRuntimeData().renderTargets;
	auto mainTarget = rts[globals::deferred->forwardRenderTargets[0]];
	if (!mainTarget.texture || !mainTarget.SRV)
		return;

	D3D11_TEXTURE2D_DESC mainDesc{};
	mainTarget.texture->GetDesc(&mainDesc);
	if (!EnsureWorkingTextures(mainDesc.Width, mainDesc.Height))
		return;

	// Build/refresh the shared dual-channel Hi-Z pyramid (closest depth in .g) for near-field cascades.
	const bool hiZReady = globals::hiZPyramid && globals::hiZPyramid->Build(device, context, true);
	ID3D11ShaderResourceView* hiZSRV = hiZReady ? globals::hiZPyramid->GetSRV() : nullptr;
	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	if (!depthSRV)
		return;

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI");

	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("RadianceCascadesGI");

	const uint32_t frame = globals::state->frameCount;
	bool resetHistory = queuedResetHistory.exchange(false);
	if (globals::state->ShouldResetHistory() || frame != lastDrawnFrame + 1u)
		resetHistory = true;
	lastDrawnFrame = frame;

	const float2 texRes{ static_cast<float>(fullWidth), static_cast<float>(fullHeight) };
	float2 dynRes = Util::ConvertToDynamic(texRes);
	dynRes.x = std::max(1.0f, std::floor(dynRes.x));
	dynRes.y = std::max(1.0f, std::floor(dynRes.y));
	const uint32_t activeW = static_cast<uint32_t>(dynRes.x);
	const uint32_t activeH = static_cast<uint32_t>(dynRes.y);

	const auto& skylighting = globals::features::skylighting;
	const auto& physSky = globals::features::physicalSky;
	const auto& dynamicCubemaps = globals::features::dynamicCubemaps;

	const bool skylightingReady = settings.UseSkylighting && skylighting.loaded && skylighting.texProbeArray && skylighting.texProbeCoverage && skylighting.texZenithOcclusion;
	const bool physSkyReady = physSky.loaded && physSky.IsRendering() && physSky.texSvLut;
	const bool dynCubeReady = dynamicCubemaps.loaded && dynamicCubemaps.envTexture && dynamicCubemaps.envReflectionsTexture;

	const WorldSceneProxyBindings worldProxy = QueryWorldSceneProxy();
	worldProxyActiveThisFrame = worldProxy.valid && (worldProxy.terrainHeightSRV || (worldProxy.proxyBoundsSRV && worldProxy.proxyPrimitiveCount > 0u));
	worldProxyCountThisFrame = worldProxyActiveThisFrame ? worldProxy.proxyPrimitiveCount : 0u;

	const uint32_t cascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	const uint32_t nearCascades = std::clamp(settings.NearFieldCascades, 1u, std::min(3u, cascadeCount));
	const uint32_t hizMips = hiZReady ? globals::hiZPyramid->GetMipCount() : 1u;

	RadianceCascadesCB cbData{};
	cbData.PrevViewProjUnjittered = globals::game::frameBufferCached.GetCameraPreviousViewProjUnjittered();
	cbData.TexDim = texRes;
	cbData.RcpTexDim = float2{ 1.0f / texRes.x, 1.0f / texRes.y };
	cbData.FrameDim = dynRes;
	cbData.RcpFrameDim = float2{ 1.0f / dynRes.x, 1.0f / dynRes.y };
	cbData.HiZTexDim = DirectX::XMUINT2{
		hiZReady ? globals::hiZPyramid->GetPaddedWidth() : 1u,
		hiZReady ? globals::hiZPyramid->GetPaddedHeight() : 1u
	};
	cbData.HiZMipCount = hiZReady ? (hizMips + 2u) : 1u;
	cbData.FrameIndex = frame;
	cbData.CascadeCount = cascadeCount;
	cbData.BaseProbeSpacing = settings.BaseProbeSpacing;
	cbData.BaseAngularRes = kBaseAngularRes;
	cbData.NearFieldCascades = nearCascades;
	cbData.RaySteps = settings.RaySteps;
	cbData.AtlasTexDim = float2{ static_cast<float>(allocatedAtlasWidth), static_cast<float>(allocatedAtlasHeight) };
	cbData.RcpAtlasTexDim = float2{ 1.0f / static_cast<float>(allocatedAtlasWidth), 1.0f / static_cast<float>(allocatedAtlasHeight) };
	cbData.BaseIntervalLength = settings.BaseIntervalLength;
	cbData.Thickness = settings.Thickness;
	cbData.NormalBias = settings.NormalBias;
	cbData.DepthFadeStart = settings.DepthFadeRange.x;
	cbData.DepthFadeEnd = std::max(settings.DepthFadeRange.y, settings.DepthFadeRange.x + 1.0f);
	cbData.GIStrength = settings.GIStrength;
	cbData.GISaturation = settings.GISaturation;
	cbData.AOPower = settings.AOPower;
	cbData.SpecularStrength = settings.SpecularStrength;
	cbData.SkyRadianceWeight = settings.SkyRadianceWeight;
	cbData.SkylightingWeight = settings.SkylightingWeight;
	cbData.WorldProxyWeight = settings.WorldProxyWeight;
	cbData.TemporalBlend = settings.TemporalBlend;
	cbData.BilateralDepthSigma = settings.BilateralDepthSigma;
	cbData.BilateralNormalPower = settings.BilateralNormalPower;
	cbData.InteriorFallbackWeight = settings.InteriorFallbackWeight;
	cbData.EnableSpecularGI = settings.EnableSpecularGI ? 1u : 0u;
	cbData.EnableSkylighting = skylightingReady ? 1u : 0u;
	cbData.EnablePhysicalSky = physSkyReady ? 1u : 0u;
	cbData.EnableDynamicCubemaps = dynCubeReady ? 1u : 0u;
	cbData.UseWorldSceneProxy = worldProxyActiveThisFrame ? 1u : 0u;
	cbData.WorldProxyPrimitiveCount = worldProxyCountThisFrame;
	cbData.ResetHistory = resetHistory ? 1u : 0u;
	cbData.ActiveBackendMode = 0u;
	cbData.TerrainOriginAndScale = worldProxy.terrainOriginAndScale;
	cbData.TerrainHeightMinMax = worldProxy.terrainHeightMinMax;
	cbData.DepthFadeScaleConst = 1.0f / (cbData.DepthFadeEnd - cbData.DepthFadeStart);
	cbData.EnableBilateralFilter = settings.EnableBilateralFilter ? 1u : 0u;

	auto normalRoughness = rts[NORMALROUGHNESS];
	auto motionVectors = rts[RE::RENDER_TARGET::kMOTION_VECTOR];
	if (!motionVectors.SRV)
		cbData.ResetHistory = 1u;

	auto* cbPtr = cascadeCB->CB();
	ID3D11Buffer* sharedBuffers[2] = {
		globals::state->sharedDataCB->CB(),
		globals::state->featureDataCB->CB()
	};
	auto* perFrameBuf = *globals::game::perFrame;
	std::array<ID3D11SamplerState*, 3> samplers = {
		pointClampSampler.get(),
		linearClampSampler.get(),
		skyWrapLinearSampler.get()
	};

	context->CSSetConstantBuffers(1, 1, &cbPtr);
	context->CSSetConstantBuffers(5, 2, sharedBuffers);
	context->CSSetConstantBuffers(12, 1, &perFrameBuf);
	context->CSSetSamplers(0, static_cast<UINT>(samplers.size()), samplers.data());

	auto resetViews = [&]() {
		ID3D11ShaderResourceView* nullSRVs[12] = {};
		ID3D11UnorderedAccessView* nullUAVs[6] = {};
		context->CSSetShaderResources(0, 12, nullSRVs);
		context->CSSetShaderResources(16, 3, nullSRVs);
		context->CSSetShaderResources(21, 2, nullSRVs);
		context->CSSetShaderResources(25, 4, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 6, nullUAVs, nullptr);
	};

	// Pass 1: Build half-res 5-mip sky-masked linear radiance pyramid from kMAIN
	// (and copy exact R32_FLOAT native depth for DX12 SM 6.6 interop when active).
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - PrepareRadiance");
		globals::profiler->BeginPass("RadianceCascadesGI::PrepareRadiance");

		const bool dx12DepthReady = PrepareDX12DepthInterop(fullWidth, fullHeight);
		cbData.ActiveBackendMode = dx12DepthReady ? 1u : 0u;
		cascadeCB->Update(cbData);
		resetViews();

		std::array<ID3D11ShaderResourceView*, 2> srvs = { mainTarget.SRV, depthSRV };
		std::array<ID3D11UnorderedAccessView*, kRadiancePyramidMips + 1u> uavs{};
		for (uint32_t i = 0u; i < kRadiancePyramidMips; ++i)
			uavs[i] = uavRadiancePyramid[i].get();
		uavs[kRadiancePyramidMips] = dx12DepthReady ? dx12Resources->depthTex.GetUAV() : nullptr;

		context->CSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
		context->CSSetShader(prepareRadianceCS.get(), nullptr, 0);

		const uint32_t halfW = (activeW + 1u) / 2u;
		const uint32_t halfH = (activeH + 1u) / 2u;
		context->Dispatch((halfW + 15u) / 16u, (halfH + 15u) / 16u, 1u);

		resetViews();
		if (dx12DepthReady && dx12Resources)
			dx12Resources->depthSyncedFrame = frame;
		cbData.ActiveBackendMode = 0u;
		globals::profiler->EndPass();
	}

	// Pass 2 & 3: Trace cascades far-to-near (C-1 -> 0) and merge into interval-preserving merged atlas.
	uint32_t mergedReadIdx = 0u;
	uint32_t mergedWriteIdx = 1u;
	uint32_t depthReadIdx = 0u;
	uint32_t depthWriteIdx = 1u;

	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - Trace & Merge Cascades");
		globals::profiler->BeginPass("RadianceCascadesGI::TraceAndMerge");

		const uint32_t inspectedCascade = static_cast<uint32_t>(std::clamp(debugCascadeIndex, 0, static_cast<int>(cascadeCount) - 1));
		ID3D11ShaderResourceView* vrsMaskSRV = vrsTraceCompiled ? globals::features::adaptiveVRS.GetShadingRateSRV() : nullptr;

		for (int c = static_cast<int>(cascadeCount) - 1; c >= 0; --c) {
			const uint32_t cascadeIdx = static_cast<uint32_t>(c);
			const CascadeDims currDims = ComputeCascadeDims(cascadeIdx, activeW, activeH);
			const CascadeDims nextDims = (cascadeIdx + 1u < cascadeCount) ?
			                                 ComputeCascadeDims(cascadeIdx + 1u, activeW, activeH) :
			                                 currDims;

			cbData.CascadeIndex = cascadeIdx;
			cbData.ProbeGridDim = DirectX::XMUINT2{ currDims.probeW, currDims.probeH };
			cbData.NextProbeGridDim = DirectX::XMUINT2{ nextDims.probeW, nextDims.probeH };
			cbData.AngularRes = currDims.angularRes;
			cbData.NextAngularRes = nextDims.angularRes;
			cascadeCB->Update(cbData);

			const bool isOutermost = (cascadeIdx == cascadeCount - 1u);
			Texture2D* traceOutputTex = isOutermost ? texCascadeMerged[mergedWriteIdx].get() : texCascadeTrace.get();

			// Try optional DX12 SM 6.6+ compute acceleration hook first; fall back seamlessly to DX11 SM 5.0.
			DX12TraceDispatchDesc dx12Desc{
				.cascadeIndex = cascadeIdx,
				.probeGridX = currDims.probeW,
				.probeGridY = currDims.probeH,
				.angularRes = currDims.angularRes,
				.cbData = &cbData,
				.constantBuffer = cbPtr,
				.depthSRV = depthSRV,
				.normalRoughnessSRV = normalRoughness.SRV,
				.hiZSRV = hiZSRV,
				.radiancePyramidSRV = texRadiancePyramid->srv.get(),
				.vrsMaskSRV = vrsMaskSRV,
				.outCascadeAtlasTex = traceOutputTex->resource.get(),
				.outProbeDepthTex = texProbeDepth[depthWriteIdx]->resource.get()
			};

			if (settings.PreferDX12Compute && TryExecuteDX12CascadeTrace(dx12Desc)) {
				dx12ActiveThisFrame = true;
			} else {
				resetViews();

				std::array<ID3D11ShaderResourceView*, 9> traceSRVs = {
					depthSRV,                                                          // t0 DepthTexture
					normalRoughness.SRV,                                               // t1 NormalRoughnessTexture
					hiZSRV,                                                            // t2 HiZPyramidTexture
					texRadiancePyramid->srv.get(),                                     // t3 RadiancePyramidTexture
					nullptr,                                                           // t4 reserved
					nullptr,                                                           // t5 reserved
					nullptr,                                                           // t6 reserved
					nullptr,                                                           // t7 reserved
					skylightingReady ? skylighting.texProbeArray->srv.get() : nullptr  // t8 SkylightingProbeArray
				};
				std::array<ID3D11ShaderResourceView*, 3> skySRVs = {
					physSkyReady ? physSky.texSvLut->srv.get() : nullptr,                       // t16 PhysSkySvLut
					dynCubeReady ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr,  // t17 EnvReflectionsTexture
					dynCubeReady ? dynamicCubemaps.envTexture->srv.get() : nullptr              // t18 EnvTexture
				};
				std::array<ID3D11ShaderResourceView*, 2> skyCoverageSRVs = {
					skylightingReady ? skylighting.texProbeCoverage->srv.get() : nullptr,   // t21 SkylightingProbeCoverage
					skylightingReady ? skylighting.texZenithOcclusion->srv.get() : nullptr  // t22 SkylightingZenithDepth
				};
				std::array<ID3D11ShaderResourceView*, 3> proxySRVs = {
					worldProxyActiveThisFrame ? worldProxy.terrainHeightSRV : nullptr,  // t25 WorldTerrainHeight
					worldProxyActiveThisFrame ? worldProxy.terrainAlbedoSRV : nullptr,  // t26 WorldTerrainAlbedo
					worldProxyActiveThisFrame ? worldProxy.proxyBoundsSRV : nullptr     // t27 WorldProxyPrimitives
				};

				std::array<ID3D11UnorderedAccessView*, 2> traceUAVs = {
					traceOutputTex->uav.get(),
					texProbeDepth[depthWriteIdx]->uav.get()
				};

				context->CSSetShaderResources(0, static_cast<UINT>(traceSRVs.size()), traceSRVs.data());
				context->CSSetShaderResources(16, static_cast<UINT>(skySRVs.size()), skySRVs.data());
				context->CSSetShaderResources(21, static_cast<UINT>(skyCoverageSRVs.size()), skyCoverageSRVs.data());
				context->CSSetShaderResources(25, static_cast<UINT>(proxySRVs.size()), proxySRVs.data());
				// t28 ShadingRateMask: an unbound mask reads 0 (kRate1x1), so tracing stays full rate without it.
				context->CSSetShaderResources(28, 1, &vrsMaskSRV);
				context->CSSetUnorderedAccessViews(0, static_cast<UINT>(traceUAVs.size()), traceUAVs.data(), nullptr);
				context->CSSetShader(traceCascadeCS.get(), nullptr, 0);

				context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				resetViews();
			}

			// Merge cascade c (texCascadeTrace) with already-merged cascade c+1 (texCascadeMerged[mergedReadIdx])
			if (!isOutermost) {
				std::array<ID3D11ShaderResourceView*, 4> mergeSRVs = {
					texCascadeTrace->srv.get(),
					texCascadeMerged[mergedReadIdx]->srv.get(),
					texProbeDepth[depthWriteIdx]->srv.get(),
					texProbeDepth[depthReadIdx]->srv.get()
				};
				ID3D11UnorderedAccessView* mergeUAV = texCascadeMerged[mergedWriteIdx]->uav.get();

				context->CSSetShaderResources(0, static_cast<UINT>(mergeSRVs.size()), mergeSRVs.data());
				context->CSSetUnorderedAccessViews(0, 1, &mergeUAV, nullptr);
				context->CSSetShader(mergeCascadeCS.get(), nullptr, 0);

				context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				resetViews();
			}

			if (cascadeIdx == inspectedCascade && texDebugCascade) {
				context->CopyResource(texDebugCascade->resource.get(), texCascadeMerged[mergedWriteIdx]->resource.get());
			}

			std::swap(mergedReadIdx, mergedWriteIdx);
			std::swap(depthReadIdx, depthWriteIdx);
		}

		finalMergedIdx = mergedReadIdx;
		globals::profiler->EndPass();
	}

	// Pass 4: Integrate Cascade 0 probes into single-frame L1 SH Y, CoCg, Directional AO, and Glossy Specular.
	const uint32_t prevHistIdx = historyIdx;
	const uint32_t currHistIdx = historyIdx ^ 1u;
	const bool runPostPass = settings.EnableBilateralFilter || (settings.TemporalBlend > 1e-3f);
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - ResolveGI");
		globals::profiler->BeginPass("RadianceCascadesGI::ResolveGI");

		const CascadeDims c0Dims = ComputeCascadeDims(0u, activeW, activeH);
		cbData.CascadeIndex = 0u;
		cbData.ProbeGridDim = DirectX::XMUINT2{ c0Dims.probeW, c0Dims.probeH };
		cbData.AngularRes = c0Dims.angularRes;
		cbData.ActiveBackendMode = dx12ActiveThisFrame ? 1u : 0u;
		cascadeCB->Update(cbData);

		resetViews();
		std::array<ID3D11ShaderResourceView*, 4> resolveSRVs = {
			texCascadeMerged[finalMergedIdx]->srv.get(),  // t0 Cascade0Merged
			texProbeDepth[depthReadIdx]->srv.get(),       // t1 Cascade0ProbeDepth (Standard-Z depth)
			depthSRV,                                     // t2 DepthTexture
			normalRoughness.SRV                           // t3 NormalRoughnessTexture
		};
		std::array<ID3D11UnorderedAccessView*, 5> resolveUAVs = {
			runPostPass ? texAoFiltered->uav.get() : texAo[currHistIdx]->uav.get(),
			runPostPass ? texIlYFiltered->uav.get() : texIlY[currHistIdx]->uav.get(),
			runPostPass ? texIlCoCgFiltered->uav.get() : texIlCoCg[currHistIdx]->uav.get(),
			runPostPass ? texSpecularFiltered->uav.get() : texSpecular[currHistIdx]->uav.get(),
			texPrevDepth[currHistIdx]->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(resolveSRVs.size()), resolveSRVs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(resolveUAVs.size()), resolveUAVs.data(), nullptr);
		context->CSSetShader(resolveGICS.get(), nullptr, 0);

		context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);
		resetViews();

		globals::profiler->EndPass();
	}

	// Pass 5: Edge-preserving 3x3 joint bilateral filter + motion-reprojected variance-clamped temporal stabilization.
	if (runPostPass) {
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - BilateralFilter");
		globals::profiler->BeginPass("RadianceCascadesGI::BilateralFilter");

		resetViews();
		std::array<ID3D11ShaderResourceView*, 12> filterSRVs = {
			depthSRV,                             // t0 DepthTexture
			normalRoughness.SRV,                  // t1 NormalRoughnessTexture
			texAoFiltered->srv.get(),             // t2 SrcAoTexture
			texIlYFiltered->srv.get(),            // t3 SrcIlYTexture
			texIlCoCgFiltered->srv.get(),         // t4 SrcIlCoCgTexture
			texSpecularFiltered->srv.get(),       // t5 SrcSpecularTexture
			motionVectors.SRV,                    // t6 MotionVectorTexture
			texAo[prevHistIdx]->srv.get(),        // t7 PrevAoTexture
			texIlY[prevHistIdx]->srv.get(),       // t8 PrevIlYTexture
			texIlCoCg[prevHistIdx]->srv.get(),    // t9 PrevIlCoCgTexture
			texSpecular[prevHistIdx]->srv.get(),  // t10 PrevSpecularTexture
			texPrevDepth[prevHistIdx]->srv.get()  // t11 PrevDepthTexture
		};
		std::array<ID3D11UnorderedAccessView*, 4> filterUAVs = {
			texAo[currHistIdx]->uav.get(),
			texIlY[currHistIdx]->uav.get(),
			texIlCoCg[currHistIdx]->uav.get(),
			texSpecular[currHistIdx]->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(filterSRVs.size()), filterSRVs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(filterUAVs.size()), filterUAVs.data(), nullptr);
		context->CSSetShader(bilateralFilterCS.get(), nullptr, 0);

		context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);
		resetViews();

		globals::profiler->EndPass();
	}

	historyIdx = currHistIdx;

	// Cleanup compute pipeline state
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
