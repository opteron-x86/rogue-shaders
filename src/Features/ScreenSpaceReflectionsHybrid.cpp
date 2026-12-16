#include "ScreenSpaceReflections.h"

#include <directx/d3dx12.h>

#include "DX12/DX12Bridge.h"
#include "DX12/DX12RayTracing.h"
#include "DX12/DX12ShaderCache.h"
#include "DX12/DX12SharedResource.h"
#include "DX12/UniversalDenoiser.h"
#include "IBL.h"
#include "ReverseZ.h"
#include "Skylighting.h"
#include "State.h"
#include "StreamLOD.h"

namespace
{
	// Mirrors HybridConstants in SSRHybridRTFallback_SM66.cs.hlsl. Root
	// constants and immutable descriptors need no per-frame upload ring.
	struct alignas(16) HybridConstants
	{
		float4x4 cameraViewProjInverse;
		uint32_t width, height, frame, halfRes;
		float maxRoughness, maxDistance, maxTraceRoughness;
		uint32_t reverseZ;
		float4 sunDirection, sunColor;
		float4 ambientR, ambientG, ambientB;
		float specularMult, normalBias, brdfBias, luminanceLimit;
	};
	static_assert(sizeof(HybridConstants) == 192);
	constexpr UINT kRootWords = sizeof(HybridConstants) / sizeof(uint32_t);
}

struct ScreenSpaceReflections::HybridResources
{
	winrt::com_ptr<ID3D12RootSignature> root;
	winrt::com_ptr<ID3D12PipelineState> pipeline;
	winrt::com_ptr<ID3D12DescriptorHeap> descriptors;
	DX12SharedTexture resolved, raw, depth, surface;
	HybridStatus failure = HybridStatus::Inactive;
	bool submitted = false;
	bool usedDenoiser = false;

	bool CreatePipeline(ID3D12Device* a_device)
	{
		auto* cache = DX12ShaderCache::GetSingleton();
		const auto shader = cache->CompileFromFile(L"Data\\Shaders\\ScreenSpaceReflections\\DX12\\SSRHybridRTFallback_SM66.cs.hlsl", "main", "cs_6_6");
		if (!shader.IsValid())
			return false;

		CD3DX12_DESCRIPTOR_RANGE1 ranges[2];
		ranges[0].Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3, 2);
		ranges[1].Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0);
		CD3DX12_ROOT_PARAMETER1 params[4];
		params[0].InitAsConstants(kRootWords, 0);
		params[1].InitAsShaderResourceView(0, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE);
		params[2].InitAsShaderResourceView(1, 0, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_VOLATILE);
		params[3].InitAsDescriptorTable(ARRAYSIZE(ranges), ranges);
		CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC desc;
		desc.Init_1_1(ARRAYSIZE(params), params);
		winrt::com_ptr<ID3DBlob> blob, errors;
		if (FAILED(D3DX12SerializeVersionedRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_1, blob.put(), errors.put())) ||
			FAILED(a_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(root.put()))))
			return false;
		root->SetName(L"SSR::HybridRoot");
		pipeline = cache->CreateComputePipelineState(root.get(), shader, L"SSR::HybridRT", a_device);
		return pipeline != nullptr;
	}

	bool CreateTextures(ID3D12Device* a_device, Texture2D& a_trace)
	{
		auto desc = a_trace.desc;
		if (!resolved.Create(desc, "SSR::ResolvedTrace") || !raw.Create(desc, "SSR::HitConfidence"))
			return false;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		if (!depth.Create(desc, "SSR::RayDepth"))
			return false;
		desc.Format = DXGI_FORMAT_R32_UINT;
		if (!surface.Create(desc, "SSR::RaySurface"))
			return false;

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.NumDescriptors = 4;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptors.put()))))
			return false;
		descriptors->SetName(L"SSR::HybridViews");
		const auto stride = a_device->GetDescriptorHandleIncrementSize(heapDesc.Type);
		auto handle = descriptors->GetCPUDescriptorHandleForHeapStart();
		for (auto* input : { &raw, &depth, &surface }) {
			a_device->CreateShaderResourceView(input->GetResource12(), nullptr, handle);
			handle.ptr += stride;
		}
		a_device->CreateUnorderedAccessView(resolved.GetResource12(), nullptr, nullptr, handle);

		// Keep the DX11 trace target and debug viewer on the same allocation.
		// Only switch after every view has succeeded. No per-frame copies.
		a_trace.resource.copy_from(resolved.GetResource11());
		a_trace.srv.copy_from(resolved.GetSRV());
		a_trace.uav.copy_from(resolved.GetUAV());
		a_trace.desc = resolved.GetDesc();
		return true;
	}
};

ScreenSpaceReflections::ScreenSpaceReflections() = default;
ScreenSpaceReflections::~ScreenSpaceReflections() = default;

void ScreenSpaceReflections::ReleaseHybrid()
{
	if (hybrid && hybrid->submitted && !globals::game::quitGame.load()) {
		auto* bridge = DX12Bridge::GetSingleton();
		if (auto fence = bridge->SignalQueue())
			bridge->WaitForFenceOnCPU(fence);
	}
	if (hybrid && hybrid->usedDenoiser)
		UniversalDenoiser::GetReflections()->Shutdown();
	hybrid.reset();
	hybridWasActive = universalWasActive = universalFailed = false;
}

bool ScreenSpaceReflections::PrepareHybrid(std::array<ID3D11UnorderedAccessView*, 4>& a_outputs)
{
	if (!settings.EnableHybridRTFallback) {
		if (hybrid) {
			ReleaseHybrid();
			resetHistory = true;
		}
		hybridStatus = HybridStatus::Disabled;
		return false;
	}
	if (hybrid && hybrid->usedDenoiser && !settings.UseUniversalDenoiser) {
		UniversalDenoiser::GetReflections()->Shutdown();
		hybrid->usedDenoiser = false;
		universalFailed = false;
	}
	// Deferred setup initializes the shared bridge even when GI is disabled.
	auto* bridge = DX12Bridge::GetSingleton();
	const auto& caps = bridge->GetCapabilities();
	if (!bridge->IsReady() || !caps.dxr11 || !caps.sm66 || REL::Module::IsVR()) {
		hybridStatus = HybridStatus::Unsupported;
		return false;
	}
	if (!DX12ShaderCache::GetSingleton()->HasDXC()) {
		hybridStatus = HybridStatus::NoDXC;
		return false;
	}

	if (!hybridShadersRequested) {
		hybridShadersRequested = true;
		for (bool half : { settings.HalfRes, !settings.HalfRes }) {
			Util::AsyncShaderSet::Defines defines{ { "DYNAMIC_CUBEMAPS", "" }, { "SSR_HYBRID", "" } };
			if (half)
				defines.emplace_back("SSR_HALF", "");
			if (globals::features::skylighting.loaded)
				defines.emplace_back("SKYLIGHTING", "");
			if (globals::features::ibl.loaded)
				defines.emplace_back("IBL", "");
			pendingShaders.Add(traceShaders[half].hybridTrace, L"Data\\Shaders\\ScreenSpaceReflections\\specularGI.cs.hlsl", std::move(defines));
		}
	}
	if (!traceShaders[settings.HalfRes].hybridTrace) {
		hybridStatus = pendingShaders.Pending() ? HybridStatus::Compiling : HybridStatus::ShaderFailure;
		return false;
	}

	if (!hybrid) {
		hybrid = std::make_unique<HybridResources>();
		auto* device = bridge->GetDevice();
		auto* rt = DX12RayTracing::GetSingleton();
		if (!rt->Initialize() || !rt->IsAvailable())
			hybrid->failure = HybridStatus::NoTLAS;
		else if (!hybrid->CreatePipeline(device))
			hybrid->failure = HybridStatus::ShaderFailure;
		else if (!hybrid->CreateTextures(device, *texRawTrace))
			hybrid->failure = HybridStatus::InteropFailure;
	}
	if (hybrid->failure != HybridStatus::Inactive) {
		hybridStatus = hybrid->failure;
		return false;
	}

	if (!DX12RayTracing::GetSingleton()->IsAvailable()) {
		hybridStatus = HybridStatus::NoTLAS;
		return false;
	}

	a_outputs[1] = hybrid->raw.GetUAV();
	a_outputs[2] = hybrid->depth.GetUAV();
	a_outputs[3] = hybrid->surface.GetUAV();
	return true;
}

void ScreenSpaceReflections::DispatchHybrid(uint32_t a_width, uint32_t a_height)
{
	auto* rt = DX12RayTracing::GetSingleton();
	const auto& shared = globals::state->GetSharedData();
	const auto& camera = globals::game::frameBufferCached;
	const uint32_t frame = globals::state->frameCount;
	const uint32_t w = settings.HalfRes ? (a_width + 1) / 2 : a_width;
	const uint32_t h = settings.HalfRes ? (a_height + 1) / 2 : a_height;
	const bool reuse = rt->HasTLASForFrame(frame);
	DX12RayTracing::FrameSceneInput scene{};
	if (!reuse) {
		// The native-depth plane comes directly from the SSR Bayer receivers.
		// Stage resident exterior proxies only if GI hasn't already done so.
		scene.frameIndex = frame;
		scene.d3d11Context = globals::d3d::context;
		scene.depthR32Resource12 = hybrid->depth.GetResource12();
		scene.depthWidth = hybrid->depth.GetDesc().Width;
		scene.depthHeight = hybrid->depth.GetDesc().Height;
		scene.frameDim = { static_cast<float>(w), static_cast<float>(h) };
		scene.cameraData = shared.CameraData;
		scene.cameraPosAbs = camera.GetCameraPosAdjust();
		scene.cameraViewProjInverse = camera.GetCameraViewProjInverse();
		scene.reverseZ = globals::features::reverseZ.loaded;
		scene.isInterior = shared.InInterior != 0;
		if (!scene.isInterior)
			scene.worldProxy = globals::features::streamLOD.GetRayTracingSceneProxy();
		scene.useWorldSceneProxy = scene.worldProxy.valid;
		rt->PrepareStageFromD3D11(scene);
	}

	HybridConstants constants{
		camera.GetCameraViewProjInverse(),
		a_width, a_height, frame, settings.HalfRes,
		settings.HybridRTMaxRoughness, settings.HybridRTMaxDistance, settings.MaxTraceRoughness, globals::features::reverseZ.loaded,
		shared.DirLightDirection, shared.DirLightColor,
		shared.AmbientSHR, shared.AmbientSHG, shared.AmbientSHB,
		settings.SpecularMult, settings.NormalBias, settings.BRDFBias, 16.f * shared.RcpPreExposure
	};
	constants.sunDirection.w = shared.InInterior ? 0.f : 1.f;

	bool dispatched = false;
	const bool ok = DX12Bridge::GetSingleton()->ExecuteComputePass([&](ID3D12GraphicsCommandList4* cmd) {
		hybrid->depth.Transition(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (reuse || rt->RecordBuildAccelerationStructures(cmd, scene)) {
			const auto tlas = rt->GetTLASGPUAddress();
			auto* instances = rt->GetInstanceInfoResource();
			if (tlas && instances && rt->GetInstanceInfoCount()) {
				hybrid->raw.Transition(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				hybrid->surface.Transition(cmd, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				hybrid->resolved.Transition(cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				ID3D12DescriptorHeap* heaps[] = { hybrid->descriptors.get() };
				cmd->SetDescriptorHeaps(1, heaps);
				cmd->SetComputeRootSignature(hybrid->root.get());
				cmd->SetPipelineState(hybrid->pipeline.get());
				cmd->SetComputeRoot32BitConstants(0, kRootWords, &constants, 0);
				cmd->SetComputeRootShaderResourceView(1, tlas);
				cmd->SetComputeRootShaderResourceView(2, instances->GetGPUVirtualAddress());
				cmd->SetComputeRootDescriptorTable(3, hybrid->descriptors->GetGPUDescriptorHandleForHeapStart());
				cmd->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
				dispatched = true;
				hybrid->resolved.Transition(cmd, D3D12_RESOURCE_STATE_COMMON);
				hybrid->surface.Transition(cmd, D3D12_RESOURCE_STATE_COMMON);
				hybrid->raw.Transition(cmd, D3D12_RESOURCE_STATE_COMMON);
			}
		}
		hybrid->depth.Transition(cmd, D3D12_RESOURCE_STATE_COMMON);
	});
	hybrid->submitted = true;
	if (!ok) {
		if (!reuse)
			rt->InvalidateTLAS(frame);
		hybridStatus = hybrid->failure = HybridStatus::SubmissionFailure;
	} else {
		hybridStatus = dispatched ? HybridStatus::Active : HybridStatus::NoTLAS;
	}
	if (hybridStatus == HybridStatus::Active && settings.UseUniversalDenoiser)
		hybrid->usedDenoiser = true;
}
