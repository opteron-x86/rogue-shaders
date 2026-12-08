#include "NTCComputeDecoder.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <directx/d3dx12.h>
#include <format>

#include "DX12/DX12Bridge.h"
#include "DX12/DX12ShaderCache.h"
#include "DX12/DX12SharedResource.h"
#include "Globals.h"
#include "Utils/D3D.h"

namespace ntc
{
	namespace
	{
		constexpr uint32_t AlignUp(uint32_t a_value, uint32_t a_alignment)
		{
			return (a_value + (a_alignment - 1u)) & ~(a_alignment - 1u);
		}

		bool CreateImmutableGridTexture(
			ID3D11Device* a_device,
			uint32_t a_width,
			uint32_t a_height,
			const std::vector<uint8_t>& a_data,
			const char* a_debugName,
			winrt::com_ptr<ID3D11Texture2D>& a_outTex,
			winrt::com_ptr<ID3D11ShaderResourceView>& a_outSrv)
		{
			if (!a_device || a_width == 0u || a_height == 0u) {
				return false;
			}
			const size_t expectedBytes = static_cast<size_t>(a_width) * static_cast<size_t>(a_height) * 4u;
			if (a_data.size() < expectedBytes) {
				return false;
			}

			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = a_width;
			desc.Height = a_height;
			desc.MipLevels = 1u;
			desc.ArraySize = 1u;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc = { 1u, 0u };
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = a_data.data();
			initData.SysMemPitch = a_width * 4u;

			HRESULT hr = a_device->CreateTexture2D(&desc, &initData, a_outTex.put());
			if (FAILED(hr) || !a_outTex) {
				return false;
			}
			Util::SetResourceName(a_outTex.get(), "%s", a_debugName);

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = desc.Format;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Texture2D.MostDetailedMip = 0u;
			srvDesc.Texture2D.MipLevels = 1u;

			hr = a_device->CreateShaderResourceView(a_outTex.get(), &srvDesc, a_outSrv.put());
			if (FAILED(hr) || !a_outSrv) {
				a_outTex = nullptr;
				return false;
			}
			Util::SetResourceName(a_outSrv.get(), "%s SRV", a_debugName);
			return true;
		}

		bool CreateImmutableWeightBuffer(
			ID3D11Device* a_device,
			const std::array<uint32_t, kMlpWeightWordCount>& a_weights,
			winrt::com_ptr<ID3D11Buffer>& a_outBuf,
			winrt::com_ptr<ID3D11ShaderResourceView>& a_outSrv)
		{
			D3D11_BUFFER_DESC desc{};
			desc.ByteWidth = kMlpWeightByteSize;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			desc.StructureByteStride = sizeof(uint32_t);

			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = a_weights.data();

			HRESULT hr = a_device->CreateBuffer(&desc, &initData, a_outBuf.put());
			if (FAILED(hr) || !a_outBuf) {
				return false;
			}
			Util::SetResourceName(a_outBuf.get(), "NTC::WeightBuffer");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
			srvDesc.BufferEx.FirstElement = 0u;
			srvDesc.BufferEx.NumElements = kMlpWeightWordCount;

			hr = a_device->CreateShaderResourceView(a_outBuf.get(), &srvDesc, a_outSrv.put());
			if (FAILED(hr) || !a_outSrv) {
				a_outBuf = nullptr;
				return false;
			}
			Util::SetResourceName(a_outSrv.get(), "NTC::WeightBuffer SRV");
			return true;
		}

		bool CreateDX12DefaultTexture2D(
			ID3D12Device* a_device,
			uint32_t a_width,
			uint32_t a_height,
			const wchar_t* a_name,
			winrt::com_ptr<ID3D12Resource>& a_outRes)
		{
			const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
			const CD3DX12_RESOURCE_DESC texDesc = CD3DX12_RESOURCE_DESC::Tex2D(
				DXGI_FORMAT_R8G8B8A8_UNORM,
				a_width,
				a_height,
				1u,
				1u);
			HRESULT hr = a_device->CreateCommittedResource(
				&defaultHeap,
				D3D12_HEAP_FLAG_NONE,
				&texDesc,
				D3D12_RESOURCE_STATE_COPY_DEST,
				nullptr,
				IID_PPV_ARGS(a_outRes.put()));
			if (FAILED(hr) || !a_outRes) {
				return false;
			}
			a_outRes->SetName(a_name);
			return true;
		}

		bool CreateDX12UploadBuffer(
			ID3D12Device* a_device,
			uint64_t a_byteSize,
			const wchar_t* a_name,
			winrt::com_ptr<ID3D12Resource>& a_outRes)
		{
			const CD3DX12_HEAP_PROPERTIES uploadHeap(D3D12_HEAP_TYPE_UPLOAD);
			const CD3DX12_RESOURCE_DESC bufDesc = CD3DX12_RESOURCE_DESC::Buffer(a_byteSize);
			HRESULT hr = a_device->CreateCommittedResource(
				&uploadHeap,
				D3D12_HEAP_FLAG_NONE,
				&bufDesc,
				D3D12_RESOURCE_STATE_GENERIC_READ,
				nullptr,
				IID_PPV_ARGS(a_outRes.put()));
			if (FAILED(hr) || !a_outRes) {
				return false;
			}
			a_outRes->SetName(a_name);
			return true;
		}
	}  // namespace

	struct NTCComputeDecoder::DX12DecoderState
	{
		static constexpr uint32_t kDescriptorCount = 9u;  // 5 SRVs (t0..t4) + 4 UAVs (u0..u3)

		winrt::com_ptr<ID3D12RootSignature> rootSignature;
		winrt::com_ptr<ID3D12PipelineState> decodePSO;
		winrt::com_ptr<ID3D12DescriptorHeap> descriptorHeap;
		UINT descriptorStride = 0u;
		bool pipelineAttempted = false;
		bool pipelineReady = false;

		void Reset(bool a_waitForGpu)
		{
			if (a_waitForGpu && !globals::game::quitGame.load(std::memory_order_relaxed)) {
				if (auto* bridge = DX12Bridge::GetSingleton(); bridge && bridge->IsReady()) {
					const uint64_t val = bridge->SignalQueue();
					if (val > 0u) {
						bridge->WaitForFenceOnCPU(val, 2000u);
					}
				}
			}
			descriptorHeap = nullptr;
			decodePSO = nullptr;
			rootSignature = nullptr;
			descriptorStride = 0u;
			pipelineAttempted = false;
			pipelineReady = false;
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

			// Root signature matching DX12/DecodeRNTC_SM66.cs.hlsl:
			// b0 (root CBV), t0..t4 (5 SRVs), u0..u3 (4 UAVs), s0 (linear wrap), s1 (linear clamp).
			CD3DX12_DESCRIPTOR_RANGE1 srvRange(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE);
			CD3DX12_DESCRIPTOR_RANGE1 uavRange(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4u, 0u, 0u, D3D12_DESCRIPTOR_RANGE_FLAG_DATA_VOLATILE);

			std::array<CD3DX12_ROOT_PARAMETER1, 3> params{};
			params[0].InitAsConstantBufferView(0u, 0u, D3D12_ROOT_DESCRIPTOR_FLAG_DATA_STATIC_WHILE_SET_AT_EXECUTE, D3D12_SHADER_VISIBILITY_ALL);
			params[1].InitAsDescriptorTable(1u, &srvRange, D3D12_SHADER_VISIBILITY_ALL);
			params[2].InitAsDescriptorTable(1u, &uavRange, D3D12_SHADER_VISIBILITY_ALL);

			std::array<CD3DX12_STATIC_SAMPLER_DESC, 2> samplers{};
			samplers[0].Init(0u, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_WRAP);
			samplers[1].Init(1u, D3D12_FILTER_MIN_MAG_MIP_LINEAR, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP, D3D12_TEXTURE_ADDRESS_MODE_CLAMP);

			CD3DX12_VERSIONED_ROOT_SIGNATURE_DESC rootDesc{};
			rootDesc.Init_1_1(
				static_cast<UINT>(params.size()),
				params.data(),
				static_cast<UINT>(samplers.size()),
				samplers.data(),
				D3D12_ROOT_SIGNATURE_FLAG_NONE);

			winrt::com_ptr<ID3DBlob> serialized;
			winrt::com_ptr<ID3DBlob> errors;
			HRESULT hr = D3DX12SerializeVersionedRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1_1, serialized.put(), errors.put());
			if (FAILED(hr) || !serialized) {
				logger::warn("[NTC] Failed to serialize DX12 decode root signature (HRESULT: 0x{:08X}); using D3D11 SM 5.0", static_cast<uint32_t>(hr));
				return false;
			}

			hr = a_device->CreateRootSignature(0u, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(rootSignature.put()));
			if (FAILED(hr) || !rootSignature) {
				logger::warn("[NTC] CreateRootSignature failed (HRESULT: 0x{:08X}); using D3D11 SM 5.0", static_cast<uint32_t>(hr));
				return false;
			}
			rootSignature->SetName(L"NTC::DX12DecodeRootSignature");

			auto* shaderCache = DX12ShaderCache::GetSingleton();
			const DX12ShaderBlob dxilBlob = shaderCache->CompileFromFile(
				L"Data\\Shaders\\NeuralTextureCompression\\DX12\\DecodeRNTC_SM66.cs.hlsl",
				"main",
				"cs_6_6",
				{});
			if (!dxilBlob.IsValid()) {
				logger::info("[NTC] DX12 SM 6.6 decoder shader unavailable (dxcompiler.dll absent or compile failed); using D3D11 SM 5.0 decoder");
				rootSignature = nullptr;
				return false;
			}

			decodePSO = shaderCache->CreateComputePipelineState(rootSignature.get(), dxilBlob, L"NTC::DX12DecodeSM66PSO", a_device);
			if (!decodePSO) {
				rootSignature = nullptr;
				return false;
			}

			D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
			heapDesc.NumDescriptors = kDescriptorCount;
			heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			hr = a_device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(descriptorHeap.put()));
			if (FAILED(hr) || !descriptorHeap) {
				decodePSO = nullptr;
				rootSignature = nullptr;
				return false;
			}
			descriptorHeap->SetName(L"NTC::DX12DecodeDescriptorHeap");
			descriptorStride = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

			pipelineReady = true;
			logger::info("[NTC] DX12 SM 6.6 half-precision RNTC decoder ready (cache={})", dxilBlob.fromDiskCache ? "disk" : "compiled");
			return true;
		}
	};

	NTCComputeDecoder::NTCComputeDecoder() = default;

	NTCComputeDecoder::~NTCComputeDecoder()
	{
		Shutdown();
	}

	bool NTCComputeDecoder::Initialize()
	{
		std::scoped_lock lock(decodeMutex);

		auto* device = globals::d3d::device;
		if (!device) {
			return false;
		}

		if (d3d11Ready && decodeCS && decodeCB && linearWrapSampler && linearClampSampler) {
			return true;
		}

		try {
			if (!decodeCB) {
				decodeCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<DecodeCB>(), "NTC::DecodeParamsCB");
			}

			if (!linearWrapSampler) {
				D3D11_SAMPLER_DESC samplerDesc{};
				samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
				samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
				samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
				samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
				samplerDesc.MaxAnisotropy = 1u;
				samplerDesc.MinLOD = 0.0f;
				samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
				DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearWrapSampler.put()));
				Util::SetResourceName(linearWrapSampler.get(), "NTC::LinearWrapSampler");

				samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
				samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
				samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
				DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
				Util::SetResourceName(linearClampSampler.get(), "NTC::LinearClampSampler");
			}

			if (!decodeCS && !d3d11CompileAttempted) {
				d3d11CompileAttempted = true;
				if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(
						Util::CompileShader(L"Data\\Shaders\\NeuralTextureCompression\\DecodeRNTC.cs.hlsl", {}, "cs_5_0"))) {
					decodeCS.attach(raw);
					Util::SetResourceName(decodeCS.get(), "NTC::DecodeRNTC_SM50_CS");
				} else {
					logger::error("[NTC] Failed to compile DecodeRNTC.cs.hlsl (cs_5_0)");
				}
			}

			d3d11Ready = (decodeCS != nullptr && decodeCB != nullptr && linearWrapSampler != nullptr && linearClampSampler != nullptr);
			return d3d11Ready;
		} catch (...) {
			logger::error("[NTC] Exception while initializing NTCComputeDecoder D3D11 resources");
			d3d11Ready = false;
			return false;
		}
	}

	void NTCComputeDecoder::Shutdown()
	{
		std::scoped_lock lock(decodeMutex);
		if (dx12State) {
			dx12State->Reset(true);
			dx12State.reset();
		}
		decodeCS = nullptr;
		linearWrapSampler = nullptr;
		linearClampSampler = nullptr;
		decodeCB = nullptr;
		d3d11Ready = false;
		d3d11CompileAttempted = false;
	}

	void NTCComputeDecoder::ClearShaderCache()
	{
		std::scoped_lock lock(decodeMutex);
		decodeCS = nullptr;
		d3d11Ready = false;
		d3d11CompileAttempted = false;
		if (dx12State) {
			dx12State->Reset(true);
			dx12State.reset();
		}
	}

	bool NTCComputeDecoder::IsDX12PipelineReady() const
	{
		std::scoped_lock lock(decodeMutex);
		return dx12State && dx12State->pipelineReady;
	}

	uint32_t NTCComputeDecoder::PackMapDescriptor(const MapDescriptor& a_desc)
	{
		return static_cast<uint32_t>(a_desc.semantic) |
		       (static_cast<uint32_t>(a_desc.channelOffset) << 8u) |
		       (static_cast<uint32_t>(a_desc.channelCount) << 16u) |
		       (static_cast<uint32_t>(a_desc.flags) << 24u);
	}

	NTCComputeDecoder::DecodeCB NTCComputeDecoder::BuildDecodeCB(const RntcHeader& a_header)
	{
		DecodeCB cb{};
		cb.OutputWidth = a_header.width;
		cb.OutputHeight = a_header.height;
		cb.OutChannels = a_header.outChannels;
		cb.MapCount = a_header.mapCount;
		cb.LeakyReluSlope = a_header.leakyReluSlope;
		cb.FineScale = a_header.fineScale;
		cb.FineBias = a_header.fineBias;
		cb.CoarseScale = a_header.coarseScale;
		cb.CoarseBias = a_header.coarseBias;
		cb.AddressClamp = (a_header.flags & ArchiveFlag_ClampAddress) ? 1u : 0u;
		cb.Map0Packed = PackMapDescriptor(a_header.maps[0]);
		cb.Map1Packed = PackMapDescriptor(a_header.maps[1]);
		cb.Map2Packed = PackMapDescriptor(a_header.maps[2]);
		cb.Map3Packed = PackMapDescriptor(a_header.maps[3]);
		cb.InvOutputDimX = 1.0f / static_cast<float>(std::max(1u, a_header.width));
		cb.InvOutputDimY = 1.0f / static_cast<float>(std::max(1u, a_header.height));
		for (uint32_t i = 0u; i < kMaxMaps; ++i) {
			cb.MapDefaultXY[i] = a_header.maps[i].defaultValue[0];
			cb.MapDefaultZW[i] = a_header.maps[i].defaultValue[1];
		}
		return cb;
	}

	bool NTCComputeDecoder::CreateOutputMapTexture(
		const MapDescriptor& a_desc,
		uint32_t a_width,
		uint32_t a_height,
		const std::string& a_debugName,
		bool a_createUav,
		DecodedMap& a_outMap,
		bool& a_outHasMips)
	{
		const bool isSrgb = (a_desc.flags & MapFlag_SRGB) != 0u;
		const bool wantMips = (a_desc.flags & MapFlag_GenerateMips) != 0u && a_width >= 2u && a_height >= 2u;
		const DXGI_FORMAT srvFormat = isSrgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
		const DXGI_FORMAT texFormat = (isSrgb && a_createUav) ? DXGI_FORMAT_R8G8B8A8_TYPELESS : srvFormat;
		const uint32_t fullMips = wantMips ? Util::MipChainLength(a_width, a_height, 16u) : 1u;

		auto tryCreate = [&](uint32_t a_mips, bool a_autogen) -> bool {
			try {
				D3D11_TEXTURE2D_DESC texDesc{};
				texDesc.Width = a_width;
				texDesc.Height = a_height;
				texDesc.MipLevels = a_mips;
				texDesc.ArraySize = 1u;
				texDesc.Format = texFormat;
				texDesc.SampleDesc = { 1u, 0u };
				texDesc.Usage = D3D11_USAGE_DEFAULT;
				texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				if (a_createUav) {
					texDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
				}
				if (a_autogen) {
					texDesc.BindFlags |= D3D11_BIND_RENDER_TARGET;
					texDesc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
				}

				auto tex = eastl::make_unique<Texture2D>(texDesc, a_debugName.c_str());

				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = srvFormat;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				srvDesc.Texture2D.MostDetailedMip = 0u;
				srvDesc.Texture2D.MipLevels = a_mips;
				tex->CreateSRV(srvDesc);

				if (a_createUav) {
					D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
					uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
					uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
					uavDesc.Texture2D.MipSlice = 0u;
					tex->CreateUAV(uavDesc);
				}

				a_outMap.semantic = static_cast<MapSemantic>(a_desc.semantic);
				a_outMap.width = a_width;
				a_outMap.height = a_height;
				a_outMap.mipLevels = a_mips;
				a_outMap.format = srvFormat;
				a_outMap.vramBytes = Util::ResourceBytes(tex->resource.get());
				a_outMap.bsTexture.texture = tex->resource.get();
				a_outMap.bsTexture.UAV = nullptr;
				a_outMap.bsTexture.resourceView = tex->srv.get();
				a_outMap.bsTexture.height = static_cast<uint16_t>(std::min<uint32_t>(a_height, 65535u));
				a_outMap.bsTexture.width = static_cast<uint16_t>(std::min<uint32_t>(a_width, 65535u));
				a_outMap.bsTexture.mips = static_cast<uint8_t>(std::min<uint32_t>(a_mips, 255u));
				a_outMap.bsTexture.format = static_cast<uint8_t>(srvFormat);
				a_outMap.bsTexture.unk1E = 0u;
				a_outMap.bsTexture.refCount = 1u;
				a_outMap.bsTexture.pad24 = 0u;
				a_outMap.texture = std::move(tex);
				a_outHasMips = a_autogen;
				return true;
			} catch (...) {
				return false;
			}
		};

		if (wantMips && tryCreate(fullMips, true)) {
			return true;
		}
		return tryCreate(1u, false);
	}

	bool NTCComputeDecoder::DecodeArchive(
		const RntcArchive& a_archive,
		const std::string& a_key,
		bool a_preferDX12,
		std::shared_ptr<DecodedMaterialSet>& a_outSet,
		std::string* a_outError)
	{
		std::string headerErr;
		if (!ValidateHeader(a_archive.header, &headerErr)) {
			if (a_outError) {
				*a_outError = headerErr;
			}
			return false;
		}

		if (!Initialize()) {
			if (a_outError) {
				*a_outError = "NTC D3D11 compute decoder not initialized (shader compilation failed or D3D11 device unavailable)";
			}
			return false;
		}

		std::scoped_lock lock(decodeMutex);

		if (a_preferDX12 && TryDecodeDX12(a_archive, a_key, a_outSet)) {
			return true;
		}

		return DecodeD3D11(a_archive, a_key, a_outSet, a_outError);
	}

	bool NTCComputeDecoder::DecodeD3D11(
		const RntcArchive& a_archive,
		const std::string& a_key,
		std::shared_ptr<DecodedMaterialSet>& a_outSet,
		std::string* a_outError)
	{
		auto* device = globals::d3d::device;
		auto* context = globals::d3d::context;
		if (!device || !context || !decodeCS || !decodeCB) {
			if (a_outError) {
				*a_outError = "D3D11 device/context or DecodeRNTC compute shader unavailable";
			}
			return false;
		}

		const auto t0 = std::chrono::steady_clock::now();
		const auto& hdr = a_archive.header;

		winrt::com_ptr<ID3D11Texture2D> fineTex0, fineTex1, coarseTex0, coarseTex1;
		winrt::com_ptr<ID3D11ShaderResourceView> fineSrv0, fineSrv1, coarseSrv0, coarseSrv1;
		winrt::com_ptr<ID3D11Buffer> weightBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> weightSrv;

		if (!CreateImmutableGridTexture(device, hdr.fineWidth, hdr.fineHeight, a_archive.fineGrid0, "NTC::FineGrid0", fineTex0, fineSrv0) ||
			!CreateImmutableGridTexture(device, hdr.fineWidth, hdr.fineHeight, a_archive.fineGrid1, "NTC::FineGrid1", fineTex1, fineSrv1) ||
			!CreateImmutableGridTexture(device, hdr.coarseWidth, hdr.coarseHeight, a_archive.coarseGrid0, "NTC::CoarseGrid0", coarseTex0, coarseSrv0) ||
			!CreateImmutableGridTexture(device, hdr.coarseWidth, hdr.coarseHeight, a_archive.coarseGrid1, "NTC::CoarseGrid1", coarseTex1, coarseSrv1) ||
			!CreateImmutableWeightBuffer(device, a_archive.packedWeights, weightBuf, weightSrv)) {
			if (a_outError) {
				*a_outError = "Failed to upload RNTC latent grids or MLP weight buffer to D3D11";
			}
			return false;
		}

		auto decoded = std::make_shared<DecodedMaterialSet>();
		decoded->key = a_key;
		decoded->backendUsed = "RNTC GPU (DX11 SM 5.0)";
		decoded->width = hdr.width;
		decoded->height = hdr.height;
		decoded->archiveBytes = a_archive.GetArchiveByteSize();
		decoded->equivalentBc7Bytes = EstimateEquivalentBC7Bytes(hdr);
		decoded->uncompressedBytes = EstimateUncompressedBytes(hdr);
		decoded->mapCount = hdr.mapCount;

		std::array<bool, kMaxMaps> mapHasMips{};
		std::array<ID3D11UnorderedAccessView*, kMaxMaps> uavs{};
		for (uint32_t m = 0u; m < hdr.mapCount; ++m) {
			const std::string debugName = std::format("NTC::{}::{}", a_key, MapSemanticName(static_cast<MapSemantic>(hdr.maps[m].semantic)));
			if (!CreateOutputMapTexture(hdr.maps[m], hdr.width, hdr.height, debugName, true, decoded->maps[m], mapHasMips[m])) {
				if (a_outError) {
					*a_outError = std::format("Failed to allocate D3D11 output texture for map {}", m);
				}
				return false;
			}
			uavs[m] = decoded->maps[m].texture->uav.get();
			decoded->totalVramBytes += decoded->maps[m].vramBytes;
		}

		const DecodeCB cbData = BuildDecodeCB(hdr);
		decodeCB->Update(cbData);

		// Save current CS pipeline state so we can dispatch safely from any render/UI hook.
		ID3D11ComputeShader* oldCS = nullptr;
		ID3D11ClassInstance* oldInstances[8]{};
		UINT oldNumInstances = 8u;
		ID3D11Buffer* oldCBs[1]{};
		ID3D11ShaderResourceView* oldSRVs[5]{};
		ID3D11SamplerState* oldSamplers[1]{};
		ID3D11UnorderedAccessView* oldUAVs[kMaxMaps]{};

		context->CSGetShader(&oldCS, oldInstances, &oldNumInstances);
		context->CSGetConstantBuffers(0u, 1u, oldCBs);
		context->CSGetShaderResources(0u, 5u, oldSRVs);
		context->CSGetSamplers(0u, 1u, oldSamplers);
		context->CSGetUnorderedAccessViews(0u, kMaxMaps, oldUAVs);

		ID3D11Buffer* cbPtr = decodeCB->CB();
		ID3D11ShaderResourceView* srvs[5] = {
			fineSrv0.get(),
			fineSrv1.get(),
			coarseSrv0.get(),
			coarseSrv1.get(),
			weightSrv.get()
		};
		ID3D11SamplerState* samplerPtr = (hdr.flags & ArchiveFlag_ClampAddress) ? linearClampSampler.get() : linearWrapSampler.get();

		context->CSSetShader(decodeCS.get(), nullptr, 0u);
		context->CSSetConstantBuffers(0u, 1u, &cbPtr);
		context->CSSetShaderResources(0u, 5u, srvs);
		context->CSSetSamplers(0u, 1u, &samplerPtr);
		context->CSSetUnorderedAccessViews(0u, kMaxMaps, uavs.data(), nullptr);

		const uint32_t groupsX = (hdr.width + 7u) / 8u;
		const uint32_t groupsY = (hdr.height + 7u) / 8u;
		context->Dispatch(groupsX, groupsY, 1u);

		// Unbind our UAVs before GenerateMips and restore prior CS state cleanly.
		ID3D11UnorderedAccessView* nullUAVs[kMaxMaps]{};
		context->CSSetUnorderedAccessViews(0u, kMaxMaps, nullUAVs, nullptr);

		context->CSSetShader(oldCS, oldInstances, oldNumInstances);
		context->CSSetConstantBuffers(0u, 1u, oldCBs);
		context->CSSetShaderResources(0u, 5u, oldSRVs);
		context->CSSetSamplers(0u, 1u, oldSamplers);
		context->CSSetUnorderedAccessViews(0u, kMaxMaps, oldUAVs, nullptr);

		if (oldCS) {
			oldCS->Release();
		}
		for (UINT i = 0u; i < oldNumInstances && i < 8u; ++i) {
			if (oldInstances[i]) {
				oldInstances[i]->Release();
			}
		}
		for (auto* p : oldCBs) {
			if (p) {
				p->Release();
			}
		}
		for (auto* p : oldSRVs) {
			if (p) {
				p->Release();
			}
		}
		for (auto* p : oldSamplers) {
			if (p) {
				p->Release();
			}
		}
		for (auto* p : oldUAVs) {
			if (p) {
				p->Release();
			}
		}

		// Generate full mip chains on resident textures and drop transient decode UAVs.
		for (uint32_t m = 0u; m < hdr.mapCount; ++m) {
			decoded->maps[m].texture->uav = nullptr;
			if (mapHasMips[m] && decoded->maps[m].texture->srv) {
				context->GenerateMips(decoded->maps[m].texture->srv.get());
			}
		}

		const auto t1 = std::chrono::steady_clock::now();
		decoded->decodeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
		a_outSet = std::move(decoded);
		return true;
	}

	bool NTCComputeDecoder::TryDecodeDX12(
		const RntcArchive& a_archive,
		const std::string& a_key,
		std::shared_ptr<DecodedMaterialSet>& a_outSet)
	{
		auto* bridge = DX12Bridge::GetSingleton();
		auto* shaderCache = DX12ShaderCache::GetSingleton();
		auto* d3d11Context = globals::d3d::context;
		if (!bridge || !bridge->IsReady() || !d3d11Context) {
			return false;
		}

		const auto& caps = bridge->GetCapabilities();
		if (!caps.sm66 || !shaderCache || !shaderCache->HasDXC()) {
			return false;
		}

		auto* device12 = bridge->GetDevice();
		if (!device12) {
			return false;
		}

		if (!dx12State) {
			dx12State = std::make_unique<DX12DecoderState>();
		}
		if (!dx12State->EnsurePipeline(device12)) {
			return false;
		}

		const auto t0 = std::chrono::steady_clock::now();
		const auto& hdr = a_archive.header;

		// Create temporary DX12 DEFAULT textures for the 4 latent planes and weight StructuredBuffer.
		std::array<winrt::com_ptr<ID3D12Resource>, 4> gridTextures{};
		if (!CreateDX12DefaultTexture2D(device12, hdr.fineWidth, hdr.fineHeight, L"NTC::DX12FineGrid0", gridTextures[0]) ||
			!CreateDX12DefaultTexture2D(device12, hdr.fineWidth, hdr.fineHeight, L"NTC::DX12FineGrid1", gridTextures[1]) ||
			!CreateDX12DefaultTexture2D(device12, hdr.coarseWidth, hdr.coarseHeight, L"NTC::DX12CoarseGrid0", gridTextures[2]) ||
			!CreateDX12DefaultTexture2D(device12, hdr.coarseWidth, hdr.coarseHeight, L"NTC::DX12CoarseGrid1", gridTextures[3])) {
			return false;
		}

		winrt::com_ptr<ID3D12Resource> weightDefaultBuf;
		{
			const CD3DX12_HEAP_PROPERTIES defaultHeap(D3D12_HEAP_TYPE_DEFAULT);
			const CD3DX12_RESOURCE_DESC wDesc = CD3DX12_RESOURCE_DESC::Buffer(kMlpWeightByteSize);
			if (FAILED(device12->CreateCommittedResource(
					&defaultHeap, D3D12_HEAP_FLAG_NONE, &wDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(weightDefaultBuf.put()))) ||
				!weightDefaultBuf) {
				return false;
			}
			weightDefaultBuf->SetName(L"NTC::DX12WeightBuffer");
		}

		// Compute upload footprints for all 4 latent textures + weights + 256B CB in one single UPLOAD buffer.
		std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 4> footprints{};
		std::array<UINT, 4> numRows{};
		std::array<UINT64, 4> rowSizes{};
		std::array<UINT64, 4> totalBytes{};
		uint64_t uploadOffset = 0ull;

		const uint64_t cbOffset = 0ull;
		uploadOffset = AlignUp(sizeof(DecodeCB), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT);
		const uint64_t weightUploadOffset = uploadOffset;
		uploadOffset += AlignUp(kMlpWeightByteSize, 256u);

		for (uint32_t i = 0u; i < 4u; ++i) {
			uploadOffset = (uploadOffset + (D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1ull)) & ~uint64_t{ D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1ull };
			const D3D12_RESOURCE_DESC desc = gridTextures[i]->GetDesc();
			device12->GetCopyableFootprints(&desc, 0u, 1u, uploadOffset, &footprints[i], &numRows[i], &rowSizes[i], &totalBytes[i]);
			uploadOffset += totalBytes[i];
		}

		winrt::com_ptr<ID3D12Resource> stagingUpload;
		if (!CreateDX12UploadBuffer(device12, uploadOffset, L"NTC::DX12DecodeUploadStaging", stagingUpload)) {
			return false;
		}

		{
			uint8_t* mapped = nullptr;
			const D3D12_RANGE readRange{ 0u, 0u };
			if (FAILED(stagingUpload->Map(0u, &readRange, reinterpret_cast<void**>(&mapped))) || !mapped) {
				return false;
			}

			const DecodeCB cbData = BuildDecodeCB(hdr);
			std::memcpy(mapped + cbOffset, &cbData, sizeof(cbData));
			std::memcpy(mapped + weightUploadOffset, a_archive.packedWeights.data(), kMlpWeightByteSize);

			const std::array<const std::vector<uint8_t>*, 4> srcGrids = {
				&a_archive.fineGrid0,
				&a_archive.fineGrid1,
				&a_archive.coarseGrid0,
				&a_archive.coarseGrid1
			};

			for (uint32_t i = 0u; i < 4u; ++i) {
				const auto& fp = footprints[i];
				const uint32_t srcRowBytes = static_cast<uint32_t>(rowSizes[i]);
				const uint8_t* srcPtr = srcGrids[i]->data();
				uint8_t* dstPtr = mapped + fp.Offset;
				for (UINT row = 0u; row < numRows[i]; ++row) {
					std::memcpy(dstPtr + static_cast<size_t>(row) * fp.Footprint.RowPitch, srcPtr + static_cast<size_t>(row) * srcRowBytes, srcRowBytes);
				}
			}

			stagingUpload->Unmap(0u, nullptr);
		}

		// Create temporary DX12SharedTexture outputs (mip-0 R8G8B8A8_UNORM) for zero-copy DX12->DX11 interop.
		std::array<DX12SharedTexture, kMaxMaps> sharedOutputs{};
		for (uint32_t m = 0u; m < hdr.mapCount; ++m) {
			D3D11_TEXTURE2D_DESC outDesc{};
			outDesc.Width = hdr.width;
			outDesc.Height = hdr.height;
			outDesc.MipLevels = 1u;
			outDesc.ArraySize = 1u;
			outDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			outDesc.SampleDesc = { 1u, 0u };
			outDesc.Usage = D3D11_USAGE_DEFAULT;
			outDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			const std::string name = std::format("NTC::DX12SharedOut[{}]", m);
			if (!sharedOutputs[m].Create(outDesc, name)) {
				return false;
			}
		}

		// Populate shader-visible descriptor heap (slots 0..3: grids, slot 4: weights, slots 5..8: outputs).
		const D3D12_CPU_DESCRIPTOR_HANDLE cpuBase = dx12State->descriptorHeap->GetCPUDescriptorHandleForHeapStart();
		const UINT stride = dx12State->descriptorStride;
		auto cpuHandle = [&](uint32_t a_slot) -> D3D12_CPU_DESCRIPTOR_HANDLE {
			return { cpuBase.ptr + static_cast<SIZE_T>(a_slot) * stride };
		};

		for (uint32_t i = 0u; i < 4u; ++i) {
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Texture2D.MipLevels = 1u;
			device12->CreateShaderResourceView(gridTextures[i].get(), &srvDesc, cpuHandle(i));
		}

		{
			D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			srvDesc.Buffer.FirstElement = 0u;
			srvDesc.Buffer.NumElements = kMlpWeightWordCount;
			srvDesc.Buffer.StructureByteStride = sizeof(uint32_t);
			device12->CreateShaderResourceView(weightDefaultBuf.get(), &srvDesc, cpuHandle(4u));
		}

		for (uint32_t m = 0u; m < kMaxMaps; ++m) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0u;
			ID3D12Resource* res12 = (m < hdr.mapCount) ? sharedOutputs[m].GetResource12() : nullptr;
			device12->CreateUnorderedAccessView(res12, nullptr, &uavDesc, cpuHandle(5u + m));
		}

		const D3D12_GPU_VIRTUAL_ADDRESS cbGpuAddr = stagingUpload->GetGPUVirtualAddress() + cbOffset;
		const D3D12_GPU_DESCRIPTOR_HANDLE gpuBase = dx12State->descriptorHeap->GetGPUDescriptorHandleForHeapStart();
		const D3D12_GPU_DESCRIPTOR_HANDLE gpuSrvTable{ gpuBase.ptr };
		const D3D12_GPU_DESCRIPTOR_HANDLE gpuUavTable{ gpuBase.ptr + static_cast<UINT64>(5u) * stride };

		const bool submitted = bridge->ExecuteComputePass(
			[&](ID3D12GraphicsCommandList4* a_cmd) {
				// Copy latent grids and weights from upload staging into DEFAULT resources.
				for (uint32_t i = 0u; i < 4u; ++i) {
					CD3DX12_TEXTURE_COPY_LOCATION dstLoc(gridTextures[i].get(), 0u);
					CD3DX12_TEXTURE_COPY_LOCATION srcLoc(stagingUpload.get(), footprints[i]);
					a_cmd->CopyTextureRegion(&dstLoc, 0u, 0u, 0u, &srcLoc, nullptr);
				}
				a_cmd->CopyBufferRegion(weightDefaultBuf.get(), 0u, stagingUpload.get(), weightUploadOffset, kMlpWeightByteSize);

				std::array<D3D12_RESOURCE_BARRIER, 5> preBarriers{};
				for (uint32_t i = 0u; i < 4u; ++i) {
					preBarriers[i] = CD3DX12_RESOURCE_BARRIER::Transition(
						gridTextures[i].get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				}
				preBarriers[4] = CD3DX12_RESOURCE_BARRIER::Transition(
					weightDefaultBuf.get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_cmd->ResourceBarrier(static_cast<UINT>(preBarriers.size()), preBarriers.data());

				for (uint32_t m = 0u; m < hdr.mapCount; ++m) {
					sharedOutputs[m].Transition(a_cmd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				}

				ID3D12DescriptorHeap* heaps[1] = { dx12State->descriptorHeap.get() };
				a_cmd->SetDescriptorHeaps(1u, heaps);
				a_cmd->SetComputeRootSignature(dx12State->rootSignature.get());
				a_cmd->SetPipelineState(dx12State->decodePSO.get());
				a_cmd->SetComputeRootConstantBufferView(0u, cbGpuAddr);
				a_cmd->SetComputeRootDescriptorTable(1u, gpuSrvTable);
				a_cmd->SetComputeRootDescriptorTable(2u, gpuUavTable);

				a_cmd->Dispatch((hdr.width + 7u) / 8u, (hdr.height + 7u) / 8u, 1u);

				for (uint32_t m = 0u; m < hdr.mapCount; ++m) {
					sharedOutputs[m].Transition(a_cmd, D3D12_RESOURCE_STATE_COMMON);
				}
			},
			/*syncFromD3D11=*/false,
			/*syncBackToD3D11=*/true,
			/*useAsyncCompute=*/false);

		if (!submitted) {
			return false;
		}

		// Wait for DX12 completion before destroying transient upload/default resources and shared scratch outputs.
		const uint64_t fenceVal = bridge->SignalQueue();
		if (fenceVal > 0u && !bridge->WaitForFenceOnCPU(fenceVal, 2000u)) {
			return false;
		}

		// Allocate final resident D3D11 Texture2D maps (supporting sRGB views and full mip chains),
		// copy mip 0 from DX12SharedTexture on GPU, and generate mips.
		auto decoded = std::make_shared<DecodedMaterialSet>();
		decoded->key = a_key;
		decoded->backendUsed = "RNTC GPU (DX12 SM 6.6)";
		decoded->width = hdr.width;
		decoded->height = hdr.height;
		decoded->archiveBytes = a_archive.GetArchiveByteSize();
		decoded->equivalentBc7Bytes = EstimateEquivalentBC7Bytes(hdr);
		decoded->uncompressedBytes = EstimateUncompressedBytes(hdr);
		decoded->mapCount = hdr.mapCount;

		for (uint32_t m = 0u; m < hdr.mapCount; ++m) {
			bool hasMips = false;
			const std::string debugName = std::format("NTC::{}::{}", a_key, MapSemanticName(static_cast<MapSemantic>(hdr.maps[m].semantic)));
			if (!CreateOutputMapTexture(hdr.maps[m], hdr.width, hdr.height, debugName, false, decoded->maps[m], hasMips)) {
				return false;
			}
			d3d11Context->CopySubresourceRegion(
				decoded->maps[m].texture->resource.get(),
				0u,
				0u,
				0u,
				0u,
				sharedOutputs[m].GetResource11(),
				0u,
				nullptr);
			if (hasMips && decoded->maps[m].texture->srv) {
				d3d11Context->GenerateMips(decoded->maps[m].texture->srv.get());
			}
			decoded->totalVramBytes += decoded->maps[m].vramBytes;
		}

		const auto t1 = std::chrono::steady_clock::now();
		decoded->decodeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
		a_outSet = std::move(decoded);
		return true;
	}
}  // namespace ntc
