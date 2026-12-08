#include "DX12RayTracing.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <format>

#include "DX12Bridge.h"
#include "DX12ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"

namespace
{
	constexpr uint64_t AlignUp(uint64_t a_value, uint64_t a_alignment) noexcept
	{
		return (a_value + a_alignment - 1ull) & ~(a_alignment - 1ull);
	}

	constexpr float kTerrainHalfExtent = 16384.0f;  // +/- 16384 Skyrim units (~234m) centered on snapped camera XY
	constexpr float kTerrainSnapStep = 512.0f;      // 1 grid cell = 32768 / 64 = 512 units
	constexpr float kCoarseProxyMaxDist = 65536.0f;
	constexpr float kStaticMeshMaxDist = 65536.0f;

	struct PackedStaticVertexPrefix
	{
		float posX;
		float posY;
		float posZ;
		uint32_t packedNormal;
		uint32_t packedUv;
		uint32_t packedColor;
	};
	static_assert(sizeof(PackedStaticVertexPrefix) == 24u);

	void FillIdentityTransform(float (&a_out)[3][4], float a_tx = 0.0f, float a_ty = 0.0f, float a_tz = 0.0f) noexcept
	{
		a_out[0][0] = 1.0f;
		a_out[0][1] = 0.0f;
		a_out[0][2] = 0.0f;
		a_out[0][3] = a_tx;

		a_out[1][0] = 0.0f;
		a_out[1][1] = 1.0f;
		a_out[1][2] = 0.0f;
		a_out[1][3] = a_ty;

		a_out[2][0] = 0.0f;
		a_out[2][1] = 0.0f;
		a_out[2][2] = 1.0f;
		a_out[2][3] = a_tz;
	}

	void FillScaleTranslateTransform(float (&a_out)[3][4], float a_scale, float a_tx, float a_ty, float a_tz) noexcept
	{
		a_out[0][0] = a_scale;
		a_out[0][1] = 0.0f;
		a_out[0][2] = 0.0f;
		a_out[0][3] = a_tx;

		a_out[1][0] = 0.0f;
		a_out[1][1] = a_scale;
		a_out[1][2] = 0.0f;
		a_out[1][3] = a_ty;

		a_out[2][0] = 0.0f;
		a_out[2][1] = 0.0f;
		a_out[2][2] = a_scale;
		a_out[2][3] = a_tz;
	}

	// Converts a row-vector SimpleMath::Matrix (WorldSceneProxy representativeTransform)
	// into a DXR column-vector 3x4 row-major transform in camera-relative world space.
	bool FillCameraRelativeTransform(float (&a_out)[3][4], const float4x4& a_worldMat, const float4& a_camPosAbs) noexcept
	{
		a_out[0][0] = a_worldMat._11;
		a_out[0][1] = a_worldMat._21;
		a_out[0][2] = a_worldMat._31;
		a_out[0][3] = a_worldMat._41 - a_camPosAbs.x;

		a_out[1][0] = a_worldMat._12;
		a_out[1][1] = a_worldMat._22;
		a_out[1][2] = a_worldMat._32;
		a_out[1][3] = a_worldMat._42 - a_camPosAbs.y;

		a_out[2][0] = a_worldMat._13;
		a_out[2][1] = a_worldMat._23;
		a_out[2][2] = a_worldMat._33;
		a_out[2][3] = a_worldMat._43 - a_camPosAbs.z;

		for (int r = 0; r < 3; ++r) {
			for (int c = 0; c < 4; ++c) {
				if (!std::isfinite(a_out[r][c]))
					return false;
			}
		}

		// Reject degenerate zero-scale basis rows that would corrupt BVH AABBs.
		const float row0Sq = a_out[0][0] * a_out[0][0] + a_out[0][1] * a_out[0][1] + a_out[0][2] * a_out[0][2];
		const float row1Sq = a_out[1][0] * a_out[1][0] + a_out[1][1] * a_out[1][1] + a_out[1][2] * a_out[1][2];
		const float row2Sq = a_out[2][0] * a_out[2][0] + a_out[2][1] * a_out[2][1] + a_out[2][2] * a_out[2][2];
		return row0Sq > 1e-6f && row1Sq > 1e-6f && row2Sq > 1e-6f;
	}

	void BuildUnitIcosahedron(std::array<float3, 12>& a_outVerts, std::array<uint32_t, 60>& a_outIndices) noexcept
	{
		constexpr float phi = 1.6180339887498948f;
		const float invLen = 1.0f / std::sqrt(1.0f + phi * phi);
		const float a = invLen;
		const float b = phi * invLen;

		a_outVerts = { {
			{ -a, b, 0.0f },
			{ a, b, 0.0f },
			{ -a, -b, 0.0f },
			{ a, -b, 0.0f },
			{ 0.0f, -a, b },
			{ 0.0f, a, b },
			{ 0.0f, -a, -b },
			{ 0.0f, a, -b },
			{ b, 0.0f, -a },
			{ b, 0.0f, a },
			{ -b, 0.0f, -a },
			{ -b, 0.0f, a },
		} };

		a_outIndices = { { 0, 11, 5, 0, 5, 1, 0, 1, 7, 0, 7, 10, 0, 10, 11,
			1, 5, 9, 5, 11, 4, 11, 10, 2, 10, 7, 6, 7, 1, 8,
			3, 9, 4, 3, 4, 2, 3, 2, 6, 3, 6, 8, 3, 8, 9,
			4, 9, 5, 2, 4, 11, 6, 2, 10, 8, 6, 7, 9, 8, 1 } };
	}

	void TransitionResource(
		ID3D12GraphicsCommandList* a_cmdList,
		ID3D12Resource* a_resource,
		D3D12_RESOURCE_STATES& a_trackedState,
		D3D12_RESOURCE_STATES a_targetState)
	{
		if (!a_cmdList || !a_resource || a_trackedState == a_targetState)
			return;
		const D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(a_resource, a_trackedState, a_targetState);
		a_cmdList->ResourceBarrier(1u, &barrier);
		a_trackedState = a_targetState;
	}

	void EmitUavBarrier(ID3D12GraphicsCommandList* a_cmdList, ID3D12Resource* a_resource = nullptr)
	{
		const D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::UAV(a_resource);
		a_cmdList->ResourceBarrier(1u, &barrier);
	}
}  // namespace

DX12RayTracing* DX12RayTracing::GetSingleton()
{
	static DX12RayTracing instance;
	return &instance;
}

DX12RayTracing::~DX12RayTracing()
{
	if (globals::game::quitGame.load(std::memory_order_relaxed))
		return;
	Shutdown(false);
}

void DX12RayTracing::WaitForIdle()
{
	if (globals::game::quitGame.load(std::memory_order_relaxed))
		return;
	if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
		const uint64_t val = bridge->SignalQueue();
		if (val > 0u)
			bridge->WaitForFenceOnCPU(val, 2000u);
	}
}

bool DX12RayTracing::Initialize()
{
	std::scoped_lock lock(stateMutex);

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady()) {
		lastError = "DX12Bridge not ready";
		return false;
	}

	const auto& caps = bridge->GetCapabilities();
	ID3D12Device5* device5 = bridge->GetDevice5();
	if (!caps.dxr11 || !caps.sm66 || !device5) {
		if (!initAttempted) {
			initAttempted = true;
			logger::info("[DX12RayTracing] Hardware DXR 1.1 unavailable (dxr11={}, sm66={}, device5={}); using software hybrid fallback",
				caps.dxr11, caps.sm66, device5 != nullptr);
		}
		lastError = std::format("GPU lacks DXR 1.1 / SM 6.6 (dxr11={}, sm66={}, device5={})",
			caps.dxr11, caps.sm66, device5 != nullptr);
		return false;
	}

	// Recover proxy compute PSO cleanly after ClearShaderCache() / RestoreDefaultSettings().
	if (available) {
		if (proxyPipelineReady)
			return true;
		if (!EnsureProxyComputePipeline(device5)) {
			logger::warn("[DX12RayTracing] Proxy geometry compute pipeline reload failed ({})", lastError);
			return false;
		}
		lastError.clear();
		return true;
	}

	if (initAttempted)
		return false;
	initAttempted = true;

	auto* shaderCache = DX12ShaderCache::GetSingleton();
	if (!shaderCache || !shaderCache->EnsureInitialized()) {
		lastError = "Runtime DXC (dxcompiler.dll) unavailable";
		logger::info("[DX12RayTracing] Runtime DXC (dxcompiler.dll) unavailable; inline ray tracing disabled (software hybrid fallback active)");
		return false;
	}

	if (!EnsureProxyComputePipeline(device5)) {
		logger::warn("[DX12RayTracing] Proxy geometry compute pipeline failed ({}); inline ray tracing disabled", lastError);
		return false;
	}

	if (!CreateStaticResources(device5)) {
		if (lastError.empty())
			lastError = "Static acceleration structure resource allocation failed";
		logger::warn("[DX12RayTracing] Static acceleration structure resource allocation failed; inline ray tracing disabled");
		return false;
	}

	available = true;
	stats.dxrAvailable = true;
	lastError.clear();
	RecomputeMemoryStatsLocked();
	logger::info("[DX12RayTracing] DXR 1.1 Inline Ray Tracing (RayQuery) ready on '{}' (budget={} MB)",
		caps.adapterName, memoryBudgetBytes / (1024ull * 1024ull));
	return true;
}

void DX12RayTracing::Shutdown(bool a_waitForGpu)
{
	std::scoped_lock lock(stateMutex);

	if (a_waitForGpu)
		WaitForIdle();

	if (proxyCbUploadRing && proxyCbMapped)
		proxyCbUploadRing->Unmap(0u, nullptr);
	proxyCbMapped = nullptr;
	proxyCbUploadRing = nullptr;

	for (uint32_t i = 0u; i < kFrameRingSize; ++i) {
		if (tlasInstanceUploadRing[i] && tlasInstanceMapped[i])
			tlasInstanceUploadRing[i]->Unmap(0u, nullptr);
		tlasInstanceMapped[i] = nullptr;
		tlasInstanceUploadRing[i] = nullptr;

		if (instanceInfoUploadRing[i] && instanceInfoMapped[i])
			instanceInfoUploadRing[i]->Unmap(0u, nullptr);
		instanceInfoMapped[i] = nullptr;
		instanceInfoUploadRing[i] = nullptr;
	}

	staticBlasCache.clear();
	pendingStaticUploads.clear();
	cachedCoarseProxies.clear();
	d3d11StagingBuf = nullptr;
	d3d11StagingCapacity = 0u;
	loggedCoarseReadbackWarning = false;

	tlasBuffer = nullptr;
	tlasBytes = 0u;
	scratchBuffer = nullptr;
	scratchBytes = 0u;

	icoBlas = nullptr;
	icoUpload = nullptr;
	icoIB = nullptr;
	icoVB = nullptr;
	icoBlasBytes = 0u;
	icoGeoUploaded = false;
	icosahedronBlasBuilt = false;

	terrainBlas = nullptr;
	terrainIBUpload = nullptr;
	terrainIB = nullptr;
	terrainVB = nullptr;
	terrainBlasBytes = 0u;
	terrainIBUploaded = false;
	terrainBlasBuilt = false;
	terrainVBState = D3D12_RESOURCE_STATE_COMMON;

	nearFieldBlas = nullptr;
	nearFieldVB = nullptr;
	nearFieldBlasBytes = 0u;
	nearFieldBlasBuilt = false;
	nearFieldVBState = D3D12_RESOURCE_STATE_COMMON;

	proxyDescHeap = nullptr;
	proxyPSO = nullptr;
	proxyRootSig = nullptr;
	proxyPipelineReady = false;
	proxyPipelineAttempted = false;

	available = false;
	initAttempted = false;
	tlasValid = false;
	activeInstanceCount = 0u;
	activeWorldspaceId = 0u;
	lastProxyRevision = 0u;
	lastTerrainRevision = 0u;
	hasLastTerrainSnap = false;
	lastError.clear();
	stats = {};
}

void DX12RayTracing::ResetScene(bool a_waitForGpu)
{
	std::scoped_lock lock(stateMutex);
	if (a_waitForGpu)
		WaitForIdle();

	staticBlasCache.clear();
	pendingStaticUploads.clear();
	cachedCoarseProxies.clear();
	terrainBlasBuilt = false;
	nearFieldBlasBuilt = false;
	tlasValid = false;
	activeWorldspaceId = 0u;
	lastProxyRevision = 0u;
	lastTerrainRevision = 0u;
	hasLastTerrainSnap = false;
	activeInstanceCount = 0u;
	RecomputeMemoryStatsLocked();
}

void DX12RayTracing::ClearShaderCache()
{
	std::scoped_lock lock(stateMutex);
	WaitForIdle();
	proxyPSO = nullptr;
	proxyRootSig = nullptr;
	proxyPipelineReady = false;
	proxyPipelineAttempted = false;
	lastError.clear();
	if (!available)
		initAttempted = false;
}

bool DX12RayTracing::IsAvailable() const
{
	std::scoped_lock lock(stateMutex);
	return available;
}

bool DX12RayTracing::IsTLASValid() const
{
	std::scoped_lock lock(stateMutex);
	return available && tlasValid && tlasBuffer != nullptr;
}

void DX12RayTracing::SetMemoryBudgetMB(uint32_t a_budgetMB)
{
	std::scoped_lock lock(stateMutex);
	const uint32_t clamped = std::clamp(a_budgetMB, kMinBudgetMB, kMaxBudgetMB);
	memoryBudgetBytes = static_cast<uint64_t>(clamped) * 1024ull * 1024ull;
	stats.budgetBytes = memoryBudgetBytes;
}

D3D12_GPU_VIRTUAL_ADDRESS DX12RayTracing::GetTLASGPUAddress() const
{
	std::scoped_lock lock(stateMutex);
	return (available && tlasValid && tlasBuffer) ? tlasBuffer->GetGPUVirtualAddress() : 0ull;
}

ID3D12Resource* DX12RayTracing::GetTLASResource() const
{
	std::scoped_lock lock(stateMutex);
	return (available && tlasValid) ? tlasBuffer.get() : nullptr;
}

ID3D12Resource* DX12RayTracing::GetInstanceInfoResource() const
{
	std::scoped_lock lock(stateMutex);
	return (available && tlasValid) ? instanceInfoUploadRing[lastSubmittedRingIndex].get() : nullptr;
}

uint32_t DX12RayTracing::GetInstanceInfoCount() const
{
	std::scoped_lock lock(stateMutex);
	return (available && tlasValid) ? activeInstanceCount : 0u;
}

DX12RayTracing::Stats DX12RayTracing::GetStats() const
{
	std::scoped_lock lock(stateMutex);
	return stats;
}

std::string DX12RayTracing::GetLastError() const
{
	std::scoped_lock lock(stateMutex);
	return lastError;
}

bool DX12RayTracing::EnsureBuffer12(
	ID3D12Device* a_device,
	winrt::com_ptr<ID3D12Resource>& a_outBuf,
	uint64_t a_byteSize,
	D3D12_HEAP_TYPE a_heapType,
	D3D12_RESOURCE_FLAGS a_flags,
	D3D12_RESOURCE_STATES a_initialState,
	const wchar_t* a_debugName)
{
	if (!a_device || a_byteSize == 0u)
		return false;

	const CD3DX12_HEAP_PROPERTIES heapProps(a_heapType);
	const CD3DX12_RESOURCE_DESC bufDesc = CD3DX12_RESOURCE_DESC::Buffer(a_byteSize, a_flags);
	const HRESULT hr = a_device->CreateCommittedResource(
		&heapProps,
		D3D12_HEAP_FLAG_NONE,
		&bufDesc,
		a_initialState,
		nullptr,
		IID_PPV_ARGS(a_outBuf.put()));
	if (FAILED(hr) || !a_outBuf) {
		logger::error("[DX12RayTracing] CreateCommittedResource failed (bytes={}, HRESULT=0x{:08X})",
			a_byteSize, static_cast<uint32_t>(hr));
		a_outBuf = nullptr;
		return false;
	}
	if (a_debugName)
		a_outBuf->SetName(a_debugName);
	return true;
}

bool DX12RayTracing::EnsureScratchBuffer(ID3D12Device5* a_device, uint64_t a_requiredBytes)
{
	const uint64_t aligned = AlignUp(std::max<uint64_t>(a_requiredBytes, 65536ull), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
	if (scratchBuffer && scratchBytes >= aligned)
		return true;

	if (scratchBuffer)
		WaitForIdle();

	const uint64_t allocBytes = std::max(aligned, scratchBytes * 2ull);
	winrt::com_ptr<ID3D12Resource> newScratch;
	if (!EnsureBuffer12(
			a_device,
			newScratch,
			allocBytes,
			D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
			L"DX12RayTracing::ScratchBuffer")) {
		lastError = "Scratch buffer allocation failed";
		return false;
	}
	scratchBuffer = std::move(newScratch);
	scratchBytes = allocBytes;
	return true;
}

bool DX12RayTracing::EnsureProxyComputePipeline(ID3D12Device5* a_device)
{
	if (proxyPipelineReady)
		return true;
	if (proxyPipelineAttempted)
		return false;
	proxyPipelineAttempted = true;

	// Root signature for BuildProxyGeometry_SM66.cs.hlsl: b0 (CBV), t0..t1 (2 SRVs), u0..u1 (2 raw UAVs), s0 (linear clamp).
	CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
	CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

	std::array<CD3DX12_ROOT_PARAMETER1, 3> params{};
	params[0].InitAsConstantBufferView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
	params[1].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
	params[2].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

	CD3DX12_STATIC_SAMPLER_DESC linearSampler(
		0u,
		D3D12_FILTER_MIN_MAG_MIP_LINEAR,
		D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
		D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
		D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

	CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
	rootDesc.Init_1_1(static_cast<UINT>(params.size()), params.data(), 1u, &linearSampler, D3D12_ROOT_SIGNATURE_FLAG_NONE);

	winrt::com_ptr<ID3DBlob> serializedSig;
	winrt::com_ptr<ID3DBlob> errorBlob;
	HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, serializedSig.put(), errorBlob.put());
	if (FAILED(hr) || !serializedSig) {
		lastError = std::format("Proxy root signature serialization failed (0x{:08X})", static_cast<uint32_t>(hr));
		logger::error("[DX12RayTracing] Failed to serialize proxy root signature (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return false;
	}

	hr = a_device->CreateRootSignature(0u, serializedSig->GetBufferPointer(), serializedSig->GetBufferSize(), IID_PPV_ARGS(proxyRootSig.put()));
	if (FAILED(hr) || !proxyRootSig) {
		lastError = std::format("Proxy CreateRootSignature failed (0x{:08X})", static_cast<uint32_t>(hr));
		logger::error("[DX12RayTracing] CreateRootSignature for proxy builder failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
		return false;
	}
	proxyRootSig->SetName(L"DX12RayTracing::ProxyRootSignature");

	auto* shaderCache = DX12ShaderCache::GetSingleton();
	if (!shaderCache || !shaderCache->EnsureInitialized()) {
		lastError = "Runtime DXC unavailable for BuildProxyGeometry_SM66";
		proxyRootSig = nullptr;
		return false;
	}
	const DX12ShaderBlob dxilBlob = shaderCache->CompileFromFile(
		L"Data\\Shaders\\RayTracedGI\\BuildProxyGeometry_SM66.cs.hlsl",
		"main",
		"cs_6_6",
		{});
	if (!dxilBlob.IsValid()) {
		lastError = "BuildProxyGeometry_SM66.cs.hlsl DXC compile failed";
		logger::warn("[DX12RayTracing] BuildProxyGeometry_SM66.cs.hlsl failed to compile via DXC");
		proxyRootSig = nullptr;
		return false;
	}

	proxyPSO = shaderCache->CreateComputePipelineState(proxyRootSig.get(), dxilBlob, L"DX12RayTracing::ProxyBuildPSO", a_device);
	if (!proxyPSO) {
		lastError = "BuildProxyGeometry_SM66 CreateComputePipelineState failed";
		proxyRootSig = nullptr;
		return false;
	}

	if (!proxyDescHeap) {
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.NumDescriptors = kFrameRingSize * 4u;  // 2 SRVs + 2 UAVs per ring slot
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(proxyDescHeap.put()));
		if (FAILED(hr) || !proxyDescHeap) {
			lastError = std::format("Proxy descriptor heap creation failed (0x{:08X})", static_cast<uint32_t>(hr));
			proxyPSO = nullptr;
			proxyRootSig = nullptr;
			return false;
		}
		proxyDescHeap->SetName(L"DX12RayTracing::ProxyDescriptorHeap");
		descStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
	}

	proxyPipelineReady = true;
	return true;
}

bool DX12RayTracing::CreateStaticResources(ID3D12Device5* a_device)
{
	// 1. Proxy CB ring (2 dispatches per frame x kFrameRingSize slots)
	proxyCbSlotStride = static_cast<uint32_t>(AlignUp(sizeof(ProxyBuildCB), 256ull));
	const uint64_t cbBytes = static_cast<uint64_t>(proxyCbSlotStride) * (kFrameRingSize * 2u);
	if (!EnsureBuffer12(a_device, proxyCbUploadRing, cbBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12RayTracing::ProxyCbUploadRing"))
		return false;
	const D3D12_RANGE emptyRead{ 0u, 0u };
	void* mapped = nullptr;
	if (FAILED(proxyCbUploadRing->Map(0u, &emptyRead, &mapped)) || !mapped)
		return false;
	proxyCbMapped = static_cast<uint8_t*>(mapped);

	// 2. Near-field depth-surface proxy vertex buffer + BLAS
	const uint64_t nearFieldVbBytes = static_cast<uint64_t>(kNearFieldVertexCount) * sizeof(float3);
	if (!EnsureBuffer12(a_device, nearFieldVB, nearFieldVbBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, L"DX12RayTracing::NearFieldProxyVB"))
		return false;
	nearFieldVBState = D3D12_RESOURCE_STATE_COMMON;

	D3D12_RAYTRACING_GEOMETRY_DESC nearGeo{};
	nearGeo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	nearGeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	nearGeo.Triangles.VertexBuffer.StartAddress = nearFieldVB->GetGPUVirtualAddress();
	nearGeo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
	nearGeo.Triangles.VertexCount = kNearFieldVertexCount;
	nearGeo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS nearInputs{};
	nearInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	nearInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	nearInputs.NumDescs = 1u;
	nearInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	nearInputs.pGeometryDescs = &nearGeo;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO nearPrebuild{};
	a_device->GetRaytracingAccelerationStructurePrebuildInfo(&nearInputs, &nearPrebuild);
	nearFieldBlasBytes = AlignUp(nearPrebuild.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
	if (!EnsureBuffer12(a_device, nearFieldBlas, nearFieldBlasBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12RayTracing::NearFieldBLAS"))
		return false;

	// 3. Terrain heightfield proxy VB, static IB, + BLAS
	const uint64_t terrainVbBytes = static_cast<uint64_t>(kTerrainVertexCount) * sizeof(float3);
	const uint64_t terrainIbBytes = static_cast<uint64_t>(kTerrainIndexCount) * sizeof(uint32_t);
	if (!EnsureBuffer12(a_device, terrainVB, terrainVbBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON, L"DX12RayTracing::TerrainProxyVB") ||
		!EnsureBuffer12(a_device, terrainIB, terrainIbBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, L"DX12RayTracing::TerrainProxyIB") ||
		!EnsureBuffer12(a_device, terrainIBUpload, terrainIbBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12RayTracing::TerrainProxyIBUpload"))
		return false;
	terrainVBState = D3D12_RESOURCE_STATE_COMMON;
	terrainIBUploaded = false;

	{
		void* ibPtr = nullptr;
		if (FAILED(terrainIBUpload->Map(0u, &emptyRead, &ibPtr)) || !ibPtr)
			return false;
		auto* dst = static_cast<uint32_t*>(ibPtr);
		size_t idx = 0u;
		for (uint32_t y = 0u; y < kProxyQuadDim; ++y) {
			for (uint32_t x = 0u; x < kProxyQuadDim; ++x) {
				const uint32_t i00 = y * kProxyGridDim + x;
				const uint32_t i10 = i00 + 1u;
				const uint32_t i01 = i00 + kProxyGridDim;
				const uint32_t i11 = i01 + 1u;
				dst[idx++] = i00;
				dst[idx++] = i10;
				dst[idx++] = i11;
				dst[idx++] = i00;
				dst[idx++] = i11;
				dst[idx++] = i01;
			}
		}
		terrainIBUpload->Unmap(0u, nullptr);
	}

	D3D12_RAYTRACING_GEOMETRY_DESC terrainGeo{};
	terrainGeo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	terrainGeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	terrainGeo.Triangles.VertexBuffer.StartAddress = terrainVB->GetGPUVirtualAddress();
	terrainGeo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
	terrainGeo.Triangles.VertexCount = kTerrainVertexCount;
	terrainGeo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	terrainGeo.Triangles.IndexBuffer = terrainIB->GetGPUVirtualAddress();
	terrainGeo.Triangles.IndexCount = kTerrainIndexCount;
	terrainGeo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS terrainInputs{};
	terrainInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	terrainInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	terrainInputs.NumDescs = 1u;
	terrainInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	terrainInputs.pGeometryDescs = &terrainGeo;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO terrainPrebuild{};
	a_device->GetRaytracingAccelerationStructurePrebuildInfo(&terrainInputs, &terrainPrebuild);
	terrainBlasBytes = AlignUp(terrainPrebuild.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
	if (!EnsureBuffer12(a_device, terrainBlas, terrainBlasBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12RayTracing::TerrainBLAS"))
		return false;

	// 4. Shared unit icosahedron VB/IB + BLAS (for coarse WorldProxyPrimitive spheres)
	constexpr uint64_t icoVbBytes = static_cast<uint64_t>(kIcoVertexCount) * sizeof(float3);
	constexpr uint64_t icoIbBytes = static_cast<uint64_t>(kIcoIndexCount) * sizeof(uint32_t);
	constexpr uint64_t icoUploadBytes = AlignUp(icoVbBytes, 16ull) + icoIbBytes;
	if (!EnsureBuffer12(a_device, icoVB, icoVbBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, L"DX12RayTracing::IcoProxyVB") ||
		!EnsureBuffer12(a_device, icoIB, icoIbBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, L"DX12RayTracing::IcoProxyIB") ||
		!EnsureBuffer12(a_device, icoUpload, icoUploadBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, L"DX12RayTracing::IcoProxyUpload"))
		return false;
	icoGeoUploaded = false;
	icosahedronBlasBuilt = false;

	{
		std::array<float3, kIcoVertexCount> verts{};
		std::array<uint32_t, kIcoIndexCount> indices{};
		BuildUnitIcosahedron(verts, indices);

		void* ptr = nullptr;
		if (FAILED(icoUpload->Map(0u, &emptyRead, &ptr)) || !ptr)
			return false;
		auto* dstBytes = static_cast<uint8_t*>(ptr);
		std::memcpy(dstBytes, verts.data(), icoVbBytes);
		std::memcpy(dstBytes + AlignUp(icoVbBytes, 16ull), indices.data(), icoIbBytes);
		icoUpload->Unmap(0u, nullptr);
	}

	D3D12_RAYTRACING_GEOMETRY_DESC icoGeo{};
	icoGeo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	icoGeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
	icoGeo.Triangles.VertexBuffer.StartAddress = icoVB->GetGPUVirtualAddress();
	icoGeo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
	icoGeo.Triangles.VertexCount = kIcoVertexCount;
	icoGeo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	icoGeo.Triangles.IndexBuffer = icoIB->GetGPUVirtualAddress();
	icoGeo.Triangles.IndexCount = kIcoIndexCount;
	icoGeo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS icoInputs{};
	icoInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	icoInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	icoInputs.NumDescs = 1u;
	icoInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	icoInputs.pGeometryDescs = &icoGeo;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO icoPrebuild{};
	a_device->GetRaytracingAccelerationStructurePrebuildInfo(&icoInputs, &icoPrebuild);
	icoBlasBytes = AlignUp(icoPrebuild.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
	if (!EnsureBuffer12(a_device, icoBlas, icoBlasBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12RayTracing::IcoProxyBLAS"))
		return false;

	// 5. TLAS buffer + triple-buffered instance descriptor & RTInstanceInfo upload rings
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
	tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	tlasInputs.NumDescs = kMaxTLASInstances;
	tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;

	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasPrebuild{};
	a_device->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasPrebuild);
	tlasBytes = AlignUp(tlasPrebuild.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
	if (!EnsureBuffer12(a_device, tlasBuffer, tlasBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, L"DX12RayTracing::SceneTLAS"))
		return false;

	const uint64_t instDescBytes = AlignUp(static_cast<uint64_t>(kMaxTLASInstances) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC), 256ull);
	const uint64_t instInfoBytes = AlignUp(static_cast<uint64_t>(kMaxTLASInstances) * sizeof(RTInstanceInfo), 256ull);

	for (uint32_t i = 0u; i < kFrameRingSize; ++i) {
		const std::wstring descName = std::format(L"DX12RayTracing::TLASInstances[{}]", i);
		const std::wstring infoName = std::format(L"DX12RayTracing::RTInstanceInfo[{}]", i);
		if (!EnsureBuffer12(a_device, tlasInstanceUploadRing[i], instDescBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, descName.c_str()) ||
			!EnsureBuffer12(a_device, instanceInfoUploadRing[i], instInfoBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, infoName.c_str()))
			return false;

		void* ptrDesc = nullptr;
		void* ptrInfo = nullptr;
		if (FAILED(tlasInstanceUploadRing[i]->Map(0u, &emptyRead, &ptrDesc)) || !ptrDesc ||
			FAILED(instanceInfoUploadRing[i]->Map(0u, &emptyRead, &ptrInfo)) || !ptrInfo)
			return false;
		tlasInstanceMapped[i] = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(ptrDesc);
		instanceInfoMapped[i] = static_cast<RTInstanceInfo*>(ptrInfo);
	}

	// 6. Initial shared scratch buffer large enough for near-field, terrain, icosahedron, static meshes, and TLAS builds
	const uint64_t initialScratch = std::max({ nearPrebuild.ScratchDataSizeInBytes,
		terrainPrebuild.ScratchDataSizeInBytes,
		icoPrebuild.ScratchDataSizeInBytes,
		tlasPrebuild.ScratchDataSizeInBytes,
		4ull * 1024ull * 1024ull });
	if (!EnsureScratchBuffer(a_device, initialScratch))
		return false;

	return true;
}

bool DX12RayTracing::EnsureStagingBuffer11(ID3D11Device* a_device11, uint32_t a_byteSize)
{
	if (!a_device11 || a_byteSize == 0u)
		return false;
	if (d3d11StagingBuf && d3d11StagingCapacity >= a_byteSize)
		return true;

	const uint32_t allocSize = static_cast<uint32_t>(AlignUp(std::max(a_byteSize, 262144u), 65536ull));
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = allocSize;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

	winrt::com_ptr<ID3D11Buffer> newBuf;
	if (FAILED(a_device11->CreateBuffer(&desc, nullptr, newBuf.put())) || !newBuf)
		return false;
	Util::SetResourceName(newBuf.get(), "DX12RayTracing::D3D11StagingReadback");
	d3d11StagingBuf = std::move(newBuf);
	d3d11StagingCapacity = allocSize;
	return true;
}

void DX12RayTracing::StageCoarsePrimitivesFromD3D11(const FrameSceneInput& a_input)
{
	const auto& wp = a_input.worldProxy;
	if (!wp.valid || !wp.proxyBoundsSRV || wp.proxyPrimitiveCount == 0u) {
		cachedCoarseProxies.clear();
		return;
	}
	if (wp.proxyRevision == lastProxyRevision && !cachedCoarseProxies.empty())
		return;

	winrt::com_ptr<ID3D11Resource> res;
	wp.proxyBoundsSRV->GetResource(res.put());
	if (!res)
		return;

	winrt::com_ptr<ID3D11Buffer> srcBuf;
	if (FAILED(res->QueryInterface(IID_PPV_ARGS(srcBuf.put()))) || !srcBuf)
		return;

	D3D11_BUFFER_DESC srcDesc{};
	srcBuf->GetDesc(&srcDesc);
	const uint32_t count = std::min<uint32_t>(wp.proxyPrimitiveCount, srcDesc.ByteWidth / static_cast<uint32_t>(sizeof(streamlod::WorldProxyPrimitive)));
	if (count == 0u)
		return;

	const uint32_t copyBytes = count * static_cast<uint32_t>(sizeof(streamlod::WorldProxyPrimitive));
	auto* dev11 = globals::d3d::device;
	if (!dev11 || !EnsureStagingBuffer11(dev11, copyBytes))
		return;

	D3D11_BOX box{ 0u, 0u, 0u, copyBytes, 1u, 1u };
	a_input.d3d11Context->CopySubresourceRegion(d3d11StagingBuf.get(), 0u, 0u, 0u, 0u, srcBuf.get(), 0u, &box);

	D3D11_MAPPED_SUBRESOURCE mapped{};
	const HRESULT mapHr = a_input.d3d11Context->Map(d3d11StagingBuf.get(), 0u, D3D11_MAP_READ, 0u, &mapped);
	if (FAILED(mapHr) || !mapped.pData) {
		if (!loggedCoarseReadbackWarning) {
			loggedCoarseReadbackWarning = true;
			logger::warn("[DX12RayTracing] Staging readback of Dynamic LOD coarse proxies failed (count={}, HRESULT=0x{:08X})",
				count, static_cast<uint32_t>(mapHr));
		}
		return;
	}

	const auto* srcPrims = static_cast<const streamlod::WorldProxyPrimitive*>(mapped.pData);
	cachedCoarseProxies.clear();
	cachedCoarseProxies.reserve(count);
	for (uint32_t i = 0u; i < count; ++i) {
		const auto& p = srcPrims[i];
		if (!std::isfinite(p.centerRadius.x) || !std::isfinite(p.centerRadius.y) ||
			!std::isfinite(p.centerRadius.z) || !std::isfinite(p.centerRadius.w) ||
			p.centerRadius.w <= 1.0f)
			continue;
		CachedCoarseProxy cp{};
		cp.centerX = p.centerRadius.x;
		cp.centerY = p.centerRadius.y;
		cp.centerZ = p.centerRadius.z;
		cp.radius = p.centerRadius.w;
		cp.albedoR = std::clamp(p.albedoEmissive.x, 0.0f, 4.0f);
		cp.albedoG = std::clamp(p.albedoEmissive.y, 0.0f, 4.0f);
		cp.albedoB = std::clamp(p.albedoEmissive.z, 0.0f, 4.0f);
		cp.emissive = std::max(0.0f, p.albedoEmissive.w);
		cachedCoarseProxies.push_back(cp);
	}
	a_input.d3d11Context->Unmap(d3d11StagingBuf.get(), 0u);
	lastProxyRevision = wp.proxyRevision;
}

void DX12RayTracing::StageStaticMeshesFromD3D11(const FrameSceneInput& a_input)
{
	const auto& wp = a_input.worldProxy;
	if (!wp.valid || wp.meshRefs.empty() || !a_input.d3d11Context || !globals::d3d::device)
		return;

	// Rank uncached candidate meshes by distance to camera, respecting per-frame upload budget.
	struct Candidate
	{
		size_t refIndex;
		float distSq;
		StaticMeshKey key;
	};
	std::vector<Candidate> candidates;
	candidates.reserve(wp.meshRefs.size());

	for (size_t i = 0u; i < wp.meshRefs.size(); ++i) {
		const auto& ref = wp.meshRefs[i];
		if (!ref.vertexBuffer || !ref.indexBuffer || ref.vertexStride != sizeof(PackedStaticVertexPrefix))
			continue;
		if (ref.vertexCount < 3u || ref.indexCount < 3u || (ref.indexCount % 3u) != 0u)
			continue;
		if (ref.indexCount / 3u > kMaxStaticTrianglesPerMesh)
			continue;

		float probeXform[3][4];
		if (!FillCameraRelativeTransform(probeXform, ref.representativeTransform, a_input.cameraPosAbs))
			continue;

		const float boundRadius = std::max(ref.boundCenterRadius.w, 16.0f);
		const float dx = probeXform[0][3];
		const float dy = probeXform[1][3];
		const float dz = probeXform[2][3];
		const float distSq = dx * dx + dy * dy + dz * dz;
		const float maxAllow = kStaticMeshMaxDist + boundRadius;
		if (distSq > maxAllow * maxAllow)
			continue;

		StaticMeshKey key{
			.worldspaceId = wp.worldspaceId,
			.variantId = ref.variantId,
			.lodTier = ref.lodTier,
			.vertexCount = ref.vertexCount,
			.indexCount = ref.indexCount
		};

		if (auto it = staticBlasCache.find(key); it != staticBlasCache.end()) {
			it->second.lastUsedFrame = a_input.frameIndex;
			it->second.representativeTransform = ref.representativeTransform;
			it->second.albedoEmissive = ref.albedoEmissive;
			it->second.boundingRadius = boundRadius;
			continue;
		}

		// Skip if already queued in pendingStaticUploads.
		const bool alreadyQueued = std::ranges::any_of(pendingStaticUploads, [&](const PendingStaticUpload& p) { return p.key == key; });
		if (!alreadyQueued)
			candidates.push_back({ i, distSq, key });
	}

	if (candidates.empty())
		return;

	const uint32_t budgetCount = std::min<uint32_t>(kMaxStaticBuildsPerFrame, static_cast<uint32_t>(candidates.size()));
	std::partial_sort(
		candidates.begin(),
		candidates.begin() + budgetCount,
		candidates.end(),
		[](const Candidate& a, const Candidate& b) { return a.distSq < b.distSq; });

	for (uint32_t c = 0u; c < budgetCount; ++c) {
		const auto& ref = wp.meshRefs[candidates[c].refIndex];

		D3D11_BUFFER_DESC vbDesc{};
		D3D11_BUFFER_DESC ibDesc{};
		ref.vertexBuffer->GetDesc(&vbDesc);
		ref.indexBuffer->GetDesc(&ibDesc);

		const uint64_t vbOffset = static_cast<uint64_t>(ref.baseVertex) * ref.vertexStride;
		const uint64_t vbBytes = static_cast<uint64_t>(ref.vertexCount) * ref.vertexStride;
		const uint64_t ibOffset = static_cast<uint64_t>(ref.startIndex) * sizeof(uint32_t);
		const uint64_t ibBytes = static_cast<uint64_t>(ref.indexCount) * sizeof(uint32_t);

		if (vbOffset + vbBytes > vbDesc.ByteWidth || ibOffset + ibBytes > ibDesc.ByteWidth)
			continue;
		const uint32_t maxBytes = static_cast<uint32_t>(std::max(vbBytes, ibBytes));
		if (maxBytes == 0u || maxBytes > 8u * 1024u * 1024u)
			continue;
		if (!EnsureStagingBuffer11(globals::d3d::device, maxBytes))
			continue;

		PendingStaticUpload upload{};
		upload.key = candidates[c].key;
		upload.representativeTransform = ref.representativeTransform;
		upload.albedoEmissive = ref.albedoEmissive;
		upload.materialFlags = ref.materialFlags;
		upload.boundingRadius = std::max(ref.boundCenterRadius.w, 16.0f);

		// Stage vertices (extract float3 position from 24-byte PackedStaticVertex)
		{
			D3D11_BOX vbBox{
				static_cast<UINT>(vbOffset), 0u, 0u,
				static_cast<UINT>(vbOffset + vbBytes), 1u, 1u
			};
			a_input.d3d11Context->CopySubresourceRegion(d3d11StagingBuf.get(), 0u, 0u, 0u, 0u, ref.vertexBuffer, 0u, &vbBox);

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_input.d3d11Context->Map(d3d11StagingBuf.get(), 0u, D3D11_MAP_READ, 0u, &mapped)) || !mapped.pData)
				continue;

			const auto* verts = static_cast<const PackedStaticVertexPrefix*>(mapped.pData);
			upload.positions.resize(ref.vertexCount);
			bool finiteOk = true;
			for (uint32_t v = 0u; v < ref.vertexCount; ++v) {
				if (!std::isfinite(verts[v].posX) || !std::isfinite(verts[v].posY) || !std::isfinite(verts[v].posZ)) {
					finiteOk = false;
					break;
				}
				upload.positions[v] = float3{ verts[v].posX, verts[v].posY, verts[v].posZ };
			}
			a_input.d3d11Context->Unmap(d3d11StagingBuf.get(), 0u);
			if (!finiteOk)
				continue;
		}

		// Stage indices & validate bounds strictly against vertexCount
		{
			D3D11_BOX ibBox{
				static_cast<UINT>(ibOffset), 0u, 0u,
				static_cast<UINT>(ibOffset + ibBytes), 1u, 1u
			};
			a_input.d3d11Context->CopySubresourceRegion(d3d11StagingBuf.get(), 0u, 0u, 0u, 0u, ref.indexBuffer, 0u, &ibBox);

			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(a_input.d3d11Context->Map(d3d11StagingBuf.get(), 0u, D3D11_MAP_READ, 0u, &mapped)) || !mapped.pData)
				continue;

			const auto* rawIdx = static_cast<const uint32_t*>(mapped.pData);
			upload.indices.resize(ref.indexCount);
			bool indicesValid = true;
			for (uint32_t k = 0u; k < ref.indexCount; ++k) {
				if (rawIdx[k] >= ref.vertexCount) {
					indicesValid = false;
					break;
				}
				upload.indices[k] = rawIdx[k];
			}
			a_input.d3d11Context->Unmap(d3d11StagingBuf.get(), 0u);
			if (!indicesValid)
				continue;
		}

		pendingStaticUploads.push_back(std::move(upload));
	}
}

void DX12RayTracing::PrepareStageFromD3D11(const FrameSceneInput& a_input)
{
	std::scoped_lock lock(stateMutex);
	if (!available || !a_input.d3d11Context)
		return;

	const uint32_t clampedBudget = std::clamp(a_input.memoryBudgetMB, kMinBudgetMB, kMaxBudgetMB);
	memoryBudgetBytes = static_cast<uint64_t>(clampedBudget) * 1024ull * 1024ull;

	if (!a_input.useWorldSceneProxy) {
		cachedCoarseProxies.clear();
		pendingStaticUploads.clear();
		return;
	}
	if (a_input.isInterior || !a_input.worldProxy.valid) {
		// Retain cached exterior BLASes & coarse proxies across transient non-interior frames
		// (e.g. map/menu overlays) and keep exterior geometry off-TLAS while inside interiors.
		pendingStaticUploads.clear();
		return;
	}

	// Clear cached static BLASes when changing worldspaces (occurs on loading screens / doors).
	if (a_input.worldProxy.worldspaceId != activeWorldspaceId) {
		if (!staticBlasCache.empty())
			WaitForIdle();
		staticBlasCache.clear();
		pendingStaticUploads.clear();
		cachedCoarseProxies.clear();
		terrainBlasBuilt = false;
		hasLastTerrainSnap = false;
		lastProxyRevision = 0u;
		lastTerrainRevision = 0u;
		activeWorldspaceId = a_input.worldProxy.worldspaceId;
	}

	StageCoarsePrimitivesFromD3D11(a_input);
	StageStaticMeshesFromD3D11(a_input);
}

void DX12RayTracing::EvictStaticBlasToBudget(uint32_t a_currentFrame, uint64_t a_extraBytesNeeded)
{
	auto currentTotalBytes = [&]() -> uint64_t {
		uint64_t total = nearFieldBlasBytes + terrainBlasBytes + icoBlasBytes + tlasBytes + scratchBytes;
		total += static_cast<uint64_t>(kNearFieldVertexCount) * sizeof(float3);
		total += static_cast<uint64_t>(kTerrainVertexCount) * sizeof(float3) + static_cast<uint64_t>(kTerrainIndexCount) * sizeof(uint32_t);
		for (const auto& [key, entry] : staticBlasCache)
			total += entry.blasBytes + entry.geometryBytes;
		return total;
	};

	while (!staticBlasCache.empty() &&
		   (staticBlasCache.size() >= kMaxStaticBlasCache || currentTotalBytes() + a_extraBytesNeeded > memoryBudgetBytes)) {
		// Find least-recently-used static BLAS that is safely past both staging and TLAS frame-ring latency.
		auto victimIt = staticBlasCache.end();
		uint32_t oldestFrame = UINT32_MAX;
		for (auto it = staticBlasCache.begin(); it != staticBlasCache.end(); ++it) {
			const uint32_t latestRef = std::max(it->second.lastUsedFrame, it->second.lastTlasFrame);
			if (a_currentFrame >= latestRef + kFrameRingSize + 2u &&
				latestRef < oldestFrame) {
				oldestFrame = latestRef;
				victimIt = it;
			}
		}
		if (victimIt == staticBlasCache.end())
			break;
		staticBlasCache.erase(victimIt);
	}
}

void DX12RayTracing::RecomputeMemoryStatsLocked()
{
	uint64_t blasTotal = nearFieldBlasBytes + terrainBlasBytes + icoBlasBytes;
	uint64_t geoTotal =
		static_cast<uint64_t>(kNearFieldVertexCount) * sizeof(float3) +
		static_cast<uint64_t>(kTerrainVertexCount) * sizeof(float3) +
		static_cast<uint64_t>(kTerrainIndexCount) * sizeof(uint32_t) +
		static_cast<uint64_t>(kIcoVertexCount) * sizeof(float3) +
		static_cast<uint64_t>(kIcoIndexCount) * sizeof(uint32_t);
	uint32_t staticTris = 0u;
	uint32_t builtStatics = 0u;
	for (const auto& [key, entry] : staticBlasCache) {
		blasTotal += entry.blasBytes;
		geoTotal += entry.geometryBytes;
		if (entry.built) {
			++builtStatics;
			staticTris += entry.triangleCount;
		}
	}

	stats.dxrAvailable = available;
	stats.tlasValid = tlasValid;
	stats.hasNearFieldBlas = nearFieldBlasBuilt;
	stats.hasTerrainBlas = terrainBlasBuilt;
	stats.staticBlasCount = builtStatics;
	stats.cachedStaticMeshCount = static_cast<uint32_t>(staticBlasCache.size());
	stats.blasCount = (nearFieldBlasBuilt ? 1u : 0u) + (terrainBlasBuilt ? 1u : 0u) + (icosahedronBlasBuilt ? 1u : 0u) + builtStatics;
	stats.nearFieldTriangles = nearFieldBlasBuilt ? kNearFieldTriangleCount : 0u;
	stats.terrainTriangles = terrainBlasBuilt ? kTerrainTriangleCount : 0u;
	stats.staticTriangles = staticTris;
	stats.blasBytes = blasTotal;
	stats.tlasBytes = tlasBytes;
	stats.scratchBytes = scratchBytes;
	stats.geometryBytes = geoTotal;
	stats.budgetBytes = memoryBudgetBytes;
}

bool DX12RayTracing::RecordBuildAccelerationStructures(ID3D12GraphicsCommandList4* a_cmdList, const FrameSceneInput& a_input)
{
	std::scoped_lock lock(stateMutex);
	if (!available || !a_cmdList) {
		tlasValid = false;
		if (lastError.empty())
			lastError = !available ? "DX12RayTracing unavailable" : "Null DX12 command list";
		return false;
	}

	auto* bridge = DX12Bridge::GetSingleton();
	ID3D12Device5* device5 = bridge ? bridge->GetDevice5() : nullptr;
	if (!device5) {
		tlasValid = false;
		lastError = "ID3D12Device5 unavailable";
		return false;
	}

	if (!proxyPipelineReady && !EnsureProxyComputePipeline(device5)) {
		tlasValid = false;
		if (lastError.empty())
			lastError = "Proxy compute pipeline unavailable";
		return false;
	}

	const uint32_t ring = currentRingIndex;
	currentRingIndex = (currentRingIndex + 1u) % kFrameRingSize;

	// Release one-time upload buffers on static BLASes once safely past the GPU frame ring.
	for (auto& [key, entry] : staticBlasCache) {
		if (entry.uploadBuffer && entry.built && a_input.frameIndex >= entry.builtFrame + kFrameRingSize + 1u)
			entry.uploadBuffer = nullptr;
	}

	// 1. One-time uploads & static icosahedron BLAS build
	if (!icoGeoUploaded && icoUpload && icoVB && icoIB) {
		constexpr uint64_t icoVbBytes = static_cast<uint64_t>(kIcoVertexCount) * sizeof(float3);
		constexpr uint64_t icoIbBytes = static_cast<uint64_t>(kIcoIndexCount) * sizeof(uint32_t);
		const D3D12_RESOURCE_BARRIER toCopy[2] = {
			CD3DX12_RESOURCE_BARRIER::Transition(icoVB.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
			CD3DX12_RESOURCE_BARRIER::Transition(icoIB.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
		};
		a_cmdList->ResourceBarrier(2u, toCopy);
		a_cmdList->CopyBufferRegion(icoVB.get(), 0u, icoUpload.get(), 0u, icoVbBytes);
		a_cmdList->CopyBufferRegion(icoIB.get(), 0u, icoUpload.get(), AlignUp(icoVbBytes, 16ull), icoIbBytes);
		const D3D12_RESOURCE_BARRIER toSrv[2] = {
			CD3DX12_RESOURCE_BARRIER::Transition(icoVB.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			CD3DX12_RESOURCE_BARRIER::Transition(icoIB.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
		};
		a_cmdList->ResourceBarrier(2u, toSrv);
		icoGeoUploaded = true;
	}

	if (icoGeoUploaded && !icosahedronBlasBuilt && icoBlas && scratchBuffer) {
		D3D12_RAYTRACING_GEOMETRY_DESC icoGeo{};
		icoGeo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		icoGeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		icoGeo.Triangles.VertexBuffer.StartAddress = icoVB->GetGPUVirtualAddress();
		icoGeo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
		icoGeo.Triangles.VertexCount = kIcoVertexCount;
		icoGeo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
		icoGeo.Triangles.IndexBuffer = icoIB->GetGPUVirtualAddress();
		icoGeo.Triangles.IndexCount = kIcoIndexCount;
		icoGeo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasDesc{};
		blasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		blasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		blasDesc.Inputs.NumDescs = 1u;
		blasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		blasDesc.Inputs.pGeometryDescs = &icoGeo;
		blasDesc.DestAccelerationStructureData = icoBlas->GetGPUVirtualAddress();
		blasDesc.ScratchAccelerationStructureData = scratchBuffer->GetGPUVirtualAddress();

		a_cmdList->BuildRaytracingAccelerationStructure(&blasDesc, 0u, nullptr);
		EmitUavBarrier(a_cmdList, nullptr);
		icosahedronBlasBuilt = true;
	}

	if (!terrainIBUploaded && terrainIBUpload && terrainIB) {
		const uint64_t terrainIbBytes = static_cast<uint64_t>(kTerrainIndexCount) * sizeof(uint32_t);
		const D3D12_RESOURCE_BARRIER toCopy = CD3DX12_RESOURCE_BARRIER::Transition(terrainIB.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
		a_cmdList->ResourceBarrier(1u, &toCopy);
		a_cmdList->CopyBufferRegion(terrainIB.get(), 0u, terrainIBUpload.get(), 0u, terrainIbBytes);
		const D3D12_RESOURCE_BARRIER toSrv = CD3DX12_RESOURCE_BARRIER::Transition(terrainIB.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		a_cmdList->ResourceBarrier(1u, &toSrv);
		terrainIBUploaded = true;
	}

	// 2. Populate per-ring descriptor slice for BuildProxyGeometry_SM66 (t0=depthR32, t1=terrainHeight, u0=nearFieldVB, u1=terrainVB)
	const uint32_t descBaseIdx = ring * 4u;
	const D3D12_CPU_DESCRIPTOR_HANDLE cpuStart = proxyDescHeap->GetCPUDescriptorHandleForHeapStart();
	const D3D12_GPU_DESCRIPTOR_HANDLE gpuStart = proxyDescHeap->GetGPUDescriptorHandleForHeapStart();
	auto cpuSlot = [&](uint32_t a_offset) {
		return CD3DX12_CPU_DESCRIPTOR_HANDLE(cpuStart, static_cast<INT>(descBaseIdx + a_offset), descStride);
	};

	{
		D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv{};
		depthSrv.Format = DXGI_FORMAT_R32_FLOAT;
		depthSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		depthSrv.Texture2D.MostDetailedMip = 0u;
		depthSrv.Texture2D.MipLevels = 1u;
		device5->CreateShaderResourceView(a_input.depthR32Resource12, &depthSrv, cpuSlot(0u));

		D3D12_SHADER_RESOURCE_VIEW_DESC terrainSrv{};
		terrainSrv.Format = DXGI_FORMAT_R16_UNORM;
		terrainSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		terrainSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		terrainSrv.Texture2D.MostDetailedMip = 0u;
		terrainSrv.Texture2D.MipLevels = 1u;
		device5->CreateShaderResourceView(a_input.terrainHeightResource12, &terrainSrv, cpuSlot(1u));

		D3D12_UNORDERED_ACCESS_VIEW_DESC nearUav{};
		nearUav.Format = DXGI_FORMAT_R32_TYPELESS;
		nearUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		nearUav.Buffer.FirstElement = 0u;
		nearUav.Buffer.NumElements = kNearFieldVertexCount * 3u;
		nearUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device5->CreateUnorderedAccessView(nearFieldVB.get(), nullptr, &nearUav, cpuSlot(2u));

		D3D12_UNORDERED_ACCESS_VIEW_DESC terrainUav{};
		terrainUav.Format = DXGI_FORMAT_R32_TYPELESS;
		terrainUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		terrainUav.Buffer.FirstElement = 0u;
		terrainUav.Buffer.NumElements = kTerrainVertexCount * 3u;
		terrainUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device5->CreateUnorderedAccessView(terrainVB.get(), nullptr, &terrainUav, cpuSlot(3u));
	}

	// 3. Build dynamic near-field depth-surface proxy BLAS (works in ALL interiors & exteriors!)
	if (a_input.depthR32Resource12 && a_input.frameDim.x > 0.0f && a_input.frameDim.y > 0.0f) {
		ProxyBuildCB cb{};
		cb.CameraViewProjInverse = a_input.cameraViewProjInverse;
		cb.CameraData = a_input.cameraData;
		cb.FrameDim = a_input.frameDim;
		cb.RcpFrameDim = float2{ 1.0f / a_input.frameDim.x, 1.0f / a_input.frameDim.y };
		cb.Mode = 0u;
		cb.GridDim = kProxyGridDim;
		cb.ReverseZ = a_input.reverseZ ? 1u : 0u;
		cb.TerrainHalfExtent = kTerrainHalfExtent;

		const uint64_t cbOffset = static_cast<uint64_t>(ring * 2u) * proxyCbSlotStride;
		std::memcpy(proxyCbMapped + cbOffset, &cb, sizeof(cb));

		TransitionResource(a_cmdList, nearFieldVB.get(), nearFieldVBState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

		ID3D12DescriptorHeap* heaps[] = { proxyDescHeap.get() };
		a_cmdList->SetDescriptorHeaps(1u, heaps);
		a_cmdList->SetComputeRootSignature(proxyRootSig.get());
		a_cmdList->SetPipelineState(proxyPSO.get());
		a_cmdList->SetComputeRootConstantBufferView(0u, proxyCbUploadRing->GetGPUVirtualAddress() + cbOffset);
		a_cmdList->SetComputeRootDescriptorTable(1u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuStart, static_cast<INT>(descBaseIdx), descStride));
		a_cmdList->SetComputeRootDescriptorTable(2u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuStart, static_cast<INT>(descBaseIdx + 2u), descStride));
		a_cmdList->Dispatch((kProxyQuadDim + 7u) / 8u, (kProxyQuadDim + 7u) / 8u, 1u);

		TransitionResource(a_cmdList, nearFieldVB.get(), nearFieldVBState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

		D3D12_RAYTRACING_GEOMETRY_DESC nearGeo{};
		nearGeo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		nearGeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		nearGeo.Triangles.VertexBuffer.StartAddress = nearFieldVB->GetGPUVirtualAddress();
		nearGeo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
		nearGeo.Triangles.VertexCount = kNearFieldVertexCount;
		nearGeo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;

		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasDesc{};
		blasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		blasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
		blasDesc.Inputs.NumDescs = 1u;
		blasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		blasDesc.Inputs.pGeometryDescs = &nearGeo;
		blasDesc.DestAccelerationStructureData = nearFieldBlas->GetGPUVirtualAddress();
		blasDesc.ScratchAccelerationStructureData = scratchBuffer->GetGPUVirtualAddress();

		a_cmdList->BuildRaytracingAccelerationStructure(&blasDesc, 0u, nullptr);
		EmitUavBarrier(a_cmdList, nullptr);
		nearFieldBlasBuilt = true;
	}

	// 4. Incrementally rebuild Dynamic LOD terrain heightfield BLAS when snapped cell or terrain revision changes
	if (a_input.useWorldSceneProxy && !a_input.isInterior && a_input.worldProxy.valid && a_input.terrainHeightResource12 && terrainIBUploaded) {
		const float snapX = std::floor(a_input.cameraPosAbs.x / kTerrainSnapStep) * kTerrainSnapStep;
		const float snapY = std::floor(a_input.cameraPosAbs.y / kTerrainSnapStep) * kTerrainSnapStep;
		const bool needTerrainRebuild =
			!terrainBlasBuilt ||
			!hasLastTerrainSnap ||
			a_input.worldProxy.terrainRevision != lastTerrainRevision ||
			std::abs(snapX - lastTerrainSnapOriginXY.x) >= kTerrainSnapStep ||
			std::abs(snapY - lastTerrainSnapOriginXY.y) >= kTerrainSnapStep;

		if (needTerrainRebuild) {
			ProxyBuildCB cb{};
			cb.CameraViewProjInverse = a_input.cameraViewProjInverse;
			cb.CameraData = a_input.cameraData;
			cb.FrameDim = a_input.frameDim;
			cb.RcpFrameDim = float2{ 1.0f / std::max(a_input.frameDim.x, 1.0f), 1.0f / std::max(a_input.frameDim.y, 1.0f) };
			cb.TerrainOriginAndScale = a_input.worldProxy.terrainOriginAndScale;
			cb.TerrainHeightMinMax = a_input.worldProxy.terrainHeightMinMax;
			cb.TerrainSnapOriginXY = float2{ snapX, snapY };
			cb.Mode = 1u;
			cb.GridDim = kProxyGridDim;
			cb.ReverseZ = a_input.reverseZ ? 1u : 0u;
			cb.TerrainHalfExtent = kTerrainHalfExtent;

			const uint64_t cbOffset = static_cast<uint64_t>(ring * 2u + 1u) * proxyCbSlotStride;
			std::memcpy(proxyCbMapped + cbOffset, &cb, sizeof(cb));

			TransitionResource(a_cmdList, terrainVB.get(), terrainVBState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			ID3D12DescriptorHeap* heaps[] = { proxyDescHeap.get() };
			a_cmdList->SetDescriptorHeaps(1u, heaps);
			a_cmdList->SetComputeRootSignature(proxyRootSig.get());
			a_cmdList->SetPipelineState(proxyPSO.get());
			a_cmdList->SetComputeRootConstantBufferView(0u, proxyCbUploadRing->GetGPUVirtualAddress() + cbOffset);
			a_cmdList->SetComputeRootDescriptorTable(1u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuStart, static_cast<INT>(descBaseIdx), descStride));
			a_cmdList->SetComputeRootDescriptorTable(2u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuStart, static_cast<INT>(descBaseIdx + 2u), descStride));
			a_cmdList->Dispatch((kProxyGridDim + 7u) / 8u, (kProxyGridDim + 7u) / 8u, 1u);

			TransitionResource(a_cmdList, terrainVB.get(), terrainVBState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

			D3D12_RAYTRACING_GEOMETRY_DESC terrainGeo{};
			terrainGeo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			terrainGeo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			terrainGeo.Triangles.VertexBuffer.StartAddress = terrainVB->GetGPUVirtualAddress();
			terrainGeo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
			terrainGeo.Triangles.VertexCount = kTerrainVertexCount;
			terrainGeo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			terrainGeo.Triangles.IndexBuffer = terrainIB->GetGPUVirtualAddress();
			terrainGeo.Triangles.IndexCount = kTerrainIndexCount;
			terrainGeo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasDesc{};
			blasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			blasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
			blasDesc.Inputs.NumDescs = 1u;
			blasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			blasDesc.Inputs.pGeometryDescs = &terrainGeo;
			blasDesc.DestAccelerationStructureData = terrainBlas->GetGPUVirtualAddress();
			blasDesc.ScratchAccelerationStructureData = scratchBuffer->GetGPUVirtualAddress();

			a_cmdList->BuildRaytracingAccelerationStructure(&blasDesc, 0u, nullptr);
			EmitUavBarrier(a_cmdList, nullptr);

			terrainBlasBuilt = true;
			hasLastTerrainSnap = true;
			lastTerrainSnapOriginXY = float2{ snapX, snapY };
			lastTerrainRevision = a_input.worldProxy.terrainRevision;
		}
	}

	// 5. Build any newly staged Dynamic LOD static mesh BLASes (budgeted, VRAM-capped)
	if (!pendingStaticUploads.empty()) {
		const D3D12_RANGE emptyRead{ 0u, 0u };
		for (auto& pending : pendingStaticUploads) {
			if (staticBlasCache.contains(pending.key))
				continue;

			const uint64_t vbBytes = static_cast<uint64_t>(pending.positions.size()) * sizeof(float3);
			const uint64_t ibBytes = static_cast<uint64_t>(pending.indices.size()) * sizeof(uint32_t);
			const uint64_t uploadBytes = AlignUp(vbBytes, 16ull) + ibBytes;

			EvictStaticBlasToBudget(a_input.frameIndex, vbBytes + ibBytes + 262144ull);
			if (staticBlasCache.size() >= kMaxStaticBlasCache)
				break;

			StaticBlasEntry entry{};
			entry.key = pending.key;
			entry.vertexCount = static_cast<uint32_t>(pending.positions.size());
			entry.indexCount = static_cast<uint32_t>(pending.indices.size());
			entry.triangleCount = entry.indexCount / 3u;
			entry.geometryBytes = vbBytes + ibBytes;
			entry.lastUsedFrame = a_input.frameIndex;
			entry.builtFrame = a_input.frameIndex;
			entry.representativeTransform = pending.representativeTransform;
			entry.albedoEmissive = pending.albedoEmissive;
			entry.materialFlags = pending.materialFlags;
			entry.boundingRadius = pending.boundingRadius;

			const std::wstring vbName = std::format(L"DX12RayTracing::StaticVB_{}", pending.key.variantId);
			const std::wstring ibName = std::format(L"DX12RayTracing::StaticIB_{}", pending.key.variantId);
			const std::wstring upName = std::format(L"DX12RayTracing::StaticUpload_{}", pending.key.variantId);
			const std::wstring blasName = std::format(L"DX12RayTracing::StaticBLAS_{}", pending.key.variantId);

			if (!EnsureBuffer12(device5, entry.vertexBuffer, vbBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, vbName.c_str()) ||
				!EnsureBuffer12(device5, entry.indexBuffer, ibBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COMMON, ibName.c_str()) ||
				!EnsureBuffer12(device5, entry.uploadBuffer, uploadBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ, upName.c_str()))
				continue;

			void* mapped = nullptr;
			if (FAILED(entry.uploadBuffer->Map(0u, &emptyRead, &mapped)) || !mapped)
				continue;
			auto* dst = static_cast<uint8_t*>(mapped);
			std::memcpy(dst, pending.positions.data(), static_cast<size_t>(vbBytes));
			std::memcpy(dst + AlignUp(vbBytes, 16ull), pending.indices.data(), static_cast<size_t>(ibBytes));
			entry.uploadBuffer->Unmap(0u, nullptr);

			D3D12_RAYTRACING_GEOMETRY_DESC geo{};
			geo.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geo.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			geo.Triangles.VertexBuffer.StartAddress = entry.vertexBuffer->GetGPUVirtualAddress();
			geo.Triangles.VertexBuffer.StrideInBytes = sizeof(float3);
			geo.Triangles.VertexCount = entry.vertexCount;
			geo.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geo.Triangles.IndexBuffer = entry.indexBuffer->GetGPUVirtualAddress();
			geo.Triangles.IndexCount = entry.indexCount;
			geo.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			inputs.NumDescs = 1u;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.pGeometryDescs = &geo;

			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO prebuild{};
			device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &prebuild);
			entry.blasBytes = AlignUp(prebuild.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);

			if (prebuild.ScratchDataSizeInBytes > scratchBytes)
				continue;  // Keep scratch reallocation off the open command list; skip oversized static mesh safely

			if (!EnsureBuffer12(device5, entry.blasBuffer, entry.blasBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, blasName.c_str()))
				continue;

			const D3D12_RESOURCE_BARRIER toCopy[2] = {
				CD3DX12_RESOURCE_BARRIER::Transition(entry.vertexBuffer.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
				CD3DX12_RESOURCE_BARRIER::Transition(entry.indexBuffer.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST)
			};
			a_cmdList->ResourceBarrier(2u, toCopy);
			a_cmdList->CopyBufferRegion(entry.vertexBuffer.get(), 0u, entry.uploadBuffer.get(), 0u, vbBytes);
			a_cmdList->CopyBufferRegion(entry.indexBuffer.get(), 0u, entry.uploadBuffer.get(), AlignUp(vbBytes, 16ull), ibBytes);
			const D3D12_RESOURCE_BARRIER toSrv[2] = {
				CD3DX12_RESOURCE_BARRIER::Transition(entry.vertexBuffer.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				CD3DX12_RESOURCE_BARRIER::Transition(entry.indexBuffer.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE)
			};
			a_cmdList->ResourceBarrier(2u, toSrv);

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC blasDesc{};
			blasDesc.Inputs = inputs;
			blasDesc.DestAccelerationStructureData = entry.blasBuffer->GetGPUVirtualAddress();
			blasDesc.ScratchAccelerationStructureData = scratchBuffer->GetGPUVirtualAddress();
			a_cmdList->BuildRaytracingAccelerationStructure(&blasDesc, 0u, nullptr);
			EmitUavBarrier(a_cmdList, nullptr);

			entry.built = true;
			staticBlasCache.emplace(pending.key, std::move(entry));
		}
		pendingStaticUploads.clear();
	}

	// 6. Populate camera-relative TLAS instances & matching RTInstanceInfo buffer
	D3D12_RAYTRACING_INSTANCE_DESC* instDescs = tlasInstanceMapped[ring];
	RTInstanceInfo* instInfos = instanceInfoMapped[ring];
	uint32_t instCount = 0u;
	uint32_t nearFieldInstCount = 0u;
	uint32_t terrainInstCount = 0u;
	uint32_t staticInstCount = 0u;
	uint32_t proxySphereCount = 0u;

	const bool includeExteriorWorld =
		a_input.useWorldSceneProxy &&
		!a_input.isInterior &&
		(a_input.worldProxy.valid || activeWorldspaceId != 0u);

	auto pushInstance = [&](D3D12_GPU_VIRTUAL_ADDRESS a_blasAddr, const float (&a_xform)[3][4], uint32_t a_flags, const RTInstanceInfo& a_info) -> bool {
		if (instCount >= kMaxTLASInstances || a_blasAddr == 0ull)
			return false;
		D3D12_RAYTRACING_INSTANCE_DESC& desc = instDescs[instCount];
		std::memcpy(desc.Transform, a_xform, sizeof(desc.Transform));
		desc.InstanceID = instCount;
		desc.InstanceMask = 0xFFu;
		desc.InstanceContributionToHitGroupIndex = 0u;
		desc.Flags = a_flags;
		desc.AccelerationStructure = a_blasAddr;
		instInfos[instCount] = a_info;
		++instCount;
		return true;
	};

	// Instance 0: Near-field depth-surface proxy (always camera-relative identity; double-sided)
	if (nearFieldBlasBuilt && nearFieldBlas) {
		float xform[3][4];
		FillIdentityTransform(xform);
		RTInstanceInfo info{};
		info.albedoR = 0.28f;
		info.albedoG = 0.28f;
		info.albedoB = 0.28f;
		info.emissive = 0.0f;
		info.kind = kKindNearFieldProxy;
		info.flags = kFlagDoubleSided;
		info.roughness = 0.85f;
		info.boundingRadius = 24000.0f;
		if (pushInstance(nearFieldBlas->GetGPUVirtualAddress(), xform, D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE, info))
			++nearFieldInstCount;
	}

	// Instance 1: Dynamic LOD terrain heightfield patch
	// Sink coarse 512-unit terrain BLAS by -8.0 units and keep single-sided upward winding
	// (no TRIANGLE_CULL_DISABLE) so coarse terrain chords never pop above Blended Roads or
	// self-occlude upward rays originating beneath a concave terrain triangle.
	if (includeExteriorWorld && terrainBlasBuilt && terrainBlas && hasLastTerrainSnap) {
		constexpr float kTerrainSelfIntersectionSink = 8.0f;
		float xform[3][4];
		FillIdentityTransform(
			xform,
			lastTerrainSnapOriginXY.x - a_input.cameraPosAbs.x,
			lastTerrainSnapOriginXY.y - a_input.cameraPosAbs.y,
			-a_input.cameraPosAbs.z - kTerrainSelfIntersectionSink);
		RTInstanceInfo info{};
		info.albedoR = 0.22f;
		info.albedoG = 0.23f;
		info.albedoB = 0.19f;
		info.emissive = 0.0f;
		info.kind = kKindTerrain;
		info.flags = kFlagNone;
		info.roughness = 0.92f;
		info.boundingRadius = kTerrainHalfExtent;
		if (pushInstance(terrainBlas->GetGPUVirtualAddress(), xform, D3D12_RAYTRACING_INSTANCE_FLAG_NONE, info))
			++terrainInstCount;
	}

	// Instances 2..N: ALL resident Dynamic LOD static meshes within camera range (sorted nearest-first)
	if (includeExteriorWorld && !staticBlasCache.empty()) {
		struct RankedStatic
		{
			StaticBlasEntry* entry;
			float sortDist;
			float xform[3][4];
		};
		std::vector<RankedStatic> rankedStatics;
		rankedStatics.reserve(staticBlasCache.size());

		for (auto& [key, entry] : staticBlasCache) {
			if (!entry.built || !entry.blasBuffer)
				continue;
			RankedStatic item{};
			if (!FillCameraRelativeTransform(item.xform, entry.representativeTransform, a_input.cameraPosAbs))
				continue;
			const float dx = item.xform[0][3];
			const float dy = item.xform[1][3];
			const float dz = item.xform[2][3];
			const float distSq = dx * dx + dy * dy + dz * dz;
			const float maxAllow = kStaticMeshMaxDist + entry.boundingRadius;
			if (distSq > maxAllow * maxAllow)
				continue;
			item.entry = &entry;
			item.sortDist = std::sqrt(distSq) - entry.boundingRadius;
			rankedStatics.push_back(item);
		}

		std::sort(rankedStatics.begin(), rankedStatics.end(),
			[](const RankedStatic& a, const RankedStatic& b) { return a.sortDist < b.sortDist; });

		for (const auto& item : rankedStatics) {
			if (instCount >= kMaxTLASInstances)
				break;
			auto& entry = *item.entry;
			RTInstanceInfo info{};
			info.albedoR = entry.albedoEmissive.x;
			info.albedoG = entry.albedoEmissive.y;
			info.albedoB = entry.albedoEmissive.z;
			info.emissive = entry.albedoEmissive.w;
			info.kind = kKindStaticMesh;
			info.flags = kFlagDoubleSided | ((entry.albedoEmissive.w > 1e-3f) ? kFlagEmissive : 0u);
			info.roughness = 0.8f;
			info.boundingRadius = entry.boundingRadius;
			if (pushInstance(entry.blasBuffer->GetGPUVirtualAddress(), item.xform, D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE, info)) {
				entry.lastTlasFrame = a_input.frameIndex;
				++staticInstCount;
			}
		}
	}

	// Remaining instances: Closest / highest solid-angle Dynamic LOD coarse proxy spheres (shared icosahedron BLAS)
	if (includeExteriorWorld && icosahedronBlasBuilt && icoBlas && !cachedCoarseProxies.empty()) {
		struct ScoredProxy
		{
			uint32_t idx;
			float score;
		};
		std::vector<ScoredProxy> ranked;
		ranked.reserve(cachedCoarseProxies.size());
		for (uint32_t i = 0u; i < cachedCoarseProxies.size(); ++i) {
			const auto& p = cachedCoarseProxies[i];
			const float dx = p.centerX - a_input.cameraPosAbs.x;
			const float dy = p.centerY - a_input.cameraPosAbs.y;
			const float dz = p.centerZ - a_input.cameraPosAbs.z;
			const float distSq = dx * dx + dy * dy + dz * dz;
			const float maxAllow = kCoarseProxyMaxDist + p.radius;
			if (distSq > maxAllow * maxAllow)
				continue;
			// Prioritize visually large angular occluders (radius / distance)
			const float score = (p.radius * p.radius) / std::max(distSq, 256.0f);
			ranked.push_back({ i, score });
		}

		const uint32_t roomLeft = (instCount < kMaxTLASInstances) ? (kMaxTLASInstances - instCount) : 0u;
		const uint32_t take = std::min({ roomLeft, kMaxCoarseProxyInstances, static_cast<uint32_t>(ranked.size()) });
		if (take > 0u) {
			std::partial_sort(
				ranked.begin(),
				ranked.begin() + take,
				ranked.end(),
				[](const ScoredProxy& a, const ScoredProxy& b) { return a.score > b.score; });

			const D3D12_GPU_VIRTUAL_ADDRESS icoAddr = icoBlas->GetGPUVirtualAddress();
			for (uint32_t k = 0u; k < take; ++k) {
				const auto& p = cachedCoarseProxies[ranked[k].idx];
				float xform[3][4];
				FillScaleTranslateTransform(
					xform,
					p.radius,
					p.centerX - a_input.cameraPosAbs.x,
					p.centerY - a_input.cameraPosAbs.y,
					p.centerZ - a_input.cameraPosAbs.z);
				RTInstanceInfo info{};
				info.albedoR = p.albedoR;
				info.albedoG = p.albedoG;
				info.albedoB = p.albedoB;
				info.emissive = p.emissive;
				info.kind = kKindCoarseProxy;
				info.flags = (p.emissive > 1e-3f) ? kFlagEmissive : kFlagNone;
				info.roughness = 0.88f;
				info.boundingRadius = p.radius;
				if (pushInstance(icoAddr, xform, D3D12_RAYTRACING_INSTANCE_FLAG_NONE, info))
					++proxySphereCount;
			}
		}
	}

	if (instCount == 0u) {
		tlasValid = false;
		activeInstanceCount = 0u;
		stats.instanceCount = 0u;
		stats.nearFieldInstances = 0u;
		stats.terrainInstances = 0u;
		stats.staticInstances = 0u;
		stats.proxySphereInstances = 0u;
		stats.worldProxyValid = a_input.worldProxy.valid;
		stats.inInterior = a_input.isInterior;
		lastError = "TLAS build produced 0 instances (near-field depth BLAS not ready)";
		RecomputeMemoryStatsLocked();
		return false;
	}

	// 7. Build TLAS & insert full UAV barrier so downstream RayQuery passes read coherent BVH nodes
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasDesc{};
	tlasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
	tlasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
	tlasDesc.Inputs.NumDescs = instCount;
	tlasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	tlasDesc.Inputs.InstanceDescs = tlasInstanceUploadRing[ring]->GetGPUVirtualAddress();
	tlasDesc.DestAccelerationStructureData = tlasBuffer->GetGPUVirtualAddress();
	tlasDesc.ScratchAccelerationStructureData = scratchBuffer->GetGPUVirtualAddress();

	a_cmdList->BuildRaytracingAccelerationStructure(&tlasDesc, 0u, nullptr);
	EmitUavBarrier(a_cmdList, nullptr);

	lastSubmittedRingIndex = ring;
	activeInstanceCount = instCount;
	tlasValid = true;
	lastError.clear();
	stats.instanceCount = instCount;
	stats.nearFieldInstances = nearFieldInstCount;
	stats.terrainInstances = terrainInstCount;
	stats.staticInstances = staticInstCount;
	stats.proxySphereInstances = proxySphereCount;
	stats.worldProxyValid = a_input.worldProxy.valid;
	stats.inInterior = a_input.isInterior;
	++stats.totalBuilds;
	RecomputeMemoryStatsLocked();
	return true;
}
