#include "SparseFluidGrid.h"
#include "Utils/ShaderTrace.h"

#include "DX12/DX12Bridge.h"
#include "DX12/DX12ShaderCache.h"
#include "DX12/DX12SharedResource.h"
#include "Feature.h"
#include "Globals.h"
#include "Profiler.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <d3dcompiler.h>
#include <directx/d3dx12.h>
#include <filesystem>
#include <format>

namespace
{
	constexpr uint64_t kBrickIdleTimeoutSteps = 180u;
	constexpr float kSkyrimUnitsPerMeter = 70.0f;

	constexpr uint32_t Align256(size_t a_bytes)
	{
		return static_cast<uint32_t>((a_bytes + 255u) & ~size_t{ 255u });
	}

	inline size_t IndirectionIndex(uint32_t a_x, uint32_t a_y, uint32_t a_z)
	{
		return static_cast<size_t>(a_x) +
		       static_cast<size_t>(a_y) * SparseFluidGrid::kVirtualBricksX +
		       static_cast<size_t>(a_z) * SparseFluidGrid::kVirtualBricksX * SparseFluidGrid::kVirtualBricksY;
	}

	void TransitionResource(
		ID3D12GraphicsCommandList* a_cmdList,
		ID3D12Resource* a_resource,
		D3D12_RESOURCE_STATES& a_trackedState,
		D3D12_RESOURCE_STATES a_targetState)
	{
		if (!a_cmdList || !a_resource || a_trackedState == a_targetState)
			return;
		D3D12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(a_resource, a_trackedState, a_targetState);
		a_cmdList->ResourceBarrier(1u, &barrier);
		a_trackedState = a_targetState;
	}

	void EmitUavBarrier(ID3D12GraphicsCommandList* a_cmdList, ID3D12Resource* a_resA, ID3D12Resource* a_resB = nullptr)
	{
		D3D12_RESOURCE_BARRIER barriers[2]{};
		UINT count = 0u;
		if (a_resA)
			barriers[count++] = CD3DX12_RESOURCE_BARRIER::UAV(a_resA);
		if (a_resB)
			barriers[count++] = CD3DX12_RESOURCE_BARRIER::UAV(a_resB);
		if (count > 0u)
			a_cmdList->ResourceBarrier(count, barriers);
	}

	std::string FormatDefineSummary(const std::vector<std::pair<const char*, const char*>>& a_defines)
	{
		std::string summary;
		for (const auto& [name, value] : a_defines) {
			if (!name || name[0] == '\0')
				continue;
			if (!summary.empty())
				summary += ", ";
			summary += name;
			if (value && value[0] != '\0') {
				summary += '=';
				summary += value;
			}
		}
		return summary;
	}

	std::string ExtractFirstErrorLine(const char* a_text, size_t a_len)
	{
		if (!a_text || a_len == 0u)
			return {};

		std::string_view view(a_text, a_len);
		while (!view.empty() && view.back() == '\0')
			view.remove_suffix(1u);

		// Prefer the first line containing "error " so header paths/notes do not hide the root cause.
		std::string_view chosen;
		size_t pos = 0u;
		while (pos < view.size()) {
			size_t end = view.find('\n', pos);
			if (end == std::string_view::npos)
				end = view.size();
			std::string_view line = view.substr(pos, end - pos);
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
				line.remove_suffix(1u);
			while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
				line.remove_prefix(1u);
			if (!line.empty()) {
				if (chosen.empty())
					chosen = line;
				if (line.find("error ") != std::string_view::npos || line.find("error:") != std::string_view::npos) {
					chosen = line;
					break;
				}
			}
			pos = (end < view.size()) ? (end + 1u) : view.size();
		}

		if (chosen.empty())
			return {};

		// Strip verbose drive/directory prefix before Data\Shaders\ if present
		if (const size_t dataPos = chosen.find("Data\\Shaders\\"); dataPos != std::string_view::npos) {
			chosen.remove_prefix(dataPos);
		} else if (const size_t altPos = chosen.find("SparseVolumetrics\\"); altPos != std::string_view::npos) {
			chosen.remove_prefix(altPos);
		}

		std::string out(chosen.substr(0u, std::min<size_t>(chosen.size(), 220u)));
		if (chosen.size() > 220u)
			out += "...";
		return out;
	}

	std::array<uint16_t, SparseFluidGrid::kVirtualBrickCount> BuildPausedIndirectionCopy(
		const std::array<uint16_t, SparseFluidGrid::kVirtualBrickCount>& a_base,
		const std::vector<SparseFluidGrid::ActiveBrickGPU>& a_activeBricks)
	{
		auto masked = a_base;
		for (const auto& b : a_activeBricks) {
			if ((b.physicalIdAndFlags & SparseFluidGrid::kBrickFlagClear) != 0u) {
				const size_t idx = IndirectionIndex(b.virtualX, b.virtualY, b.virtualZ);
				if (idx < masked.size())
					masked[idx] = SparseFluidGrid::kEmptyBrickId;
			}
		}
		return masked;
	}
}

struct SparseFluidGrid::DX12Resources
{
	static constexpr uint32_t kRingSlots = 3u;
	static constexpr uint32_t kSimSubpassesMax = 12u;                                                // Inject + Advect + Div + 8*Jacobi + Project
	static constexpr uint32_t kStepComboCount = 8u;                                                  // 2 vel x 2 state x 2 press
	static constexpr uint32_t kDescriptorsPerStepCombo = 10u;                                        // t0..t6 (7 SRV) + u0..u2 (3 UAV)
	static constexpr uint32_t kRaymarchDescriptorBase = kStepComboCount * kDescriptorsPerStepCombo;  // 80
	static constexpr uint32_t kTotalDescriptors = kRaymarchDescriptorBase + 8u;                      // 2 state parities x (3 SRV + 1 UAV)

	winrt::com_ptr<ID3D12RootSignature> stepRootSig;
	winrt::com_ptr<ID3D12RootSignature> raymarchRootSig;
	winrt::com_ptr<ID3D12CommandSignature> dispatchCmdSig;

	winrt::com_ptr<ID3D12PipelineState> psoInject;
	winrt::com_ptr<ID3D12PipelineState> psoAdvectCombust;
	winrt::com_ptr<ID3D12PipelineState> psoDivergence;
	winrt::com_ptr<ID3D12PipelineState> psoJacobi;
	winrt::com_ptr<ID3D12PipelineState> psoProject;
	winrt::com_ptr<ID3D12PipelineState> psoRaymarch;

	winrt::com_ptr<ID3D12DescriptorHeap> descriptorHeap;
	UINT descriptorStride = 0u;

	// Native DX12 3D sparse brick pools (resident on DX12 DEFAULT heap; zero 3D cross-API copies)
	std::array<winrt::com_ptr<ID3D12Resource>, 2> texVel;
	std::array<winrt::com_ptr<ID3D12Resource>, 2> texState;
	std::array<winrt::com_ptr<ID3D12Resource>, 2> texPress;
	winrt::com_ptr<ID3D12Resource> texIndirection;

	std::array<D3D12_RESOURCE_STATES, 2> velStates{ D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
	std::array<D3D12_RESOURCE_STATES, 2> stateStates{ D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
	std::array<D3D12_RESOURCE_STATES, 2> pressStates{ D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
	D3D12_RESOURCE_STATES indirectionState = D3D12_RESOURCE_STATE_COMMON;

	// Native DX12 DEFAULT buffers populated each frame from the upload ring
	winrt::com_ptr<ID3D12Resource> bufActiveBricks;
	winrt::com_ptr<ID3D12Resource> bufEmitters;
	winrt::com_ptr<ID3D12Resource> bufColliders;
	winrt::com_ptr<ID3D12Resource> bufDispatchArgs;
	D3D12_RESOURCE_STATES activeBricksState = D3D12_RESOURCE_STATE_COMMON;
	D3D12_RESOURCE_STATES emittersState = D3D12_RESOURCE_STATE_COMMON;
	D3D12_RESOURCE_STATES collidersState = D3D12_RESOURCE_STATE_COMMON;
	D3D12_RESOURCE_STATES dispatchArgsState = D3D12_RESOURCE_STATE_COMMON;

	// Triple-buffered persistently mapped UPLOAD ring for CBs + indirection + structured buffers
	winrt::com_ptr<ID3D12Resource> uploadRing;
	uint8_t* uploadMapped = nullptr;
	uint64_t ringSlotStride = 0u;
	uint64_t offSimCBs = 0u;
	uint64_t offRayCB = 0u;
	uint64_t offIndirection = 0u;
	uint64_t offActiveBricks = 0u;
	uint64_t offEmitters = 0u;
	uint64_t offColliders = 0u;
	uint64_t offDispatchArgs = 0u;
	D3D12_PLACED_SUBRESOURCE_FOOTPRINT indirectionFootprint{};
	uint32_t ringIndex = 0u;

	// Shared 2D interop textures (proven zero-hazard on AMD RADV/VKD3D-Proton and Windows native)
	DX12SharedTexture sharedHalfDepth;
	DX12SharedTexture sharedHalfVolOut;
	uint32_t sharedHalfW = 0u;
	uint32_t sharedHalfH = 0u;

	uint32_t allocatedCapacity = 0u;
	uint32_t velReadIdx = 0u;
	uint32_t stateReadIdx = 0u;
	uint32_t pressReadIdx = 0u;

	bool pipelineAttempted = false;
	bool pipelineReady = false;
	bool interopFailed = false;
	bool asyncQueueFallback = false;
	bool descriptorsDirty = true;
	std::string lastError;

	~DX12Resources()
	{
		Reset(false);
	}

	void WaitGpuIdle()
	{
		if (globals::game::quitGame.load(std::memory_order_relaxed))
			return;
		if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
			if (auto* computeQ = bridge->GetComputeQueue()) {
				const uint64_t v = bridge->SignalQueue(computeQ);
				if (v > 0u)
					bridge->WaitForFenceOnCPU(v, 2000u);
			}
			const uint64_t v = bridge->SignalQueue();
			if (v > 0u)
				bridge->WaitForFenceOnCPU(v, 2000u);
		}
	}

	void Reset(bool a_waitForGpu, bool a_clearAsyncFallback = true)
	{
		if (a_waitForGpu)
			WaitGpuIdle();

		if (uploadRing && uploadMapped)
			uploadRing->Unmap(0u, nullptr);
		uploadMapped = nullptr;
		uploadRing = nullptr;

		sharedHalfDepth.Reset();
		sharedHalfVolOut.Reset();
		sharedHalfW = 0u;
		sharedHalfH = 0u;

		for (auto& r : texVel)
			r = nullptr;
		for (auto& r : texState)
			r = nullptr;
		for (auto& r : texPress)
			r = nullptr;
		texIndirection = nullptr;
		bufActiveBricks = nullptr;
		bufEmitters = nullptr;
		bufColliders = nullptr;
		bufDispatchArgs = nullptr;

		descriptorHeap = nullptr;
		psoInject = nullptr;
		psoAdvectCombust = nullptr;
		psoDivergence = nullptr;
		psoJacobi = nullptr;
		psoProject = nullptr;
		psoRaymarch = nullptr;
		dispatchCmdSig = nullptr;
		stepRootSig = nullptr;
		raymarchRootSig = nullptr;

		allocatedCapacity = 0u;
		velReadIdx = 0u;
		stateReadIdx = 0u;
		pressReadIdx = 0u;
		pipelineAttempted = false;
		pipelineReady = false;
		interopFailed = false;
		if (a_clearAsyncFallback)
			asyncQueueFallback = false;
		descriptorsDirty = true;
		lastError.clear();
	}

	bool EnsurePipeline(ID3D12Device* a_device)
	{
		if (pipelineReady)
			return true;
		if (pipelineAttempted)
			return false;
		pipelineAttempted = true;
		lastError.clear();

		if (!a_device) {
			lastError = "DX12 device unavailable";
			return false;
		}

		// 1. Step root signature: b0 (CBV), t0..t6 (7 SRVs), u0..u2 (3 UAVs), s0..s1 (static point/linear clamp)
		{
			CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 7u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
			CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 3u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

			std::array<CD3DX12_ROOT_PARAMETER1, 3> params{};
			params[0].InitAsConstantBufferView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
			params[1].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
			params[2].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

			std::array<CD3DX12_STATIC_SAMPLER_DESC, 2> samplers{};
			samplers[0].Init(0u, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
			samplers[1].Init(1u, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

			CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
			rootDesc.Init_1_1(static_cast<UINT>(params.size()), params.data(), static_cast<UINT>(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE);

			winrt::com_ptr<ID3DBlob> sigBlob;
			winrt::com_ptr<ID3DBlob> errBlob;
			HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, sigBlob.put(), errBlob.put());
			if (FAILED(hr) || !sigBlob) {
				lastError = std::format("Step root signature serialize failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] Failed to serialize DX12 step root signature (0x{:08X})", static_cast<uint32_t>(hr));
				return false;
			}
			hr = a_device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(stepRootSig.put()));
			if (FAILED(hr) || !stepRootSig) {
				lastError = std::format("Step CreateRootSignature failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] {}", lastError);
				return false;
			}
			stepRootSig->SetName(L"SparseVolumetrics::DX12StepRootSignature");
		}

		// 2. Raymarch root signature: b0 (CBV), t0..t2 (3 SRVs), u0 (1 UAV), s0..s1 (static point/linear clamp)
		{
			CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 3u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
			CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

			std::array<CD3DX12_ROOT_PARAMETER1, 3> params{};
			params[0].InitAsConstantBufferView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
			params[1].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
			params[2].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

			std::array<CD3DX12_STATIC_SAMPLER_DESC, 2> samplers{};
			samplers[0].Init(0u, D3D12_FILTER_MIN_MAG_MIP_POINT, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);
			samplers[1].Init(1u, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

			CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
			rootDesc.Init_1_1(static_cast<UINT>(params.size()), params.data(), static_cast<UINT>(samplers.size()), samplers.data(), D3D12_ROOT_SIGNATURE_FLAG_NONE);

			winrt::com_ptr<ID3DBlob> sigBlob;
			winrt::com_ptr<ID3DBlob> errBlob;
			HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, sigBlob.put(), errBlob.put());
			if (FAILED(hr) || !sigBlob) {
				lastError = std::format("Raymarch root signature serialize failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] {}", lastError);
				return false;
			}
			hr = a_device->CreateRootSignature(0u, sigBlob->GetBufferPointer(), sigBlob->GetBufferSize(), IID_PPV_ARGS(raymarchRootSig.put()));
			if (FAILED(hr) || !raymarchRootSig) {
				lastError = std::format("Raymarch CreateRootSignature failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] {}", lastError);
				return false;
			}
			raymarchRootSig->SetName(L"SparseVolumetrics::DX12RaymarchRootSignature");
		}

		// 3. ExecuteIndirect command signature for active-brick compute dispatch
		{
			D3D12_INDIRECT_ARGUMENT_DESC argDesc{};
			argDesc.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
			D3D12_COMMAND_SIGNATURE_DESC cmdDesc{};
			cmdDesc.ByteStride = sizeof(D3D12_DISPATCH_ARGUMENTS);
			cmdDesc.NumArgumentDescs = 1u;
			cmdDesc.pArgumentDescs = &argDesc;
			cmdDesc.NodeMask = 0u;
			HRESULT hr = a_device->CreateCommandSignature(&cmdDesc, nullptr, IID_PPV_ARGS(dispatchCmdSig.put()));
			if (FAILED(hr) || !dispatchCmdSig) {
				lastError = std::format("CreateCommandSignature failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] {}", lastError);
				return false;
			}
			dispatchCmdSig->SetName(L"SparseVolumetrics::DX12DispatchCommandSignature");
		}

		// 4. Collect common feature defines (REVERSE_Z, ENABLE_ACESCG, etc.)
		std::vector<DX12ShaderDefine> commonDefines;
		for (auto* feature : Feature::GetFeatureList()) {
			if (!feature || !feature->loaded)
				continue;
			for (const auto& [name, value] : feature->GetCommonShaderDefines()) {
				if (std::ranges::none_of(commonDefines, [&](const DX12ShaderDefine& d) { return d.name == name; })) {
					commonDefines.push_back({ std::string(name), std::string(value) });
				}
			}
		}

		auto* shaderCache = DX12ShaderCache::GetSingleton();
		auto compileStepPso = [&](const char* a_passVal, std::wstring_view a_name, winrt::com_ptr<ID3D12PipelineState>& a_outPso) -> bool {
			std::vector<DX12ShaderDefine> defs = commonDefines;
			defs.push_back({ "FLUID_PASS", a_passVal });
			const DX12ShaderBlob blob = shaderCache->CompileFromFile(
				L"Data\\Shaders\\SparseVolumetrics\\DX12\\FluidStep_SM66.cs.hlsl",
				"main",
				"cs_6_6",
				defs);
			if (!blob.IsValid()) {
				lastError = std::format("FluidStep_SM66.cs.hlsl (FLUID_PASS={}): {}",
					a_passVal,
					shaderCache->HasDXC() ? "DXC compile failed" : "dxcompiler.dll unavailable");
				return false;
			}
			a_outPso = shaderCache->CreateComputePipelineState(stepRootSig.get(), blob, a_name, a_device);
			if (!a_outPso) {
				lastError = std::format("FluidStep_SM66.cs.hlsl (FLUID_PASS={}): CreateComputePipelineState failed", a_passVal);
				return false;
			}
			return true;
		};

		if (!compileStepPso("0", L"SparseVolumetrics::DX12InjectPSO", psoInject) ||
			!compileStepPso("1", L"SparseVolumetrics::DX12AdvectCombustPSO", psoAdvectCombust) ||
			!compileStepPso("2", L"SparseVolumetrics::DX12DivergencePSO", psoDivergence) ||
			!compileStepPso("3", L"SparseVolumetrics::DX12JacobiPSO", psoJacobi) ||
			!compileStepPso("4", L"SparseVolumetrics::DX12ProjectPSO", psoProject)) {
			logger::warn("[SparseVolumetrics] DX12 SM 6.6 FluidStep unavailable ({}); falling back to DX11 SM 5.0", lastError);
			return false;
		}

		const DX12ShaderBlob rayBlob = shaderCache->CompileFromFile(
			L"Data\\Shaders\\SparseVolumetrics\\DX12\\FluidRaymarch_SM66.cs.hlsl",
			"main",
			"cs_6_6",
			commonDefines);
		if (!rayBlob.IsValid()) {
			lastError = std::format("FluidRaymarch_SM66.cs.hlsl: {}",
				shaderCache->HasDXC() ? "DXC compile failed" : "dxcompiler.dll unavailable");
			logger::warn("[SparseVolumetrics] DX12 SM 6.6 FluidRaymarch unavailable ({}); falling back to DX11 SM 5.0", lastError);
			return false;
		}
		psoRaymarch = shaderCache->CreateComputePipelineState(raymarchRootSig.get(), rayBlob, L"SparseVolumetrics::DX12RaymarchPSO", a_device);
		if (!psoRaymarch) {
			lastError = "FluidRaymarch_SM66.cs.hlsl: CreateComputePipelineState failed";
			logger::warn("[SparseVolumetrics] {}", lastError);
			return false;
		}

		// 5. Create shader-visible CBV/SRV/UAV descriptor heap
		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.NumDescriptors = kTotalDescriptors;
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		HRESULT hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptorHeap.put()));
		if (FAILED(hr) || !descriptorHeap) {
			lastError = std::format("CreateDescriptorHeap failed (0x{:08X})", static_cast<uint32_t>(hr));
			logger::warn("[SparseVolumetrics] {}", lastError);
			return false;
		}
		descriptorHeap->SetName(L"SparseVolumetrics::DX12DescriptorHeap");
		descriptorStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

		pipelineReady = true;
		descriptorsDirty = true;
		logger::info("[SparseVolumetrics] DX12 SM 6.6 Async Compute sparse-brick pipeline ready");
		return true;
	}

	bool EnsurePoolsAndSharedTargets(ID3D12Device* a_device, uint32_t a_capacity, uint32_t a_halfW, uint32_t a_halfH)
	{
		if (!a_device || a_capacity == 0u || a_halfW == 0u || a_halfH == 0u)
			return false;

		const bool poolChanged = (allocatedCapacity != a_capacity || !texVel[0] || !texState[0] || !texPress[0] || !texIndirection || !uploadRing);
		const bool targetChanged = (sharedHalfW != a_halfW || sharedHalfH != a_halfH || !sharedHalfDepth.IsValid() || !sharedHalfVolOut.IsValid());

		if (!poolChanged && !targetChanged)
			return true;

		WaitGpuIdle();

		if (poolChanged) {
			if (uploadRing && uploadMapped)
				uploadRing->Unmap(0u, nullptr);
			uploadMapped = nullptr;
			uploadRing = nullptr;

			const uint32_t atlasW = kAtlasBricksX * kBrickSize;
			const uint32_t atlasH = kAtlasBricksY * kBrickSize;
			const uint32_t atlasD = (a_capacity / kBricksPerLayer) * kBrickSize;
			const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);

			auto createTex3D = [&](uint32_t w, uint32_t h, uint32_t d, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, const wchar_t* name, winrt::com_ptr<ID3D12Resource>& out) -> bool {
				const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Tex3D(fmt, w, h, static_cast<UINT16>(d), 1u, flags);
				HRESULT hr = a_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.put()));
				if (FAILED(hr) || !out) {
					lastError = std::format("DX12 Tex3D '{}' creation failed (0x{:08X})", Util::WStringToString(name), static_cast<uint32_t>(hr));
					logger::warn("[SparseVolumetrics] {}", lastError);
					return false;
				}
				out->SetName(name);
				return true;
			};

			auto createDefaultBuf = [&](uint64_t bytes, const wchar_t* name, winrt::com_ptr<ID3D12Resource>& out) -> bool {
				const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(bytes);
				HRESULT hr = a_device->CreateCommittedResource(&defaultHeap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(out.put()));
				if (FAILED(hr) || !out) {
					lastError = std::format("DX12 Buffer '{}' creation failed (0x{:08X})", Util::WStringToString(name), static_cast<uint32_t>(hr));
					logger::warn("[SparseVolumetrics] {}", lastError);
					return false;
				}
				out->SetName(name);
				return true;
			};

			if (!createTex3D(atlasW, atlasH, atlasD, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"SparseVolumetrics::DX12Velocity[0]", texVel[0]) ||
				!createTex3D(atlasW, atlasH, atlasD, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"SparseVolumetrics::DX12Velocity[1]", texVel[1]) ||
				!createTex3D(atlasW, atlasH, atlasD, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"SparseVolumetrics::DX12State[0]", texState[0]) ||
				!createTex3D(atlasW, atlasH, atlasD, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"SparseVolumetrics::DX12State[1]", texState[1]) ||
				!createTex3D(atlasW, atlasH, atlasD, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"SparseVolumetrics::DX12Pressure[0]", texPress[0]) ||
				!createTex3D(atlasW, atlasH, atlasD, DXGI_FORMAT_R16_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"SparseVolumetrics::DX12Pressure[1]", texPress[1]) ||
				!createTex3D(kVirtualBricksX, kVirtualBricksY, kVirtualBricksZ, DXGI_FORMAT_R16_UINT, D3D12_RESOURCE_FLAG_NONE, L"SparseVolumetrics::DX12Indirection3D", texIndirection)) {
				return false;
			}

			const uint64_t bricksBytes = static_cast<uint64_t>(a_capacity) * sizeof(ActiveBrickGPU);
			const uint64_t emittersBytes = static_cast<uint64_t>(VolumetricEmitterCatalog::kMaxActiveEmitters) * sizeof(FluidEmitterGPU);
			const uint64_t collidersBytes = static_cast<uint64_t>(VolumetricEmitterCatalog::kMaxActiveColliders) * sizeof(FluidColliderGPU);
			const uint64_t argsBytes = 64u;

			if (!createDefaultBuf(bricksBytes, L"SparseVolumetrics::DX12ActiveBricks", bufActiveBricks) ||
				!createDefaultBuf(emittersBytes, L"SparseVolumetrics::DX12Emitters", bufEmitters) ||
				!createDefaultBuf(collidersBytes, L"SparseVolumetrics::DX12Colliders", bufColliders) ||
				!createDefaultBuf(argsBytes, L"SparseVolumetrics::DX12DispatchArgs", bufDispatchArgs)) {
				return false;
			}

			// Compute exact copyable footprint for the 32x32x16 R16_UINT indirection texture
			const D3D12_RESOURCE_DESC indDesc = texIndirection->GetDesc();
			UINT64 indTotalBytes = 0u;
			a_device->GetCopyableFootprints(&indDesc, 0u, 1u, 0u, &indirectionFootprint, nullptr, nullptr, &indTotalBytes);

			offSimCBs = 0u;
			offRayCB = offSimCBs + static_cast<uint64_t>(Align256(sizeof(FluidSimCB))) * kSimSubpassesMax;
			offIndirection = (offRayCB + Align256(sizeof(FluidRaymarchCB)) + 511u) & ~uint64_t{ 511u };
			offActiveBricks = (offIndirection + indTotalBytes + 255u) & ~uint64_t{ 255u };
			offEmitters = (offActiveBricks + bricksBytes + 255u) & ~uint64_t{ 255u };
			offColliders = (offEmitters + emittersBytes + 255u) & ~uint64_t{ 255u };
			offDispatchArgs = (offColliders + collidersBytes + 255u) & ~uint64_t{ 255u };
			ringSlotStride = (offDispatchArgs + argsBytes + 511u) & ~uint64_t{ 511u };
			ringIndex = 0u;

			const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
			const CD3DX12_RESOURCE_DESC upDesc = CD3DX12_RESOURCE_DESC::Buffer(ringSlotStride * kRingSlots);
			HRESULT hr = a_device->CreateCommittedResource(&uploadHeap, D3D12_HEAP_FLAG_NONE, &upDesc, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(uploadRing.put()));
			if (FAILED(hr) || !uploadRing) {
				lastError = std::format("DX12 upload ring creation failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] {}", lastError);
				return false;
			}
			uploadRing->SetName(L"SparseVolumetrics::DX12UploadRing");

			const D3D12_RANGE emptyRead{ 0u, 0u };
			void* mapped = nullptr;
			hr = uploadRing->Map(0u, &emptyRead, &mapped);
			if (FAILED(hr) || !mapped) {
				lastError = std::format("DX12 upload ring Map failed (0x{:08X})", static_cast<uint32_t>(hr));
				logger::warn("[SparseVolumetrics] {}", lastError);
				return false;
			}
			uploadMapped = static_cast<uint8_t*>(mapped);

			velStates = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
			stateStates = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
			pressStates = { D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COMMON };
			indirectionState = D3D12_RESOURCE_STATE_COMMON;
			activeBricksState = D3D12_RESOURCE_STATE_COMMON;
			emittersState = D3D12_RESOURCE_STATE_COMMON;
			collidersState = D3D12_RESOURCE_STATE_COMMON;
			dispatchArgsState = D3D12_RESOURCE_STATE_COMMON;
			velReadIdx = 0u;
			stateReadIdx = 0u;
			pressReadIdx = 0u;
			allocatedCapacity = a_capacity;
			descriptorsDirty = true;
		}

		if (targetChanged) {
			D3D11_TEXTURE2D_DESC depthDesc{};
			depthDesc.Width = a_halfW;
			depthDesc.Height = a_halfH;
			depthDesc.MipLevels = 1u;
			depthDesc.ArraySize = 1u;
			depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
			depthDesc.SampleDesc = { 1u, 0u };
			depthDesc.Usage = D3D11_USAGE_DEFAULT;
			depthDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			D3D11_TEXTURE2D_DESC volDesc = depthDesc;
			volDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;

			if (!sharedHalfDepth.Create(depthDesc, "SparseVolumetrics::DX12SharedHalfDepth") ||
				!sharedHalfVolOut.Create(volDesc, "SparseVolumetrics::DX12SharedHalfVolumetric")) {
				lastError = std::format("DX12 shared interop 2D targets ({}x{}) failed", a_halfW, a_halfH);
				logger::warn("[SparseVolumetrics] {}", lastError);
				interopFailed = true;
				return false;
			}
			sharedHalfW = a_halfW;
			sharedHalfH = a_halfH;
			descriptorsDirty = true;
		}

		return true;
	}

	void PopulateDescriptors(ID3D12Device* a_device)
	{
		if (!descriptorsDirty || !descriptorHeap)
			return;

		const D3D12_CPU_DESCRIPTOR_HANDLE heapBase = descriptorHeap->GetCPUDescriptorHandleForHeapStart();
		auto slot = [&](uint32_t a_index) {
			return CD3DX12_CPU_DESCRIPTOR_HANDLE(heapBase, static_cast<INT>(a_index), descriptorStride);
		};

		auto createSrv3D = [&](uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_fmt) {
			D3D12_SHADER_RESOURCE_VIEW_DESC d{};
			d.Format = a_fmt;
			d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
			d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			d.Texture3D.MostDetailedMip = 0u;
			d.Texture3D.MipLevels = 1u;
			a_device->CreateShaderResourceView(a_res, &d, slot(a_slot));
		};

		auto createUav3D = [&](uint32_t a_slot, ID3D12Resource* a_res, DXGI_FORMAT a_fmt, uint32_t a_depth) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
			d.Format = a_fmt;
			d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
			d.Texture3D.MipSlice = 0u;
			d.Texture3D.FirstWSlice = 0u;
			d.Texture3D.WSize = a_depth;
			a_device->CreateUnorderedAccessView(a_res, nullptr, &d, slot(a_slot));
		};

		auto createStructuredSrv = [&](uint32_t a_slot, ID3D12Resource* a_res, uint32_t a_count, uint32_t a_stride) {
			D3D12_SHADER_RESOURCE_VIEW_DESC d{};
			d.Format = DXGI_FORMAT_UNKNOWN;
			d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			d.Buffer.FirstElement = 0u;
			d.Buffer.NumElements = a_count;
			d.Buffer.StructureByteStride = a_stride;
			a_device->CreateShaderResourceView(a_res, &d, slot(a_slot));
		};

		const uint32_t atlasD = (allocatedCapacity / kBricksPerLayer) * kBrickSize;

		for (uint32_t combo = 0u; combo < kStepComboCount; ++combo) {
			const uint32_t vr = combo & 1u;
			const uint32_t sr = (combo >> 1u) & 1u;
			const uint32_t pr = (combo >> 2u) & 1u;
			const uint32_t base = combo * kDescriptorsPerStepCombo;

			createSrv3D(base + 0u, texVel[vr].get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
			createSrv3D(base + 1u, texState[sr].get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
			createSrv3D(base + 2u, texPress[pr].get(), DXGI_FORMAT_R16_FLOAT);
			createSrv3D(base + 3u, texIndirection.get(), DXGI_FORMAT_R16_UINT);
			createStructuredSrv(base + 4u, bufActiveBricks.get(), allocatedCapacity, sizeof(ActiveBrickGPU));
			createStructuredSrv(base + 5u, bufEmitters.get(), VolumetricEmitterCatalog::kMaxActiveEmitters, sizeof(FluidEmitterGPU));
			createStructuredSrv(base + 6u, bufColliders.get(), VolumetricEmitterCatalog::kMaxActiveColliders, sizeof(FluidColliderGPU));

			createUav3D(base + 7u, texVel[vr ^ 1u].get(), DXGI_FORMAT_R16G16B16A16_FLOAT, atlasD);
			createUav3D(base + 8u, texState[sr ^ 1u].get(), DXGI_FORMAT_R16G16B16A16_FLOAT, atlasD);
			createUav3D(base + 9u, texPress[pr ^ 1u].get(), DXGI_FORMAT_R16_FLOAT, atlasD);
		}

		// Raymarch descriptor tables for stateReadIdx = 0 and 1
		for (uint32_t sr = 0u; sr < 2u; ++sr) {
			const uint32_t base = kRaymarchDescriptorBase + sr * 4u;
			createSrv3D(base + 0u, texState[sr].get(), DXGI_FORMAT_R16G16B16A16_FLOAT);
			createSrv3D(base + 1u, texIndirection.get(), DXGI_FORMAT_R16_UINT);

			D3D12_SHADER_RESOURCE_VIEW_DESC depthSrv{};
			depthSrv.Format = DXGI_FORMAT_R32_FLOAT;
			depthSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			depthSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			depthSrv.Texture2D.MostDetailedMip = 0u;
			depthSrv.Texture2D.MipLevels = 1u;
			a_device->CreateShaderResourceView(sharedHalfDepth.GetResource12(), &depthSrv, slot(base + 2u));

			D3D12_UNORDERED_ACCESS_VIEW_DESC volUav{};
			volUav.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			volUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			volUav.Texture2D.MipSlice = 0u;
			a_device->CreateUnorderedAccessView(sharedHalfVolOut.GetResource12(), nullptr, &volUav, slot(base + 3u));
		}

		descriptorsDirty = false;
	}
};

SparseFluidGrid::SparseFluidGrid()
{
	indirectionCPU.fill(kEmptyBrickId);
}

SparseFluidGrid::~SparseFluidGrid()
{
	ReleaseDX12Resources(false);
}

uint32_t SparseFluidGrid::QuantizeBrickBudget(uint32_t a_requested)
{
	const uint32_t clamped = std::clamp(a_requested, kMinBrickBudget, kMaxBrickBudget);
	return ((clamped + kBricksPerLayer - 1u) / kBricksPerLayer) * kBricksPerLayer;
}

void SparseFluidGrid::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device)
		return;

	if (!DX12Bridge::GetSingleton()->IsReady() && globals::d3d::context) {
		DX12Bridge::GetSingleton()->InitializeFromD3D11(device, globals::d3d::context);
	}

	cbSim = std::make_unique<ConstantBuffer>(ConstantBufferDesc<FluidSimCB>(), "SparseVolumetrics::FluidSimCB");
	cbRaymarch = std::make_unique<ConstantBuffer>(ConstantBufferDesc<FluidRaymarchCB>(), "SparseVolumetrics::FluidRaymarchCB");

	{
		D3D11_SAMPLER_DESC sDesc{};
		sDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		sDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sDesc.MaxAnisotropy = 1u;
		sDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&sDesc, pointClampSampler.put()));
		Util::SetResourceName(pointClampSampler.get(), "SparseVolumetrics::PointClampSampler");

		sDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		DX::ThrowIfFailed(device->CreateSamplerState(&sDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "SparseVolumetrics::LinearClampSampler");
	}

	{
		D3D11_BUFFER_DESC emitDesc{};
		emitDesc.Usage = D3D11_USAGE_DYNAMIC;
		emitDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		emitDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		emitDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		emitDesc.StructureByteStride = sizeof(FluidEmitterGPU);
		emitDesc.ByteWidth = sizeof(FluidEmitterGPU) * VolumetricEmitterCatalog::kMaxActiveEmitters;
		bufEmitters = std::make_unique<Buffer>(emitDesc, nullptr, "SparseVolumetrics::EmittersBuffer");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0u;
		srvDesc.Buffer.NumElements = VolumetricEmitterCatalog::kMaxActiveEmitters;
		bufEmitters->CreateSRV(srvDesc);
	}

	{
		D3D11_BUFFER_DESC colDesc{};
		colDesc.Usage = D3D11_USAGE_DYNAMIC;
		colDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		colDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		colDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		colDesc.StructureByteStride = sizeof(FluidColliderGPU);
		colDesc.ByteWidth = sizeof(FluidColliderGPU) * VolumetricEmitterCatalog::kMaxActiveColliders;
		bufColliders = std::make_unique<Buffer>(colDesc, nullptr, "SparseVolumetrics::CollidersBuffer");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0u;
		srvDesc.Buffer.NumElements = VolumetricEmitterCatalog::kMaxActiveColliders;
		bufColliders->CreateSRV(srvDesc);
	}

	{
		D3D11_BUFFER_DESC argsDesc{};
		argsDesc.Usage = D3D11_USAGE_DEFAULT;
		argsDesc.BindFlags = 0u;
		argsDesc.CPUAccessFlags = 0u;
		argsDesc.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
		argsDesc.ByteWidth = sizeof(uint32_t) * 4u;
		bufDispatchArgs = std::make_unique<Buffer>(argsDesc, nullptr, "SparseVolumetrics::DispatchIndirectArgs");
	}

	{
		D3D11_TEXTURE3D_DESC indDesc{};
		indDesc.Width = kVirtualBricksX;
		indDesc.Height = kVirtualBricksY;
		indDesc.Depth = kVirtualBricksZ;
		indDesc.MipLevels = 1u;
		indDesc.Format = DXGI_FORMAT_R16_UINT;
		indDesc.Usage = D3D11_USAGE_DEFAULT;
		indDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		texIndirection = std::make_unique<Texture3D>(indDesc, "SparseVolumetrics::IndirectionTable3D");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_R16_UINT;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		srvDesc.Texture3D.MostDetailedMip = 0u;
		srvDesc.Texture3D.MipLevels = 1u;
		texIndirection->CreateSRV(srvDesc);
	}

	CompileDX11Shaders();
	ResetGrid();
}

std::string SparseFluidGrid::DescribeDX11CompileFailure(
	const wchar_t* a_path,
	const std::vector<std::pair<const char*, const char*>>& a_defines)
{
	const std::filesystem::path fsPath = a_path ? std::filesystem::path(a_path) : std::filesystem::path();
	const std::string shortName = fsPath.filename().empty() ? Util::WStringToString(a_path ? a_path : L"") : fsPath.filename().string();
	const std::string defSummary = FormatDefineSummary(a_defines);
	const std::string label = defSummary.empty() ? shortName : std::format("{} [{}]", shortName, defSummary);

	std::error_code ec;
	if (!a_path || !std::filesystem::exists(fsPath, ec)) {
		return std::format("{}: file not found ({})", label, Util::WStringToString(a_path ? a_path : L""));
	}

	Util::CustomInclude include;
	std::vector<D3D_SHADER_MACRO> macros;
	for (const auto& [name, value] : a_defines) {
		if (name && name[0] != '\0')
			macros.push_back({ name, value });
	}
	auto stateDefs = globals::state ? globals::state->GetDefines() : nullptr;
	if (stateDefs && !stateDefs->empty()) {
		for (const auto& [name, value] : *stateDefs)
			macros.push_back({ name.c_str(), value.c_str() });
	}
	std::vector<std::pair<std::string, std::string>> featureDefs;
	for (auto* feature : Feature::GetFeatureList()) {
		if (!feature || !feature->loaded)
			continue;
		for (const auto& [name, value] : feature->GetCommonShaderDefines()) {
			if (std::ranges::none_of(macros, [&](const D3D_SHADER_MACRO& m) { return m.Name && name == m.Name; }) &&
				std::ranges::none_of(featureDefs, [&](const auto& d) { return d.first == name; })) {
				featureDefs.emplace_back(std::string(name), std::string(value));
			}
		}
	}
	for (const auto& [name, value] : featureDefs) {
		macros.push_back({ name.c_str(), value.empty() ? nullptr : value.c_str() });
	}
	macros.push_back({ "COMPUTESHADER", "" });
	macros.push_back({ "WINPC", "" });
	macros.push_back({ "DX11", "" });
	macros.push_back({ nullptr, nullptr });

	winrt::com_ptr<ID3DBlob> codeBlob;
	winrt::com_ptr<ID3DBlob> errBlob;
	const HRESULT hr = ShaderTrace::Compile<D3DCompileFromFile>("FXC.SparseFluid",
		a_path,
		macros.data(),
		&include,
		"main",
		"cs_5_0",
		D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3,
		0u,
		codeBlob.put(),
		errBlob.put());
	if (FAILED(hr)) {
		if (errBlob && errBlob->GetBufferPointer() && errBlob->GetBufferSize() > 0u) {
			const std::string line = ExtractFirstErrorLine(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize());
			if (!line.empty())
				return std::format("{}: {}", label, line);
		}
		return std::format("{}: D3DCompileFromFile failed (0x{:08X})", label, static_cast<uint32_t>(hr));
	}

	return std::format("{}: D3D11 CreateComputeShader failed (see CommunityShaders.log)", label);
}

void SparseFluidGrid::CompileDX11Shaders()
{
	injectCS = nullptr;
	advectCombustCS = nullptr;
	divergenceCS = nullptr;
	jacobiCS = nullptr;
	projectCS = nullptr;
	raymarchCS = nullptr;
	smokeBoundsCS = nullptr;
	copyDepthCS = nullptr;
	telemetry.dx11CompileError.clear();

	uint32_t failedCount = 0u;
	std::string firstError;

	auto compile = [&](const wchar_t* a_path, const std::vector<std::pair<const char*, const char*>>& a_defines, const char* a_name, winrt::com_ptr<ID3D11ComputeShader>& a_out) {
		if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path, a_defines, "cs_5_0"))) {
			a_out.attach(raw);
			Util::SetResourceName(a_out.get(), "%s", a_name);
		} else {
			const std::string reason = DescribeDX11CompileFailure(a_path, a_defines);
			logger::error("[SparseVolumetrics] {}", reason);
			if (firstError.empty())
				firstError = reason;
			++failedCount;
		}
	};

	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidInjectCS.hlsl", {}, "SparseVolumetrics::FluidInjectCS", injectCS);
	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidAdvectCombustCS.hlsl", {}, "SparseVolumetrics::FluidAdvectCombustCS", advectCombustCS);
	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidProjectCS.hlsl", { { "PROJECT_PASS", "0" } }, "SparseVolumetrics::FluidDivergenceCS", divergenceCS);
	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidProjectCS.hlsl", { { "PROJECT_PASS", "1" } }, "SparseVolumetrics::FluidJacobiCS", jacobiCS);
	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidProjectCS.hlsl", { { "PROJECT_PASS", "2" } }, "SparseVolumetrics::FluidProjectCS", projectCS);
	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidRaymarchCS.hlsl", {}, "SparseVolumetrics::FluidRaymarchCS", raymarchCS);
	compile(L"Data\\Shaders\\SparseVolumetrics\\FluidRaymarchCS.hlsl", { { "COPY_DEPTH_ONLY", "1" } }, "SparseVolumetrics::FluidCopyHalfDepthCS", copyDepthCS);

	// Optional acceleration. A missing shader leaves the full DDA intact.
	if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(
			L"Data\\Shaders\\SparseVolumetrics\\SmokeBoundsCS.hlsl", {}, "cs_5_0"))) {
		smokeBoundsCS.attach(raw);
		Util::SetResourceName(smokeBoundsCS.get(), "SparseVolumetrics::SmokeBoundsCS");
	}

	if (failedCount > 1u) {
		telemetry.dx11CompileError = std::format("{} (+{} more)", firstError, failedCount - 1u);
	} else {
		telemetry.dx11CompileError = firstError;
	}
	telemetry.dx11ShadersOk = ShadersOK();
}

bool SparseFluidGrid::ShadersOK() const
{
	return injectCS && advectCombustCS && divergenceCS && jacobiCS && projectCS && raymarchCS && copyDepthCS;
}

void SparseFluidGrid::ClearShaderCache()
{
	ReleaseDX12Resources(true);
	CompileDX11Shaders();
	ResetGrid();
}

void SparseFluidGrid::ReleaseDX12Resources(bool a_waitForGpu)
{
	if (dx12) {
		dx12->Reset(a_waitForGpu);
		dx12.reset();
	}
}

void SparseFluidGrid::ReleaseGPUResources()
{
	for (auto& t : texVelocity)
		t.reset();
	for (auto& t : texState)
		t.reset();
	for (auto& t : texPressure)
		t.reset();
	bufActiveBricks.reset();
	bufSmokeBounds.reset();
	telemetry.brickCapacity = 0;
	telemetry.halfWidth = telemetry.halfHeight = 0;
	texHalfVolumetric.reset();
	texHalfDepth.reset();
	texPreview.reset();
	allocatedHalfW = 0u;
	allocatedHalfH = 0u;
	poolCapacity = 0u;
	activeVolOutputSRV = nullptr;
	activeHalfDepthSRV = nullptr;
	ReleaseDX12Resources(true);
	ResetGrid();
}

void SparseFluidGrid::ResetGrid()
{
	indirectionCPU.fill(kEmptyBrickId);
	brickSlots.clear();
	freeBrickStack.clear();
	activeBricksCPU.clear();

	if (poolCapacity > 0u) {
		brickSlots.resize(poolCapacity);
		freeBrickStack.reserve(poolCapacity);
		for (uint32_t i = poolCapacity; i > 0u; --i)
			freeBrickStack.push_back(static_cast<uint16_t>(i - 1u));
	}

	hasGridOrigin = false;
	forceResetAllBricks = true;
	velReadIdx = 0u;
	stateReadIdx = 0u;
	pressReadIdx = 0u;
	telemetry.activeBrickCount = 0u;
	telemetry.allocatedBrickCount = 0u;
	telemetry.newlyClearedCount = 0u;
	telemetry.evictedCount = 0u;

	if (auto* context = globals::d3d::context) {
		constexpr float kZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		for (auto& t : texVelocity) {
			if (t && t->uav)
				context->ClearUnorderedAccessViewFloat(t->uav.get(), kZero);
		}
		for (auto& t : texState) {
			if (t && t->uav)
				context->ClearUnorderedAccessViewFloat(t->uav.get(), kZero);
		}
		for (auto& t : texPressure) {
			if (t && t->uav)
				context->ClearUnorderedAccessViewFloat(t->uav.get(), kZero);
		}
		if (texHalfVolumetric && texHalfVolumetric->uav) {
			constexpr float kClearVol[4]{ 0.0f, 0.0f, 0.0f, 1.0f };
			context->ClearUnorderedAccessViewFloat(texHalfVolumetric->uav.get(), kClearVol);
		}
	}
}

void SparseFluidGrid::SetExternalWindField(ID3D11ShaderResourceView* a_windSRV, const WindFieldParams& a_params)
{
	externalWindSRV = a_windSRV;
	externalWindParams = a_params;
	telemetry.externalWindBound = (externalWindSRV != nullptr) || (externalWindParams.invExtentAndEnabled.w > 0.5f);
}

bool SparseFluidGrid::EnsureDX11PoolResources(uint32_t a_brickCapacity)
{
	if (poolCapacity == a_brickCapacity && texVelocity[0] && texState[0] && texPressure[0] && bufActiveBricks)
		return true;

	auto* device = globals::d3d::device;
	if (!device || a_brickCapacity == 0u)
		return false;

	try {
		const uint32_t atlasW = kAtlasBricksX * kBrickSize;
		const uint32_t atlasH = kAtlasBricksY * kBrickSize;
		const uint32_t atlasD = (a_brickCapacity / kBricksPerLayer) * kBrickSize;

		auto makePoolTex = [&](DXGI_FORMAT a_fmt, const char* a_name) {
			D3D11_TEXTURE3D_DESC desc{};
			desc.Width = atlasW;
			desc.Height = atlasH;
			desc.Depth = atlasD;
			desc.MipLevels = 1u;
			desc.Format = a_fmt;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			auto tex = std::make_unique<Texture3D>(desc, a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_fmt;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
			srvDesc.Texture3D.MostDetailedMip = 0u;
			srvDesc.Texture3D.MipLevels = 1u;
			tex->CreateSRV(srvDesc);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_fmt;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
			uavDesc.Texture3D.MipSlice = 0u;
			uavDesc.Texture3D.FirstWSlice = 0u;
			uavDesc.Texture3D.WSize = atlasD;
			tex->CreateUAV(uavDesc);
			return tex;
		};

		texVelocity[0] = makePoolTex(DXGI_FORMAT_R16G16B16A16_FLOAT, "SparseVolumetrics::VelocityAtlas[0]");
		texVelocity[1] = makePoolTex(DXGI_FORMAT_R16G16B16A16_FLOAT, "SparseVolumetrics::VelocityAtlas[1]");
		texState[0] = makePoolTex(DXGI_FORMAT_R16G16B16A16_FLOAT, "SparseVolumetrics::StateAtlas[0]");
		texState[1] = makePoolTex(DXGI_FORMAT_R16G16B16A16_FLOAT, "SparseVolumetrics::StateAtlas[1]");
		texPressure[0] = makePoolTex(DXGI_FORMAT_R16_FLOAT, "SparseVolumetrics::PressureAtlas[0]");
		texPressure[1] = makePoolTex(DXGI_FORMAT_R16_FLOAT, "SparseVolumetrics::PressureAtlas[1]");

		D3D11_BUFFER_DESC bDesc{};
		bDesc.Usage = D3D11_USAGE_DYNAMIC;
		bDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bDesc.StructureByteStride = sizeof(ActiveBrickGPU);
		bDesc.ByteWidth = sizeof(ActiveBrickGPU) * a_brickCapacity;
		bufActiveBricks = std::make_unique<Buffer>(bDesc, nullptr, "SparseVolumetrics::ActiveBricksBuffer");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0u;
		srvDesc.Buffer.NumElements = a_brickCapacity;
		bufActiveBricks->CreateSRV(srvDesc);

		bDesc.Usage = D3D11_USAGE_DEFAULT;
		bDesc.CPUAccessFlags = 0;
		bDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
		bDesc.StructureByteStride = sizeof(uint32_t);
		bDesc.ByteWidth = sizeof(uint32_t) * a_brickCapacity;
		bufSmokeBounds = std::make_unique<Buffer>(bDesc, nullptr, "SparseVolumetrics::SmokeBounds");
		bufSmokeBounds->CreateSRV(srvDesc);
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.NumElements = a_brickCapacity;
		bufSmokeBounds->CreateUAV(uavDesc);

		const bool hadMatchingCpuPool = (poolCapacity == a_brickCapacity && brickSlots.size() == a_brickCapacity);
		poolCapacity = a_brickCapacity;
		telemetry.brickCapacity = a_brickCapacity;
		if (!hadMatchingCpuPool) {
			ResetGrid();
		} else {
			velReadIdx = 0u;
			stateReadIdx = 0u;
			pressReadIdx = 0u;
			if (auto* context = globals::d3d::context) {
				constexpr float kZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
				for (auto& t : texVelocity)
					if (t && t->uav)
						context->ClearUnorderedAccessViewFloat(t->uav.get(), kZero);
				for (auto& t : texState)
					if (t && t->uav)
						context->ClearUnorderedAccessViewFloat(t->uav.get(), kZero);
				for (auto& t : texPressure)
					if (t && t->uav)
						context->ClearUnorderedAccessViewFloat(t->uav.get(), kZero);
			}
		}
		logger::info("[SparseVolumetrics] Allocated sparse 3D brick pool: {} bricks ({}x{}x{} atlas)", a_brickCapacity, atlasW, atlasH, atlasD);
		return true;
	} catch (...) {
		logger::error("[SparseVolumetrics] Failed to allocate DX11 sparse 3D brick pool");
		return false;
	}
}

bool SparseFluidGrid::EnsureHalfResTextures(uint32_t a_halfW, uint32_t a_halfH)
{
	if (a_halfW == 0u || a_halfH == 0u)
		return false;

	if (allocatedHalfW == a_halfW && allocatedHalfH == a_halfH && texHalfVolumetric && texHalfDepth && texPreview)
		return true;

	try {
		auto make2D = [&](DXGI_FORMAT a_fmt, const char* a_name) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_halfW;
			desc.Height = a_halfH;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = a_fmt;
			desc.SampleDesc = { 1u, 0u };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			auto tex = std::make_unique<Texture2D>(desc, a_name);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = a_fmt;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0u;
			srvDesc.Texture2D.MipLevels = 1u;
			tex->CreateSRV(srvDesc);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = a_fmt;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0u;
			tex->CreateUAV(uavDesc);
			return tex;
		};

		texHalfVolumetric = make2D(DXGI_FORMAT_R16G16B16A16_FLOAT, "SparseVolumetrics::HalfResVolumetric");
		texHalfDepth = make2D(DXGI_FORMAT_R32_FLOAT, "SparseVolumetrics::HalfResDepth");
		texPreview = make2D(DXGI_FORMAT_R16G16B16A16_FLOAT, "SparseVolumetrics::DebugPreview");

		allocatedHalfW = a_halfW;
		allocatedHalfH = a_halfH;
		telemetry.halfWidth = a_halfW;
		telemetry.halfHeight = a_halfH;
		return true;
	} catch (...) {
		logger::error("[SparseVolumetrics] Failed to allocate half-res volumetric textures {}x{}", a_halfW, a_halfH);
		return false;
	}
}

void SparseFluidGrid::FreeBrickSlot(uint16_t a_physId)
{
	if (a_physId >= brickSlots.size())
		return;
	auto& slot = brickSlots[a_physId];
	if (!slot.allocated)
		return;
	const size_t idx = IndirectionIndex(slot.virtualX, slot.virtualY, slot.virtualZ);
	if (idx < indirectionCPU.size() && indirectionCPU[idx] == a_physId)
		indirectionCPU[idx] = kEmptyBrickId;
	slot = {};
	freeBrickStack.push_back(a_physId);
}

uint16_t SparseFluidGrid::TouchOrAllocateBrick(int32_t a_vx, int32_t a_vy, int32_t a_vz, uint64_t a_simStep, const float3& a_playerBrickCoord)
{
	if (a_vx < 0 || a_vx >= static_cast<int32_t>(kVirtualBricksX) ||
		a_vy < 0 || a_vy >= static_cast<int32_t>(kVirtualBricksY) ||
		a_vz < 0 || a_vz >= static_cast<int32_t>(kVirtualBricksZ)) {
		return kEmptyBrickId;
	}

	const size_t idx = IndirectionIndex(static_cast<uint32_t>(a_vx), static_cast<uint32_t>(a_vy), static_cast<uint32_t>(a_vz));
	const uint16_t existing = indirectionCPU[idx];
	if (existing != kEmptyBrickId && existing < brickSlots.size()) {
		brickSlots[existing].lastTouchedFrame = a_simStep;
		return existing;
	}

	uint16_t chosen = kEmptyBrickId;
	if (!freeBrickStack.empty()) {
		chosen = freeBrickStack.back();
		freeBrickStack.pop_back();
	} else {
		// LRU eviction preferring oldest untouched brick (and furthest from player on tie)
		uint64_t oldestStep = UINT64_MAX;
		float bestDistSq = -1.0f;
		for (uint32_t i = 0u; i < brickSlots.size(); ++i) {
			const auto& s = brickSlots[i];
			if (!s.allocated || s.lastTouchedFrame == a_simStep)
				continue;
			const float dx = static_cast<float>(s.virtualX) + 0.5f - a_playerBrickCoord.x;
			const float dy = static_cast<float>(s.virtualY) + 0.5f - a_playerBrickCoord.y;
			const float dz = static_cast<float>(s.virtualZ) + 0.5f - a_playerBrickCoord.z;
			const float distSq = dx * dx + dy * dy + dz * dz;
			if (s.lastTouchedFrame < oldestStep || (s.lastTouchedFrame == oldestStep && distSq > bestDistSq)) {
				oldestStep = s.lastTouchedFrame;
				bestDistSq = distSq;
				chosen = static_cast<uint16_t>(i);
			}
		}
		if (chosen == kEmptyBrickId)
			return kEmptyBrickId;

		// Unlink evicted slot from its previous virtual coordinate
		const auto& oldSlot = brickSlots[chosen];
		const size_t oldIdx = IndirectionIndex(oldSlot.virtualX, oldSlot.virtualY, oldSlot.virtualZ);
		if (oldIdx < indirectionCPU.size() && indirectionCPU[oldIdx] == chosen)
			indirectionCPU[oldIdx] = kEmptyBrickId;
		++telemetry.evictedCount;
	}

	auto& slot = brickSlots[chosen];
	slot.virtualX = static_cast<uint16_t>(a_vx);
	slot.virtualY = static_cast<uint16_t>(a_vy);
	slot.virtualZ = static_cast<uint16_t>(a_vz);
	slot.allocated = true;
	slot.needsClear = true;
	slot.lastTouchedFrame = a_simStep;
	indirectionCPU[idx] = chosen;
	return chosen;
}

void SparseFluidGrid::UpdateBrickAllocation(
	const float3& a_anchorWS,
	float a_voxelSize,
	uint32_t a_brickCapacity,
	const std::vector<VolumetricEmitterCatalog::ActiveEmitter>& a_emitters,
	const float3& a_windWorldVel,
	uint64_t a_simStep,
	bool a_simWillRun)
{
	if (brickSlots.size() != a_brickCapacity) {
		poolCapacity = a_brickCapacity;
		ResetGrid();
	}

	const float brickWorldSize = a_voxelSize * static_cast<float>(kBrickSize);
	const float invBrickWorld = 1.0f / std::max(brickWorldSize, 1.0f);
	if (std::abs(a_voxelSize - lastVoxelSize) > 0.05f) {
		lastVoxelSize = a_voxelSize;
		ResetGrid();
	}

	const int32_t targetOx = static_cast<int32_t>(std::floor(a_anchorWS.x * invBrickWorld)) - static_cast<int32_t>(kVirtualBricksX / 2u);
	const int32_t targetOy = static_cast<int32_t>(std::floor(a_anchorWS.y * invBrickWorld)) - static_cast<int32_t>(kVirtualBricksY / 2u);
	const int32_t targetOz = static_cast<int32_t>(std::floor(a_anchorWS.z * invBrickWorld)) - 6;

	if (!hasGridOrigin) {
		originBrickX = targetOx;
		originBrickY = targetOy;
		originBrickZ = targetOz;
		hasGridOrigin = true;
	} else if (targetOx != originBrickX || targetOy != originBrickY || targetOz != originBrickZ) {
		const int32_t dx = targetOx - originBrickX;
		const int32_t dy = targetOy - originBrickY;
		const int32_t dz = targetOz - originBrickZ;

		if (std::abs(dx) >= static_cast<int32_t>(kVirtualBricksX) ||
			std::abs(dy) >= static_cast<int32_t>(kVirtualBricksY) ||
			std::abs(dz) >= static_cast<int32_t>(kVirtualBricksZ)) {
			ResetGrid();
			originBrickX = targetOx;
			originBrickY = targetOy;
			originBrickZ = targetOz;
			hasGridOrigin = true;
		} else {
			// Shift world-locked indirection table while preserving in-bounds physical bricks seamlessly
			indirectionCPU.fill(kEmptyBrickId);
			for (uint32_t i = 0u; i < brickSlots.size(); ++i) {
				auto& s = brickSlots[i];
				if (!s.allocated)
					continue;
				const int32_t nx = static_cast<int32_t>(s.virtualX) - dx;
				const int32_t ny = static_cast<int32_t>(s.virtualY) - dy;
				const int32_t nz = static_cast<int32_t>(s.virtualZ) - dz;
				if (nx < 0 || nx >= static_cast<int32_t>(kVirtualBricksX) ||
					ny < 0 || ny >= static_cast<int32_t>(kVirtualBricksY) ||
					nz < 0 || nz >= static_cast<int32_t>(kVirtualBricksZ)) {
					s = {};
					freeBrickStack.push_back(static_cast<uint16_t>(i));
				} else {
					s.virtualX = static_cast<uint16_t>(nx);
					s.virtualY = static_cast<uint16_t>(ny);
					s.virtualZ = static_cast<uint16_t>(nz);
					indirectionCPU[IndirectionIndex(static_cast<uint32_t>(nx), static_cast<uint32_t>(ny), static_cast<uint32_t>(nz))] = static_cast<uint16_t>(i);
				}
			}
			originBrickX = targetOx;
			originBrickY = targetOy;
			originBrickZ = targetOz;
		}
	}

	const double originXWS = static_cast<double>(originBrickX) * static_cast<double>(brickWorldSize);
	const double originYWS = static_cast<double>(originBrickY) * static_cast<double>(brickWorldSize);
	const double originZWS = static_cast<double>(originBrickZ) * static_cast<double>(brickWorldSize);

	telemetry.gridOriginWS = { static_cast<float>(originXWS), static_cast<float>(originYWS), static_cast<float>(originZWS) };
	telemetry.brickWorldSize = brickWorldSize;
	telemetry.evictedCount = 0u;

	const float3 playerBrickCoord{
		static_cast<float>((static_cast<double>(a_anchorWS.x) - originXWS) * invBrickWorld),
		static_cast<float>((static_cast<double>(a_anchorWS.y) - originYWS) * invBrickWorld),
		static_cast<float>((static_cast<double>(a_anchorWS.z) - originZWS) * invBrickWorld)
	};

	// Reclaim idle bricks whose emitters have moved out of range or expired
	for (uint32_t i = 0u; i < brickSlots.size(); ++i) {
		const auto& s = brickSlots[i];
		if (s.allocated && a_simStep > s.lastTouchedFrame && (a_simStep - s.lastTouchedFrame) > kBrickIdleTimeoutSteps) {
			FreeBrickSlot(static_cast<uint16_t>(i));
		}
	}

	// Touch/allocate bricks covering each active emitter and its buoyant/wind-drifted plume column
	const float windShiftX = std::clamp(a_windWorldVel.x * 0.45f, -brickWorldSize, brickWorldSize);
	const float windShiftY = std::clamp(a_windWorldVel.y * 0.45f, -brickWorldSize, brickWorldSize);

	for (const auto& em : a_emitters) {
		const float gx = static_cast<float>(static_cast<double>(em.worldPos.x) - originXWS);
		const float gy = static_cast<float>(static_cast<double>(em.worldPos.y) - originYWS);
		const float gz = static_cast<float>(static_cast<double>(em.worldPos.z) - originZWS);

		const float horizPad = std::max(em.radius * 1.45f, a_voxelSize * 5.0f);
		const float plumeUp = em.height + static_cast<float>(std::clamp(em.plumeHeightBricks, 1u, 3u)) * brickWorldSize * 0.85f;
		const float jetX = std::clamp(em.velocity.x * 0.6f, -brickWorldSize * 1.25f, brickWorldSize * 1.25f) + windShiftX;
		const float jetY = std::clamp(em.velocity.y * 0.6f, -brickWorldSize * 1.25f, brickWorldSize * 1.25f) + windShiftY;
		const float jetZMin = std::min(-em.radius * 0.6f, em.velocity.z * 0.35f);
		const float jetZMax = std::max(plumeUp, em.velocity.z * 0.65f + em.height);

		const int32_t minBx = std::clamp(static_cast<int32_t>(std::floor((gx - horizPad + std::min(0.0f, jetX)) * invBrickWorld)), 0, static_cast<int32_t>(kVirtualBricksX) - 1);
		const int32_t maxBx = std::clamp(static_cast<int32_t>(std::floor((gx + horizPad + std::max(0.0f, jetX)) * invBrickWorld)), 0, static_cast<int32_t>(kVirtualBricksX) - 1);
		const int32_t minBy = std::clamp(static_cast<int32_t>(std::floor((gy - horizPad + std::min(0.0f, jetY)) * invBrickWorld)), 0, static_cast<int32_t>(kVirtualBricksY) - 1);
		const int32_t maxBy = std::clamp(static_cast<int32_t>(std::floor((gy + horizPad + std::max(0.0f, jetY)) * invBrickWorld)), 0, static_cast<int32_t>(kVirtualBricksY) - 1);
		const int32_t minBz = std::clamp(static_cast<int32_t>(std::floor((gz + jetZMin) * invBrickWorld)), 0, static_cast<int32_t>(kVirtualBricksZ) - 1);
		const int32_t maxBz = std::clamp(static_cast<int32_t>(std::floor((gz + jetZMax) * invBrickWorld)), 0, static_cast<int32_t>(kVirtualBricksZ) - 1);

		// Skip emitters entirely outside the virtual 32x32x16 domain
		if (gx + horizPad < 0.0f || gx - horizPad > brickWorldSize * kVirtualBricksX ||
			gy + horizPad < 0.0f || gy - horizPad > brickWorldSize * kVirtualBricksY ||
			gz + jetZMax < 0.0f || gz + jetZMin > brickWorldSize * kVirtualBricksZ) {
			continue;
		}

		// Cap per-emitter brick footprint to prevent a single large source from exhausting the pool
		const int32_t cappedMaxBx = std::min(maxBx, minBx + 2);
		const int32_t cappedMaxBy = std::min(maxBy, minBy + 2);
		const int32_t cappedMaxBz = std::min(maxBz, minBz + 3);

		for (int32_t bz = minBz; bz <= cappedMaxBz; ++bz) {
			for (int32_t by = minBy; by <= cappedMaxBy; ++by) {
				for (int32_t bx = minBx; bx <= cappedMaxBx; ++bx) {
					TouchOrAllocateBrick(bx, by, bz, a_simStep, playerBrickCoord);
				}
			}
		}
	}

	// Build compact active brick list for DispatchIndirect / ExecuteIndirect
	activeBricksCPU.clear();
	uint32_t clearedThisStep = 0u;
	for (uint32_t i = 0u; i < brickSlots.size(); ++i) {
		auto& s = brickSlots[i];
		if (!s.allocated)
			continue;
		const bool clearFlag = s.needsClear || forceResetAllBricks;
		if (clearFlag && a_simWillRun) {
			s.needsClear = false;
			++clearedThisStep;
		}
		ActiveBrickGPU entry{};
		entry.virtualX = s.virtualX;
		entry.virtualY = s.virtualY;
		entry.virtualZ = s.virtualZ;
		entry.physicalIdAndFlags = i | (clearFlag ? kBrickFlagClear : 0u);
		activeBricksCPU.push_back(entry);
	}
	if (a_simWillRun)
		forceResetAllBricks = false;

	telemetry.activeBrickCount = static_cast<uint32_t>(activeBricksCPU.size());
	telemetry.allocatedBrickCount = static_cast<uint32_t>(activeBricksCPU.size());
	telemetry.newlyClearedCount = clearedThisStep;
}

void SparseFluidGrid::BuildGPUUploadLists(
	const std::vector<VolumetricEmitterCatalog::ActiveEmitter>& a_emitters,
	const std::vector<VolumetricEmitterCatalog::ActiveCollider>& a_colliders)
{
	const double originX = static_cast<double>(originBrickX) * static_cast<double>(telemetry.brickWorldSize);
	const double originY = static_cast<double>(originBrickY) * static_cast<double>(telemetry.brickWorldSize);
	const double originZ = static_cast<double>(originBrickZ) * static_cast<double>(telemetry.brickWorldSize);

	emittersCPU.clear();
	emittersCPU.reserve(std::min<size_t>(a_emitters.size(), VolumetricEmitterCatalog::kMaxActiveEmitters));
	for (const auto& em : a_emitters) {
		if (emittersCPU.size() >= VolumetricEmitterCatalog::kMaxActiveEmitters)
			break;
		FluidEmitterGPU gpu{};
		gpu.posGridAndRadius = {
			static_cast<float>(static_cast<double>(em.worldPos.x) - originX),
			static_cast<float>(static_cast<double>(em.worldPos.y) - originY),
			static_cast<float>(static_cast<double>(em.worldPos.z) - originZ),
			em.radius
		};
		gpu.velAndHeight = { em.velocity.x, em.velocity.y, em.velocity.z, em.height };
		gpu.fuelTempDensityTint = { em.fuelRate, em.temperature, em.smokeRate, em.mediumTint };
		gpu.turbKindPhaseFlags = { em.turbulence, static_cast<float>(static_cast<uint32_t>(em.kind)), em.flickerPhase, 1.0f };
		emittersCPU.push_back(gpu);
	}

	collidersCPU.clear();
	collidersCPU.reserve(std::min<size_t>(a_colliders.size(), VolumetricEmitterCatalog::kMaxActiveColliders));
	for (const auto& col : a_colliders) {
		if (collidersCPU.size() >= VolumetricEmitterCatalog::kMaxActiveColliders)
			break;
		FluidColliderGPU gpu{};
		gpu.baseGridAndRadius = {
			static_cast<float>(static_cast<double>(col.baseWorldPos.x) - originX),
			static_cast<float>(static_cast<double>(col.baseWorldPos.y) - originY),
			static_cast<float>(static_cast<double>(col.baseWorldPos.z) - originZ),
			col.radius
		};
		gpu.velAndHeight = { col.velocity.x, col.velocity.y, col.velocity.z, col.height };
		collidersCPU.push_back(gpu);
	}
}

void SparseFluidGrid::CopyHalfResDepthDX11(
	ID3D11DeviceContext* a_context,
	ID3D11ShaderResourceView* a_fullDepthSRV,
	ID3D11UnorderedAccessView* a_outHalfDepthUAV,
	const FluidRaymarchCB& a_rayCB)
{
	if (!a_context || !a_fullDepthSRV || !a_outHalfDepthUAV || !copyDepthCS || !cbRaymarch)
		return;

	cbRaymarch->Update(a_rayCB);
	ID3D11Buffer* cb = cbRaymarch->CB();
	a_context->CSSetConstantBuffers(0u, 1u, &cb);
	a_context->CSSetShaderResources(2u, 1u, &a_fullDepthSRV);
	a_context->CSSetUnorderedAccessViews(0u, 1u, &a_outHalfDepthUAV, nullptr);
	a_context->CSSetShader(copyDepthCS.get(), nullptr, 0u);

	const uint32_t halfW = static_cast<uint32_t>(a_rayCB.halfDimAndFullDim.x);
	const uint32_t halfH = static_cast<uint32_t>(a_rayCB.halfDimAndFullDim.y);
	a_context->Dispatch((halfW + 7u) / 8u, (halfH + 7u) / 8u, 1u);

	ID3D11ShaderResourceView* nullSrv = nullptr;
	ID3D11UnorderedAccessView* nullUav = nullptr;
	a_context->CSSetShaderResources(2u, 1u, &nullSrv);
	a_context->CSSetUnorderedAccessViews(0u, 1u, &nullUav, nullptr);
	a_context->CSSetShader(nullptr, nullptr, 0u);
}

bool SparseFluidGrid::ExecuteDX11StepAndRaymarch(
	const SimParams& a_simParams,
	const RenderFrameInputs& a_inputs,
	const FluidSimCB& a_simCB,
	const FluidRaymarchCB& a_rayCB)
{
	auto* context = globals::d3d::context;
	if (!context || !ShadersOK() || !cbSim || !cbRaymarch || !texIndirection || !bufActiveBricks || !bufEmitters || !bufColliders || !bufDispatchArgs)
		return false;

	const uint32_t activeCount = static_cast<uint32_t>(activeBricksCPU.size());
	const uint32_t halfW = static_cast<uint32_t>(a_rayCB.halfDimAndFullDim.x);
	const uint32_t halfH = static_cast<uint32_t>(a_rayCB.halfDimAndFullDim.y);

	// 1. Upload indirection table, active bricks, emitters, colliders, and indirect dispatch args
	std::array<uint16_t, kVirtualBrickCount> pausedIndirection{};
	const uint16_t* indirectionData = indirectionCPU.data();
	if (a_inputs.paused) {
		pausedIndirection = BuildPausedIndirectionCopy(indirectionCPU, activeBricksCPU);
		indirectionData = pausedIndirection.data();
	}
	context->UpdateSubresource(
		texIndirection->resource.get(),
		0u,
		nullptr,
		indirectionData,
		kVirtualBricksX * sizeof(uint16_t),
		kVirtualBricksX * kVirtualBricksY * sizeof(uint16_t));

	auto uploadDynamic = [&](Buffer* a_buf, const void* a_data, size_t a_bytes) {
		if (!a_buf || !a_buf->resource || a_bytes == 0u)
			return;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(a_buf->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, a_data, a_bytes);
			context->Unmap(a_buf->resource.get(), 0u);
		}
	};

	if (activeCount > 0u)
		uploadDynamic(bufActiveBricks.get(), activeBricksCPU.data(), activeCount * sizeof(ActiveBrickGPU));
	if (!emittersCPU.empty())
		uploadDynamic(bufEmitters.get(), emittersCPU.data(), emittersCPU.size() * sizeof(FluidEmitterGPU));
	if (!collidersCPU.empty())
		uploadDynamic(bufColliders.get(), collidersCPU.data(), collidersCPU.size() * sizeof(FluidColliderGPU));

	const uint32_t dispatchArgs[4]{ activeCount * 2u, 2u, 4u, 0u };
	context->UpdateSubresource(bufDispatchArgs->resource.get(), 0u, nullptr, dispatchArgs, 0u, 0u);

	auto resetBindings = [&]() {
		ID3D11ShaderResourceView* nullSrvs[8]{};
		ID3D11UnorderedAccessView* nullUavs[3]{};
		context->CSSetShaderResources(0u, 8u, nullSrvs);
		context->CSSetUnorderedAccessViews(0u, 3u, nullUavs, nullptr);
	};

	std::array<ID3D11SamplerState*, 2> samplers = { pointClampSampler.get(), linearClampSampler.get() };
	context->CSSetSamplers(0u, 2u, samplers.data());

	// 2. Step sparse fluid simulation (skipped cleanly when paused or 0 active bricks)
	if (!a_inputs.paused && activeCount > 0u) {
		globals::profiler->BeginPass("SparseVolumetrics::FluidSimDX11");

		FluidSimCB simCB = a_simCB;
		ID3D11Buffer* simCbPtr = cbSim->CB();
		context->CSSetConstantBuffers(0u, 1u, &simCbPtr);

		// Pass A: Inject emitters, actor wake colliders, and external 3D wind field
		{
			simCB.passParams[0] = 0u;
			cbSim->Update(simCB);
			resetBindings();

			const uint32_t vw = velReadIdx ^ 1u;
			const uint32_t sw = stateReadIdx ^ 1u;
			ID3D11ShaderResourceView* srvs[8] = {
				texVelocity[velReadIdx]->srv.get(),
				texState[stateReadIdx]->srv.get(),
				texPressure[pressReadIdx]->srv.get(),
				texIndirection->srv.get(),
				bufActiveBricks->srv.get(),
				bufEmitters->srv.get(),
				bufColliders->srv.get(),
				externalWindSRV
			};
			ID3D11UnorderedAccessView* uavs[2] = {
				texVelocity[vw]->uav.get(),
				texState[sw]->uav.get()
			};
			context->CSSetShaderResources(0u, 8u, srvs);
			context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			context->CSSetShader(injectCS.get(), nullptr, 0u);
			context->DispatchIndirect(bufDispatchArgs->resource.get(), 0u);
			resetBindings();

			velReadIdx = vw;
			stateReadIdx = sw;
		}

		// Pass B: Cross-brick MacCormack advection, combustion, buoyancy, and vorticity confinement
		{
			simCB.passParams[0] = 1u;
			cbSim->Update(simCB);
			resetBindings();

			const uint32_t vw = velReadIdx ^ 1u;
			const uint32_t sw = stateReadIdx ^ 1u;
			ID3D11ShaderResourceView* srvs[5] = {
				texVelocity[velReadIdx]->srv.get(),
				texState[stateReadIdx]->srv.get(),
				nullptr,
				texIndirection->srv.get(),
				bufActiveBricks->srv.get()
			};
			ID3D11UnorderedAccessView* uavs[2] = {
				texVelocity[vw]->uav.get(),
				texState[sw]->uav.get()
			};
			context->CSSetShaderResources(0u, 5u, srvs);
			context->CSSetUnorderedAccessViews(0u, 2u, uavs, nullptr);
			context->CSSetShader(advectCombustCS.get(), nullptr, 0u);
			context->DispatchIndirect(bufDispatchArgs->resource.get(), 0u);
			resetBindings();

			velReadIdx = vw;
			stateReadIdx = sw;
		}

		// Pass C: Divergence + warm-started pressure initialization
		{
			simCB.passParams[0] = 2u;
			cbSim->Update(simCB);
			resetBindings();

			const uint32_t vw = velReadIdx ^ 1u;
			const uint32_t pw = pressReadIdx ^ 1u;
			ID3D11ShaderResourceView* srvs[5] = {
				texVelocity[velReadIdx]->srv.get(),
				texState[stateReadIdx]->srv.get(),
				texPressure[pressReadIdx]->srv.get(),
				texIndirection->srv.get(),
				bufActiveBricks->srv.get()
			};
			ID3D11UnorderedAccessView* uavs[3] = {
				texVelocity[vw]->uav.get(),
				nullptr,
				texPressure[pw]->uav.get()
			};
			context->CSSetShaderResources(0u, 5u, srvs);
			context->CSSetUnorderedAccessViews(0u, 3u, uavs, nullptr);
			context->CSSetShader(divergenceCS.get(), nullptr, 0u);
			context->DispatchIndirect(bufDispatchArgs->resource.get(), 0u);
			resetBindings();

			velReadIdx = vw;
			pressReadIdx = pw;
		}

		// Pass D: Jacobi pressure projection iterations (4-8 iterations)
		const uint32_t iters = std::clamp(a_simParams.jacobiIterations, 4u, 8u);
		for (uint32_t iter = 0u; iter < iters; ++iter) {
			simCB.passParams[0] = 3u;
			simCB.passParams[1] = iter;
			cbSim->Update(simCB);
			resetBindings();

			const uint32_t pw = pressReadIdx ^ 1u;
			ID3D11ShaderResourceView* srvs[5] = {
				texVelocity[velReadIdx]->srv.get(),
				nullptr,
				texPressure[pressReadIdx]->srv.get(),
				texIndirection->srv.get(),
				bufActiveBricks->srv.get()
			};
			ID3D11UnorderedAccessView* uavs[3] = {
				nullptr,
				nullptr,
				texPressure[pw]->uav.get()
			};
			context->CSSetShaderResources(0u, 5u, srvs);
			context->CSSetUnorderedAccessViews(0u, 3u, uavs, nullptr);
			context->CSSetShader(jacobiCS.get(), nullptr, 0u);
			context->DispatchIndirect(bufDispatchArgs->resource.get(), 0u);
			resetBindings();

			pressReadIdx = pw;
		}

		// Pass E: Subtract pressure gradient to enforce incompressible curl
		{
			simCB.passParams[0] = 4u;
			cbSim->Update(simCB);
			resetBindings();

			const uint32_t vw = velReadIdx ^ 1u;
			ID3D11ShaderResourceView* srvs[5] = {
				texVelocity[velReadIdx]->srv.get(),
				nullptr,
				texPressure[pressReadIdx]->srv.get(),
				texIndirection->srv.get(),
				bufActiveBricks->srv.get()
			};
			ID3D11UnorderedAccessView* uavs[1] = {
				texVelocity[vw]->uav.get()
			};
			context->CSSetShaderResources(0u, 5u, srvs);
			context->CSSetUnorderedAccessViews(0u, 1u, uavs, nullptr);
			context->CSSetShader(projectCS.get(), nullptr, 0u);
			context->DispatchIndirect(bufDispatchArgs->resource.get(), 0u);
			resetBindings();

			velReadIdx = vw;
		}

		globals::profiler->EndPass();
	}

	// 3. Downsample scene depth to half-res R32_FLOAT for bilateral composite & raymarch
	CopyHalfResDepthDX11(context, a_inputs.depthSRV, texHalfDepth->uav.get(), a_rayCB);

	// The GPU reduces a shell of 18³ densities to a conservative box per
	// active 16³ brick. The solver retains its full room for advection.
	const bool bounded = a_simParams.hearthSmoke && smokeBoundsCS && bufSmokeBounds;
	if (bounded) {
		globals::profiler->BeginPass("SparseVolumetrics::SmokeBounds");
		resetBindings();
		cbRaymarch->Update(a_rayCB);
		ID3D11Buffer* cb = cbRaymarch->CB();
		context->CSSetConstantBuffers(0, 1, &cb);
		ID3D11ShaderResourceView* inputs[] = { texState[stateReadIdx]->srv.get(), texIndirection->srv.get(), bufActiveBricks->srv.get() };
		auto* outputs = bufSmokeBounds->uav.get();
		context->CSSetShaderResources(0, 3, inputs);
		context->CSSetUnorderedAccessViews(0, 1, &outputs, nullptr);
		context->CSSetShader(smokeBoundsCS.get(), nullptr, 0u);
		context->Dispatch(activeCount, 1, 1);
		resetBindings();
		globals::profiler->EndPass();
	}

	// 4. Half-res sparse brick-skipping volumetric raymarch + coarse directional self-shadowing
	{
		globals::profiler->BeginPass("SparseVolumetrics::RaymarchDX11");

		FluidRaymarchCB ray = a_rayCB;
		if (bounded)
			ray.dynResAndFlags.w = 2.f;
		cbRaymarch->Update(ray);
		ID3D11Buffer* rayCbPtr = cbRaymarch->CB();
		context->CSSetConstantBuffers(0u, 1u, &rayCbPtr);

		resetBindings();
		ID3D11ShaderResourceView* srvs[4] = {
			texState[stateReadIdx]->srv.get(),
			texIndirection->srv.get(),
			texHalfDepth->srv.get(),
			bounded ? bufSmokeBounds->srv.get() : nullptr
		};
		ID3D11UnorderedAccessView* uav = texHalfVolumetric->uav.get();
		context->CSSetShaderResources(0u, 4u, srvs);
		context->CSSetUnorderedAccessViews(0u, 1u, &uav, nullptr);
		context->CSSetShader(raymarchCS.get(), nullptr, 0u);
		context->Dispatch((halfW + 7u) / 8u, (halfH + 7u) / 8u, 1u);
		resetBindings();

		globals::profiler->EndPass();
	}

	// Copy to stable preview texture for Debug UI BUFFER_VIEWER_NODE_TITLE
	if (texPreview && texHalfVolumetric)
		context->CopyResource(texPreview->resource.get(), texHalfVolumetric->resource.get());

	// Clean up compute pipeline state
	ID3D11Buffer* nullCb = nullptr;
	context->CSSetConstantBuffers(0u, 1u, &nullCb);
	ID3D11SamplerState* nullSamplers[2]{ nullptr, nullptr };
	context->CSSetSamplers(0u, 2u, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0u);

	activeVolOutputSRV = texHalfVolumetric->srv.get();
	activeHalfDepthSRV = texHalfDepth->srv.get();
	telemetry.dx12AsyncActive = false;
	telemetry.dx12ComputeQueueUsed = false;
	return true;
}

bool SparseFluidGrid::TryExecuteDX12AsyncStepAndRaymarch(
	const SimParams& a_simParams,
	const RenderFrameInputs& a_inputs,
	const FluidSimCB& a_simCB,
	const FluidRaymarchCB& a_rayCB)
{
	if (!a_simParams.preferDX12AsyncCompute || REL::Module::IsVR())
		return false;

	auto* bridge = DX12Bridge::GetSingleton();
	if (!bridge || !bridge->IsReady() || !bridge->GetCapabilities().sm66)
		return false;

	ID3D12Device* dev12 = bridge->GetDevice();
	auto* ctx11 = globals::d3d::context;
	if (!dev12 || !ctx11 || !copyDepthCS)
		return false;

	if (!dx12)
		dx12 = std::make_unique<DX12Resources>();

	if (dx12->interopFailed || !dx12->EnsurePipeline(dev12))
		return false;

	const uint32_t halfW = static_cast<uint32_t>(a_rayCB.halfDimAndFullDim.x);
	const uint32_t halfH = static_cast<uint32_t>(a_rayCB.halfDimAndFullDim.y);
	const uint32_t capacity = QuantizeBrickBudget(a_simParams.brickBudget);

	if (!dx12->EnsurePoolsAndSharedTargets(dev12, capacity, halfW, halfH))
		return false;

	dx12->PopulateDescriptors(dev12);

	// 1. Populate plain R32_FLOAT shared half-res depth on D3D11 before GPU fence handoff to DX12
	CopyHalfResDepthDX11(ctx11, a_inputs.depthSRV, dx12->sharedHalfDepth.GetUAV(), a_rayCB);

	std::array<uint16_t, kVirtualBrickCount> pausedIndirection{};
	const uint16_t* indirectionData = indirectionCPU.data();
	if (a_inputs.paused) {
		pausedIndirection = BuildPausedIndirectionCopy(indirectionCPU, activeBricksCPU);
		indirectionData = pausedIndirection.data();
	}

	const uint32_t jacobiIters = std::clamp(a_simParams.jacobiIterations, 4u, 8u);
	const uint32_t activeCount = static_cast<uint32_t>(activeBricksCPU.size());
	const uint64_t bricksBytes = static_cast<uint64_t>(activeCount) * sizeof(ActiveBrickGPU);
	const uint64_t emittersBytes = static_cast<uint64_t>(emittersCPU.size()) * sizeof(FluidEmitterGPU);
	const uint64_t collidersBytes = static_cast<uint64_t>(collidersCPU.size()) * sizeof(FluidColliderGPU);
	const bool useAsync = !dx12->asyncQueueFallback && bridge->GetCapabilities().asyncCompute && (bridge->GetComputeQueue() != nullptr);

	// 2. Record and submit all fluid simulation passes + half-res raymarch on DX12 Compute Queue.
	// Packing the persistently mapped upload ring inside recordFn guarantees DX12Bridge::ExecuteComputePass
	// has already waited on the oldest in-flight ring slot fence before CPU overwrites its bytes.
	globals::profiler->BeginPass("SparseVolumetrics::DX12AsyncCompute");

	const bool submitted = bridge->ExecuteComputePass(
		[&](ID3D12GraphicsCommandList4* a_cmdList) {
			const uint32_t slotIdx = dx12->ringIndex;
			dx12->ringIndex = (dx12->ringIndex + 1u) % DX12Resources::kRingSlots;
			const uint64_t slotBaseOffset = static_cast<uint64_t>(slotIdx) * dx12->ringSlotStride;
			uint8_t* dst = dx12->uploadMapped + slotBaseOffset;
			const D3D12_GPU_VIRTUAL_ADDRESS slotGpuAddr = dx12->uploadRing->GetGPUVirtualAddress() + slotBaseOffset;
			const uint32_t simCbStride = Align256(sizeof(FluidSimCB));

			auto writeSimCB = [&](uint32_t a_subSlot, uint32_t a_passMode, uint32_t a_iterIdx) -> D3D12_GPU_VIRTUAL_ADDRESS {
				FluidSimCB cb = a_simCB;
				cb.passParams[0] = a_passMode;
				cb.passParams[1] = a_iterIdx;
				const uint64_t off = dx12->offSimCBs + static_cast<uint64_t>(a_subSlot) * simCbStride;
				std::memcpy(dst + off, &cb, sizeof(FluidSimCB));
				return slotGpuAddr + off;
			};

			const D3D12_GPU_VIRTUAL_ADDRESS cbInjectAddr = writeSimCB(0u, 0u, 0u);
			const D3D12_GPU_VIRTUAL_ADDRESS cbAdvectAddr = writeSimCB(1u, 1u, 0u);
			const D3D12_GPU_VIRTUAL_ADDRESS cbDivAddr = writeSimCB(2u, 2u, 0u);
			std::array<D3D12_GPU_VIRTUAL_ADDRESS, 8> cbJacobiAddrs{};
			for (uint32_t i = 0u; i < jacobiIters; ++i)
				cbJacobiAddrs[i] = writeSimCB(3u + i, 3u, i);
			const D3D12_GPU_VIRTUAL_ADDRESS cbProjectAddr = writeSimCB(11u, 4u, 0u);

			std::memcpy(dst + dx12->offRayCB, &a_rayCB, sizeof(FluidRaymarchCB));
			const D3D12_GPU_VIRTUAL_ADDRESS cbRayAddr = slotGpuAddr + dx12->offRayCB;

			// Copy 32x32x16 R16_UINT indirection texture respecting exact D3D12 RowPitch alignment
			const uint32_t rowPitch = dx12->indirectionFootprint.Footprint.RowPitch;
			const uint32_t rowBytes = kVirtualBricksX * sizeof(uint16_t);
			uint8_t* indDst = dst + dx12->offIndirection;
			for (uint32_t z = 0u; z < kVirtualBricksZ; ++z) {
				for (uint32_t y = 0u; y < kVirtualBricksY; ++y) {
					const size_t srcIdx = IndirectionIndex(0u, y, z);
					const size_t dstOff = (static_cast<size_t>(z) * kVirtualBricksY + static_cast<size_t>(y)) * rowPitch;
					std::memcpy(indDst + dstOff, &indirectionData[srcIdx], rowBytes);
				}
			}

			if (bricksBytes > 0u)
				std::memcpy(dst + dx12->offActiveBricks, activeBricksCPU.data(), bricksBytes);
			if (emittersBytes > 0u)
				std::memcpy(dst + dx12->offEmitters, emittersCPU.data(), emittersBytes);
			if (collidersBytes > 0u)
				std::memcpy(dst + dx12->offColliders, collidersCPU.data(), collidersBytes);

			const D3D12_DISPATCH_ARGUMENTS args{ activeCount * 2u, 2u, 4u };
			std::memcpy(dst + dx12->offDispatchArgs, &args, sizeof(args));

			// Upload indirection 3D texture and structured/indirect buffers
			TransitionResource(a_cmdList, dx12->texIndirection.get(), dx12->indirectionState, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionResource(a_cmdList, dx12->bufActiveBricks.get(), dx12->activeBricksState, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionResource(a_cmdList, dx12->bufEmitters.get(), dx12->emittersState, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionResource(a_cmdList, dx12->bufColliders.get(), dx12->collidersState, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionResource(a_cmdList, dx12->bufDispatchArgs.get(), dx12->dispatchArgsState, D3D12_RESOURCE_STATE_COPY_DEST);

			D3D12_TEXTURE_COPY_LOCATION srcLoc{};
			srcLoc.pResource = dx12->uploadRing.get();
			srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
			srcLoc.PlacedFootprint = dx12->indirectionFootprint;
			srcLoc.PlacedFootprint.Offset = slotBaseOffset + dx12->offIndirection;

			D3D12_TEXTURE_COPY_LOCATION dstLoc{};
			dstLoc.pResource = dx12->texIndirection.get();
			dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dstLoc.SubresourceIndex = 0u;
			a_cmdList->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);

			if (bricksBytes > 0u)
				a_cmdList->CopyBufferRegion(dx12->bufActiveBricks.get(), 0u, dx12->uploadRing.get(), slotBaseOffset + dx12->offActiveBricks, bricksBytes);
			if (emittersBytes > 0u)
				a_cmdList->CopyBufferRegion(dx12->bufEmitters.get(), 0u, dx12->uploadRing.get(), slotBaseOffset + dx12->offEmitters, emittersBytes);
			if (collidersBytes > 0u)
				a_cmdList->CopyBufferRegion(dx12->bufColliders.get(), 0u, dx12->uploadRing.get(), slotBaseOffset + dx12->offColliders, collidersBytes);
			a_cmdList->CopyBufferRegion(dx12->bufDispatchArgs.get(), 0u, dx12->uploadRing.get(), slotBaseOffset + dx12->offDispatchArgs, sizeof(D3D12_DISPATCH_ARGUMENTS));

			TransitionResource(a_cmdList, dx12->texIndirection.get(), dx12->indirectionState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			TransitionResource(a_cmdList, dx12->bufActiveBricks.get(), dx12->activeBricksState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			TransitionResource(a_cmdList, dx12->bufEmitters.get(), dx12->emittersState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			TransitionResource(a_cmdList, dx12->bufColliders.get(), dx12->collidersState, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			TransitionResource(a_cmdList, dx12->bufDispatchArgs.get(), dx12->dispatchArgsState, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);

			ID3D12DescriptorHeap* heaps[] = { dx12->descriptorHeap.get() };
			a_cmdList->SetDescriptorHeaps(1u, heaps);
			const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = dx12->descriptorHeap->GetGPUDescriptorHandleForHeapStart();

			auto bindStepCombo = [&](uint32_t a_vr, uint32_t a_sr, uint32_t a_pr) {
				TransitionResource(a_cmdList, dx12->texVel[a_vr].get(), dx12->velStates[a_vr], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionResource(a_cmdList, dx12->texState[a_sr].get(), dx12->stateStates[a_sr], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionResource(a_cmdList, dx12->texPress[a_pr].get(), dx12->pressStates[a_pr], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionResource(a_cmdList, dx12->texVel[a_vr ^ 1u].get(), dx12->velStates[a_vr ^ 1u], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionResource(a_cmdList, dx12->texState[a_sr ^ 1u].get(), dx12->stateStates[a_sr ^ 1u], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionResource(a_cmdList, dx12->texPress[a_pr ^ 1u].get(), dx12->pressStates[a_pr ^ 1u], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

				const uint32_t combo = a_vr | (a_sr << 1u) | (a_pr << 2u);
				const uint32_t baseSlot = combo * DX12Resources::kDescriptorsPerStepCombo;
				a_cmdList->SetComputeRootDescriptorTable(1u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(baseSlot), dx12->descriptorStride));
				a_cmdList->SetComputeRootDescriptorTable(2u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(baseSlot + 7u), dx12->descriptorStride));
			};

			if (!a_inputs.paused && activeCount > 0u) {
				a_cmdList->SetComputeRootSignature(dx12->stepRootSig.get());

				// Stage 0: Inject
				bindStepCombo(dx12->velReadIdx, dx12->stateReadIdx, dx12->pressReadIdx);
				a_cmdList->SetPipelineState(dx12->psoInject.get());
				a_cmdList->SetComputeRootConstantBufferView(0u, cbInjectAddr);
				a_cmdList->ExecuteIndirect(dx12->dispatchCmdSig.get(), 1u, dx12->bufDispatchArgs.get(), 0u, nullptr, 0u);
				dx12->velReadIdx ^= 1u;
				dx12->stateReadIdx ^= 1u;
				EmitUavBarrier(a_cmdList, dx12->texVel[dx12->velReadIdx].get(), dx12->texState[dx12->stateReadIdx].get());

				// Stage 1: Advect + Combust + Vorticity
				bindStepCombo(dx12->velReadIdx, dx12->stateReadIdx, dx12->pressReadIdx);
				a_cmdList->SetPipelineState(dx12->psoAdvectCombust.get());
				a_cmdList->SetComputeRootConstantBufferView(0u, cbAdvectAddr);
				a_cmdList->ExecuteIndirect(dx12->dispatchCmdSig.get(), 1u, dx12->bufDispatchArgs.get(), 0u, nullptr, 0u);
				dx12->velReadIdx ^= 1u;
				dx12->stateReadIdx ^= 1u;
				EmitUavBarrier(a_cmdList, dx12->texVel[dx12->velReadIdx].get(), dx12->texState[dx12->stateReadIdx].get());

				// Stage 2: Divergence + warm-started pressure init
				bindStepCombo(dx12->velReadIdx, dx12->stateReadIdx, dx12->pressReadIdx);
				a_cmdList->SetPipelineState(dx12->psoDivergence.get());
				a_cmdList->SetComputeRootConstantBufferView(0u, cbDivAddr);
				a_cmdList->ExecuteIndirect(dx12->dispatchCmdSig.get(), 1u, dx12->bufDispatchArgs.get(), 0u, nullptr, 0u);
				dx12->velReadIdx ^= 1u;
				dx12->pressReadIdx ^= 1u;
				EmitUavBarrier(a_cmdList, dx12->texVel[dx12->velReadIdx].get(), dx12->texPress[dx12->pressReadIdx].get());

				// Stage 3: Jacobi pressure relaxation
				a_cmdList->SetPipelineState(dx12->psoJacobi.get());
				for (uint32_t iter = 0u; iter < jacobiIters; ++iter) {
					bindStepCombo(dx12->velReadIdx, dx12->stateReadIdx, dx12->pressReadIdx);
					a_cmdList->SetComputeRootConstantBufferView(0u, cbJacobiAddrs[iter]);
					a_cmdList->ExecuteIndirect(dx12->dispatchCmdSig.get(), 1u, dx12->bufDispatchArgs.get(), 0u, nullptr, 0u);
					dx12->pressReadIdx ^= 1u;
					EmitUavBarrier(a_cmdList, dx12->texPress[dx12->pressReadIdx].get());
				}

				// Stage 4: Subtract pressure gradient
				bindStepCombo(dx12->velReadIdx, dx12->stateReadIdx, dx12->pressReadIdx);
				a_cmdList->SetPipelineState(dx12->psoProject.get());
				a_cmdList->SetComputeRootConstantBufferView(0u, cbProjectAddr);
				a_cmdList->ExecuteIndirect(dx12->dispatchCmdSig.get(), 1u, dx12->bufDispatchArgs.get(), 0u, nullptr, 0u);
				dx12->velReadIdx ^= 1u;
				EmitUavBarrier(a_cmdList, dx12->texVel[dx12->velReadIdx].get());
			}

			// Stage 5: Half-res SM 6.6 wave-coherent DDA volumetric raymarch
			TransitionResource(a_cmdList, dx12->texState[dx12->stateReadIdx].get(), dx12->stateStates[dx12->stateReadIdx], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->sharedHalfDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			dx12->sharedHalfVolOut.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			a_cmdList->SetComputeRootSignature(dx12->raymarchRootSig.get());
			a_cmdList->SetPipelineState(dx12->psoRaymarch.get());
			a_cmdList->SetComputeRootConstantBufferView(0u, cbRayAddr);

			const uint32_t rayBase = DX12Resources::kRaymarchDescriptorBase + dx12->stateReadIdx * 4u;
			a_cmdList->SetComputeRootDescriptorTable(1u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(rayBase), dx12->descriptorStride));
			a_cmdList->SetComputeRootDescriptorTable(2u, CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, static_cast<INT>(rayBase + 3u), dx12->descriptorStride));
			a_cmdList->Dispatch((halfW + 7u) / 8u, (halfH + 7u) / 8u, 1u);

			// Return shared textures to COMMON before D3D11 reads them for bilateral composite
			dx12->sharedHalfDepth.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			dx12->sharedHalfVolOut.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
		},
		/*syncFromD3D11=*/true,
		/*syncBackToD3D11=*/true,
		/*useAsyncCompute=*/useAsync);

	globals::profiler->EndPass();

	if (!submitted) {
		if (useAsync) {
			logger::warn("[SparseVolumetrics] DX12 Async Compute Queue submission failed; switching to DX12 Direct Queue");
			dx12->Reset(true, /*a_clearAsyncFallback=*/false);
			dx12->asyncQueueFallback = true;
			dx12->lastError = "Async compute queue submission failed; retrying on Direct Queue";
			forceResetAllBricks = true;
		} else {
			logger::warn("[SparseVolumetrics] DX12 Direct Compute submission failed; falling back to DX11 SM 5.0");
			dx12->Reset(true);
			dx12->interopFailed = true;
			dx12->lastError = "DX12 ExecuteComputePass failed";
		}
		telemetry.dx12StatusDetail = dx12->lastError;
		return false;
	}

	if (texPreview && dx12->sharedHalfVolOut.GetResource11())
		ctx11->CopyResource(texPreview->resource.get(), dx12->sharedHalfVolOut.GetResource11());

	activeVolOutputSRV = dx12->sharedHalfVolOut.GetSRV();
	activeHalfDepthSRV = dx12->sharedHalfDepth.GetSRV();
	telemetry.dx12AsyncActive = true;
	telemetry.dx12ComputeQueueUsed = useAsync;
	telemetry.dx12StatusDetail = useAsync ? "Ready (SM 6.6 Async Compute Queue)" : "Ready (SM 6.6 Direct Queue)";
	return true;
}

bool SparseFluidGrid::ContainsSmokeSource(const float3& a_world) const
{
	if (!hasGridOrigin || !poolCapacity || !activeVolOutputSRV)
		return false;
	const double brick = static_cast<double>(lastVoxelSize) * kBrickSize;
	const double x = std::floor(a_world.x / brick) - originBrickX;
	const double y = std::floor(a_world.y / brick) - originBrickY;
	const double z = std::floor(a_world.z / brick) - originBrickZ;
	if (!(x >= 0 && x < kVirtualBricksX && y >= 0 && y < kVirtualBricksY && z >= 0 && z < kVirtualBricksZ))
		return false;
	const auto index = indirectionCPU[IndirectionIndex(static_cast<uint32_t>(x), static_cast<uint32_t>(y), static_cast<uint32_t>(z))];
	return index < brickSlots.size() && !brickSlots[index].needsClear && !forceResetAllBricks;
}

bool SparseFluidGrid::StepAndRaymarch(
	const SimParams& a_simParams,
	const RenderFrameInputs& a_inputs,
	const std::vector<VolumetricEmitterCatalog::ActiveEmitter>& a_emitters,
	const std::vector<VolumetricEmitterCatalog::ActiveCollider>& a_colliders)
{
	activeVolOutputSRV = nullptr;
	activeHalfDepthSRV = nullptr;

	if (!a_inputs.depthSRV || a_inputs.activeWidth == 0u || a_inputs.activeHeight == 0u)
		return false;

	const uint32_t capacity = QuantizeBrickBudget(a_simParams.brickBudget);
	const uint32_t halfW = std::max(1u, (a_inputs.activeWidth + 1u) / 2u);
	const uint32_t halfH = std::max(1u, (a_inputs.activeHeight + 1u) / 2u);

	if (!EnsureHalfResTextures(halfW, halfH))
		return false;

	const float dt = a_inputs.paused ? 0.0f : std::clamp(a_inputs.deltaTime, 1.0f / 240.0f, 1.0f / 20.0f);
	if (!a_inputs.paused) {
		++simStepCounter;
		simClockSec += static_cast<double>(dt);
	}

	const float voxelSize = std::clamp(a_simParams.voxelSize, 6.0f, 20.0f);
	const bool windEnabled = (externalWindParams.invExtentAndEnabled.w > 0.5f) && (a_simParams.windCoupling > 1e-4f);
	const float windScaleWorld = a_inputs.inInterior ? (0.12f * a_simParams.windCoupling) : a_simParams.windCoupling;
	const float3 windWorldVel{
		externalWindParams.globalWind.x * kSkyrimUnitsPerMeter * windScaleWorld,
		externalWindParams.globalWind.y * kSkyrimUnitsPerMeter * windScaleWorld,
		externalWindParams.globalWind.z * kSkyrimUnitsPerMeter * windScaleWorld
	};

	// Determine whether DX12 path will be attempted; proactively warm up SM 6.6 PSOs so telemetry
	// reflects DX12 readiness immediately and there is no first-emitter compilation hitch.
	auto* bridge = DX12Bridge::GetSingleton();
	bool wantDX12 = false;
	if (!a_simParams.preferDX12AsyncCompute) {
		telemetry.dx12StatusDetail = "Disabled by setting (using DX11 SM 5.0)";
	} else if (REL::Module::IsVR()) {
		telemetry.dx12StatusDetail = "VR mode (using DX11 SM 5.0)";
	} else if (!bridge || !bridge->IsReady()) {
		telemetry.dx12StatusDetail = "DX12Bridge unavailable (using DX11 SM 5.0)";
	} else if (!bridge->GetCapabilities().sm66) {
		telemetry.dx12StatusDetail = "Adapter lacks SM 6.6 (using DX11 SM 5.0)";
	} else {
		if (!dx12)
			dx12 = std::make_unique<DX12Resources>();
		if (!dx12->interopFailed && !dx12->pipelineAttempted) {
			dx12->EnsurePipeline(bridge->GetDevice());
		}
		if (!dx12->interopFailed && dx12->pipelineReady) {
			wantDX12 = true;
			const bool useAsync = !dx12->asyncQueueFallback && bridge->GetCapabilities().asyncCompute && (bridge->GetComputeQueue() != nullptr);
			telemetry.dx12StatusDetail = useAsync ? "Ready (SM 6.6 Async Compute Queue)" : "Ready (SM 6.6 Direct Queue)";
		} else {
			telemetry.dx12StatusDetail = dx12->lastError.empty() ? "DX12 pipeline unavailable (using DX11 SM 5.0)" : dx12->lastError;
		}
	}

	if (wantDX12 != lastFrameUsedDX12) {
		forceResetAllBricks = true;
	}

	// Ensure DX11 pool is sized when needed (or keep capacity synchronized for CPU allocator)
	if (!wantDX12) {
		if (!EnsureDX11PoolResources(capacity))
			return false;
	} else if (poolCapacity != capacity) {
		poolCapacity = capacity;
		telemetry.brickCapacity = capacity;
		ResetGrid();
	}

	UpdateBrickAllocation(a_inputs.eyePosWS, voxelSize, capacity, a_emitters, windWorldVel, simStepCounter, !a_inputs.paused);
	BuildGPUUploadLists(a_emitters, a_colliders);

	const uint32_t activeCount = static_cast<uint32_t>(activeBricksCPU.size());
	telemetry.externalWindBound = (externalWindSRV != nullptr) || windEnabled;

	// If no bricks are active at all, skip GPU simulation & raymarching completely (zero cost!)
	if (activeCount == 0u) {
		telemetry.dx12AsyncActive = wantDX12 && dx12 && dx12->pipelineReady;
		telemetry.dx12ComputeQueueUsed = telemetry.dx12AsyncActive && !dx12->asyncQueueFallback && bridge &&
		                                 bridge->GetCapabilities().asyncCompute && (bridge->GetComputeQueue() != nullptr);
		return false;
	}

	const float brickWorldSize = voxelSize * static_cast<float>(kBrickSize);
	const double gridOriginX = static_cast<double>(originBrickX) * static_cast<double>(brickWorldSize);
	const double gridOriginY = static_cast<double>(originBrickY) * static_cast<double>(brickWorldSize);
	const double gridOriginZ = static_cast<double>(originBrickZ) * static_cast<double>(brickWorldSize);

	const uint32_t atlasBricksZ = capacity / kBricksPerLayer;

	FluidSimCB simCB{};
	simCB.gridBricks[0] = kVirtualBricksX;
	simCB.gridBricks[1] = kVirtualBricksY;
	simCB.gridBricks[2] = kVirtualBricksZ;
	simCB.gridBricks[3] = activeCount;
	simCB.atlasBricks[0] = kAtlasBricksX;
	simCB.atlasBricks[1] = kAtlasBricksY;
	simCB.atlasBricks[2] = atlasBricksZ;
	simCB.atlasBricks[3] = capacity;
	simCB.voxelAndTime = { voxelSize, 1.0f / voxelSize, dt, static_cast<float>(std::fmod(simClockSec, 3600.0)) };
	simCB.emitterAndColliderCounts = {
		static_cast<float>(emittersCPU.size()),
		static_cast<float>(collidersCPU.size()),
		static_cast<float>(a_inputs.frameIndex & 0xFFFFu),
		a_inputs.inInterior ? 1.0f : 0.0f
	};
	simCB.combustionParams = {
		std::clamp(a_simParams.buoyancy, 20.0f, 360.0f),
		std::clamp(a_simParams.vorticity, 0.0f, 6.0f),
		0.35f,  // ignition temperature threshold
		2.8f    // fuel burn rate
	};
	simCB.decayParams = {
		1.45f,  // combustion heat release per unit fuel burned
		0.55f,  // soot/smoke generation per unit fuel burned
		std::clamp(a_simParams.coolingRate, 0.4f, 5.0f),
		std::clamp(a_simParams.dissipationRate, 0.1f, 2.5f)
	};
	simCB.scaleParams = {
		std::clamp(a_simParams.fireIntensity, 0.0f, 4.0f),
		std::clamp(a_simParams.smokeDensity, 0.0f, 4.0f),
		windScaleWorld,
		std::max(voxelSize * 55.0f, 420.0f)  // max stable fluid speed (game units/s)
	};
	simCB.gridToWindOffset = {
		static_cast<float>(gridOriginX - static_cast<double>(externalWindParams.originAndStrength.x)),
		static_cast<float>(gridOriginY - static_cast<double>(externalWindParams.originAndStrength.y)),
		static_cast<float>(gridOriginZ - static_cast<double>(externalWindParams.originAndStrength.z)),
		(externalWindSRV != nullptr && windEnabled) ? 1.0f : 0.0f
	};
	simCB.windInvExtentAndStrength = {
		externalWindParams.invExtentAndEnabled.x,
		externalWindParams.invExtentAndEnabled.y,
		externalWindParams.invExtentAndEnabled.z,
		externalWindParams.originAndStrength.w
	};
	simCB.globalWindAndGust = {
		externalWindParams.globalWind.x,
		externalWindParams.globalWind.y,
		externalWindParams.globalWind.z,
		externalWindParams.globalWind.w
	};
	simCB.gridExtentAndBrickSize = {
		brickWorldSize * static_cast<float>(kVirtualBricksX),
		brickWorldSize * static_cast<float>(kVirtualBricksY),
		brickWorldSize * static_cast<float>(kVirtualBricksZ),
		brickWorldSize
	};

	FluidRaymarchCB rayCB{};
	rayCB.cameraViewProjInverse = a_inputs.cameraViewProjInverse;
	rayCB.cameraOriginGridAndVoxel = {
		static_cast<float>(static_cast<double>(a_inputs.eyePosWS.x) - gridOriginX),
		static_cast<float>(static_cast<double>(a_inputs.eyePosWS.y) - gridOriginY),
		static_cast<float>(static_cast<double>(a_inputs.eyePosWS.z) - gridOriginZ),
		voxelSize
	};
	rayCB.gridExtentAndInvVoxel = {
		brickWorldSize * static_cast<float>(kVirtualBricksX),
		brickWorldSize * static_cast<float>(kVirtualBricksY),
		brickWorldSize * static_cast<float>(kVirtualBricksZ),
		1.0f / voxelSize
	};
	rayCB.gridBricksAndActive[0] = kVirtualBricksX;
	rayCB.gridBricksAndActive[1] = kVirtualBricksY;
	rayCB.gridBricksAndActive[2] = kVirtualBricksZ;
	rayCB.gridBricksAndActive[3] = activeCount;
	rayCB.atlasBricksAndFrame[0] = kAtlasBricksX;
	rayCB.atlasBricksAndFrame[1] = kAtlasBricksY;
	rayCB.atlasBricksAndFrame[2] = atlasBricksZ;
	rayCB.atlasBricksAndFrame[3] = a_inputs.frameIndex;
	rayCB.halfDimAndFullDim = {
		static_cast<float>(halfW),
		static_cast<float>(halfH),
		static_cast<float>(a_inputs.activeWidth),
		static_cast<float>(a_inputs.activeHeight)
	};
	rayCB.invHalfDimAndInvFullDim = {
		1.0f / static_cast<float>(halfW),
		1.0f / static_cast<float>(halfH),
		1.0f / static_cast<float>(a_inputs.activeWidth),
		1.0f / static_cast<float>(a_inputs.activeHeight)
	};
	rayCB.cameraData = a_inputs.cameraData;
	rayCB.dirLightDirAndShadow = {
		a_inputs.dirLightDirWS.x,
		a_inputs.dirLightDirWS.y,
		a_inputs.dirLightDirWS.z,
		std::clamp(a_simParams.selfShadowStrength, 0.0f, 2.0f)
	};
	rayCB.dirLightColorAndFire = {
		a_inputs.dirLightColor.x,
		a_inputs.dirLightColor.y,
		a_inputs.dirLightColor.z,
		std::clamp(a_simParams.fireIntensity, 0.0f, 4.0f)
	};
	rayCB.ambientColorAndSmoke = {
		a_inputs.ambientColor.x,
		a_inputs.ambientColor.y,
		a_inputs.ambientColor.z,
		std::clamp(a_simParams.smokeDensity, 0.0f, 4.0f)
	};
	rayCB.renderParams = {
		std::clamp(a_inputs.preExposure, 0.01f, 64.0f),
		brickWorldSize * 20.0f,            // max raymarch distance (~3200 units at default voxelSize=10)
		0.65f,                             // sub-voxel march step multiplier
		std::max(voxelSize * 2.2f, 18.0f)  // soft depth intersection fade distance
	};
	// Anchor sub-voxel eddies to world space through camera-grid shifts.
	// The simulation clock stops while paused, independent of frame rate.
	rayCB.dynResAndFlags = {
		static_cast<float>(gridOriginX),
		static_cast<float>(gridOriginY),
		static_cast<float>(gridOriginZ - 38.0 * simCB.voxelAndTime.w),
		a_simParams.hearthSmoke ? 1.f : 0.f
	};

	if (wantDX12 && TryExecuteDX12AsyncStepAndRaymarch(a_simParams, a_inputs, simCB, rayCB)) {
		lastFrameUsedDX12 = true;
		return true;
	}
	if (wantDX12 && dx12 && !dx12->lastError.empty()) {
		telemetry.dx12StatusDetail = dx12->lastError;
	}

	// Seamless fallback to DX11 SM 5.0
	if (!EnsureDX11PoolResources(capacity))
		return false;
	if (lastFrameUsedDX12 || wantDX12) {
		for (auto& b : activeBricksCPU)
			b.physicalIdAndFlags |= kBrickFlagClear;
		if (a_inputs.paused)
			forceResetAllBricks = true;
		lastFrameUsedDX12 = false;
	}
	return ExecuteDX11StepAndRaymarch(a_simParams, a_inputs, simCB, rayCB);
}

ID3D11ShaderResourceView* SparseFluidGrid::GetVolumetricOutputSRV() const
{
	return activeVolOutputSRV;
}

ID3D11ShaderResourceView* SparseFluidGrid::GetHalfDepthSRV() const
{
	return activeHalfDepthSRV;
}
