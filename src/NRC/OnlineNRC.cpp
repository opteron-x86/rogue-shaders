#include "OnlineNRC.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <directx/d3dx12.h>
#include <vector>

#include "DX12/DX12Bridge.h"
#include "DX12/DX12ShaderCache.h"
#include "DX12/DX12SharedResource.h"
#include "Deferred.h"
#include "Features/HorizonFix.h"
#include "Features/LinearLighting.h"
#include "Features/ReverseZ.h"
#include "Globals.h"
#include "Profiler.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"

namespace nrc
{
	namespace
	{
		constexpr uint32_t kTrainStatsUintCount = 8u;  // Double-buffered 4-uint stat blocks
		constexpr uint32_t kCbAlignment = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;

		constexpr uint32_t AlignUp(uint32_t a_val, uint32_t a_align)
		{
			return (a_val + (a_align - 1u)) & ~(a_align - 1u);
		}

		constexpr uint64_t AlignUp64(uint64_t a_val, uint64_t a_align)
		{
			return (a_val + (a_align - 1ull)) & ~(a_align - 1ull);
		}

		uint32_t XorShift32(uint32_t& a_state)
		{
			uint32_t x = a_state;
			x ^= x << 13u;
			x ^= x >> 17u;
			x ^= x << 5u;
			a_state = x;
			return x;
		}

		float RandUniformSigned(uint32_t& a_state, float a_halfRange)
		{
			const float u = static_cast<float>(XorShift32(a_state) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
			return (u * 2.0f - 1.0f) * a_halfRange;
		}

		void BuildInitialParameters(std::vector<float>& a_outMlpWeights, std::vector<float2>& a_outHashFeatures)
		{
			uint32_t rng = 0x4E524333u;  // Deterministic "NRC3" seed

			a_outMlpWeights.assign(kMlpWeightCount, 0.0f);

			// He/Kaiming uniform initialization for ReLU hidden layers (scaled conservatively for online stability)
			const float limitW0 = std::sqrt(6.0f / static_cast<float>(kMlpInputDim)) * 0.5f;
			for (uint32_t i = 0u; i < kMlpHiddenDim * kMlpInputDim; ++i) {
				a_outMlpWeights[kOffsetW0 + i] = RandUniformSigned(rng, limitW0);
			}

			const float limitW1 = std::sqrt(6.0f / static_cast<float>(kMlpHiddenDim)) * 0.5f;
			for (uint32_t i = 0u; i < kMlpHiddenDim * kMlpHiddenDim; ++i) {
				a_outMlpWeights[kOffsetW1 + i] = RandUniformSigned(rng, limitW1);
			}

			// Xavier uniform initialization for output layer + dark softplus bias (~0.022 initial bounce radiance)
			// so unvisited spatial hash voxels never cast a gray veil before local training converges.
			const float limitW2 = std::sqrt(6.0f / static_cast<float>(kMlpHiddenDim + kMlpOutputDim)) * 0.25f;
			for (uint32_t i = 0u; i < kMlpOutputDim * kMlpHiddenDim; ++i) {
				a_outMlpWeights[kOffsetW2 + i] = RandUniformSigned(rng, limitW2);
			}
			for (uint32_t c = 0u; c < kMlpOutputDim; ++c) {
				a_outMlpWeights[kOffsetB2 + c] = -3.8f;
			}

			// Instant-NGP tiny uniform spatial hash initialization [-1e-3, +1e-3]
			a_outHashFeatures.resize(kTotalHashBuckets);
			for (uint32_t b = 0u; b < kTotalHashBuckets; ++b) {
				a_outHashFeatures[b] = float2{
					RandUniformSigned(rng, 1e-3f),
					RandUniformSigned(rng, 1e-3f)
				};
			}
		}

		struct TextureKey
		{
			uint32_t width = 0u;
			uint32_t height = 0u;
			DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

			bool operator==(const TextureKey&) const = default;
		};

		void TransitionBuffer(
			ID3D12GraphicsCommandList* a_cmdList,
			ID3D12Resource* a_resource,
			D3D12_RESOURCE_STATES& a_currentState,
			D3D12_RESOURCE_STATES a_targetState)
		{
			if (!a_cmdList || !a_resource || a_currentState == a_targetState) {
				return;
			}
			const CD3DX12_RESOURCE_BARRIER barrier = CD3DX12_RESOURCE_BARRIER::Transition(a_resource, a_currentState, a_targetState);
			a_cmdList->ResourceBarrier(1u, &barrier);
			a_currentState = a_targetState;
		}

		bool CreateDX12DefaultBuffer(
			ID3D12Device* a_device,
			uint64_t a_byteSize,
			D3D12_RESOURCE_FLAGS a_flags,
			const wchar_t* a_debugName,
			winrt::com_ptr<ID3D12Resource>& a_outResource)
		{
			const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
			const CD3DX12_RESOURCE_DESC desc = CD3DX12_RESOURCE_DESC::Buffer(a_byteSize, a_flags);
			HRESULT hr = a_device->CreateCommittedResource(
				&defaultHeap,
				D3D12_HEAP_FLAG_NONE,
				&desc,
				D3D12_RESOURCE_STATE_COMMON,
				nullptr,
				IID_PPV_ARGS(a_outResource.put()));
			if (FAILED(hr) || !a_outResource) {
				a_outResource = nullptr;
				return false;
			}
			a_outResource->SetName(a_debugName);
			return true;
		}

		void CreateBufferSRV(ID3D12Device* a_device, ID3D12Resource* a_res, uint32_t a_numElements, uint32_t a_stride, D3D12_CPU_DESCRIPTOR_HANDLE a_handle)
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_UNKNOWN;
			desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			desc.Buffer.FirstElement = 0u;
			desc.Buffer.NumElements = a_numElements;
			desc.Buffer.StructureByteStride = a_stride;
			desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
			a_device->CreateShaderResourceView(a_res, &desc, a_handle);
		}

		void CreateBufferUAV(ID3D12Device* a_device, ID3D12Resource* a_res, uint32_t a_numElements, uint32_t a_stride, D3D12_CPU_DESCRIPTOR_HANDLE a_handle)
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = DXGI_FORMAT_UNKNOWN;
			desc.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
			desc.Buffer.FirstElement = 0u;
			desc.Buffer.NumElements = a_numElements;
			desc.Buffer.StructureByteStride = a_stride;
			desc.Buffer.CounterOffsetInBytes = 0u;
			desc.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_NONE;
			a_device->CreateUnorderedAccessView(a_res, nullptr, &desc, a_handle);
		}

		void CreateTex2DSRV(ID3D12Device* a_device, ID3D12Resource* a_res, DXGI_FORMAT a_format, D3D12_CPU_DESCRIPTOR_HANDLE a_handle)
		{
			D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			desc.Texture2D.MostDetailedMip = 0u;
			desc.Texture2D.MipLevels = 1u;
			desc.Texture2D.PlaneSlice = 0u;
			desc.Texture2D.ResourceMinLODClamp = 0.0f;
			a_device->CreateShaderResourceView(a_res, &desc, a_handle);
		}

		void CreateTex2DUAV(ID3D12Device* a_device, ID3D12Resource* a_res, DXGI_FORMAT a_format, D3D12_CPU_DESCRIPTOR_HANDLE a_handle)
		{
			D3D12_UNORDERED_ACCESS_VIEW_DESC desc{};
			desc.Format = a_format;
			desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			desc.Texture2D.MipSlice = 0u;
			desc.Texture2D.PlaneSlice = 0u;
			a_device->CreateUnorderedAccessView(a_res, nullptr, &desc, a_handle);
		}

		void CreateD3D11StructuredBuffer(
			uint32_t a_count,
			uint32_t a_stride,
			bool a_createSrv,
			bool a_createUav,
			const char* a_name,
			eastl::unique_ptr<Buffer>& a_outBuf)
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = a_count * a_stride;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = (a_createSrv ? D3D11_BIND_SHADER_RESOURCE : 0u) |
			                 (a_createUav ? D3D11_BIND_UNORDERED_ACCESS : 0u);
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = a_stride;

			auto buf = eastl::make_unique<Buffer>(desc, nullptr, a_name);

			if (a_createSrv) {
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = DXGI_FORMAT_UNKNOWN;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
				srvDesc.BufferEx.FirstElement = 0u;
				srvDesc.BufferEx.NumElements = a_count;
				buf->CreateSRV(srvDesc);
			}
			if (a_createUav) {
				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = DXGI_FORMAT_UNKNOWN;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uavDesc.Buffer.FirstElement = 0u;
				uavDesc.Buffer.NumElements = a_count;
				buf->CreateUAV(uavDesc);
			}

			a_outBuf = std::move(buf);
		}

		bool IsReverseZActive()
		{
			auto& rz = globals::features::reverseZ;
			return rz.loaded && !rz.GetCommonShaderDefines().empty();
		}
	}  // namespace

	// ==================================================================================================
	// DX12 SM 6.6 Engine State (pImpl)
	// ==================================================================================================
	struct OnlineNRC::DX12State
	{
		// Descriptor heap layout (16 descriptors total):
		//   0..5  : SRVs t0..t5 (MainColor, DepthR32F, NormalRoughness, Albedo, MlpWeights, HashFeatures)
		//   6..13 : Train/Optimize UAVs u0..u7 (MlpGradInt, HashGradInt, TrainStatsInt, MlpWeights, MlpAdamMV, HashFeatures, HashAdamMV, TelemetryOut)
		//   14..15: Infer UAVs u0..u1 (OutPredictedRadiance, OutErrorHeatmap)
		static constexpr uint32_t kDescriptorCount = 16u;
		static constexpr uint32_t kCbSlotStride = AlignUp(sizeof(NRCParamsCB), kCbAlignment);

		winrt::com_ptr<ID3D12RootSignature> rootSigTrainOpt;
		winrt::com_ptr<ID3D12RootSignature> rootSigInfer;
		winrt::com_ptr<ID3D12PipelineState> trainPSO;
		winrt::com_ptr<ID3D12PipelineState> optimizePSO;
		winrt::com_ptr<ID3D12PipelineState> inferPSO;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptorHeap;
		UINT descriptorStride = 0u;

		// Native DX12 DEFAULT heap neural network + optimizer buffers
		winrt::com_ptr<ID3D12Resource> mlpWeights;
		winrt::com_ptr<ID3D12Resource> mlpAdamMV;
		winrt::com_ptr<ID3D12Resource> mlpGradInt;
		winrt::com_ptr<ID3D12Resource> hashFeatures;
		winrt::com_ptr<ID3D12Resource> hashAdamMV;
		winrt::com_ptr<ID3D12Resource> hashGradInt;
		winrt::com_ptr<ID3D12Resource> trainStatsInt;
		winrt::com_ptr<ID3D12Resource> telemetryOut;

		D3D12_RESOURCE_STATES stateMlpWeights = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateMlpAdamMV = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateMlpGradInt = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateHashFeatures = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateHashAdamMV = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateHashGradInt = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateTrainStatsInt = D3D12_RESOURCE_STATE_COMMON;
		D3D12_RESOURCE_STATES stateTelemetryOut = D3D12_RESOURCE_STATE_COMMON;

		// Persistent initialization upload buffer (for deterministic init & ResetWeights)
		winrt::com_ptr<ID3D12Resource> initUploadBuf;
		uint64_t initOffsetMlpWeights = 0ull;
		uint64_t initOffsetHashFeatures = 0ull;
		uint64_t initOffsetZeroRegion = 0ull;
		uint64_t initZeroRegionBytes = 0ull;

		// Triple-buffered constant buffer upload ring
		winrt::com_ptr<ID3D12Resource> cbUploadRing;
		uint8_t* cbMapped = nullptr;
		uint32_t cbRingIndex = 0u;

		// Triple-buffered non-blocking telemetry readback ring
		std::array<winrt::com_ptr<ID3D12Resource>, kTelemetryRingSize> telemetryReadbackRing{};
		std::array<const float*, kTelemetryRingSize> telemetryReadbackMapped{};
		std::array<uint64_t, kTelemetryRingSize> telemetryReadbackFence{};
		uint32_t telemetryWriteIndex = 0u;

		// Shared D3D11 <-> DX12 interop textures
		DX12SharedTexture sharedMainColor;
		DX12SharedTexture sharedDepthR32F;
		DX12SharedTexture sharedNormalRoughness;
		DX12SharedTexture sharedAlbedo;
		DX12SharedTexture sharedPredictedRadiance;
		DX12SharedTexture sharedErrorHeatmap;

		TextureKey keyMain{};
		TextureKey keyDepth{};
		TextureKey keyNormal{};
		TextureKey keyAlbedo{};
		TextureKey keyOutPred{};
		TextureKey keyOutHeat{};

		bool pipelineAttempted = false;
		bool pipelineReady = false;
		bool buffersReady = false;
		bool interopFailed = false;
		bool descriptorsDirty = true;

		~DX12State()
		{
			Reset(false);
		}

		void WaitIdle()
		{
			if (globals::game::quitGame.load(std::memory_order_relaxed)) {
				return;
			}
			if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
				const uint64_t fenceVal = bridge->SignalQueue();
				if (fenceVal > 0u) {
					bridge->WaitForFenceOnCPU(fenceVal, 2000u);
				}
			}
		}

		void Reset(bool a_waitForGpu)
		{
			if (a_waitForGpu) {
				WaitIdle();
			}

			if (cbUploadRing && cbMapped) {
				cbUploadRing->Unmap(0u, nullptr);
			}
			cbMapped = nullptr;
			cbUploadRing = nullptr;
			cbRingIndex = 0u;

			for (uint32_t i = 0u; i < kTelemetryRingSize; ++i) {
				if (telemetryReadbackRing[i] && telemetryReadbackMapped[i]) {
					telemetryReadbackRing[i]->Unmap(0u, nullptr);
				}
				telemetryReadbackMapped[i] = nullptr;
				telemetryReadbackRing[i] = nullptr;
				telemetryReadbackFence[i] = 0ull;
			}
			telemetryWriteIndex = 0u;

			initUploadBuf = nullptr;
			mlpWeights = nullptr;
			mlpAdamMV = nullptr;
			mlpGradInt = nullptr;
			hashFeatures = nullptr;
			hashAdamMV = nullptr;
			hashGradInt = nullptr;
			trainStatsInt = nullptr;
			telemetryOut = nullptr;

			stateMlpWeights = D3D12_RESOURCE_STATE_COMMON;
			stateMlpAdamMV = D3D12_RESOURCE_STATE_COMMON;
			stateMlpGradInt = D3D12_RESOURCE_STATE_COMMON;
			stateHashFeatures = D3D12_RESOURCE_STATE_COMMON;
			stateHashAdamMV = D3D12_RESOURCE_STATE_COMMON;
			stateHashGradInt = D3D12_RESOURCE_STATE_COMMON;
			stateTrainStatsInt = D3D12_RESOURCE_STATE_COMMON;
			stateTelemetryOut = D3D12_RESOURCE_STATE_COMMON;

			sharedMainColor.Reset();
			sharedDepthR32F.Reset();
			sharedNormalRoughness.Reset();
			sharedAlbedo.Reset();
			sharedPredictedRadiance.Reset();
			sharedErrorHeatmap.Reset();

			keyMain = {};
			keyDepth = {};
			keyNormal = {};
			keyAlbedo = {};
			keyOutPred = {};
			keyOutHeat = {};

			descriptorHeap = nullptr;
			trainPSO = nullptr;
			optimizePSO = nullptr;
			inferPSO = nullptr;
			rootSigTrainOpt = nullptr;
			rootSigInfer = nullptr;
			descriptorStride = 0u;

			pipelineAttempted = false;
			pipelineReady = false;
			buffersReady = false;
			interopFailed = false;
			descriptorsDirty = true;
		}

		bool CreateRootSig(
			ID3D12Device* a_device,
			uint32_t a_srvCount,
			uint32_t a_uavCount,
			const wchar_t* a_name,
			winrt::com_ptr<ID3D12RootSignature>& a_outSig)
		{
			CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, a_srvCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);
			CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, a_uavCount, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

			std::array<CD3DX12_ROOT_PARAMETER1, 3> params{};
			params[0].InitAsConstantBufferView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
			params[1].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
			params[2].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

			CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
			rootDesc.Init_1_1(static_cast<UINT>(params.size()), params.data(), 0u, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE);

			winrt::com_ptr<ID3DBlob> serialized;
			winrt::com_ptr<ID3DBlob> errors;
			HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, serialized.put(), errors.put());
			if (FAILED(hr) || !serialized) {
				logger::warn("[OnlineNRC] Failed to serialize DX12 root signature (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
				return false;
			}

			hr = a_device->CreateRootSignature(0u, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(a_outSig.put()));
			if (FAILED(hr) || !a_outSig) {
				logger::warn("[OnlineNRC] CreateRootSignature failed (HRESULT: 0x{:08X})", static_cast<uint32_t>(hr));
				return false;
			}
			a_outSig->SetName(a_name);
			return true;
		}

		bool EnsurePipeline(ID3D12Device* a_device)
		{
			if (pipelineReady) {
				return true;
			}
			if (pipelineAttempted || !a_device) {
				return false;
			}
			pipelineAttempted = true;

			auto* shaderCache = DX12ShaderCache::GetSingleton();
			auto* bridge = DX12Bridge::GetSingleton();
			if (!shaderCache || !shaderCache->EnsureInitialized() || !shaderCache->HasDXC() || !bridge) {
				return false;
			}

			if (!CreateRootSig(a_device, 6u, 8u, L"OnlineNRC::DX12TrainOptRootSig", rootSigTrainOpt) ||
				!CreateRootSig(a_device, 6u, 2u, L"OnlineNRC::DX12InferRootSig", rootSigInfer)) {
				rootSigTrainOpt = nullptr;
				rootSigInfer = nullptr;
				return false;
			}

			const DX12ShaderBlob trainBlob = shaderCache->CompileFromFile(
				L"Data\\Shaders\\NeuralRadianceCache\\DX12\\NRCTrain_SM66.cs.hlsl",
				"main",
				"cs_6_6",
				{});
			const DX12ShaderBlob optBlob = shaderCache->CompileFromFile(
				L"Data\\Shaders\\NeuralRadianceCache\\DX12\\NRCTrain_SM66.cs.hlsl",
				"OptimizeAdam",
				"cs_6_6",
				{});
			const DX12ShaderBlob inferBlob = shaderCache->CompileFromFile(
				L"Data\\Shaders\\NeuralRadianceCache\\DX12\\NRCInfer_SM66.cs.hlsl",
				"main",
				"cs_6_6",
				{});

			if (!trainBlob.IsValid() || !optBlob.IsValid() || !inferBlob.IsValid()) {
				logger::info("[OnlineNRC] DX12 SM 6.6 shader compilation unavailable; falling back cleanly to DX11 SM 5.0");
				rootSigTrainOpt = nullptr;
				rootSigInfer = nullptr;
				return false;
			}

			trainPSO = shaderCache->CreateComputePipelineState(rootSigTrainOpt.get(), trainBlob, L"OnlineNRC::DX12TrainSM66PSO", a_device);
			optimizePSO = shaderCache->CreateComputePipelineState(rootSigTrainOpt.get(), optBlob, L"OnlineNRC::DX12OptimizeSM66PSO", a_device);
			inferPSO = shaderCache->CreateComputePipelineState(rootSigInfer.get(), inferBlob, L"OnlineNRC::DX12InferSM66PSO", a_device);
			if (!trainPSO || !optimizePSO || !inferPSO) {
				trainPSO = nullptr;
				optimizePSO = nullptr;
				inferPSO = nullptr;
				rootSigTrainOpt = nullptr;
				rootSigInfer = nullptr;
				return false;
			}

			D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
			heapDesc.NumDescriptors = kDescriptorCount;
			heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			HRESULT hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptorHeap.put()));
			if (FAILED(hr) || !descriptorHeap) {
				trainPSO = nullptr;
				optimizePSO = nullptr;
				inferPSO = nullptr;
				rootSigTrainOpt = nullptr;
				rootSigInfer = nullptr;
				return false;
			}
			descriptorHeap->SetName(L"OnlineNRC::DX12DescriptorHeap");
			descriptorStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

			const auto& caps = bridge->GetCapabilities();
			pipelineReady = true;
			descriptorsDirty = true;

			logger::info("[OnlineNRC] DX12 SM 6.6 FP16 wave-cooperative NRC pipeline ready (hardware CoopVec={}, cache={})",
				caps.coopVec,
				trainBlob.fromDiskCache ? "disk" : "compiled");
			return true;
		}

		bool EnsureNeuralBuffers(ID3D12Device* a_device)
		{
			if (buffersReady) {
				return true;
			}
			if (!a_device) {
				return false;
			}

			const uint64_t mlpWeightsBytes = static_cast<uint64_t>(kMlpWeightCount) * sizeof(float);
			const uint64_t mlpAdamBytes = static_cast<uint64_t>(kMlpWeightCount) * sizeof(float2);
			const uint64_t mlpGradBytes = static_cast<uint64_t>(kMlpWeightCount) * sizeof(int32_t);
			const uint64_t hashFeatBytes = static_cast<uint64_t>(kTotalHashBuckets) * sizeof(float2);
			const uint64_t hashAdamBytes = static_cast<uint64_t>(kTotalHashBuckets) * sizeof(float4);
			const uint64_t hashGradBytes = static_cast<uint64_t>(kTotalHashFloats) * sizeof(int32_t);
			const uint64_t statsBytes = static_cast<uint64_t>(kTrainStatsUintCount) * sizeof(uint32_t);
			const uint64_t telemetryBytes = sizeof(float4);

			if (!CreateDX12DefaultBuffer(a_device, mlpWeightsBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12MlpWeights", mlpWeights) ||
				!CreateDX12DefaultBuffer(a_device, mlpAdamBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12MlpAdamMV", mlpAdamMV) ||
				!CreateDX12DefaultBuffer(a_device, mlpGradBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12MlpGradInt", mlpGradInt) ||
				!CreateDX12DefaultBuffer(a_device, hashFeatBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12HashFeatures", hashFeatures) ||
				!CreateDX12DefaultBuffer(a_device, hashAdamBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12HashAdamMV", hashAdamMV) ||
				!CreateDX12DefaultBuffer(a_device, hashGradBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12HashGradInt", hashGradInt) ||
				!CreateDX12DefaultBuffer(a_device, statsBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12TrainStatsInt", trainStatsInt) ||
				!CreateDX12DefaultBuffer(a_device, telemetryBytes, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"OnlineNRC::DX12TelemetryOut", telemetryOut)) {
				return false;
			}

			// Single UPLOAD buffer holding deterministic initial MLP weights, initial hash features, and a reusable zero block
			// large enough to zero the largest state buffer (HashAdamMV = 1 MB) on ResetWeights().
			initOffsetMlpWeights = 0ull;
			initOffsetHashFeatures = AlignUp64(mlpWeightsBytes, 256ull);
			initOffsetZeroRegion = AlignUp64(initOffsetHashFeatures + hashFeatBytes, 256ull);
			initZeroRegionBytes = hashAdamBytes;
			const uint64_t totalInitBytes = initOffsetZeroRegion + initZeroRegionBytes;

			{
				const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
				const CD3DX12_RESOURCE_DESC upDesc = CD3DX12_RESOURCE_DESC::Buffer(totalInitBytes);
				HRESULT hr = a_device->CreateCommittedResource(
					&uploadHeap,
					D3D12_HEAP_FLAG_NONE,
					&upDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ,
					nullptr,
					IID_PPV_ARGS(initUploadBuf.put()));
				if (FAILED(hr) || !initUploadBuf) {
					return false;
				}
				initUploadBuf->SetName(L"OnlineNRC::DX12InitUploadBuffer");

				std::vector<float> initW;
				std::vector<float2> initHash;
				BuildInitialParameters(initW, initHash);

				uint8_t* mapped = nullptr;
				const D3D12_RANGE emptyRead{ 0u, 0u };
				if (FAILED(initUploadBuf->Map(0u, &emptyRead, reinterpret_cast<void**>(&mapped))) || !mapped) {
					return false;
				}
				std::memcpy(mapped + initOffsetMlpWeights, initW.data(), mlpWeightsBytes);
				std::memcpy(mapped + initOffsetHashFeatures, initHash.data(), hashFeatBytes);
				std::memset(mapped + initOffsetZeroRegion, 0, static_cast<size_t>(initZeroRegionBytes));
				initUploadBuf->Unmap(0u, nullptr);
			}

			// Persistently mapped 3-slot constant buffer ring
			{
				const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
				const CD3DX12_RESOURCE_DESC cbDesc = CD3DX12_RESOURCE_DESC::Buffer(static_cast<uint64_t>(kCbSlotStride) * kTelemetryRingSize);
				HRESULT hr = a_device->CreateCommittedResource(
					&uploadHeap,
					D3D12_HEAP_FLAG_NONE,
					&cbDesc,
					D3D12_RESOURCE_STATE_GENERIC_READ,
					nullptr,
					IID_PPV_ARGS(cbUploadRing.put()));
				if (FAILED(hr) || !cbUploadRing) {
					return false;
				}
				cbUploadRing->SetName(L"OnlineNRC::DX12CbUploadRing");

				void* mappedPtr = nullptr;
				const D3D12_RANGE emptyRead{ 0u, 0u };
				if (FAILED(cbUploadRing->Map(0u, &emptyRead, &mappedPtr)) || !mappedPtr) {
					return false;
				}
				cbMapped = static_cast<uint8_t*>(mappedPtr);
			}

			// 3-frame non-blocking READBACK ring for live training loss telemetry
			for (uint32_t i = 0u; i < kTelemetryRingSize; ++i) {
				const CD3DX12_HEAP_PROPERTIES rbHeap(D3D12_HEAP_TYPE_READBACK);
				const CD3DX12_RESOURCE_DESC rbDesc = CD3DX12_RESOURCE_DESC::Buffer(telemetryBytes);
				HRESULT hr = a_device->CreateCommittedResource(
					&rbHeap,
					D3D12_HEAP_FLAG_NONE,
					&rbDesc,
					D3D12_RESOURCE_STATE_COPY_DEST,
					nullptr,
					IID_PPV_ARGS(telemetryReadbackRing[i].put()));
				if (FAILED(hr) || !telemetryReadbackRing[i]) {
					return false;
				}
				const std::wstring rbName = L"OnlineNRC::DX12TelemetryReadback[" + std::to_wstring(i) + L"]";
				telemetryReadbackRing[i]->SetName(rbName.c_str());

				void* rbPtr = nullptr;
				const D3D12_RANGE fullRead{ 0u, telemetryBytes };
				if (FAILED(telemetryReadbackRing[i]->Map(0u, &fullRead, &rbPtr)) || !rbPtr) {
					return false;
				}
				telemetryReadbackMapped[i] = static_cast<const float*>(rbPtr);
				telemetryReadbackFence[i] = 0ull;
			}

			buffersReady = true;
			descriptorsDirty = true;
			return true;
		}

		bool EnsureSharedTex(
			DX12SharedTexture& a_tex,
			TextureKey& a_cachedKey,
			uint32_t a_width,
			uint32_t a_height,
			DXGI_FORMAT a_format,
			UINT a_bindFlags,
			const char* a_name)
		{
			const TextureKey wanted{ a_width, a_height, a_format };
			if (a_tex.IsValid() && a_cachedKey == wanted) {
				return true;
			}
			if (a_tex.IsValid()) {
				WaitIdle();
			}

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = a_format;
			desc.SampleDesc = { 1u, 0u };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = a_bindFlags;

			if (!a_tex.Create(desc, a_name)) {
				return false;
			}

			a_cachedKey = wanted;
			descriptorsDirty = true;
			return true;
		}

		void PopulateDescriptors(ID3D12Device* a_device)
		{
			if (!descriptorsDirty || !descriptorHeap) {
				return;
			}

			const D3D12_CPU_DESCRIPTOR_HANDLE base = descriptorHeap->GetCPUDescriptorHandleForHeapStart();
			auto slot = [&](uint32_t a_index) {
				return CD3DX12_CPU_DESCRIPTOR_HANDLE(base, static_cast<INT>(a_index), descriptorStride);
			};

			// SRVs t0..t5
			CreateTex2DSRV(a_device, sharedMainColor.GetResource12(), keyMain.format, slot(0u));
			CreateTex2DSRV(a_device, sharedDepthR32F.GetResource12(), DXGI_FORMAT_R32_FLOAT, slot(1u));
			CreateTex2DSRV(a_device, sharedNormalRoughness.GetResource12(), keyNormal.format, slot(2u));
			CreateTex2DSRV(a_device, sharedAlbedo.GetResource12(), keyAlbedo.format, slot(3u));
			CreateBufferSRV(a_device, mlpWeights.get(), kMlpWeightCount, sizeof(float), slot(4u));
			CreateBufferSRV(a_device, hashFeatures.get(), kTotalHashBuckets, sizeof(float2), slot(5u));

			// Train/Optimize UAVs u0..u7
			CreateBufferUAV(a_device, mlpGradInt.get(), kMlpWeightCount, sizeof(int32_t), slot(6u));
			CreateBufferUAV(a_device, hashGradInt.get(), kTotalHashFloats, sizeof(int32_t), slot(7u));
			CreateBufferUAV(a_device, trainStatsInt.get(), kTrainStatsUintCount, sizeof(uint32_t), slot(8u));
			CreateBufferUAV(a_device, mlpWeights.get(), kMlpWeightCount, sizeof(float), slot(9u));
			CreateBufferUAV(a_device, mlpAdamMV.get(), kMlpWeightCount, sizeof(float2), slot(10u));
			CreateBufferUAV(a_device, hashFeatures.get(), kTotalHashBuckets, sizeof(float2), slot(11u));
			CreateBufferUAV(a_device, hashAdamMV.get(), kTotalHashBuckets, sizeof(float4), slot(12u));
			CreateBufferUAV(a_device, telemetryOut.get(), 1u, sizeof(float4), slot(13u));

			// Infer UAVs u0..u1
			CreateTex2DUAV(a_device, sharedPredictedRadiance.GetResource12(), DXGI_FORMAT_R16G16B16A16_FLOAT, slot(14u));
			CreateTex2DUAV(a_device, sharedErrorHeatmap.GetResource12(), DXGI_FORMAT_R16G16B16A16_FLOAT, slot(15u));

			descriptorsDirty = false;
		}

		void RecordResetCopies(ID3D12GraphicsCommandList4* a_cmdList)
		{
			TransitionBuffer(a_cmdList, mlpWeights.get(), stateMlpWeights, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, mlpAdamMV.get(), stateMlpAdamMV, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, mlpGradInt.get(), stateMlpGradInt, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, hashFeatures.get(), stateHashFeatures, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, hashAdamMV.get(), stateHashAdamMV, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, hashGradInt.get(), stateHashGradInt, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, trainStatsInt.get(), stateTrainStatsInt, D3D12_RESOURCE_STATE_COPY_DEST);
			TransitionBuffer(a_cmdList, telemetryOut.get(), stateTelemetryOut, D3D12_RESOURCE_STATE_COPY_DEST);

			a_cmdList->CopyBufferRegion(mlpWeights.get(), 0ull, initUploadBuf.get(), initOffsetMlpWeights, static_cast<uint64_t>(kMlpWeightCount) * sizeof(float));
			a_cmdList->CopyBufferRegion(hashFeatures.get(), 0ull, initUploadBuf.get(), initOffsetHashFeatures, static_cast<uint64_t>(kTotalHashBuckets) * sizeof(float2));
			a_cmdList->CopyBufferRegion(mlpAdamMV.get(), 0ull, initUploadBuf.get(), initOffsetZeroRegion, static_cast<uint64_t>(kMlpWeightCount) * sizeof(float2));
			a_cmdList->CopyBufferRegion(mlpGradInt.get(), 0ull, initUploadBuf.get(), initOffsetZeroRegion, static_cast<uint64_t>(kMlpWeightCount) * sizeof(int32_t));
			a_cmdList->CopyBufferRegion(hashAdamMV.get(), 0ull, initUploadBuf.get(), initOffsetZeroRegion, static_cast<uint64_t>(kTotalHashBuckets) * sizeof(float4));
			a_cmdList->CopyBufferRegion(hashGradInt.get(), 0ull, initUploadBuf.get(), initOffsetZeroRegion, static_cast<uint64_t>(kTotalHashFloats) * sizeof(int32_t));
			a_cmdList->CopyBufferRegion(trainStatsInt.get(), 0ull, initUploadBuf.get(), initOffsetZeroRegion, static_cast<uint64_t>(kTrainStatsUintCount) * sizeof(uint32_t));
			a_cmdList->CopyBufferRegion(telemetryOut.get(), 0ull, initUploadBuf.get(), initOffsetZeroRegion, sizeof(float4));
		}
	};

	// ==================================================================================================
	// OnlineNRC Implementation
	// ==================================================================================================
	OnlineNRC* OnlineNRC::GetSingleton()
	{
		static OnlineNRC instance;
		return &instance;
	}

	OnlineNRC::~OnlineNRC()
	{
		Shutdown();
	}

	const char* OnlineNRC::GetTierLabel(BackendTier a_tier)
	{
		switch (a_tier) {
		case BackendTier::DX12_CoopVec_SM69:
			return "DX12 CoopVec SM 6.9+";
		case BackendTier::DX12_SM66_FP16:
			return "DX12 SM 6.6 FP16 Wave VALU";
		case BackendTier::DX11_SM50:
			return "DX11 SM 5.0 VALU";
		case BackendTier::None:
		default:
			return "Inactive";
		}
	}

	bool OnlineNRC::Initialize()
	{
		std::scoped_lock lock(stateMutex);

		auto* device = globals::d3d::device;
		auto* context = globals::d3d::context;
		if (!device || !context) {
			return false;
		}

		if (auto* bridge = DX12Bridge::GetSingleton(); !d3d11CompileAttempted && bridge && !bridge->IsReady()) {
			bridge->InitializeFromD3D11(device, context);
		}

		const bool d3d11Ok = EnsureD3D11Resources() && CompileD3D11Shaders();
		initialized.store(d3d11Ok, std::memory_order_release);
		RefreshCapabilities();
		return d3d11Ok;
	}

	void OnlineNRC::Shutdown()
	{
		std::scoped_lock lock(stateMutex);

		if (dx12State) {
			dx12State->Reset(true);
			dx12State.reset();
		}

		pendingD3D11.Cancel();
		d3d11SampleTrainCS = nullptr;
		d3d11OptimizeCS = nullptr;
		d3d11InferCS = nullptr;
		d3d11CopyDepthCS = nullptr;

		for (uint32_t i = 0u; i < kTelemetryRingSize; ++i) {
			d3d11TelemetryStaging[i] = nullptr;
			d3d11TelemetryPending[i] = false;
		}
		d3d11TelemetryWriteSlot = 0u;

		d3d11TelemetryOut = nullptr;
		d3d11TrainStatsInt = nullptr;
		d3d11HashGradInt = nullptr;
		d3d11HashAdamMV = nullptr;
		d3d11HashFeatures = nullptr;
		d3d11MlpGradInt = nullptr;
		d3d11MlpAdamMV = nullptr;
		d3d11MlpWeights = nullptr;
		paramsCB = nullptr;

		texPredictedRadiance = nullptr;
		texErrorHeatmap = nullptr;

		outputWidth = 0u;
		outputHeight = 0u;
		trainingStep.store(0u, std::memory_order_relaxed);
		weightBackend = BackendTier::None;
		lastExecutedFrame = UINT32_MAX;
		initialized.store(false, std::memory_order_release);
		d3d11ShadersCompiled = false;
		d3d11CompileAttempted = false;
		outputReady.store(false, std::memory_order_release);
	}

	void OnlineNRC::RefreshCapabilities()
	{
		auto* bridge = DX12Bridge::GetSingleton();
		auto* shaderCache = DX12ShaderCache::GetSingleton();

		const bool bridgeReady = bridge && bridge->IsReady();
		const DX12Bridge::Capabilities caps = bridgeReady ? bridge->GetCapabilities() : DX12Bridge::Capabilities{};
		const bool dxcReady = shaderCache && shaderCache->HasDXC();

		BackendTier hwTier = BackendTier::DX11_SM50;
		if (bridgeReady && caps.coopVec && caps.maxShaderModel >= 0x69u && dxcReady) {
			hwTier = BackendTier::DX12_CoopVec_SM69;
		} else if (bridgeReady && caps.sm66 && dxcReady) {
			hwTier = BackendTier::DX12_SM66_FP16;
		}

		std::scoped_lock tLock(telemetryMutex);
		telemetry.initialized = initialized.load(std::memory_order_acquire);
		telemetry.d3d11PipelineReady = d3d11ShadersCompiled;
		telemetry.dx12BridgeReady = bridgeReady;
		telemetry.dx12Sm66 = caps.sm66;
		telemetry.dx12CoopVec = caps.coopVec;
		telemetry.dxcAvailable = dxcReady;
		telemetry.dx12PipelineReady = dx12State && dx12State->pipelineReady;
		telemetry.maxShaderModel = caps.maxShaderModel;
		telemetry.adapterName = caps.adapterName;
		telemetry.hardwareMaxTier = hwTier;
	}

	void OnlineNRC::ClearShaderCache()
	{
		std::scoped_lock lock(stateMutex);

		pendingD3D11.Cancel();
		d3d11SampleTrainCS = nullptr;
		d3d11OptimizeCS = nullptr;
		d3d11InferCS = nullptr;
		d3d11CopyDepthCS = nullptr;
		d3d11ShadersCompiled = false;
		d3d11CompileAttempted = false;

		if (dx12State) {
			dx12State->Reset(true);
			dx12State.reset();
			weightBackend = BackendTier::None;
		}

		// An inactive cache should not recreate the training pipeline.
		initialized.store(false, std::memory_order_release);
		outputReady.store(false, std::memory_order_release);
		RefreshCapabilities();
	}

	void OnlineNRC::ResetWeights()
	{
		outputReady.store(false, std::memory_order_release);
		queuedResetD3D11.store(true, std::memory_order_release);
		queuedResetDX12.store(true, std::memory_order_release);

		std::scoped_lock tLock(telemetryMutex);
		trainingStep.store(0u, std::memory_order_relaxed);
		telemetry.trainingStep = 0u;
		telemetry.validSamplesLastFrame = 0u;
		telemetry.touchedHashBucketsLastFrame = 0u;
		telemetry.activeHashBucketsTotal = 0u;
		telemetry.currentLoss = 0.0f;
		telemetry.rollingLoss = 0.0f;
		telemetry.initialLoss = 0.0f;
		telemetry.convergencePercent = 0.0f;
		telemetry.lossHistory.fill(0.0f);
		telemetry.lossHistoryCount = 0u;
		telemetry.lossHistoryWriteIndex = 0u;
	}

	bool OnlineNRC::EnsureD3D11Resources()
	{
		auto* device = globals::d3d::device;
		if (!device) {
			return false;
		}

		if (paramsCB && d3d11MlpWeights && d3d11MlpAdamMV && d3d11MlpGradInt &&
			d3d11HashFeatures && d3d11HashAdamMV && d3d11HashGradInt &&
			d3d11TrainStatsInt && d3d11TelemetryOut && d3d11TelemetryStaging[0]) {
			return true;
		}

		try {
			paramsCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<NRCParamsCB>(), "OnlineNRC::ParamsCB");

			CreateD3D11StructuredBuffer(kMlpWeightCount, sizeof(float), true, true, "OnlineNRC::D3D11MlpWeights", d3d11MlpWeights);
			CreateD3D11StructuredBuffer(kMlpWeightCount, sizeof(float2), false, true, "OnlineNRC::D3D11MlpAdamMV", d3d11MlpAdamMV);
			CreateD3D11StructuredBuffer(kMlpWeightCount, sizeof(int32_t), false, true, "OnlineNRC::D3D11MlpGradInt", d3d11MlpGradInt);
			CreateD3D11StructuredBuffer(kTotalHashBuckets, sizeof(float2), true, true, "OnlineNRC::D3D11HashFeatures", d3d11HashFeatures);
			CreateD3D11StructuredBuffer(kTotalHashBuckets, sizeof(float4), false, true, "OnlineNRC::D3D11HashAdamMV", d3d11HashAdamMV);
			CreateD3D11StructuredBuffer(kTotalHashFloats, sizeof(int32_t), false, true, "OnlineNRC::D3D11HashGradInt", d3d11HashGradInt);
			CreateD3D11StructuredBuffer(kTrainStatsUintCount, sizeof(uint32_t), false, true, "OnlineNRC::D3D11TrainStatsInt", d3d11TrainStatsInt);
			CreateD3D11StructuredBuffer(1u, sizeof(float4), false, true, "OnlineNRC::D3D11TelemetryOut", d3d11TelemetryOut);

			for (uint32_t i = 0u; i < kTelemetryRingSize; ++i) {
				D3D11_BUFFER_DESC stgDesc{};
				stgDesc.ByteWidth = sizeof(float4);
				stgDesc.Usage = D3D11_USAGE_STAGING;
				stgDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				DX::ThrowIfFailed(device->CreateBuffer(&stgDesc, nullptr, d3d11TelemetryStaging[i].put()));
				Util::SetResourceName(d3d11TelemetryStaging[i].get(), "OnlineNRC::D3D11TelemetryStaging[%u]", i);
				d3d11TelemetryPending[i] = false;
			}
			d3d11TelemetryWriteSlot = 0u;
			queuedResetD3D11.store(true, std::memory_order_release);
			return true;
		} catch (...) {
			logger::error("[OnlineNRC] Exception creating D3D11 neural buffers");
			return false;
		}
	}

	bool OnlineNRC::CompileD3D11Shaders()
	{
		if (!d3d11CompileAttempted) {
			pendingD3D11.Add(d3d11SampleTrainCS, L"Data\\Shaders\\NeuralRadianceCache\\NRCSampleTrain_SM50.cs.hlsl");
			pendingD3D11.Add(d3d11OptimizeCS, L"Data\\Shaders\\NeuralRadianceCache\\NRCOptimize_SM50.cs.hlsl");
			pendingD3D11.Add(d3d11InferCS, L"Data\\Shaders\\NeuralRadianceCache\\NRCInfer_SM50.cs.hlsl");
			pendingD3D11.Add(d3d11CopyDepthCS, L"Data\\Shaders\\NeuralRadianceCache\\NRCInfer_SM50.cs.hlsl", {}, "CopyDepthR32F");
			d3d11CompileAttempted = true;
		}
		if (pendingD3D11.Pending()) {
			pendingD3D11.Publish();
			if (pendingD3D11.Pending())
				return false;
			d3d11ShadersCompiled = d3d11SampleTrainCS && d3d11OptimizeCS && d3d11InferCS && d3d11CopyDepthCS;
			if (!d3d11ShadersCompiled)
				logger::error("[OnlineNRC] Failed to prepare the SM 5.0 training and inference shaders");
		}
		return d3d11ShadersCompiled;
	}

	bool OnlineNRC::EnsureOutputTextures(uint32_t a_outW, uint32_t a_outH)
	{
		if (a_outW == 0u || a_outH == 0u) {
			return false;
		}
		if (texPredictedRadiance && texErrorHeatmap && outputWidth == a_outW && outputHeight == a_outH) {
			return true;
		}

		try {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_outW;
			desc.Height = a_outH;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			desc.SampleDesc = { 1u, 0u };
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0u;
			srvDesc.Texture2D.MipLevels = 1u;

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = desc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0u;

			auto predTex = eastl::make_unique<Texture2D>(desc, "OnlineNRC::PredictedRadiance");
			predTex->CreateSRV(srvDesc);
			predTex->CreateUAV(uavDesc);

			auto heatTex = eastl::make_unique<Texture2D>(desc, "OnlineNRC::ErrorHeatmap");
			heatTex->CreateSRV(srvDesc);
			heatTex->CreateUAV(uavDesc);

			texPredictedRadiance = std::move(predTex);
			texErrorHeatmap = std::move(heatTex);
			outputWidth = a_outW;
			outputHeight = a_outH;

			{
				std::scoped_lock tLock(telemetryMutex);
				telemetry.outputWidth = a_outW;
				telemetry.outputHeight = a_outH;
			}
			return true;
		} catch (...) {
			logger::error("[OnlineNRC] Failed to allocate {}x{} output textures", a_outW, a_outH);
			return false;
		}
	}

	void OnlineNRC::UploadInitialD3D11Weights()
	{
		auto* context = globals::d3d::context;
		if (!context || !d3d11MlpWeights || !d3d11HashFeatures) {
			return;
		}

		std::vector<float> initW;
		std::vector<float2> initHash;
		BuildInitialParameters(initW, initHash);

		context->UpdateSubresource(d3d11MlpWeights->resource.get(), 0u, nullptr, initW.data(), 0u, 0u);
		context->UpdateSubresource(d3d11HashFeatures->resource.get(), 0u, nullptr, initHash.data(), 0u, 0u);

		const std::vector<float2> zeroMlpMV(kMlpWeightCount, float2{ 0.0f, 0.0f });
		const std::vector<int32_t> zeroMlpGrad(kMlpWeightCount, 0);
		const std::vector<float4> zeroHashMV(kTotalHashBuckets, float4{ 0.0f, 0.0f, 0.0f, 0.0f });
		const std::vector<int32_t> zeroHashGrad(kTotalHashFloats, 0);
		const std::array<uint32_t, kTrainStatsUintCount> zeroStats{};
		const float4 zeroTelemetry{ 0.0f, 0.0f, 0.0f, 0.0f };

		context->UpdateSubresource(d3d11MlpAdamMV->resource.get(), 0u, nullptr, zeroMlpMV.data(), 0u, 0u);
		context->UpdateSubresource(d3d11MlpGradInt->resource.get(), 0u, nullptr, zeroMlpGrad.data(), 0u, 0u);
		context->UpdateSubresource(d3d11HashAdamMV->resource.get(), 0u, nullptr, zeroHashMV.data(), 0u, 0u);
		context->UpdateSubresource(d3d11HashGradInt->resource.get(), 0u, nullptr, zeroHashGrad.data(), 0u, 0u);
		context->UpdateSubresource(d3d11TrainStatsInt->resource.get(), 0u, nullptr, zeroStats.data(), 0u, 0u);
		context->UpdateSubresource(d3d11TelemetryOut->resource.get(), 0u, nullptr, &zeroTelemetry, 0u, 0u);

		for (uint32_t i = 0u; i < kTelemetryRingSize; ++i) {
			d3d11TelemetryPending[i] = false;
		}
	}

	void OnlineNRC::RecordTelemetrySample(float a_meanLoss, uint32_t a_validSamples, uint32_t a_touchedBuckets, uint32_t a_activeBuckets)
	{
		if (!std::isfinite(a_meanLoss) || a_validSamples == 0u) {
			return;
		}
		const float clampedLoss = std::clamp(a_meanLoss, 0.0f, 100.0f);

		std::scoped_lock tLock(telemetryMutex);
		telemetry.trainingStep = trainingStep.load(std::memory_order_relaxed);
		telemetry.validSamplesLastFrame = a_validSamples;
		telemetry.touchedHashBucketsLastFrame = std::min(a_touchedBuckets, kTotalHashBuckets);
		telemetry.activeHashBucketsTotal = std::min(a_activeBuckets, kTotalHashBuckets);
		telemetry.currentLoss = clampedLoss;

		if (telemetry.lossHistoryCount == 0u) {
			telemetry.rollingLoss = clampedLoss;
			telemetry.initialLoss = std::max(clampedLoss, 1e-4f);
		} else {
			telemetry.rollingLoss = telemetry.rollingLoss * 0.92f + clampedLoss * 0.08f;
			telemetry.initialLoss = std::max(telemetry.initialLoss, telemetry.rollingLoss);
		}

		const float ratio = telemetry.rollingLoss / std::max(telemetry.initialLoss, 1e-4f);
		telemetry.convergencePercent = std::clamp((1.0f - ratio) * 100.0f, 0.0f, 100.0f);

		telemetry.lossHistory[telemetry.lossHistoryWriteIndex] = telemetry.rollingLoss;
		telemetry.lossHistoryWriteIndex = (telemetry.lossHistoryWriteIndex + 1u) % static_cast<uint32_t>(kLossHistorySize);
		if (telemetry.lossHistoryCount < static_cast<uint32_t>(kLossHistorySize)) {
			++telemetry.lossHistoryCount;
		}
	}

	void OnlineNRC::PollD3D11Telemetry()
	{
		auto* context = globals::d3d::context;
		if (!context) {
			return;
		}

		// Read oldest completed staging buffer with DO_NOT_WAIT so the CPU never stalls.
		const uint32_t readSlot = (d3d11TelemetryWriteSlot + 1u) % kTelemetryRingSize;
		if (!d3d11TelemetryPending[readSlot] || !d3d11TelemetryStaging[readSlot]) {
			return;
		}

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = context->Map(d3d11TelemetryStaging[readSlot].get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (SUCCEEDED(hr) && mapped.pData) {
			const auto* data = static_cast<const float*>(mapped.pData);
			const float meanLoss = data[0];
			const uint32_t validSamples = static_cast<uint32_t>(std::max(0.0f, data[1] + 0.5f));
			const uint32_t touchedBuckets = static_cast<uint32_t>(std::max(0.0f, data[2] + 0.5f));
			const uint32_t activeBuckets = static_cast<uint32_t>(std::max(0.0f, data[3] + 0.5f));
			context->Unmap(d3d11TelemetryStaging[readSlot].get(), 0u);
			d3d11TelemetryPending[readSlot] = false;
			RecordTelemetrySample(meanLoss, validSamples, touchedBuckets, activeBuckets);
		}
	}

	void OnlineNRC::CopyDepthToSharedR32F(
		const NRCParamsCB& a_cb,
		ID3D11ShaderResourceView* a_depthSrv,
		ID3D11UnorderedAccessView* a_outDepthR32FUav)
	{
		auto* context = globals::d3d::context;
		if (!context || !d3d11CopyDepthCS || !paramsCB || !a_depthSrv || !a_outDepthR32FUav) {
			return;
		}

		paramsCB->Update(a_cb);
		ID3D11Buffer* cbPtr = paramsCB->CB();
		ID3D11ShaderResourceView* srvs[2] = { nullptr, a_depthSrv };
		ID3D11UnorderedAccessView* uavs[3] = { nullptr, nullptr, a_outDepthR32FUav };

		context->CSSetConstantBuffers(0u, 1u, &cbPtr);
		context->CSSetShaderResources(0u, 2u, srvs);
		context->CSSetUnorderedAccessViews(0u, 3u, uavs, nullptr);
		context->CSSetShader(d3d11CopyDepthCS.get(), nullptr, 0u);

		const uint32_t fullW = static_cast<uint32_t>(a_cb.FrameDim.x);
		const uint32_t fullH = static_cast<uint32_t>(a_cb.FrameDim.y);
		context->Dispatch((fullW + 7u) / 8u, (fullH + 7u) / 8u, 1u);

		ID3D11ShaderResourceView* nullSRVs[2]{};
		ID3D11UnorderedAccessView* nullUAVs[3]{};
		ID3D11Buffer* nullCB = nullptr;
		context->CSSetShaderResources(0u, 2u, nullSRVs);
		context->CSSetUnorderedAccessViews(0u, 3u, nullUAVs, nullptr);
		context->CSSetConstantBuffers(0u, 1u, &nullCB);
		context->CSSetShader(nullptr, nullptr, 0u);
	}

	void OnlineNRC::BeginTrainingStep(NRCParamsCB& a_cb, BackendTier a_backend)
	{
		// Select the actual weight bank after interop checks, so persistent DX11 fallback
		// can keep training even with the DX12 preference enabled.
		if (weightBackend != a_backend) {
			ResetWeights();
			weightBackend = a_backend;
		}
		a_cb.TrainingStep = trainingStep.fetch_add(1u, std::memory_order_relaxed) + 1u;
	}

	bool OnlineNRC::ExecuteD3D11Frame(
		NRCParamsCB& a_cb,
		ID3D11ShaderResourceView* a_mainSrv,
		ID3D11ShaderResourceView* a_depthSrv,
		ID3D11ShaderResourceView* a_normalRoughnessSrv,
		ID3D11ShaderResourceView* a_albedoSrv)
	{
		auto* context = globals::d3d::context;
		if (!context || !d3d11ShadersCompiled || !paramsCB || !texPredictedRadiance || !texErrorHeatmap) {
			return false;
		}

		BeginTrainingStep(a_cb, BackendTier::DX11_SM50);
		// The SM 5.0 sample pass uses FrameIndex for both jitter and the stat slot.
		a_cb.FrameIndex = a_cb.TrainingStep;
		if (queuedResetD3D11.exchange(false, std::memory_order_acq_rel)) {
			UploadInitialD3D11Weights();
		}

		PollD3D11Telemetry();
		paramsCB->Update(a_cb);

		ID3D11Buffer* cbPtr = paramsCB->CB();
		context->CSSetConstantBuffers(0u, 1u, &cbPtr);

		auto clearComputeViews = [&]() {
			ID3D11ShaderResourceView* nullSRVs[6]{};
			ID3D11UnorderedAccessView* nullUAVs[8]{};
			context->CSSetShaderResources(0u, 6u, nullSRVs);
			context->CSSetUnorderedAccessViews(0u, 8u, nullUAVs, nullptr);
		};

		// Pass 1: Stratified Sample Gather + Forward + Analytical Relative-L2 Backprop
		{
			TracyD3D11Zone(globals::state->tracyCtx, "OnlineNRC::SampleTrain_SM50");
			globals::profiler->BeginPass("OnlineNRC::Train");

			clearComputeViews();
			std::array<ID3D11ShaderResourceView*, 6> srvs = {
				a_mainSrv,
				a_depthSrv,
				a_normalRoughnessSrv,
				a_albedoSrv,
				d3d11MlpWeights->srv.get(),
				d3d11HashFeatures->srv.get()
			};
			std::array<ID3D11UnorderedAccessView*, 3> uavs = {
				d3d11MlpGradInt->uav.get(),
				d3d11HashGradInt->uav.get(),
				d3d11TrainStatsInt->uav.get()
			};
			context->CSSetShaderResources(0u, static_cast<UINT>(srvs.size()), srvs.data());
			context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			context->CSSetShader(d3d11SampleTrainCS.get(), nullptr, 0u);
			context->Dispatch((a_cb.SampleCount + 63u) / 64u, 1u, 1u);
			clearComputeViews();

			globals::profiler->EndPass();
		}

		// Pass 2: In-Place GPU Adam Optimizer + Telemetry Emit
		{
			TracyD3D11Zone(globals::state->tracyCtx, "OnlineNRC::Optimize_SM50");
			globals::profiler->BeginPass("OnlineNRC::Optimize");

			std::array<ID3D11UnorderedAccessView*, 8> uavs = {
				d3d11MlpGradInt->uav.get(),
				d3d11HashGradInt->uav.get(),
				d3d11TrainStatsInt->uav.get(),
				d3d11MlpWeights->uav.get(),
				d3d11MlpAdamMV->uav.get(),
				d3d11HashFeatures->uav.get(),
				d3d11HashAdamMV->uav.get(),
				d3d11TelemetryOut->uav.get()
			};
			context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			context->CSSetShader(d3d11OptimizeCS.get(), nullptr, 0u);
			context->Dispatch((kTotalHashBuckets + 63u) / 64u, 1u, 1u);
			clearComputeViews();

			// Enqueue non-blocking telemetry copy into the 3-frame staging ring
			const uint32_t slot = d3d11TelemetryWriteSlot;
			d3d11TelemetryWriteSlot = (d3d11TelemetryWriteSlot + 1u) % kTelemetryRingSize;
			if (d3d11TelemetryStaging[slot]) {
				context->CopyResource(d3d11TelemetryStaging[slot].get(), d3d11TelemetryOut->resource.get());
				d3d11TelemetryPending[slot] = true;
			}

			globals::profiler->EndPass();
		}

		// Pass 3: Tiny-MLP Radiance Inference + Residual Error Heatmap
		{
			TracyD3D11Zone(globals::state->tracyCtx, "OnlineNRC::Infer_SM50");
			globals::profiler->BeginPass("OnlineNRC::Infer");

			std::array<ID3D11ShaderResourceView*, 6> srvs = {
				a_mainSrv,
				a_depthSrv,
				a_normalRoughnessSrv,
				a_albedoSrv,
				d3d11MlpWeights->srv.get(),
				d3d11HashFeatures->srv.get()
			};
			std::array<ID3D11UnorderedAccessView*, 2> uavs = {
				texPredictedRadiance->uav.get(),
				texErrorHeatmap->uav.get()
			};
			context->CSSetShaderResources(0u, static_cast<UINT>(srvs.size()), srvs.data());
			context->CSSetUnorderedAccessViews(0u, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
			context->CSSetShader(d3d11InferCS.get(), nullptr, 0u);
			context->Dispatch((outputWidth + 7u) / 8u, (outputHeight + 7u) / 8u, 1u);
			clearComputeViews();

			globals::profiler->EndPass();
		}

		ID3D11Buffer* nullCB = nullptr;
		context->CSSetConstantBuffers(0u, 1u, &nullCB);
		context->CSSetShader(nullptr, nullptr, 0u);
		return true;
	}

	bool OnlineNRC::TryExecuteDX12Frame(
		NRCParamsCB& a_cb,
		ID3D11Texture2D* a_mainTex,
		ID3D11ShaderResourceView* a_depthSrv,
		ID3D11Texture2D* a_normalRoughnessTex,
		ID3D11Texture2D* a_albedoTex)
	{
		if (REL::Module::IsVR() || !a_mainTex || !a_depthSrv || !a_normalRoughnessTex || !a_albedoTex) {
			return false;
		}

		auto* bridge = DX12Bridge::GetSingleton();
		auto* ctx11 = globals::d3d::context;
		if (!bridge || !bridge->IsReady() || !bridge->GetCapabilities().sm66 || !ctx11) {
			return false;
		}

		ID3D12Device* dev12 = bridge->GetDevice();
		if (!dev12 || !d3d11CopyDepthCS) {
			return false;
		}

		if (!dx12State) {
			dx12State = std::make_unique<DX12State>();
		}
		if (dx12State->interopFailed || !dx12State->EnsurePipeline(dev12) || !dx12State->EnsureNeuralBuffers(dev12)) {
			return false;
		}

		D3D11_TEXTURE2D_DESC mainDesc{};
		D3D11_TEXTURE2D_DESC normalDesc{};
		D3D11_TEXTURE2D_DESC albedoDesc{};
		a_mainTex->GetDesc(&mainDesc);
		a_normalRoughnessTex->GetDesc(&normalDesc);
		a_albedoTex->GetDesc(&albedoDesc);

		const uint32_t fullW = mainDesc.Width;
		const uint32_t fullH = mainDesc.Height;

		if (!dx12State->EnsureSharedTex(dx12State->sharedMainColor, dx12State->keyMain, fullW, fullH, mainDesc.Format, D3D11_BIND_SHADER_RESOURCE, "OnlineNRC::DX12MainColor") ||
			!dx12State->EnsureSharedTex(dx12State->sharedDepthR32F, dx12State->keyDepth, fullW, fullH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "OnlineNRC::DX12DepthR32F") ||
			!dx12State->EnsureSharedTex(dx12State->sharedNormalRoughness, dx12State->keyNormal, normalDesc.Width, normalDesc.Height, normalDesc.Format, D3D11_BIND_SHADER_RESOURCE, "OnlineNRC::DX12NormalRoughness") ||
			!dx12State->EnsureSharedTex(dx12State->sharedAlbedo, dx12State->keyAlbedo, albedoDesc.Width, albedoDesc.Height, albedoDesc.Format, D3D11_BIND_SHADER_RESOURCE, "OnlineNRC::DX12Albedo") ||
			!dx12State->EnsureSharedTex(dx12State->sharedPredictedRadiance, dx12State->keyOutPred, outputWidth, outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "OnlineNRC::DX12PredictedRadiance") ||
			!dx12State->EnsureSharedTex(dx12State->sharedErrorHeatmap, dx12State->keyOutHeat, outputWidth, outputHeight, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "OnlineNRC::DX12ErrorHeatmap")) {
			logger::info("[OnlineNRC] Shared D3D11/DX12 texture interop unavailable; falling back to DX11 SM 5.0");
			dx12State->interopFailed = true;
			return false;
		}

		dx12State->PopulateDescriptors(dev12);

		BeginTrainingStep(a_cb, BackendTier::DX12_SM66_FP16);
		const bool doReset = queuedResetDX12.exchange(false, std::memory_order_acq_rel);
		if (doReset)
			dx12State->telemetryReadbackFence.fill(0ull);

		// Poll completed non-blocking telemetry readback slots before recording new frame.
		if (auto* fence12 = bridge->GetD3D12Fence()) {
			const uint64_t completed = fence12->GetCompletedValue();
			const uint32_t readSlot = (dx12State->telemetryWriteIndex + 1u) % kTelemetryRingSize;
			if (dx12State->telemetryReadbackFence[readSlot] > 0ull &&
				completed >= dx12State->telemetryReadbackFence[readSlot] &&
				dx12State->telemetryReadbackMapped[readSlot]) {
				const float* rb = dx12State->telemetryReadbackMapped[readSlot];
				const float meanLoss = rb[0];
				const uint32_t validSamples = static_cast<uint32_t>(std::max(0.0f, rb[1] + 0.5f));
				const uint32_t touchedBuckets = static_cast<uint32_t>(std::max(0.0f, rb[2] + 0.5f));
				const uint32_t activeBuckets = static_cast<uint32_t>(std::max(0.0f, rb[3] + 0.5f));
				dx12State->telemetryReadbackFence[readSlot] = 0ull;
				RecordTelemetrySample(meanLoss, validSamples, touchedBuckets, activeBuckets);
			}
		}

		// Copy D3D11 frame inputs into shared interop textures + plain R32_FLOAT depth.
		CopyDepthToSharedR32F(a_cb, a_depthSrv, dx12State->sharedDepthR32F.GetUAV());
		ctx11->CopyResource(dx12State->sharedMainColor.GetResource11(), a_mainTex);
		ctx11->CopyResource(dx12State->sharedNormalRoughness.GetResource11(), a_normalRoughnessTex);
		ctx11->CopyResource(dx12State->sharedAlbedo.GetResource11(), a_albedoTex);

		const uint32_t cbSlot = dx12State->cbRingIndex;
		dx12State->cbRingIndex = (dx12State->cbRingIndex + 1u) % kTelemetryRingSize;
		const uint64_t cbByteOffset = static_cast<uint64_t>(cbSlot) * DX12State::kCbSlotStride;
		std::memcpy(dx12State->cbMapped + cbByteOffset, &a_cb, sizeof(NRCParamsCB));
		const D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddr = dx12State->cbUploadRing->GetGPUVirtualAddress() + cbByteOffset;

		const uint32_t rbSlot = dx12State->telemetryWriteIndex;
		dx12State->telemetryWriteIndex = (dx12State->telemetryWriteIndex + 1u) % kTelemetryRingSize;

		globals::profiler->BeginPass("OnlineNRC::DX12TrainOptInfer");
		const bool ok = bridge->ExecuteComputePass(
			[&](ID3D12GraphicsCommandList4* a_cmdList) {
				if (doReset) {
					dx12State->RecordResetCopies(a_cmdList);
				}

				// Prepare shared input textures & buffers for Pass 1 (Train)
				dx12State->sharedMainColor.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				dx12State->sharedDepthR32F.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				dx12State->sharedNormalRoughness.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				dx12State->sharedAlbedo.Transition(a_cmdList, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

				TransitionBuffer(a_cmdList, dx12State->mlpWeights.get(), dx12State->stateMlpWeights, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionBuffer(a_cmdList, dx12State->hashFeatures.get(), dx12State->stateHashFeatures, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionBuffer(a_cmdList, dx12State->mlpGradInt.get(), dx12State->stateMlpGradInt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionBuffer(a_cmdList, dx12State->hashGradInt.get(), dx12State->stateHashGradInt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionBuffer(a_cmdList, dx12State->trainStatsInt.get(), dx12State->stateTrainStatsInt, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

				ID3D12DescriptorHeap* heaps[] = { dx12State->descriptorHeap.get() };
				a_cmdList->SetDescriptorHeaps(1u, heaps);

				const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = dx12State->descriptorHeap->GetGPUDescriptorHandleForHeapStart();
				const auto srvTable = CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, 0, dx12State->descriptorStride);
				const auto trainOptUavTable = CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, 6, dx12State->descriptorStride);
				const auto inferUavTable = CD3DX12_GPU_DESCRIPTOR_HANDLE(gpuBase, 14, dx12State->descriptorStride);

				// Pass 1: FP16 Wave-Cooperative Training Sample Gather + Forward + Backprop
				a_cmdList->SetComputeRootSignature(dx12State->rootSigTrainOpt.get());
				a_cmdList->SetPipelineState(dx12State->trainPSO.get());
				a_cmdList->SetComputeRootConstantBufferView(0u, cbGpuAddr);
				a_cmdList->SetComputeRootDescriptorTable(1u, srvTable);
				a_cmdList->SetComputeRootDescriptorTable(2u, trainOptUavTable);
				a_cmdList->Dispatch((a_cb.SampleCount + 63u) / 64u, 1u, 1u);

				// Barrier before Pass 2 (OptimizeAdam)
				const std::array<CD3DX12_RESOURCE_BARRIER, 3> gradBarriers = {
					CD3DX12_RESOURCE_BARRIER::UAV(dx12State->mlpGradInt.get()),
					CD3DX12_RESOURCE_BARRIER::UAV(dx12State->hashGradInt.get()),
					CD3DX12_RESOURCE_BARRIER::UAV(dx12State->trainStatsInt.get())
				};
				a_cmdList->ResourceBarrier(static_cast<UINT>(gradBarriers.size()), gradBarriers.data());

				TransitionBuffer(a_cmdList, dx12State->mlpWeights.get(), dx12State->stateMlpWeights, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionBuffer(a_cmdList, dx12State->mlpAdamMV.get(), dx12State->stateMlpAdamMV, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionBuffer(a_cmdList, dx12State->hashFeatures.get(), dx12State->stateHashFeatures, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionBuffer(a_cmdList, dx12State->hashAdamMV.get(), dx12State->stateHashAdamMV, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				TransitionBuffer(a_cmdList, dx12State->telemetryOut.get(), dx12State->stateTelemetryOut, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

				// Pass 2: In-Place GPU Adam Optimizer
				a_cmdList->SetPipelineState(dx12State->optimizePSO.get());
				a_cmdList->Dispatch((kTotalHashBuckets + 63u) / 64u, 1u, 1u);

				// Transition updated weights/hash to SRV for inference + copy telemetry to READBACK ring
				TransitionBuffer(a_cmdList, dx12State->mlpWeights.get(), dx12State->stateMlpWeights, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionBuffer(a_cmdList, dx12State->hashFeatures.get(), dx12State->stateHashFeatures, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				TransitionBuffer(a_cmdList, dx12State->telemetryOut.get(), dx12State->stateTelemetryOut, D3D12_RESOURCE_STATE_COPY_SOURCE);

				a_cmdList->CopyBufferRegion(dx12State->telemetryReadbackRing[rbSlot].get(), 0ull, dx12State->telemetryOut.get(), 0ull, sizeof(float4));

				// Pass 3: FP16 Wave-Cooperative Tiny-MLP Inference + Residual Error Heatmap
				dx12State->sharedPredictedRadiance.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				dx12State->sharedErrorHeatmap.Transition(a_cmdList, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

				a_cmdList->SetComputeRootSignature(dx12State->rootSigInfer.get());
				a_cmdList->SetPipelineState(dx12State->inferPSO.get());
				a_cmdList->SetComputeRootConstantBufferView(0u, cbGpuAddr);
				a_cmdList->SetComputeRootDescriptorTable(1u, srvTable);
				a_cmdList->SetComputeRootDescriptorTable(2u, inferUavTable);
				a_cmdList->Dispatch((outputWidth + 7u) / 8u, (outputHeight + 7u) / 8u, 1u);

				// Return all shared textures cleanly to COMMON before handing back to D3D11
				dx12State->sharedMainColor.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12State->sharedDepthR32F.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12State->sharedNormalRoughness.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12State->sharedAlbedo.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12State->sharedPredictedRadiance.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
				dx12State->sharedErrorHeatmap.Transition(a_cmdList, D3D12_RESOURCE_STATE_COMMON);
			},
			/*syncFromD3D11=*/true,
			/*syncBackToD3D11=*/true,
			/*useAsyncCompute=*/false);
		globals::profiler->EndPass();

		if (!ok) {
			ResetWeights();
			return false;
		}

		dx12State->telemetryReadbackFence[rbSlot] = bridge->SignalQueue();

		ctx11->CopyResource(texPredictedRadiance->resource.get(), dx12State->sharedPredictedRadiance.GetResource11());
		if (a_cb.EnableErrorHeatmap != 0u) {
			ctx11->CopyResource(texErrorHeatmap->resource.get(), dx12State->sharedErrorHeatmap.GetResource11());
		}
		return true;
	}

	void OnlineNRC::ExecuteFrame(const Config& a_config)
	{
		if (!a_config.enabled) {
			outputReady.store(false, std::memory_order_release);
			std::scoped_lock tLock(telemetryMutex);
			telemetry.activeTier = BackendTier::None;
			return;
		}

		if (!globals::state || !globals::game::renderer || !globals::deferred ||
			!globals::state->inWorld || globals::state->IsMainLoadingOrFlatMapOpen()) {
			return;
		}

		if (!initialized.load(std::memory_order_acquire)) {
			if (!Initialize()) {
				return;
			}
		}

		std::scoped_lock lock(stateMutex);

		const uint32_t frame = globals::state->frameCount;
		if (frame == lastExecutedFrame) {
			return;
		}
		lastExecutedFrame = frame;
		// A failed dispatch must not recycle an older viewport's prediction.
		outputReady.store(false, std::memory_order_release);

		if (!initialized.load(std::memory_order_acquire)) {
			return;
		}

		auto* renderer = globals::game::renderer;
		auto rts = renderer->GetRuntimeData().renderTargets;
		const auto mainRT = rts[globals::deferred->forwardRenderTargets[0]];
		const auto normalRoughnessRT = rts[NORMALROUGHNESS];
		const auto albedoRT = rts[ALBEDO];
		ID3D11ShaderResourceView* depthSrv = Util::GetCurrentSceneDepthSRV(false);

		if (!mainRT.texture || !mainRT.SRV || !normalRoughnessRT.texture || !normalRoughnessRT.SRV ||
			!albedoRT.texture || !albedoRT.SRV || !depthSrv) {
			return;
		}

		D3D11_TEXTURE2D_DESC mainDesc{};
		mainRT.texture->GetDesc(&mainDesc);
		if (mainDesc.Width == 0u || mainDesc.Height == 0u) {
			return;
		}

		const float2 texRes{ static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) };
		float2 dynRes = Util::ConvertToDynamic(texRes);
		dynRes.x = std::clamp(std::floor(dynRes.x), 1.0f, texRes.x);
		dynRes.y = std::clamp(std::floor(dynRes.y), 1.0f, texRes.y);
		const uint32_t activeW = static_cast<uint32_t>(dynRes.x);
		const uint32_t activeH = static_cast<uint32_t>(dynRes.y);

		const uint32_t targetOutW = a_config.fullResInference ? activeW : std::max(1u, (activeW + 1u) / 2u);
		const uint32_t targetOutH = a_config.fullResInference ? activeH : std::max(1u, (activeH + 1u) / 2u);
		if (!EnsureOutputTextures(targetOutW, targetOutH)) {
			return;
		}

		const uint32_t requestedSamples = std::clamp(a_config.trainingSamplesPerFrame, kMinTrainingSamples, kMaxTrainingSamples);
		const float aspect = dynRes.x / std::max(dynRes.y, 1.0f);
		const uint32_t gridX = std::max(1u, static_cast<uint32_t>(std::round(std::sqrt(static_cast<float>(requestedSamples) * aspect))));
		const uint32_t gridY = std::max(1u, (requestedSamples + gridX - 1u) / gridX);
		const uint32_t actualSamples = std::min(gridX * gridY, kMaxTrainingSamples);

		const auto& fb = globals::game::frameBufferCached;
		const auto& shared = globals::state->GetSharedData();
		const auto& ll = globals::features::linearLighting;
		const bool linearLightingActive = ll.IsLinearLightingActive();
		const bool acesCgActive = ll.IsACEScgActive();
		const bool isInterior = shared.InInterior != 0u;

		// Clamp far fade distance against HorizonFix far water skirt when present so horizon/fogged silhouettes stay strictly masked.
		float fadeEnd = kDistanceFadeEnd;
		if (globals::features::horizonFix.loaded) {
			const float farWaterDist = globals::features::horizonFix.GetCommonBufferData().farWaterDistance;
			if (std::isfinite(farWaterDist) && farWaterDist > 0.0f) {
				fadeEnd = std::min(fadeEnd, std::max(kDistanceFadeStart + 1.0f, farWaterDist * 0.95f));
			}
		}

		// Physical secondary diffuse bounce reflectance (average diffuse albedo / PI):
		// Interiors use enclosed bounce reflectance (~0.28/PI); exteriors use subtle (~0.20/PI) to avoid daylight haze.
		constexpr float kInvPi = 0.31830988618f;
		const float bounceReflectanceScale = (isInterior ? 0.28f : 0.20f) * kInvPi;

		float4 camData = shared.CameraData;
		if (!std::isfinite(camData.w) || camData.w <= 0.0f || !std::isfinite(camData.x) || camData.x <= 0.0f) {
			camData = float4{ 400000.0f, 15.0f, 399985.0f, 6000000.0f };
		}

		uint32_t flags = 0u;
		if (linearLightingActive) {
			flags |= kFlagLinearLighting;
		}
		if (acesCgActive) {
			flags |= kFlagACEScg;
		}
		if (isInterior) {
			flags |= kFlagInterior;
		}

		NRCParamsCB cb{};
		cb.CameraViewProjInverse = fb.GetCameraViewProjInverse();
		cb.CameraViewInverse = fb.GetCameraViewInverse();
		cb.CameraPosAdjust = fb.GetCameraPosAdjust();
		cb.CameraData = camData;
		cb.FrameDim = dynRes;
		cb.RcpFrameDim = float2{ 1.0f / dynRes.x, 1.0f / dynRes.y };
		cb.OutputDim = float2{ static_cast<float>(outputWidth), static_cast<float>(outputHeight) };
		cb.RcpOutputDim = float2{ 1.0f / static_cast<float>(outputWidth), 1.0f / static_cast<float>(outputHeight) };
		cb.SampleGridDim = DirectX::XMUINT2{ gridX, gridY };
		cb.SampleCount = actualSamples;
		cb.FrameIndex = frame;
		cb.LearningRate = std::clamp(a_config.learningRate, 1e-4f, 0.05f);
		cb.HashScale = std::clamp(a_config.hashScale, 0.25f, 4.0f);
		cb.RcpPreExposure = (linearLightingActive && std::isfinite(shared.RcpPreExposure) && shared.RcpPreExposure > 0.0f) ? shared.RcpPreExposure : 1.0f;
		cb.ReverseZ = IsReverseZActive() ? 1u : 0u;
		cb.EnableErrorHeatmap = a_config.generateErrorHeatmap ? 1u : 0u;
		cb.MultiBounceStrength = std::clamp(a_config.multiBounceStrength, 0.0f, kMaxMultiBounceStrength);
		cb.Flags = flags;
		cb.DistanceFadeStart = kDistanceFadeStart;
		cb.DistanceFadeEnd = fadeEnd;
		cb.BounceReflectanceScale = bounceReflectanceScale;
		cb.MaxInputLuminance = kMaxInputLuminance;

		ZoneScoped;
		if (globals::state->frameAnnotations) {
			globals::state->BeginPerfEvent("OnlineNRC");
		}

		BackendTier executedTier = BackendTier::None;
		if (a_config.preferDX12 && TryExecuteDX12Frame(cb, mainRT.texture, depthSrv, normalRoughnessRT.texture, albedoRT.texture)) {
			executedTier = BackendTier::DX12_SM66_FP16;
		} else if (ExecuteD3D11Frame(cb, mainRT.SRV, depthSrv, normalRoughnessRT.SRV, albedoRT.SRV)) {
			executedTier = BackendTier::DX11_SM50;
		}

		if (globals::state->frameAnnotations) {
			globals::state->EndPerfEvent();
		}

		outputReady.store(executedTier != BackendTier::None, std::memory_order_release);

		{
			std::scoped_lock tLock(telemetryMutex);
			telemetry.activeTier = executedTier;
			telemetry.dx12PipelineReady = dx12State && dx12State->pipelineReady;
			telemetry.trainingStep = trainingStep.load(std::memory_order_relaxed);
		}
	}

	ID3D11ShaderResourceView* OnlineNRC::GetPredictedRadianceSRV() const
	{
		if (!outputReady.load(std::memory_order_acquire) || !texPredictedRadiance) {
			return nullptr;
		}
		return texPredictedRadiance->srv.get();
	}

	ID3D11ShaderResourceView* OnlineNRC::GetErrorHeatmapSRV() const
	{
		if (!outputReady.load(std::memory_order_acquire) || !texErrorHeatmap) {
			return nullptr;
		}
		return texErrorHeatmap->srv.get();
	}

	Telemetry OnlineNRC::GetTelemetry() const
	{
		std::scoped_lock tLock(telemetryMutex);
		return telemetry;
	}
}  // namespace nrc
