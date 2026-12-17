#include "RadianceCascadesGI.h"
#include "FrameTrace.h"
#include "RadianceCascadesProxyGrid.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>

#include "../DX12/DX12Bridge.h"
#include "../DX12/DX12ShaderCache.h"
#include "../DX12/DX12SharedResource.h"
#include "../I18n/I18n.h"
#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "Features/RemoteControl/DevFlags.h"
#include "GIBackendSelection.h"
#include "HiZPyramid.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "NeuralRadianceCache.h"
#include "PhysicalSky.h"
#include "RayTracedGI.h"
#include "ScreenSpaceGI.h"
#include "Skylighting.h"
#include "State.h"
#include "StreamLOD.h"
#include "Util.h"
#include "Utils/DebugSection.h"
#include "Utils/WeatherContext.h"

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
	EnableInteriorCache,
	InteriorCacheWeight,
	EnableNRCFallback,
	NRCFallbackStrength,
	GIStrength,
	GISaturation,
	MultiBounce,
	AOPower,
	SpecularStrength,
	EnableBilateralFilter,
	BilateralDepthSigma,
	BilateralNormalPower,
	TemporalBlend)

namespace
{
	// EnablePhysicalSky bits mirror Common.hlsli. A working sky-view LUT and
	// physical directional illuminance are independent lighting inputs.
	constexpr uint32_t kPhysicalSkyLutBit = 1u;
	constexpr uint32_t kPhysicalSkyDirLightBit = 2u;

	auto MakeCascadeTexture(const D3D11_TEXTURE2D_DESC& a_desc, const char* a_name)
	{
		auto tex = eastl::make_unique<Texture2D>(a_desc, a_name);
		tex->CreateSRV({ .Format = a_desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
		tex->CreateUAV({ .Format = a_desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
		return tex;
	}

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
	static constexpr uint32_t kSrvCount = 4u;  // t0..t3
	static constexpr uint32_t kUavCount = 2u;  // u0..u1
	static constexpr uint32_t kUavBaseSlot = kSrvCount;
	static constexpr uint32_t kDescriptorCount = kSrvCount + kUavCount;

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
	DX12SharedTexture outAtlasTex;
	DX12SharedTexture outProbeDepthTex;

	TextureKey depthKey{};
	TextureKey normalKey{};
	TextureKey hiZKey{};
	TextureKey radianceKey{};
	TextureKey outAtlasKey{};
	TextureKey outProbeDepthKey{};

	uint32_t depthSyncedFrame = UINT32_MAX;
	uint32_t lastInputsSyncedFrame = UINT32_MAX;
	bool pipelineAttempted = false;
	bool pipelineReady = false;
	bool interopFailed = false;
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
		outAtlasTex.Reset();
		outProbeDepthTex.Reset();

		depthKey = {};
		normalKey = {};
		hiZKey = {};
		radianceKey = {};
		outAtlasKey = {};
		outProbeDepthKey = {};

		descriptorHeap = nullptr;
		tracePSO = nullptr;
		rootSignature = nullptr;
		descriptorStride = 0u;
		depthSyncedFrame = UINT32_MAX;
		lastInputsSyncedFrame = UINT32_MAX;
		pipelineAttempted = false;
		pipelineReady = false;
		interopFailed = false;
		descriptorsDirty = true;
	}

	bool EnsurePipeline(ID3D12Device* a_device)
	{
		if (pipelineAttempted)
			return pipelineReady;
		pipelineAttempted = true;

		if (!a_device)
			return false;

		// Build root signature matching RadianceCascadeTrace_SM66.cs.hlsl (b1/b5/b12, t0..t3, u0..u1, s0..s1).
		CD3DX12_DESCRIPTOR_RANGE1 srvRangeNear(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, kSrvCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
		CD3DX12_DESCRIPTOR_RANGE1 uavRangeOut(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, kUavCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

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

		pipelineReady = true;
		descriptorsDirty = true;
		logger::info("[RadianceCascadesGI] DX12 SM 6.6 wave-ops near-field trace pipeline ready (cache={})",
			dxilBlob.fromDiskCache ? "disk" : "compiled");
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
		return true;
	}

	void PopulateDescriptors(ID3D12Device* a_device)
	{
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
	queuedResetHistory = true;
	outputReady = false;
}

std::span<Feature* const> RadianceCascadesGI::GetEmbeddedFeatures() const
{
	using namespace globals::features;
	static constexpr std::array<Feature*, 3> children{ &screenSpaceGI, &rayTracedGI, &neuralRadianceCache };
	return children;
}

namespace
{
	using GI::Backend;

	const char* BackendLabel(Backend backend)
	{
		switch (backend) {
		case Backend::ScreenSpace:
			return T("feature.global_illumination.screen_space", "Screen-Space GI");
		case Backend::RadianceCascades:
			return T(TKEY("name"), "Radiance Cascades GI");
		case Backend::RayTraced:
			return T("feature.ray_traced_gi.name", "Ray Traced GI");
		default:
			return T("feature.global_illumination.off", "Off");
		}
	}

	Backend DrawBackendSelector()
	{
		using namespace globals::features;
		auto selected = GI::GetSelection().Preferred();
		if (ImGui::BeginCombo(T("feature.global_illumination.backend", "GI Backend"), BackendLabel(selected))) {
			for (const auto option : { Backend::Off, Backend::ScreenSpace, Backend::RadianceCascades, Backend::RayTraced }) {
				if ((option == Backend::ScreenSpace && !screenSpaceGI.loaded) ||
					(option == Backend::RayTraced && !rayTracedGI.loaded))
					continue;
				if (Util::Selectable(BackendLabel(option), option == selected)) {
					GI::SelectBackend(option);
					selected = option;
				}
			}
			ImGui::EndCombo();
		}

		const auto* active = GetActiveGIBackend();
		const auto& palette = globals::menu->GetTheme().StatusPalette;
		if (active) {
			const bool dx12 = active == &rayTracedGI ? rayTracedGI.IsDXRActive() :
			                                           active == &radianceCascadesGI && radianceCascadesGI.IsDX12ComputeActive();
			const auto backend = active == &rayTracedGI        ? Backend::RayTraced :
			                     active == &radianceCascadesGI ? Backend::RadianceCascades :
			                                                     Backend::ScreenSpace;
			Util::Badge(BackendLabel(backend), palette.SuccessColor);
			ImGui::SameLine();
			ImGui::TextUnformatted(dx12 ? T("feature.global_illumination.dx12", "DX12") : T("feature.global_illumination.dx11", "DX11"));
		} else {
			Util::Badge(selected == Backend::Off ? BackendLabel(Backend::Off) : T("feature.global_illumination.inactive", "Inactive"), palette.Disable);
		}

		// Keep startup controls accessible even for a pack that disables a
		// secondary feature at boot. Only loaded backends can be selected live.
		if (ImGui::TreeNode(T("feature.global_illumination.startup", "Load at startup"))) {
			ImGui::TextWrapped("%s", T("feature.global_illumination.restart", "Changes here take effect after restarting the game."));
			for (Feature* feature : radianceCascadesGI.GetEmbeddedFeatures()) {
				if (!feature->installed)
					continue;
				bool load = !globals::state->IsFeatureDisabled(feature->GetShortName());
				if (ImGui::Checkbox(feature->GetDisplayName().c_str(), &load))
					feature->ToggleAtBootSetting();
			}
			ImGui::TreePop();
		}

		const auto effective = GI::GetSelection().Resolve(REL::Module::IsVR(), screenSpaceGI.loaded);
		if (effective != selected)
			Util::Text::WrappedInfo("%s", T("feature.global_illumination.vr", "Radiance Cascades uses one camera. VR falls back to Screen-Space GI when available."));
		return effective;
	}
}

void RadianceCascadesGI::DrawSettings()
{
	static bool showAdvanced = false;
	// Scene Manager replicates each backend independently, using its original
	// serialized addresses. Only the live menu hosts the other features.
	const bool replica = SceneWidgetInterceptor::IsArmed();
	const auto selected = replica ? Backend::RadianceCascades : DrawBackendSelector();
	if (selected == Backend::Off)
		return;
	if (selected == Backend::ScreenSpace) {
		FeatureListRenderer::DrawFeatureControls(&globals::features::screenSpaceGI, true, false);
		return;
	}

	auto& cache = globals::features::neuralRadianceCache;
	if (replica || ImGui::CollapsingHeader(T("feature.global_illumination.cache", "Online Multi-Bounce Cache (NRC)"))) {
		if (!replica)
			ImGui::TextWrapped("%s", T("feature.global_illumination.cost", "Training and inference add GPU work every frame while in use. Start at half resolution. Higher sample counts and full resolution cost more."));
		if (selected == Backend::RadianceCascades) {
			ImGui::Checkbox(T(TKEY("enable_nrc_fallback"), "Use NRC for missing indirect light"), &settings.EnableNRCFallback);
			Util::HoverTip(T(TKEY("nrc_fallback_tip"), "Fills gaps in the cascades with learned diffuse light, especially in enclosed rooms. Turn this off to stop training unless the cache preview is open."));
			auto guard = Util::DisableGuard(!replica && (!settings.EnableNRCFallback || !cache.IsActive()));
			ImGui::SliderFloat(T(TKEY("nrc_fallback_strength"), "NRC Fallback Strength"), &settings.NRCFallbackStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		}
		if (!replica) {
			if (cache.loaded)
				FeatureListRenderer::DrawFeatureControls(&cache, true, false);
			else
				Util::Text::WrappedWarning("%s", T("feature.global_illumination.cache_unavailable", "The cache is unavailable. Check its installation and Load at startup setting."));
		}
	}
	if (selected == Backend::RayTraced) {
		FeatureListRenderer::DrawFeatureControls(&globals::features::rayTracedGI, true, false);
		return;
	}

	if (!pendingShaders.Pending() && !ShadersOK())
		Util::Text::Error("%s", T(TKEY("shader_compile_error"), "Compute shaders failed to compile!"));

	ImGui::SeparatorText(T(TKEY("toggles"), "Toggles"));

	ImGui::Checkbox(T(TKEY("show_advanced"), "Show Advanced Options"), &showAdvanced);

	if (ImGui::BeginTable("##RCGIToggles", replica ? 4 : 3)) {
		if (replica) {
			ImGui::TableNextColumn();
			if (ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled)) {
				queuedResetHistory = true;
				outputReady = false;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable 3D Hybrid Radiance Cascades GI. Automatically pauses Screen Space GI when active."));
			}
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

	ImGui::SeparatorText(T(TKEY("quality_performance"), "Quality / Performance"));

	{
		auto qualityGuard = Util::DisableGuard(!settings.Enabled);

		if (!SceneWidgetInterceptor::IsArmed() && ImGui::BeginTable("##RCGIPresets", 4)) {
			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_performance"), "Performance"), { -1, 0 })) {
				// 8 px probes give the same ray count per cascade as a half-resolution probe grid.
				settings.CascadeCount = 4u;
				settings.BaseProbeSpacing = 8u;
				settings.NearFieldCascades = 2u;
				settings.RaySteps = 6u;
				settings.EnableSpecularGI = false;
				settings.EnableBilateralFilter = true;
				settings.TemporalBlend = 0.9f;
				queuedResetHistory = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("preset_performance_diffuse_tooltip"), "4 cascades, 8 px probe spacing, 6 steps per cascade, and diffuse GI only."));
			}

			ImGui::TableNextColumn();
			if (Util::Button(T(TKEY("preset_balanced"), "Balanced"), { -1, 0 })) {
				settings.CascadeCount = 5u;
				settings.BaseProbeSpacing = 4u;
				settings.NearFieldCascades = 3u;
				settings.RaySteps = 12u;
				settings.EnableSpecularGI = true;
				settings.EnableBilateralFilter = true;
				settings.TemporalBlend = 0.9f;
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
				settings.TemporalBlend = 0.9f;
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
				settings.TemporalBlend = 0.9f;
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
			ImGui::Text("%s", T(TKEY("use_skylighting_sky_tooltip"), "Uses Skylighting's sky-visibility volume to decide how much sky light reaches GI rays that leave the screen, so overhangs and buildings off screen block the sky. It does not darken AO, since Skylighting already shades the ambient light."));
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

		ImGui::Checkbox(T(TKEY("enable_interior_cache"), "Remember Interior Lighting"), &settings.EnableInteriorCache);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_interior_cache_tooltip"), "Use recently visible surfaces for indirect light when a ray leaves the screen indoors. Reserves 4 MiB for the room and fades samples over 1.8 seconds."));
		}
		if (showAdvanced) {
			{
				auto cacheGuard = Util::DisableGuard(!settings.EnableInteriorCache);
				Util::PercentageSlider(T(TKEY("interior_cache_weight"), "Remembered Light Weight"), &settings.InteriorCacheWeight);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("interior_cache_weight_tooltip"), "How much remembered light can replace the environment on an off-screen miss. Reduce this if bright objects leave a glow after moving."));
				}
			}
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
		ImGui::SliderFloat(T(TKEY("multi_bounce"), "Extra Bounces"), &settings.MultiBounce, 0.0f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("multi_bounce_tooltip"), "Feeds part of last frame's indirect light back in as a light source, so light keeps bouncing between surfaces. 0 = single bounce."));
		}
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

		ImGui::SliderFloat(T(TKEY("temporal_blend"), "Temporal Stabilization"), &settings.TemporalBlend, 0.0f, 0.95f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("temporal_accumulation_tooltip"), "Accumulates up to 1 / (1 - value) frames of reprojected, variance-clamped history to average out the per-frame ray jitter. History restarts where surfaces are newly revealed (0 = single-frame only)."));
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

	const auto* active = GetActiveGIBackend();
	if (!active) {
		Util::DebugSection section;
		if (section)
			section.Hint(T("feature.global_illumination.no_debug", "No GI backend is active."));
		return;
	}
	auto& cache = globals::features::neuralRadianceCache;
	if (active == &globals::features::screenSpaceGI) {
		FeatureListRenderer::DrawFeatureControls(&globals::features::screenSpaceGI, false, true);
		return;
	}
	if (cache.IsActive())
		FeatureListRenderer::DrawFeatureControls(&cache, false, true);
	if (active == &globals::features::rayTracedGI) {
		FeatureListRenderer::DrawFeatureControls(&globals::features::rayTracedGI, false, true);
		return;
	}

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
	if (settings.EnableInteriorCache) {
		if (!captureInteriorCS || !interiorEnvironmentCS || !mergeInteriorCS || interiorAllocationFailed)
			ImGui::TextUnformatted(T(TKEY("debug_interior_fallback"), "Interior cache unavailable. Using the environment fallback."));
		else if (interiorCacheActiveThisFrame)
			ImGui::Text(T(TKEY("debug_interior_active"), "Interior cache active, %u spatial cascades"), settings.NearFieldCascades);
		else
			ImGui::TextUnformatted(T(TKEY("debug_interior_idle"), "Interior cache inactive"));
	}
	if (gridActiveThisFrame)
		ImGui::Text(T(TKEY("debug_proxy_tiles"), "%u of %u proxy tiles exceed the %u-object limit"),
			gridOverflowTiles, RCGI::ProxyGrid::kTiles, RCGI::ProxyGrid::kCapacity);

	// Runtime comparisons are deliberately separate from saved or weather-driven settings.
	bool directMerge = DEV_FLAG("rcgi.directMerge");
	if (ImGui::Checkbox(T(TKEY("debug_direct_merge"), "Compare with direct 16-tap merge"), &directMerge))
		DevFlags::Set("rcgi.directMerge", directMerge);
	bool directOrigins = DEV_FLAG("rcgi.directOrigins");
	if (ImGui::Checkbox(T(TKEY("debug_direct_origins"), "Reconstruct the probe position for every ray"), &directOrigins))
		DevFlags::Set("rcgi.directOrigins", directOrigins);
	bool directProxies = DEV_FLAG("rcgi.directProxies");
	if (ImGui::Checkbox(T(TKEY("debug_direct_proxies"), "Compare with first 48 proxies"), &directProxies))
		DevFlags::Set("rcgi.directProxies", directProxies);
	if (outputReady && !useReducedMerge && !directMerge)
		ImGui::TextUnformatted(T(TKEY("debug_merge_fallback"), "Reduced merge unavailable. Using the direct merge."));

	static float debugRescale = 0.3f;
	ImGui::SliderFloat(T(TKEY("view_resize"), "View Resize"), &debugRescale, 0.05f, 1.0f, "%.2f");

	if (ImGui::TreeNode(T(TKEY("debug_merged_view"), "Inspect merged cascade"))) {
		debugViewDrawnFrame.store(globals::state->frameCount, std::memory_order_relaxed);
		const int maxCascade = std::max(0, static_cast<int>(interiorCacheActiveThisFrame ? settings.NearFieldCascades : settings.CascadeCount) - 1);
		debugCascadeIndex = std::clamp(debugCascadeIndex, 0, maxCascade);
		ImGui::SliderInt(T(TKEY("debug_inspect_cascade"), "Inspect Cascade Level"), &debugCascadeIndex, 0, maxCascade, "%d", ImGuiSliderFlags_AlwaysClamp);
		if (texDebugCascade && texDebugCascade->srv)
			ImGui::Image(texDebugCascade->srv.get(), { allocatedAtlasWidth * debugRescale, allocatedAtlasHeight * debugRescale });
		ImGui::TreePop();
	}

	BUFFER_VIEWER_NODE(texRadiancePyramid, debugRescale)
	BUFFER_VIEWER_NODE(texCascadeTrace, debugRescale)
	BUFFER_VIEWER_NODE(texCascadeMerged, debugRescale)
	BUFFER_VIEWER_NODE(texProbeDepth[0], debugRescale)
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
	ClampFloatSetting(settings.InteriorCacheWeight, 0.0f, 1.0f, defaults.InteriorCacheWeight);
	ClampFloatSetting(settings.InteriorFallbackWeight, 0.0f, 1.5f, defaults.InteriorFallbackWeight);
	ClampFloatSetting(settings.NRCFallbackStrength, 0.0f, 1.0f, defaults.NRCFallbackStrength);
	ClampFloatSetting(settings.GIStrength, 0.0f, 4.0f, defaults.GIStrength);
	ClampFloatSetting(settings.GISaturation, 0.0f, 2.0f, defaults.GISaturation);
	ClampFloatSetting(settings.AOPower, 0.0f, 4.0f, defaults.AOPower);
	ClampFloatSetting(settings.SpecularStrength, 0.0f, 2.0f, defaults.SpecularStrength);
	ClampFloatSetting(settings.BilateralDepthSigma, 1.0f, 40.0f, defaults.BilateralDepthSigma);
	ClampFloatSetting(settings.BilateralNormalPower, 1.0f, 64.0f, defaults.BilateralNormalPower);
	ClampFloatSetting(settings.TemporalBlend, 0.0f, 0.95f, defaults.TemporalBlend);
	ClampFloatSetting(settings.MultiBounce, 0.0f, 1.0f, defaults.MultiBounce);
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

	const bool reduce = (pendingShaders.Pending() || (standard.reduce && standard.mergeReduced)) && !DEV_FLAG("rcgi.directMerge");
	if (texCascadeTrace && texCascadeMerged && texCascadeAux &&
		texProbeDepth[0] && texProbeDepth[1] && useReducedMerge == reduce &&
		allocatedAtlasWidth == reqAtlasW && allocatedAtlasHeight == reqAtlasH &&
		allocatedProbeWidth == c0Dims.probeW && allocatedProbeHeight == c0Dims.probeH) {
		return true;
	}

	visibility = {};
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
		auto newTrace = MakeCascadeTexture(atlasDesc, "RadianceCascadesGI::CascadeTrace");
		auto newMerged = MakeCascadeTexture(atlasDesc, "RadianceCascadesGI::CascadeMerged");

		auto auxDesc = atlasDesc;
		if (reduce) {
			auxDesc.Width /= 2u;
			auxDesc.Height /= 2u;
		}
		auto newAux = MakeCascadeTexture(auxDesc, "RadianceCascadesGI::CascadeAux");

		D3D11_TEXTURE2D_DESC probeDesc = atlasDesc;
		probeDesc.Width = c0Dims.probeW;
		probeDesc.Height = c0Dims.probeH;
		probeDesc.Format = DXGI_FORMAT_R32_FLOAT;
		auto newProbeDepth0 = MakeCascadeTexture(probeDesc, "RadianceCascadesGI::ProbeDepth[0]");
		auto newProbeDepth1 = MakeCascadeTexture(probeDesc, "RadianceCascadesGI::ProbeDepth[1]");

		// One full precision position and a validity flag per probe. All levels
		// reuse the same storage, with no history across frames or cascades.
		eastl::unique_ptr<Texture2D> newOrigins;
		try {
			probeDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			newOrigins = MakeCascadeTexture(probeDesc, "RadianceCascadesGI::ProbeOrigins");
		} catch (...) {
			logger::warn("[RadianceCascadesGI] Probe position buffer unavailable, using per-ray reconstruction");
		}

		texCascadeTrace = std::move(newTrace);
		texCascadeMerged = std::move(newMerged);
		texCascadeAux = std::move(newAux);
		texDebugCascade = nullptr;
		debugAllocationFailed = false;
		loggedPath = false;
		useReducedMerge = reduce;
		queuedResetHistory = true;
		texProbeDepth[0] = std::move(newProbeDepth0);
		texProbeDepth[1] = std::move(newProbeDepth1);
		texProbeOrigins = std::move(newOrigins);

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

bool RadianceCascadesGI::EnsureVisibilityAtlases()
{
	if (!separateAoRequested) {
		QueueCascadeShaders(separateAo);
		separateAoRequested = true;
	}
	const bool mergeReady = useReducedMerge ? (separateAo.reduce && separateAo.mergeReduced) : bool(separateAo.merge);
	if (!mergeReady || !separateAo.trace || !(settings.EnableSpecularGI ? separateAo.resolveGI : separateAo.resolveDiffuse)) {
		visibility = {};
		return false;
	}
	if (visibility.allocationFailed)
		return false;
	if (visibility.trace)
		return true;

	try {
		// Match the padded transport extent for ResolveGI's normalized UVs.
		// The payload is W*H bytes each for trace and merged, plus W*H/4
		// for reduction or W*H for direct ping-pong.
		auto full = texCascadeTrace->desc;
		auto aux = texCascadeAux->desc;
		full.Format = aux.Format = DXGI_FORMAT_R8_UNORM;
		visibility.trace = MakeCascadeTexture(full, "RadianceCascadesGI::CascadeTraceAo");
		visibility.merged = MakeCascadeTexture(full, "RadianceCascadesGI::CascadeMergedAo");
		visibility.aux = MakeCascadeTexture(aux, "RadianceCascadesGI::CascadeAuxAo");
		return true;
	} catch (...) {
		visibility = {};
		visibility.allocationFailed = true;
		logger::warn("[RadianceCascadesGI] Could not allocate screen visibility atlases, disabling world proxies");
		return false;
	}
}

void RadianceCascadesGI::UpdateDebugAtlas(bool a_visible)
{
	if (!a_visible) {
		texDebugCascade = nullptr;
		debugAllocationFailed = false;
		return;
	}
	if (texDebugCascade || debugAllocationFailed)
		return;
	try {
		auto desc = texCascadeMerged->desc;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		auto debug = eastl::make_unique<Texture2D>(desc, "RadianceCascadesGI::DebugCascade");
		debug->CreateSRV({ .Format = desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
		texDebugCascade = std::move(debug);
	} catch (...) {
		debugAllocationFailed = true;
		logger::warn("[RadianceCascadesGI] Could not allocate the optional debug atlas");
	}
}

bool RadianceCascadesGI::EnsureInteriorCache()
{
	if (!captureInteriorCS || !interiorEnvironmentCS || !mergeInteriorCS || interiorAllocationFailed)
		return false;
	if (interiorSurfaces && interiorEnvironment)
		return true;

	try {
		// Mirrors InteriorSurface.hlsli. At most three screen-space levels.
		constexpr uint32_t cells = 64u * 64u * 32u;
		constexpr uint32_t width = kBaseAngularRes << 2u;
		using Surface = std::array<uint32_t, 8>;
		auto surfaces = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<Surface>(cells, true, false), cells, "RadianceCascadesGI::InteriorSurfaces");
		auto environment = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<float4>(width * width, true, false), width * width, "RadianceCascadesGI::InteriorEnvironment");
		surfaces->CreateSRV();
		surfaces->CreateUAV();
		environment->CreateSRV();
		environment->CreateUAV();
		interiorSurfaces = std::move(surfaces);
		interiorEnvironment = std::move(environment);
		queuedResetHistory = true;
		logger::info("[RadianceCascadesGI] Interior cache ready ({} world cells)", cells);
		return true;
	} catch (...) {
		interiorAllocationFailed = true;
		logger::warn("[RadianceCascadesGI] Interior cache allocation failed, using the full environment path");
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

	if (!texRadiancePyramid || !texAo[0] || !texAo[1] || !texIlY[0] || !texIlY[1] ||
		!texIlCoCg[0] || !texIlCoCg[1] ||
		!texHistory[0] || !texHistory[1] || !texAoFiltered || !texIlYFiltered ||
		!texIlCoCgFiltered ||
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

			texSpecular[0] = nullptr;
			texSpecular[1] = nullptr;
			texSpecularFiltered = nullptr;

			texHistory[0] = makeFullRes(DXGI_FORMAT_R32_UINT, "RadianceCascadesGI::History[0]");
			texHistory[1] = makeFullRes(DXGI_FORMAT_R32_UINT, "RadianceCascadesGI::History[1]");

			historyIdx = 0u;
			queuedResetHistory = true;
			outputReady = false;
		} catch (...) {
			logger::error("[RadianceCascadesGI] Failed to allocate full-res GI output textures");
			ReleaseWorkingTextures();
			return false;
		}
	}

	// A glossy toggle should never reallocate the diffuse targets or the radiance pyramid.
	if (settings.EnableSpecularGI && !texSpecularFiltered) {
		try {
			texSpecular[0] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::Specular[0]");
			texSpecular[1] = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::Specular[1]");
			texSpecularFiltered = makeFullRes(DXGI_FORMAT_R16G16B16A16_FLOAT, "RadianceCascadesGI::SpecularFiltered");
			queuedResetHistory = true;
		} catch (...) {
			texSpecular[0] = nullptr;
			texSpecular[1] = nullptr;
			logger::error("[RadianceCascadesGI] Failed to allocate glossy GI textures");
			return false;
		}
	} else if (!settings.EnableSpecularGI && texSpecularFiltered) {
		texSpecular[0] = nullptr;
		texSpecular[1] = nullptr;
		texSpecularFiltered = nullptr;
		queuedResetHistory = true;
	}

	return EnsureCascadeAtlases(a_fullW, a_fullH);
}

void RadianceCascadesGI::ReleaseWorkingTextures()
{
	interiorSurfaces = nullptr;
	interiorEnvironment = nullptr;
	interiorCacheActiveThisFrame = false;
	interiorAllocationFailed = false;
	texRadiancePyramid = nullptr;
	for (auto& uav : uavRadiancePyramid)
		uav = nullptr;

	texCascadeTrace = nullptr;
	texCascadeMerged = nullptr;
	texCascadeAux = nullptr;
	visibility = {};
	texProbeDepth[0] = nullptr;
	texProbeDepth[1] = nullptr;
	texProbeOrigins = nullptr;
	texDebugCascade = nullptr;

	texAo[0] = nullptr;
	texAo[1] = nullptr;
	texIlY[0] = nullptr;
	texIlY[1] = nullptr;
	texIlCoCg[0] = nullptr;
	texIlCoCg[1] = nullptr;
	texSpecular[0] = nullptr;
	texSpecular[1] = nullptr;
	texHistory[0] = nullptr;
	texHistory[1] = nullptr;

	texAoFiltered = nullptr;
	texIlYFiltered = nullptr;
	texIlCoCgFiltered = nullptr;
	texSpecularFiltered = nullptr;

	allocatedAtlasWidth = 0u;
	allocatedAtlasHeight = 0u;
	allocatedProbeWidth = 0u;
	allocatedProbeHeight = 0u;
	proxyGrid = nullptr;
	proxyMasks = nullptr;
	gridRevision = 0u;
	gridActiveThisFrame = false;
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

	dx12InitAttempted = false;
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

	// Allocate the preferred layout during startup. EnsureCascadeAtlases
	// checks it again after publication in case an optional shader failed.
	CompileComputeShaders();
	if (renderer && loaded && settings.Enabled && !REL::Module::IsVR()) {
		auto mainTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
		if (mainTex.texture) {
			D3D11_TEXTURE2D_DESC mainDesc{};
			mainTex.texture->GetDesc(&mainDesc);
			EnsureWorkingTextures(mainDesc.Width, mainDesc.Height);
		}
	}
}

void RadianceCascadesGI::ClearShaderCache()
{
	queuedResetHistory = true;
	outputReady = false;
	interiorAllocationFailed = false;
	visibility.allocationFailed = false;
	ReleaseDX12Resources(true);
	CompileComputeShaders();
}

void RadianceCascadesGI::CompileComputeShaders()
{
	pendingShaders.Cancel();
	pendingSeparateAo.Cancel();
	pendingShaders.Add(prepareRadianceCS, L"Data\\Shaders\\RadianceCascadesGI\\PrepareRadiance.cs.hlsl");
	pendingShaders.Add(captureInteriorCS, L"Data\\Shaders\\RadianceCascadesGI\\CaptureInterior.cs.hlsl");
	pendingShaders.Add(mergeInteriorCS, L"Data\\Shaders\\RadianceCascadesGI\\MergeInterior.cs.hlsl");
	pendingShaders.Add(prepareProbesCS, L"Data\\Shaders\\RadianceCascadesGI\\PrepareProbes.cs.hlsl");
	QueueCascadeShaders(standard);
	const bool needsSeparateAo = globals::features::streamLOD.loaded || static_cast<bool>(worldSceneProxyProvider);
	separateAoRequested = needsSeparateAo;
	if (needsSeparateAo)
		QueueCascadeShaders(separateAo);
	else
		separateAo = {};
	pendingShaders.Add(bilateralDiffuseCS, L"Data\\Shaders\\RadianceCascadesGI\\BilateralFilter.cs.hlsl", { { "RCGI_DIFFUSE_ONLY", "1" } });
	pendingShaders.Add(bilateralFilterCS, L"Data\\Shaders\\RadianceCascadesGI\\BilateralFilter.cs.hlsl");
}

void RadianceCascadesGI::QueueCascadeShaders(CascadeShaders& shaders)
{
	// Keep the standard path available while a late proxy's permutations compile.
	auto& queue = &shaders == &separateAo ? pendingSeparateAo : pendingShaders;
	Util::AsyncShaderSet::Defines trace;
	if (globals::features::skylighting.loaded)
		trace.push_back({ "SKYLIGHTING", "" });
	if (globals::features::physicalSky.loaded)
		trace.push_back({ "PHYSICAL_SKY", "" });
	if (globals::features::dynamicCubemaps.loaded)
		trace.push_back({ "DYNAMIC_CUBEMAPS", "" });

	Util::AsyncShaderSet::Defines merge;
	if (globals::features::physicalSky.loaded)
		merge.push_back({ "PHYSICAL_SKY", "" });
	if (globals::features::dynamicCubemaps.loaded)
		merge.push_back({ "DYNAMIC_CUBEMAPS", "" });

	const auto baseAngularRes = std::to_string(kBaseAngularRes);
	Util::AsyncShaderSet::Defines reduce;
	Util::AsyncShaderSet::Defines resolve{ { "RCGI_BASE_ANGULAR_RES", baseAngularRes.c_str() } };
	if (&shaders == &separateAo) {
		for (auto* defines : { &trace, &merge, &reduce, &resolve })
			defines->emplace_back("RCGI_SEPARATE_AO", "1");
	} else {
		queue.Add(interiorEnvironmentCS, L"Data\\Shaders\\RadianceCascadesGI\\InteriorEnvironment.cs.hlsl", trace);
	}
	queue.Add(shaders.trace, L"Data\\Shaders\\RadianceCascadesGI\\TraceCascade.cs.hlsl", trace);
	trace.emplace_back("RCGI_CACHED_ORIGIN", "1");
	queue.Add(shaders.traceCached, L"Data\\Shaders\\RadianceCascadesGI\\TraceCascade.cs.hlsl", trace);
	queue.Add(shaders.merge, L"Data\\Shaders\\RadianceCascadesGI\\MergeCascade.cs.hlsl", merge);
	queue.Add(shaders.reduce, L"Data\\Shaders\\RadianceCascadesGI\\ReduceCascade.cs.hlsl", reduce);
	merge.emplace_back("RCGI_REDUCED_INPUT", "1");
	queue.Add(shaders.mergeReduced, L"Data\\Shaders\\RadianceCascadesGI\\MergeCascade.cs.hlsl", merge);
	if (&shaders == &standard) {
		merge.emplace_back("RCGI_EMPTY_INTERVAL", "1");
		queue.Add(mergeEmptyCS, L"Data\\Shaders\\RadianceCascadesGI\\MergeCascade.cs.hlsl", merge);
	}
	queue.Add(shaders.resolveGI, L"Data\\Shaders\\RadianceCascadesGI\\ResolveGI.cs.hlsl", resolve);
	resolve.emplace_back("RCGI_DIFFUSE_ONLY", "1");
	queue.Add(shaders.resolveDiffuse, L"Data\\Shaders\\RadianceCascadesGI\\ResolveGI.cs.hlsl", resolve);
}

bool RadianceCascadesGI::ShadersOK() const
{
	// Optional proxy permutations are checked by EnsureVisibilityAtlases.
	return !pendingShaders.Pending() && prepareRadianceCS && standard.trace && standard.merge &&
	       (settings.EnableSpecularGI ? (standard.resolveGI && bilateralFilterCS) : (standard.resolveDiffuse && bilateralDiffuseCS));
}

RadianceCascadesGI::WorldSceneProxyBindings RadianceCascadesGI::QueryWorldSceneProxy()
{
	if (!settings.UseWorldSceneProxy)
		return {};

	if (worldSceneProxyProvider)
		return worldSceneProxyProvider();

	if (globals::features::streamLOD.loaded) {
		const auto snap = globals::features::streamLOD.GetWorldSceneProxy();
		if (snap.valid && snap.proxyBoundsSRV && snap.proxyPrimitiveCount > 0u &&
			snap.proxyPrimitives.size() == snap.proxyPrimitiveCount && !DEV_FLAG("rcgi.directProxies")) {
			if (gridRevision != snap.proxyRevision) {
				FrameTrace::CpuStages timings;
				gridRevision = snap.proxyRevision;
				try {
					RCGI::ProxyGrid grid;
					grid.Build(snap.proxyPrimitives, snap.proxyCameraXY.x, snap.proxyCameraXY.y);
					if (!proxyGrid) {
						constexpr unsigned count = RCGI::ProxyGrid::kWords;
						proxyGrid = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<uint32_t>(count, false, true), count, "RadianceCascadesGI::ProxyGrid");
						proxyGrid->CreateSRV();
					}
					proxyGrid->Update(grid.words.data(), grid.words.size() * sizeof(uint32_t));
					gridOverflowTiles = grid.overflowTiles;
					timings.Mark("GI.ProxyGrid");
					try {
						const auto masks = grid.BuildMasks(snap.proxyPrimitives);
						using Grid = RCGI::ProxyGrid;
						if (!proxyMasks) {
							proxyMasks = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<Grid::Mask>(Grid::kMasks, false, true), Grid::kMasks, "RadianceCascadesGI::ProxyMasks");
							proxyMasks->CreateSRV();
						}
						proxyMasks->Update(masks.data(), masks.size() * sizeof(Grid::Mask));
						timings.Mark("GI.Masks");
					} catch (...) {
						proxyMasks = nullptr;
						logger::warn("[RadianceCascadesGI] Could not update proxy masks, using full grid lists");
					}
				} catch (...) {
					proxyGrid = nullptr;
					logger::warn("[RadianceCascadesGI] Could not update the spatial index, using the bounded direct proxy list");
				}
			}
			gridActiveThisFrame = proxyGrid != nullptr;
		}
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
	if (bridge && !bridge->IsReady() && !dx12InitAttempted) {
		dx12InitAttempted = true;
		bridge->InitializeFromD3D11(globals::d3d::device, globals::d3d::context);
	}
	if (!bridge || !bridge->IsReady() || !bridge->GetCapabilities().sm66)
		return false;

	ID3D12Device* dev12 = bridge->GetDevice();
	if (!dev12)
		return false;

	if (!dx12Resources)
		dx12Resources = std::make_unique<DX12CascadeResources>();

	if (dx12Resources->interopFailed || !dx12Resources->EnsurePipeline(dev12))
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
	// The SM 6.6 shader has no WorldSceneProxy bindings, so while the proxy is active the near-field
	// cascades also stay on DX11, which continues off-screen rays against the proxies and terrain.
	if (a_desc.cascadeIndex >= a_desc.cbData->NearFieldCascades ||
		a_desc.cascadeIndex + 1u >= a_desc.cbData->CascadeCount ||
		a_desc.cbData->UseWorldSceneProxy != 0u)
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

	if (!dx12Resources || dx12Resources->interopFailed || !dx12Resources->EnsurePipeline(dev12))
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

	dx12Resources->PopulateDescriptors(dev12);

	// Copy the remaining 3 D3D11 input textures into shared interop textures once per frame
	// (depthTex was already written directly by PrepareRadiance).
	if (dx12Resources->lastInputsSyncedFrame != a_desc.cbData->FrameIndex) {
		globals::profiler->BeginPass("RadianceCascadesGI::DX11 to DX12 copies");
		ctx11->CopyResource(dx12Resources->normalRoughnessTex.GetResource11(), srcNormalTex.get());
		ctx11->CopyResource(dx12Resources->hiZTex.GetResource11(), srcHiZTex.get());
		ctx11->CopyResource(dx12Resources->radiancePyramidTex.GetResource11(), srcRadTex.get());
		dx12Resources->lastInputsSyncedFrame = a_desc.cbData->FrameIndex;
		globals::profiler->EndPass();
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

	// The DX11 timer spans the queue waits as well as the DX12 dispatch.
	static constexpr std::array<std::string_view, 3> names{
		"RadianceCascadesGI::DX12 trace + sync C0",
		"RadianceCascadesGI::DX12 trace + sync C1",
		"RadianceCascadesGI::DX12 trace + sync C2"
	};
	globals::profiler->BeginPass(names.at(a_desc.cascadeIndex));
	const bool ok = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			dx12Resources->depthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->normalRoughnessTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->hiZTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12Resources->radiancePyramidTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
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
			dx12Resources->outAtlasTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12Resources->outProbeDepthTex.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/false);
	globals::profiler->EndPass();

	if (!ok)
		return false;

	globals::profiler->BeginPass("RadianceCascadesGI::DX12 to DX11 copies");
	ctx11->CopyResource(a_desc.outCascadeAtlasTex, dx12Resources->outAtlasTex.GetResource11());
	ctx11->CopyResource(a_desc.outProbeDepthTex, dx12Resources->outProbeDepthTex.GetResource11());
	globals::profiler->EndPass();
	return true;
}

void RadianceCascadesGI::ClearInactiveOutputs()
{
	outputReady = false;
	queuedResetHistory = true;
	dx12ActiveThisFrame = false;
	worldProxyActiveThisFrame = false;
	worldProxyCountThisFrame = 0u;
	visibility = {};

	if (texAo[0] && (!settings.Enabled || !pendingShaders.Pending()))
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
	interiorCacheActiveThisFrame = false;
	dx12ActiveThisFrame = false;

	auto* imageSpaceManager = globals::game::imageSpaceManager;
	if (imageSpaceManager) {
		if (auto* ssaoBlur = imageSpaceManager->GetRuntimeData().BSImagespaceShaderISSAOBlurH)
			ssaoBlur->enableSAO = settings.EnableVanillaSSAO;
	}

	if (!IsGIActive() || globals::state->IsFlatWorldMapOpen()) {
		queuedResetHistory = true;
		visibility = {};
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
	const bool physSkyOwnsDirLight = physSky.loaded && physSky.IsRendering() && physSky.OwnsDirectionalLight() && physSky.settings.overrideDirLight;
	const bool dynCubeReady = dynamicCubemaps.loaded && dynamicCubemaps.envTexture && dynamicCubemaps.envReflectionsTexture;

	const auto& shared = globals::state->GetSharedData();
	gridActiveThisFrame = false;
	const WorldSceneProxyBindings worldProxy = (shared.InInterior || shared.HideSky) ? WorldSceneProxyBindings{} : QueryWorldSceneProxy();
	const bool hasProxy = worldProxy.valid && (worldProxy.terrainHeightSRV || (worldProxy.proxyBoundsSRV && worldProxy.proxyPrimitiveCount > 0u));
	if (!hasProxy)
		visibility = {};
	// Never let proxy opacity enter the single-channel AO path. The proxy
	// history key also covers changes to the visibility representation.
	worldProxyActiveThisFrame = hasProxy && EnsureVisibilityAtlases();
	gridActiveThisFrame = gridActiveThisFrame && worldProxyActiveThisFrame;
	worldProxyCountThisFrame = worldProxyActiveThisFrame && worldProxy.proxyBoundsSRV ? worldProxy.proxyPrimitiveCount : 0u;

	const uint32_t cascadeCount = std::clamp(settings.CascadeCount, kMinCascades, kMaxCascades);
	const uint32_t nearCascades = std::clamp(settings.NearFieldCascades, 1u, std::min(3u, cascadeCount));
	const uint32_t hizMips = hiZReady ? globals::hiZPyramid->GetMipCount() : 1u;
	const bool runPostPass = settings.EnableBilateralFilter || settings.TemporalBlend > 1e-3f;
	const auto& scene = WeatherContext::Get();
	const auto normalRoughness = rts[NORMALROUGHNESS];
	const auto motionVectors = rts[RE::RENDER_TARGET::kMOTION_VECTOR];
	const bool lightning = WeatherContext::LightningActive();
	if (!settings.EnableInteriorCache) {
		interiorSurfaces = nullptr;
		interiorEnvironment = nullptr;
		interiorAllocationFailed = false;
	}
	// HideSky alone is not a room identity. The compact path is only valid
	// if the reference far intervals would have no exterior geometry or sky.
	interiorCacheActiveThisFrame = settings.EnableInteriorCache && settings.InteriorCacheWeight > 0.0f &&
	                               settings.GIStrength > 0.0f && scene.interiorCell && scene.cell != 0u &&
	                               (shared.InInterior || shared.HideSky) && !lightning &&
	                               normalRoughness.SRV && motionVectors.SRV && EnsureInteriorCache();
	const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	const auto& prevEye = globals::game::frameBufferCached.GetCameraPreviousPosAdjust();
	const bool cameraCut = interiorCacheActiveThisFrame && RCGI::InteriorCameraCut(eye.x - prevEye.x, eye.y - prevEye.y, eye.z - prevEye.z);
	// Scene Manager can call LoadSettings every frame of a weather blend. Only
	// reset for changes that invalidate the signal, leaving visual fades continuous.
	const RCGI::HistoryKey key{
		.width = activeW,
		.height = activeH,
		.space = scene.interiorCell ? scene.cell : scene.worldspace,
		.cascades = cascadeCount,
		.nearCascades = nearCascades,
		.spacing = settings.BaseProbeSpacing,
		.interior = scene.interiorCell,
		.hideSky = shared.HideSky != 0,
		.proxy = worldProxyActiveThisFrame,
		.postPass = runPostPass,
		.grid = gridActiveThisFrame,
		.skylighting = skylightingReady,
		.glossy = settings.EnableSpecularGI,
		.preferDX12 = settings.PreferDX12Compute,
		.steps = settings.RaySteps,
		.interval = settings.BaseIntervalLength,
		.thickness = settings.Thickness,
		.bias = settings.NormalBias,
		.bounce = settings.MultiBounce,
		.interiorCache = interiorCacheActiveThisFrame,
		.interiorCubemap = interiorCacheActiveThisFrame && dynCubeReady,
		.nrcFallback = settings.EnableNRCFallback && globals::features::neuralRadianceCache.IsActive(),
		.physicalDirLight = worldProxyActiveThisFrame && physSkyOwnsDirLight
	};
	const bool discontinuity = history.Advance(frame, key, lightning);
	const bool resetHistory = queuedResetHistory.exchange(false) || discontinuity || cameraCut || globals::state->ShouldResetHistory();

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
	if (interiorCacheActiveThisFrame) {
		cbData.InteriorCacheWeight = settings.InteriorCacheWeight;
		cbData.InteriorTimeMS = static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
	}
	cbData.EnableSpecularGI = settings.EnableSpecularGI ? 1u : 0u;
	cbData.EnableSkylighting = skylightingReady ? 1u : 0u;
	cbData.EnablePhysicalSky = (physSkyReady ? kPhysicalSkyLutBit : 0u) | (physSkyOwnsDirLight ? kPhysicalSkyDirLightBit : 0u);
	cbData.EnableDynamicCubemaps = dynCubeReady ? 1u : 0u;
	cbData.UseWorldSceneProxy = worldProxyActiveThisFrame ? 1u : 0u;
	cbData.WorldProxyPrimitiveCount = worldProxyCountThisFrame;
	cbData.UseProxyGrid = gridActiveThisFrame ? (proxyMasks ? 2u : 1u) : 0u;
	cbData.ResetHistory = resetHistory ? 1u : 0u;
	cbData.ActiveBackendMode = 0u;
	cbData.TerrainOriginAndScale = worldProxy.terrainHeightSRV ? worldProxy.terrainOriginAndScale : float4(0, 0, 0, 0);
	cbData.TerrainHeightMinMax = worldProxy.terrainHeightMinMax;
	cbData.DepthFadeScaleConst = 1.0f / (cbData.DepthFadeEnd - cbData.DepthFadeStart);
	cbData.EnableBilateralFilter = settings.EnableBilateralFilter ? 1u : 0u;
	cbData.MaxHistoryFrames = std::clamp(1.0f / std::max(1.0f - settings.TemporalBlend, 0.05f), 1.0f, 20.0f);
	cbData.WriteResolveHistory = runPostPass ? 0u : 1u;

	auto albedo = rts[ALBEDO];
	if (!motionVectors.SRV)
		cbData.ResetHistory = 1u;

	// Multi-bounce feeds last frame's final GI (history slot historyIdx) back into PrepareRadiance.
	// Divided by max(GIStrength, 1) so the feedback loop gain stays below 1 at high GI strength.
	const bool multiBounceReady = settings.MultiBounce > 1e-3f && settings.GIStrength > 0.0f && cbData.ResetHistory == 0u && normalRoughness.SRV && albedo.SRV &&
	                              texIlY[historyIdx] && texIlCoCg[historyIdx] && texHistory[historyIdx];
	cbData.MultiBounce = multiBounceReady ? settings.MultiBounce / std::max(settings.GIStrength, 1.0f) : 0.0f;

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

	ID3D11ShaderResourceView* nullSRVs[12] = {};
	ID3D11UnorderedAccessView* nullUAVs[6] = {};
	auto resetViews = [&]() {
		context->CSSetShaderResources(0, 12, nullSRVs);
		context->CSSetShaderResources(16, 3, nullSRVs);
		context->CSSetShaderResources(21, 2, nullSRVs);
		context->CSSetShaderResources(25, 3, nullSRVs);
		context->CSSetUnorderedAccessViews(0, 6, nullUAVs, nullptr);
	};

	// Match the DX12 trace requirements before asking PrepareRadiance to export full-size depth.
	const bool dx12DepthReady = !worldProxyActiveThisFrame && normalRoughness.SRV && hiZSRV &&
	                            PrepareDX12DepthInterop(fullWidth, fullHeight);

	// Pass 1: Build half-res 5-mip sky-masked linear radiance pyramid from kMAIN
	// (and copy exact R32_FLOAT native depth for DX12 SM 6.6 interop when active).
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - PrepareRadiance");
		globals::profiler->BeginPass("RadianceCascadesGI::PrepareRadiance");

		cbData.ActiveBackendMode = dx12DepthReady ? 1u : 0u;
		cascadeCB->Update(cbData);
		resetViews();

		std::array<ID3D11ShaderResourceView*, 8> srvs = {
			mainTarget.SRV,                                                  // t0 MainColorTexture
			depthSRV,                                                        // t1 DepthTexture
			multiBounceReady ? texIlY[historyIdx]->srv.get() : nullptr,      // t2 PrevIlYTexture
			multiBounceReady ? texIlCoCg[historyIdx]->srv.get() : nullptr,   // t3 PrevIlCoCgTexture
			multiBounceReady ? texHistory[historyIdx]->srv.get() : nullptr,  // t4 PrevHistoryTexture
			multiBounceReady ? motionVectors.SRV : nullptr,                  // t5 MotionVectorTexture
			multiBounceReady ? normalRoughness.SRV : nullptr,                // t6 NormalRoughnessTexture
			multiBounceReady ? albedo.SRV : nullptr                          // t7 AlbedoTexture
		};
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

	if (interiorCacheActiveThisFrame) {
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - Capture Interior");
		globals::profiler->BeginPass("RadianceCascadesGI::Capture Interior");
		ID3D11ShaderResourceView* inputs[] = { mainTarget.SRV, depthSRV, normalRoughness.SRV, motionVectors.SRV };
		auto* surfaces = interiorSurfaces->UAV();
		context->CSSetShaderResources(0, 4, inputs);
		context->CSSetUnorderedAccessViews(0, 1, &surfaces, nullptr);
		context->CSSetShader(captureInteriorCS.get(), nullptr, 0);
		context->Dispatch(16, 16, 8);  // 4x4x4 threads per group cover the entire 64x64x32 volume.
		resetViews();

		auto* cube = dynCubeReady ? dynamicCubemaps.envTexture->srv.get() : nullptr;
		auto* environment = interiorEnvironment->UAV();
		context->CSSetShaderResources(18, 1, &cube);
		context->CSSetUnorderedAccessViews(0, 1, &environment, nullptr);
		context->CSSetShader(interiorEnvironmentCS.get(), nullptr, 0);
		const uint32_t width = kBaseAngularRes << (nearCascades - 1u);
		context->Dispatch(width, width, 1);
		resetViews();
		globals::profiler->EndPass();
	}

	// Pass 2 & 3: Trace cascades far-to-near (C-1 -> 0) and merge into interval-preserving merged atlas.
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - Trace & Merge Cascades");
		static constexpr std::array<std::string_view, kMaxCascades> traceNames{
			"RadianceCascadesGI::Trace C0",
			"RadianceCascadesGI::Trace C1",
			"RadianceCascadesGI::Trace C2",
			"RadianceCascadesGI::Trace C3",
			"RadianceCascadesGI::Trace C4",
			"RadianceCascadesGI::Trace C5"
		};
		static constexpr std::array<std::string_view, kMaxCascades> reduceNames{
			"RadianceCascadesGI::Reduce C0",
			"RadianceCascadesGI::Reduce C1",
			"RadianceCascadesGI::Reduce C2",
			"RadianceCascadesGI::Reduce C3",
			"RadianceCascadesGI::Reduce C4",
			"RadianceCascadesGI::Reduce C5"
		};
		static constexpr std::array<std::string_view, kMaxCascades> mergeNames{
			"RadianceCascadesGI::Merge C0",
			"RadianceCascadesGI::Merge C1",
			"RadianceCascadesGI::Merge C2",
			"RadianceCascadesGI::Merge C3",
			"RadianceCascadesGI::Merge C4",
			"RadianceCascadesGI::Merge C5"
		};

		const uint32_t spatialCount = interiorCacheActiveThisFrame ? nearCascades : cascadeCount;
		const uint32_t inspectedCascade = static_cast<uint32_t>(std::clamp(debugCascadeIndex, 0, static_cast<int>(spatialCount) - 1));
		UpdateDebugAtlas((frame - debugViewDrawnFrame.load(std::memory_order_relaxed)) <= 2u);
		const bool useOrigins = texProbeOrigins && prepareProbesCS && standard.traceCached &&
		                        (!worldProxyActiveThisFrame || separateAo.traceCached) && !DEV_FLAG("rcgi.directOrigins");

		for (int c = static_cast<int>(spatialCount) - 1; c >= 0; --c) {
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

			// Limit padding at tile edges to 12.5%. Far cascades benefit more
			// from contiguous writes than from grouping screen-space samples.
			static_assert(std::has_single_bit(kBaseAngularRes));
			static_assert((kBaseAngularRes << (kMaxCascades - 1u)) < 256u);
			const auto tilesX = (currDims.probeW + 7u) / 8u;
			const auto tilesY = (currDims.probeH + 7u) / 8u;
			cbData.TraceProbeTiles = useOrigins && cascadeIdx < nearCascades && currDims.probeW >= 64u && currDims.probeH >= 32u &&
				tilesX * tilesY * 64u * 8u <= currDims.probeW * currDims.probeH * 9u;
			cascadeCB->Update(cbData);

			const bool isOutermost = (cascadeIdx == cascadeCount - 1u);
			// Parity fixes the final depth and direct-merge output at index zero for any cascade count.
			const uint32_t depthWriteIdx = cascadeIdx & 1u;
			const uint32_t depthReadIdx = depthWriteIdx ^ 1u;
			const bool writeAux = !useReducedMerge && depthWriteIdx != 0u;
			Texture2D* merged = writeAux ? texCascadeAux.get() : texCascadeMerged.get();
			Texture2D* farInput = writeAux ? texCascadeMerged.get() : texCascadeAux.get();
			Texture2D* traceOutputTex = isOutermost ? merged : texCascadeTrace.get();
			const bool writeAo = worldProxyActiveThisFrame && cascadeIdx < nearCascades;
			const bool readFarAo = worldProxyActiveThisFrame && cascadeIdx + 1u < nearCascades;
			const auto& shaders = writeAo ? separateAo : standard;
			Texture2D* mergedAo = writeAux ? visibility.aux.get() : visibility.merged.get();
			Texture2D* farAo = writeAux ? visibility.merged.get() : visibility.aux.get();
			const bool empty = useReducedMerge && mergeEmptyCS && !isOutermost && cascadeIdx >= nearCascades && !worldProxyActiveThisFrame;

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
				.outCascadeAtlasTex = traceOutputTex->resource.get(),
				.outProbeDepthTex = texProbeDepth[depthWriteIdx]->resource.get()
			};

			if (dx12DepthReady && TryExecuteDX12CascadeTrace(dx12Desc)) {
				dx12ActiveThisFrame = true;
			} else if (!empty) {
				globals::profiler->BeginPass(traceNames[cascadeIdx]);
				resetViews();

				std::array<ID3D11ShaderResourceView*, 9> traceSRVs = {
					depthSRV,                                                          // t0 DepthTexture
					normalRoughness.SRV,                                               // t1 NormalRoughnessTexture
					hiZSRV,                                                            // t2 HiZPyramidTexture
					texRadiancePyramid->srv.get(),                                     // t3 RadiancePyramidTexture
					gridActiveThisFrame ? proxyGrid->SRV() : nullptr,                  // t4 WorldProxyGrid
					gridActiveThisFrame && proxyMasks ? proxyMasks->SRV() : nullptr,  // t5 WorldProxyMasks
					useOrigins ? texProbeOrigins->srv.get() : nullptr,                 // t6 ProbeOrigins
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

				if (useOrigins) {
					ID3D11UnorderedAccessView* outputs[] = {
						texProbeOrigins->uav.get(), texProbeDepth[depthWriteIdx]->uav.get()
					};
					context->CSSetShaderResources(0, 2, traceSRVs.data());
					context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
					context->CSSetShader(prepareProbesCS.get(), nullptr, 0);
					context->Dispatch(tilesX, tilesY, 1u);
					context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
				}

				std::array<ID3D11UnorderedAccessView*, 3> traceUAVs = {
					traceOutputTex->uav.get(),
					useOrigins ? nullptr : texProbeDepth[depthWriteIdx]->uav.get(),
					writeAo ? visibility.trace->uav.get() : nullptr
				};

				context->CSSetShaderResources(0, static_cast<UINT>(traceSRVs.size()), traceSRVs.data());
				context->CSSetShaderResources(16, static_cast<UINT>(skySRVs.size()), skySRVs.data());
				context->CSSetShaderResources(21, static_cast<UINT>(skyCoverageSRVs.size()), skyCoverageSRVs.data());
				context->CSSetShaderResources(25, static_cast<UINT>(proxySRVs.size()), proxySRVs.data());
				context->CSSetUnorderedAccessViews(0, writeAo ? 3u : 2u, traceUAVs.data(), nullptr);
				context->CSSetShader(useOrigins ? shaders.traceCached.get() : shaders.trace.get(), nullptr, 0);

				if (cbData.TraceProbeTiles)
					context->Dispatch(currDims.angularRes * currDims.angularRes, tilesX, tilesY);
				else
					context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				resetViews();
				globals::profiler->EndPass();
			}

			if (interiorCacheActiveThisFrame && cascadeIdx + 1u == nearCascades) {
				// DX11 and DX12 both return an unclosed near interval here.
				// Replace all empty spatial levels with one directional lookup.
				globals::profiler->BeginPass("RadianceCascadesGI::Merge Interior");
				ID3D11ShaderResourceView* inputs[] = {
					texCascadeTrace->srv.get(), texProbeDepth[depthWriteIdx]->srv.get(), normalRoughness.SRV,
					depthSRV, interiorSurfaces->SRV(), interiorEnvironment->SRV()
				};
				auto* output = merged->uav.get();
				context->CSSetShaderResources(0, 6, inputs);
				context->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
				context->CSSetShader(mergeInteriorCS.get(), nullptr, 0);
				context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				resetViews();
				globals::profiler->EndPass();
			} else if (!isOutermost) {
				if (useReducedMerge) {
					// Read the complete far level before overwriting it with the next merged level.
					globals::profiler->BeginPass(reduceNames[cascadeIdx]);
					ID3D11ShaderResourceView* inputs[] = { texCascadeMerged->srv.get(), readFarAo ? visibility.merged->srv.get() : nullptr };
					ID3D11UnorderedAccessView* outputs[] = { texCascadeAux->uav.get(), readFarAo ? visibility.aux->uav.get() : nullptr };
					const UINT views = readFarAo ? 2u : 1u;
					context->CSSetShaderResources(0, views, inputs);
					context->CSSetUnorderedAccessViews(0, views, outputs, nullptr);
					context->CSSetShader(readFarAo ? separateAo.reduce.get() : standard.reduce.get(), nullptr, 0);
					context->Dispatch((nextDims.atlasW / 2u + 7u) / 8u, (nextDims.atlasH / 2u + 7u) / 8u, 1u);
					context->CSSetShaderResources(0, views, nullSRVs);
					context->CSSetUnorderedAccessViews(0, views, nullUAVs, nullptr);
					globals::profiler->EndPass();
				}

				globals::profiler->BeginPass(mergeNames[cascadeIdx]);
				std::array<ID3D11ShaderResourceView*, 6> mergeSRVs = {
					empty ? nullptr : texCascadeTrace->srv.get(),
					farInput->srv.get(),
					empty ? depthSRV : texProbeDepth[depthWriteIdx]->srv.get(),
					texProbeDepth[depthReadIdx]->srv.get(),
					writeAo ? visibility.trace->srv.get() : nullptr,
					readFarAo ? farAo->srv.get() : nullptr
				};
				std::array<ID3D11ShaderResourceView*, 2> mergeSkySRVs = {
					physSkyReady ? physSky.texSvLut->srv.get() : nullptr,                      // t16 PhysSkySvLut
					dynCubeReady ? dynamicCubemaps.envReflectionsTexture->srv.get() : nullptr  // t17 EnvReflectionsTexture
				};
				ID3D11UnorderedAccessView* mergeUAVs[] = {
					merged->uav.get(),
					empty ? texProbeDepth[depthWriteIdx]->uav.get() : nullptr,
					writeAo ? mergedAo->uav.get() : nullptr
				};
				auto* mergeShader = empty ? mergeEmptyCS.get() : (useReducedMerge ? shaders.mergeReduced.get() : shaders.merge.get());
				context->CSSetShaderResources(0, writeAo ? 6u : 4u, mergeSRVs.data());
				context->CSSetShaderResources(16, static_cast<UINT>(mergeSkySRVs.size()), mergeSkySRVs.data());
				context->CSSetUnorderedAccessViews(0, writeAo ? 3u : 2u, mergeUAVs, nullptr);
				context->CSSetShader(mergeShader, nullptr, 0);
				context->Dispatch((currDims.atlasW + 7u) / 8u, (currDims.atlasH + 7u) / 8u, 1u);
				context->CSSetShaderResources(0, writeAo ? 6u : 4u, nullSRVs);
				context->CSSetShaderResources(16, 2, nullSRVs);
				context->CSSetUnorderedAccessViews(0, writeAo ? 3u : 2u, nullUAVs, nullptr);
				globals::profiler->EndPass();
			}

			if (cascadeIdx == inspectedCascade && texDebugCascade)
				context->CopyResource(texDebugCascade->resource.get(), merged->resource.get());
		}
	}

	// Pass 4: Integrate Cascade 0 probes into single-frame L1 SH Y, CoCg, Directional AO, and Glossy Specular.
	const uint32_t prevHistIdx = historyIdx;
	const uint32_t currHistIdx = historyIdx ^ 1u;
	{
		TracyD3D11Zone(globals::state->tracyCtx, "RadianceCascadesGI - ResolveGI");
		globals::profiler->BeginPass("RadianceCascadesGI::ResolveGI");

		const CascadeDims c0Dims = ComputeCascadeDims(0u, activeW, activeH);
		cbData.CascadeIndex = 0u;
		cbData.ProbeGridDim = DirectX::XMUINT2{ c0Dims.probeW, c0Dims.probeH };
		cbData.AngularRes = c0Dims.angularRes;
		cbData.ActiveBackendMode = dx12ActiveThisFrame ? 1u : 0u;

		// Training follows composite. Only reproject predictions from a compatible
		// previous frame, using the same surface history as the temporal filter.
		ID3D11ShaderResourceView* prediction = nullptr;
		if (key.nrcFallback && cbData.ResetHistory == 0u && settings.NRCFallbackStrength > 0.001f && settings.GIStrength > 0.0f) {
			prediction = globals::features::neuralRadianceCache.GetPredictedRadianceSRV();
			if (prediction)
				cbData.NRCStrength = std::clamp(settings.NRCFallbackStrength, 0.0f, 1.0f);
		}
		cascadeCB->Update(cbData);

		resetViews();
		const auto& shaders = worldProxyActiveThisFrame ? separateAo : standard;
		std::array<ID3D11ShaderResourceView*, 8> resolveSRVs = {
			texCascadeMerged->srv.get(),                                        // t0 Cascade0Merged
			texProbeDepth[0]->srv.get(),                                        // t1 Cascade0ProbeDepth (Standard-Z depth)
			depthSRV,                                                           // t2 DepthTexture
			normalRoughness.SRV,                                                // t3 NormalRoughnessTexture
			prediction,                                                         // t4 PredictedRadiance
			prediction ? motionVectors.SRV : nullptr,                           // t5 MotionVectorTexture
			prediction ? texHistory[prevHistIdx]->srv.get() : nullptr,          // t6 PrevHistoryTexture
			worldProxyActiveThisFrame ? visibility.merged->srv.get() : nullptr  // t7 Cascade0MergedAo
		};
		std::array<ID3D11UnorderedAccessView*, 5> resolveUAVs = {
			runPostPass ? texAoFiltered->uav.get() : texAo[currHistIdx]->uav.get(),
			runPostPass ? texIlYFiltered->uav.get() : texIlY[currHistIdx]->uav.get(),
			runPostPass ? texIlCoCgFiltered->uav.get() : texIlCoCg[currHistIdx]->uav.get(),
			settings.EnableSpecularGI ? (runPostPass ? texSpecularFiltered->uav.get() : texSpecular[currHistIdx]->uav.get()) : nullptr,
			runPostPass ? nullptr : texHistory[currHistIdx]->uav.get()
		};

		context->CSSetShaderResources(0, worldProxyActiveThisFrame ? 8u : (prediction ? 7u : 4u), resolveSRVs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(resolveUAVs.size()), resolveUAVs.data(), nullptr);
		context->CSSetShader(settings.EnableSpecularGI ? shaders.resolveGI.get() : shaders.resolveDiffuse.get(), nullptr, 0);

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
			depthSRV,                                                                   // t0 DepthTexture
			normalRoughness.SRV,                                                        // t1 NormalRoughnessTexture
			texAoFiltered->srv.get(),                                                   // t2 SrcAoTexture
			texIlYFiltered->srv.get(),                                                  // t3 SrcIlYTexture
			texIlCoCgFiltered->srv.get(),                                               // t4 SrcIlCoCgTexture
			settings.EnableSpecularGI ? texSpecularFiltered->srv.get() : nullptr,       // t5 SrcSpecularTexture
			motionVectors.SRV,                                                          // t6 MotionVectorTexture
			texAo[prevHistIdx]->srv.get(),                                              // t7 PrevAoTexture
			texIlY[prevHistIdx]->srv.get(),                                             // t8 PrevIlYTexture
			texIlCoCg[prevHistIdx]->srv.get(),                                          // t9 PrevIlCoCgTexture
			settings.EnableSpecularGI ? texSpecular[prevHistIdx]->srv.get() : nullptr,  // t10 PrevSpecularTexture
			texHistory[prevHistIdx]->srv.get()                                          // t11 PrevHistoryTexture
		};
		std::array<ID3D11UnorderedAccessView*, 5> filterUAVs = {
			texAo[currHistIdx]->uav.get(),
			texIlY[currHistIdx]->uav.get(),
			texIlCoCg[currHistIdx]->uav.get(),
			settings.EnableSpecularGI ? texSpecular[currHistIdx]->uav.get() : nullptr,
			texHistory[currHistIdx]->uav.get()
		};

		context->CSSetShaderResources(0, static_cast<UINT>(filterSRVs.size()), filterSRVs.data());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(filterUAVs.size()), filterUAVs.data(), nullptr);
		context->CSSetShader(settings.EnableSpecularGI ? bilateralFilterCS.get() : bilateralDiffuseCS.get(), nullptr, 0);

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

	if (!loggedPath) {
		logger::info("[RadianceCascadesGI] {} at {}x{}, {} cascades ({} near), {}px spacing, {} steps, {} merge, glossy={}, extra bounces={}, world proxy={}",
			dx12ActiveThisFrame ? "DX12 near" : "DX11", activeW, activeH, cascadeCount, nearCascades,
			settings.BaseProbeSpacing, settings.RaySteps, useReducedMerge ? "reduced" : "direct", settings.EnableSpecularGI, settings.MultiBounce, worldProxyActiveThisFrame);
		loggedPath = true;
	}
	outputReady = true;

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

#undef I18N_KEY_PREFIX
