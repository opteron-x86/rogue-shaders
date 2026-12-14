#include "GpuCullPipeline.h"
#include "ShaderPrograms.h"

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace streamlod::adapter
{
	namespace
	{
		constexpr std::uint32_t kCullGroupSize = 64u;
		constexpr std::uint32_t kFlagFrustumCull = 1u << 0;
		constexpr std::uint32_t kFlagReverseZ = 1u << 1;
		constexpr std::uint32_t kFlagCheckModelMeta = 1u << 2;
		constexpr std::uint32_t kFlagCheckVisibilityBits = 1u << 3;
		constexpr std::uint32_t kFlagMesh3DEnabled = 1u << 4;
		constexpr std::uint32_t kFlagImpostorsEnabled = 1u << 5;

		struct DrawIndexedInstancedIndirectArgs
		{
			std::uint32_t indexCountPerInstance = 0u;
			std::uint32_t instanceCount = 0u;
			std::uint32_t startIndexLocation = 0u;
			std::int32_t baseVertexLocation = 0;
			std::uint32_t startInstanceLocation = 0u;
		};
		static_assert(sizeof(DrawIndexedInstancedIndirectArgs) == 20);
	}  // namespace

	void GpuCullPipeline::SetupResources()
	{
		cullParamsCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<GpuCullParamsCB>(),
			"StreamLOD::CullParamsCB");
	}

	void GpuCullPipeline::ClearShaderCache()
	{
		if (cullCSStandardZ_) {
			cullCSStandardZ_->Release();
			cullCSStandardZ_ = nullptr;
		}
		if (cullCSReverseZ_) {
			cullCSReverseZ_->Release();
			cullCSReverseZ_ = nullptr;
		}
	}

	void GpuCullPipeline::Release()
	{
		ClearShaderCache();
		instanceCountUAV_ = nullptr;
		indirectArgsBuf_.reset();
		visibleIndicesBuf_.reset();
		instancesBuf_.reset();
		cullParamsCB_.reset();
		instanceCount_ = 0u;
		capacity_ = 0u;
		meshIndexCount_ = 0u;
	}

	ID3D11ComputeShader* GpuCullPipeline::GetCullCS(bool reverseZ)
	{
		ID3D11ComputeShader*& slot = reverseZ ? cullCSReverseZ_ : cullCSStandardZ_;
		if (!slot) {
			std::vector<std::pair<const char*, const char*>> defines;
			if (reverseZ) {
				defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
			}
			slot = static_cast<ID3D11ComputeShader*>(
				streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\CullInstances.cs.hlsl", defines, "cs_5_0"));
			if (!slot) {
				logger::error("[StreamLOD] Failed to compile CullInstances.cs.hlsl (reverseZ={})", reverseZ);
			}
		}
		return slot;
	}

	bool GpuCullPipeline::CreateIndirectArgsBuffer(ID3D11Device* device, std::uint32_t indexCount)
	{
		if (!device) {
			return false;
		}

		instanceCountUAV_ = nullptr;
		indirectArgsBuf_.reset();

		DrawIndexedInstancedIndirectArgs initArgs{};
		initArgs.indexCountPerInstance = indexCount;

		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = sizeof(DrawIndexedInstancedIndirectArgs);
		bd.Usage = D3D11_USAGE_DEFAULT;
		bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;

		D3D11_SUBRESOURCE_DATA initData{ &initArgs, 0, 0 };
		try {
			indirectArgsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::IndirectArgs");
		} catch (...) {
			logger::error("[StreamLOD] Failed to create DrawIndexedInstancedIndirect args buffer");
			return false;
		}

		// Window raw UAV onto element 1 (byte offset 4 = InstanceCount) so ClearUnorderedAccessViewUint
		// resets InstanceCount to 0 every frame without disturbing IndexCountPerInstance at element 0.
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		uavDesc.Buffer.FirstElement = 1u;
		uavDesc.Buffer.NumElements = 1u;
		uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;

		if (FAILED(device->CreateUnorderedAccessView(
				indirectArgsBuf_->resource.get(),
				&uavDesc,
				instanceCountUAV_.put())) ||
			!instanceCountUAV_) {
			logger::error("[StreamLOD] Failed to create indirect InstanceCount UAV");
			indirectArgsBuf_.reset();
			return false;
		}
		Util::SetResourceName(instanceCountUAV_.get(), "StreamLOD::IndirectInstanceCount UAV");
		meshIndexCount_ = indexCount;
		return true;
	}

	bool GpuCullPipeline::UploadInstances(
		ID3D11Device* device,
		std::span<const GpuInstanceData> instances,
		std::uint32_t meshIndexCount)
	{
		if (!device || instances.empty() || meshIndexCount == 0u) {
			instanceCount_ = 0u;
			return false;
		}

		const std::uint32_t count = static_cast<std::uint32_t>(instances.size());

		instancesBuf_.reset();
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = count * static_cast<std::uint32_t>(sizeof(GpuInstanceData));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuInstanceData);

			D3D11_SUBRESOURCE_DATA initData{ instances.data(), 0, 0 };
			try {
				instancesBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::Instances");
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = DXGI_FORMAT_UNKNOWN;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				srvDesc.Buffer.FirstElement = 0u;
				srvDesc.Buffer.NumElements = count;
				instancesBuf_->CreateSRV(srvDesc);
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate instance StructuredBuffer ({} instances)", count);
				instancesBuf_.reset();
				instanceCount_ = 0u;
				return false;
			}
		}

		if (count > capacity_ || !visibleIndicesBuf_) {
			visibleIndicesBuf_.reset();
			capacity_ = 0u;

			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = count * static_cast<std::uint32_t>(sizeof(std::uint32_t));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(std::uint32_t);

			try {
				visibleIndicesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::VisibleIndices");

				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				srvDesc.Format = DXGI_FORMAT_UNKNOWN;
				srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				srvDesc.Buffer.FirstElement = 0u;
				srvDesc.Buffer.NumElements = count;
				visibleIndicesBuf_->CreateSRV(srvDesc);

				D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
				uavDesc.Format = DXGI_FORMAT_UNKNOWN;
				uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				uavDesc.Buffer.FirstElement = 0u;
				uavDesc.Buffer.NumElements = count;
				visibleIndicesBuf_->CreateUAV(uavDesc);

				capacity_ = count;
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate visible-index StructuredBuffer ({} entries)", count);
				visibleIndicesBuf_.reset();
				instanceCount_ = 0u;
				return false;
			}
		}

		if (!indirectArgsBuf_ || meshIndexCount_ != meshIndexCount) {
			if (!CreateIndirectArgsBuffer(device, meshIndexCount)) {
				instanceCount_ = 0u;
				return false;
			}
		}

		instanceCount_ = count;
		logger::info("[StreamLOD] Uploaded {} GPU instances ({:.2f} KB, indexCount={})", count,
			static_cast<double>(count * sizeof(GpuInstanceData)) / 1024.0, meshIndexCount);
		return true;
	}

	bool GpuCullPipeline::DispatchCull(ID3D11DeviceContext* ctx, const CullDispatchInput& input)
	{
		if (!ctx || instanceCount_ == 0u || !cullParamsCB_ || !instancesBuf_ || !visibleIndicesBuf_ || !instanceCountUAV_) {
			return false;
		}

		ID3D11ComputeShader* cs = GetCullCS(input.reverseZ);
		if (!cs) {
			return false;
		}

		const bool hasMesh3D =
			input.enableMesh3D &&
			input.tree3DBucketsSRV &&
			input.mesh3DVisibleIndicesUAV &&
			input.mesh3DModelCountsUAV &&
			input.mesh3DBucketCount > 0u &&
			input.mesh3DMaxDist > 0.0f;

		const UINT clearZero[4]{ 0u, 0u, 0u, 0u };
		ctx->ClearUnorderedAccessViewUint(instanceCountUAV_.get(), clearZero);
		if (hasMesh3D) {
			ctx->ClearUnorderedAccessViewUint(input.mesh3DModelCountsUAV, clearZero);
		}

		GpuCullParamsCB cb{};
		for (std::size_t i = 0; i < 6u; ++i) {
			cb.frustumPlanes[i][0] = input.frustum.planes[i].x;
			cb.frustumPlanes[i][1] = input.frustum.planes[i].y;
			cb.frustumPlanes[i][2] = input.frustum.planes[i].z;
			cb.frustumPlanes[i][3] = input.frustum.planes[i].w;
		}

		const float maxDist = std::max(1.0f, input.maxRenderDistance);
		const float minDist = std::max(0.0f, input.minRenderDistance);
		cb.maxDistSq = maxDist * maxDist;
		cb.minDistSq = minDist * minDist;
		cb.projScale = std::max(1.0f, input.projScale);
		cb.minPixelSize = std::max(0.0f, input.minPixelSize);

		cb.hiZEnabled = input.hiZ.valid ? 1.0f : 0.0f;
		cb.hiZWidth = input.hiZ.width;
		cb.hiZHeight = input.hiZ.height;
		cb.hiZTexelPixels = std::max(1.0f, input.hiZ.texelPixels);
		cb.hiZMipCount = std::max(1.0f, input.hiZ.mipCount);
		cb.occlusionBias = std::max(0.0f, input.occlusionBias);
		cb.hiZUVScaleX = input.hiZ.uvScaleX;
		cb.hiZUVScaleY = input.hiZ.uvScaleY;

		cb.activeGridOriginX = input.activeCells.originCellX;
		cb.activeGridOriginY = input.activeCells.originCellY;
		cb.activeGridLength = input.activeCells.gridLength;
		cb.activeGridEnabled = (input.enableActiveCellCull && input.activeCells.valid) ? 1u : 0u;
		cb.activeMaskLo = input.activeCells.MaskLo();
		cb.activeMaskHi = input.activeCells.MaskHi();
		cb.instanceCount = instanceCount_;
		const bool checkMeta = (input.modelMetaSRV != nullptr) || hasMesh3D;
		cb.flags = (input.enableFrustumCull ? kFlagFrustumCull : 0u) |
		           (input.reverseZ ? kFlagReverseZ : 0u) |
		           (checkMeta ? kFlagCheckModelMeta : 0u) |
		           (input.enableVisibilitySRV ? kFlagCheckVisibilityBits : 0u) |
		           (hasMesh3D ? kFlagMesh3DEnabled : 0u) |
		           ((input.enableImpostors && input.modelMetaSRV) ? kFlagImpostorsEnabled : 0u);

		cb.mesh3DMaxDist = hasMesh3D ? std::max(1.0f, input.mesh3DMaxDist) : 0.0f;
		cb.mesh3DFadeStart = hasMesh3D ? std::max(0.0f, cb.mesh3DMaxDist - std::max(0.0f, input.mesh3DFadeWidth)) : 0.0f;
		cb.mesh3DBucketCount = hasMesh3D ? input.mesh3DBucketCount : 0u;

		cullParamsCB_->Update(cb);

		ID3D11Buffer* pf = input.perFrameOverride ? input.perFrameOverride : (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
		if (!pf) {
			return false;
		}

		ID3D11Buffer* cbs[1]{ cullParamsCB_->CB() };
		ID3D11Buffer* perFrameCB[1]{ pf };
		ID3D11ShaderResourceView* srvs[5]{
			instancesBuf_->srv.get(),
			input.hiZ.valid ? input.hiZ.srv : nullptr,
			input.modelMetaSRV,
			input.enableVisibilitySRV,
			hasMesh3D ? input.tree3DBucketsSRV : nullptr
		};
		ID3D11UnorderedAccessView* uavs[4]{
			visibleIndicesBuf_->uav.get(),
			instanceCountUAV_.get(),
			hasMesh3D ? input.mesh3DVisibleIndicesUAV : nullptr,
			hasMesh3D ? input.mesh3DModelCountsUAV : nullptr
		};

		ctx->CSSetShader(cs, nullptr, 0);
		ctx->CSSetConstantBuffers(0, 1, cbs);
		ctx->CSSetConstantBuffers(12, 1, perFrameCB);
		ctx->CSSetShaderResources(0, 5, srvs);
		ctx->CSSetUnorderedAccessViews(0, hasMesh3D ? 4u : 2u, uavs, nullptr);

		const std::uint32_t groups = (instanceCount_ + kCullGroupSize - 1u) / kCullGroupSize;
		ctx->Dispatch(groups, 1u, 1u);

		ID3D11UnorderedAccessView* nullUAVs[4]{ nullptr, nullptr, nullptr, nullptr };
		ID3D11ShaderResourceView* nullSRVs[5]{ nullptr, nullptr, nullptr, nullptr, nullptr };
		ctx->CSSetUnorderedAccessViews(0, 4, nullUAVs, nullptr);
		ctx->CSSetShaderResources(0, 5, nullSRVs);
		ctx->CSSetShader(nullptr, nullptr, 0);

		return true;
	}

	// ============================================================================
	// GpuMeshCompactor — 2-Pass GPU Compute Compaction for Multi-Draw Consolidation
	// ============================================================================

	namespace
	{
		struct DrawInstancedIndirectArgs
		{
			std::uint32_t vertexCountPerInstance = kMeshChunkIndices;
			std::uint32_t instanceCount = 0u;
			std::uint32_t startVertexLocation = 0u;
			std::uint32_t startInstanceLocation = 0u;
		};
		static_assert(sizeof(DrawInstancedIndirectArgs) == 16u);
	}  // namespace

	void GpuMeshCompactor::SetupResources(std::uint32_t maxChunks, const char* debugPrefix)
	{
		maxChunks_ = std::clamp(maxChunks, 16384u, 524288u);
		debugPrefix_ = (debugPrefix && debugPrefix[0] != '\0') ? debugPrefix : "StreamLOD::Compact";

		if (!globals::d3d::device) {
			return;
		}

		const std::string taskCbName = debugPrefix_ + "::TaskParamsCB";
		const std::string expandCbName = debugPrefix_ + "::ExpandParamsCB";
		const std::string drawCbName = debugPrefix_ + "::GroupDrawCB";

		taskParamsCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<CompactTaskParamsCB>(),
			taskCbName.c_str());
		expandParamsCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<CompactExpandParamsCB>(),
			expandCbName.c_str());
		groupDrawCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<CompactedGroupDrawCB>(),
			drawCbName.c_str());
	}

	void GpuMeshCompactor::ClearShaderCache()
	{
		if (tasksCS_) {
			tasksCS_->Release();
			tasksCS_ = nullptr;
		}
		if (chunksCS_) {
			chunksCS_->Release();
			chunksCS_ = nullptr;
		}
	}

	void GpuMeshCompactor::Release()
	{
		ClearShaderCache();
		compactedChunksBuf_.reset();
		dispatchArgsBuf_.reset();
		workTasksBuf_.reset();
		groupDrawArgsBuf_.reset();
		groupScratchBuf_.reset();
		groupRangesBuf_.reset();
		candidatesBuf_.reset();
		groupDrawCB_.reset();
		expandParamsCB_.reset();
		taskParamsCB_.reset();
		candidateCapacity_ = 0u;
		groupCapacity_ = 0u;
		chunkCapacity_ = 0u;
		taskCapacity_ = 0u;
	}

	ID3D11ComputeShader* GpuMeshCompactor::GetTasksCS()
	{
		if (!tasksCS_) {
			tasksCS_ = static_cast<ID3D11ComputeShader*>(
				streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\CompactMeshTasks.cs.hlsl", {}, "cs_5_0"));
			if (!tasksCS_) {
				logger::error("[StreamLOD] Failed to compile CompactMeshTasks.cs.hlsl");
			}
		}
		return tasksCS_;
	}

	ID3D11ComputeShader* GpuMeshCompactor::GetChunksCS()
	{
		if (!chunksCS_) {
			chunksCS_ = static_cast<ID3D11ComputeShader*>(
				streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\CompactMeshChunks.cs.hlsl", {}, "cs_5_0"));
			if (!chunksCS_) {
				logger::error("[StreamLOD] Failed to compile CompactMeshChunks.cs.hlsl");
			}
		}
		return chunksCS_;
	}

	bool GpuMeshCompactor::EnsureCandidateBuffer(ID3D11Device* device, std::uint32_t neededCandidates)
	{
		if (!device || neededCandidates == 0u) {
			return false;
		}
		if (neededCandidates <= candidateCapacity_ && candidatesBuf_) {
			return true;
		}

		const std::uint32_t newCap = std::max<std::uint32_t>(256u, ((neededCandidates + 255u) / 256u) * 256u);
		candidatesBuf_.reset();
		candidateCapacity_ = 0u;

		try {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = newCap * static_cast<UINT>(sizeof(CompactMeshCandidate));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(CompactMeshCandidate);
			const std::string name = debugPrefix_ + "::Candidates";
			candidatesBuf_ = std::make_unique<Buffer>(bd, nullptr, name.c_str());

			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.NumElements = newCap;
			candidatesBuf_->CreateSRV(sd);
		} catch (...) {
			logger::error("[StreamLOD] Failed to allocate compaction candidate buffer ({} entries)", newCap);
			candidatesBuf_.reset();
			return false;
		}

		candidateCapacity_ = newCap;
		return true;
	}

	bool GpuMeshCompactor::EnsureGroupBuffers(ID3D11Device* device, std::uint32_t neededGroups)
	{
		if (!device || neededGroups == 0u || neededGroups > kMaxCompactGroups) {
			return false;
		}
		if (neededGroups <= groupCapacity_ && groupRangesBuf_ && groupScratchBuf_ && groupDrawArgsBuf_) {
			return true;
		}

		const std::uint32_t newCap = std::min<std::uint32_t>(
			kMaxCompactGroups,
			std::max<std::uint32_t>(16u, ((neededGroups + 15u) / 16u) * 16u));
		groupRangesBuf_.reset();
		groupScratchBuf_.reset();
		groupDrawArgsBuf_.reset();
		groupCapacity_ = 0u;

		try {
			{
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = newCap * static_cast<UINT>(sizeof(CompactGroupRange));
				bd.Usage = D3D11_USAGE_DYNAMIC;
				bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				bd.StructureByteStride = sizeof(CompactGroupRange);
				const std::string name = debugPrefix_ + "::GroupRanges";
				groupRangesBuf_ = std::make_unique<Buffer>(bd, nullptr, name.c_str());

				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.NumElements = newCap;
				groupRangesBuf_->CreateSRV(sd);
			}

			{
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = newCap * static_cast<UINT>(sizeof(std::uint32_t));
				bd.Usage = D3D11_USAGE_DEFAULT;
				bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
				const std::string name = debugPrefix_ + "::GroupScratchCounts";
				groupScratchBuf_ = std::make_unique<Buffer>(bd, nullptr, name.c_str());

				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_R32_TYPELESS;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.FirstElement = 0u;
				ud.Buffer.NumElements = newCap;
				ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				groupScratchBuf_->CreateUAV(ud);
			}

			{
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = newCap * static_cast<UINT>(sizeof(DrawInstancedIndirectArgs));
				bd.Usage = D3D11_USAGE_DEFAULT;
				bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
				const std::string name = debugPrefix_ + "::GroupDrawArgs";
				groupDrawArgsBuf_ = std::make_unique<Buffer>(bd, nullptr, name.c_str());

				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_R32_TYPELESS;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.FirstElement = 0u;
				ud.Buffer.NumElements = newCap * 4u;
				ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				groupDrawArgsBuf_->CreateUAV(ud);
			}
		} catch (...) {
			logger::error("[StreamLOD] Failed to allocate compaction group buffers ({} groups)", newCap);
			groupRangesBuf_.reset();
			groupScratchBuf_.reset();
			groupDrawArgsBuf_.reset();
			return false;
		}

		groupCapacity_ = newCap;
		return true;
	}

	bool GpuMeshCompactor::EnsureStaticBuffers(ID3D11Device* device, std::uint32_t neededChunks, std::uint32_t neededTasks)
	{
		if (!device || neededChunks == 0u || neededTasks == 0u) {
			return false;
		}

		const std::uint32_t clampedChunks = std::min(neededChunks, maxChunks_);
		const std::uint32_t clampedTasks = std::min<std::uint32_t>(neededTasks, 65535u);

		if (clampedChunks > chunkCapacity_ || !compactedChunksBuf_) {
			const std::uint32_t newChunkCap = std::min<std::uint32_t>(
				maxChunks_,
				std::max<std::uint32_t>(clampedChunks, std::max<std::uint32_t>(chunkCapacity_ + chunkCapacity_ / 2u, 65536u)));
			compactedChunksBuf_.reset();
			chunkCapacity_ = 0u;

			try {
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = newChunkCap * static_cast<UINT>(sizeof(CompactedMeshChunk));
				bd.Usage = D3D11_USAGE_DEFAULT;
				bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				bd.StructureByteStride = sizeof(CompactedMeshChunk);
				const std::string name = debugPrefix_ + "::CompactedChunks";
				compactedChunksBuf_ = std::make_unique<Buffer>(bd, nullptr, name.c_str());

				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.NumElements = newChunkCap;
				compactedChunksBuf_->CreateSRV(sd);

				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_UNKNOWN;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.NumElements = newChunkCap;
				compactedChunksBuf_->CreateUAV(ud);
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate compacted chunk buffer ({} chunks)", newChunkCap);
				compactedChunksBuf_.reset();
				return false;
			}
			chunkCapacity_ = newChunkCap;
		}

		if (clampedTasks > taskCapacity_ || !workTasksBuf_) {
			const std::uint32_t newTaskCap = std::min<std::uint32_t>(
				65535u,
				std::max<std::uint32_t>(clampedTasks, std::max<std::uint32_t>(taskCapacity_ + taskCapacity_ / 2u, 16384u)));
			workTasksBuf_.reset();
			taskCapacity_ = 0u;

			try {
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = newTaskCap * static_cast<UINT>(sizeof(CompactWorkTask));
				bd.Usage = D3D11_USAGE_DEFAULT;
				bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
				bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
				bd.StructureByteStride = sizeof(CompactWorkTask);
				const std::string name = debugPrefix_ + "::WorkTasks";
				workTasksBuf_ = std::make_unique<Buffer>(bd, nullptr, name.c_str());

				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.NumElements = newTaskCap;
				workTasksBuf_->CreateSRV(sd);

				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_UNKNOWN;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.NumElements = newTaskCap;
				workTasksBuf_->CreateUAV(ud);
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate compaction task buffer ({} tasks)", newTaskCap);
				workTasksBuf_.reset();
				return false;
			}
			taskCapacity_ = newTaskCap;
		}

		if (!dispatchArgsBuf_) {
			try {
				const std::uint32_t initDispatch[3]{ 0u, 1u, 1u };
				D3D11_BUFFER_DESC bd{};
				bd.ByteWidth = sizeof(initDispatch);
				bd.Usage = D3D11_USAGE_DEFAULT;
				bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
				bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
				D3D11_SUBRESOURCE_DATA initData{ initDispatch, 0u, 0u };
				const std::string name = debugPrefix_ + "::DispatchArgs";
				dispatchArgsBuf_ = std::make_unique<Buffer>(bd, &initData, name.c_str());

				D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
				ud.Format = DXGI_FORMAT_R32_TYPELESS;
				ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
				ud.Buffer.FirstElement = 0u;
				ud.Buffer.NumElements = 3u;
				ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
				dispatchArgsBuf_->CreateUAV(ud);
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate compaction DispatchIndirect args buffer");
				dispatchArgsBuf_.reset();
				return false;
			}
		}

		return compactedChunksBuf_ != nullptr && workTasksBuf_ != nullptr && dispatchArgsBuf_ != nullptr;
	}

	bool GpuMeshCompactor::Execute(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		std::span<const CompactMeshCandidate> candidates,
		std::span<const CompactGroupRange> groupRanges,
		ID3D11ShaderResourceView* modelCountsSRV,
		ID3D11ShaderResourceView* visibleIndicesSRV)
	{
		if (!device || !ctx || candidates.empty() || groupRanges.empty() ||
			groupRanges.size() > kMaxCompactGroups || !modelCountsSRV || !visibleIndicesSRV ||
			!taskParamsCB_ || !expandParamsCB_ || !groupDrawCB_) {
			return false;
		}

		ID3D11ComputeShader* tasksCS = GetTasksCS();
		ID3D11ComputeShader* chunksCS = GetChunksCS();
		if (!tasksCS || !chunksCS) {
			return false;
		}

		const std::uint32_t candCount = static_cast<std::uint32_t>(candidates.size());
		const std::uint32_t groupCount = static_cast<std::uint32_t>(groupRanges.size());

		std::uint32_t totalNeededChunks = 0u;
		for (const CompactGroupRange& r : groupRanges) {
			totalNeededChunks = std::max(totalNeededChunks, r.dstOffset + r.dstCapacity);
		}
		if (totalNeededChunks == 0u || totalNeededChunks > maxChunks_) {
			return false;
		}

		// Mathematically guarantee worst-case task count (candCount + ceil(totalChunks/64)) <= 65535
		// (D3D11_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION) so DispatchIndirect never overflows
		// and CompactedChunks never has partial/unwritten holes.
		const std::uint64_t worstCaseTasks =
			static_cast<std::uint64_t>(candCount) + ((static_cast<std::uint64_t>(totalNeededChunks) + 63u) / 64u);
		if (worstCaseTasks > 65535u) {
			return false;
		}
		const std::uint32_t neededTasks = std::min<std::uint32_t>(
			65535u,
			static_cast<std::uint32_t>(worstCaseTasks) + 64u);

		if (!EnsureCandidateBuffer(device, candCount) ||
			!EnsureGroupBuffers(device, groupCount) ||
			!EnsureStaticBuffers(device, totalNeededChunks, neededTasks)) {
			return false;
		}

		// Upload per-pass candidates and group ranges via WRITE_DISCARD (typically < 32 KB).
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(ctx->Map(candidatesBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) || !mapped.pData) {
				return false;
			}
			std::memcpy(mapped.pData, candidates.data(), candidates.size_bytes());
			ctx->Unmap(candidatesBuf_->resource.get(), 0u);
		}
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (FAILED(ctx->Map(groupRangesBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) || !mapped.pData) {
				return false;
			}
			std::memcpy(mapped.pData, groupRanges.data(), groupRanges.size_bytes());
			ctx->Unmap(groupRangesBuf_->resource.get(), 0u);
		}

		// Reset group scratch counters, DispatchIndirect args ({0, 1, 1}), and GroupDrawArgs ({192, 0, 0, 0}).
		const UINT clearZero[4]{ 0u, 0u, 0u, 0u };
		ctx->ClearUnorderedAccessViewUint(groupScratchBuf_->uav.get(), clearZero);

		static constexpr std::uint32_t kInitDispatchArgs[3]{ 0u, 1u, 1u };
		ctx->UpdateSubresource(dispatchArgsBuf_->resource.get(), 0u, nullptr, kInitDispatchArgs, 0u, 0u);

		static const std::array<DrawInstancedIndirectArgs, kMaxCompactGroups> kInitGroupDrawArgs{};
		const D3D11_BOX groupArgsBox{
			0u,
			0u,
			0u,
			groupCount * static_cast<UINT>(sizeof(DrawInstancedIndirectArgs)),
			1u,
			1u
		};
		ctx->UpdateSubresource(groupDrawArgsBuf_->resource.get(), 0u, &groupArgsBox, kInitGroupDrawArgs.data(), 0u, 0u);

		// Pass 1: Build 64-chunk work tasks & per-group DrawInstancedIndirect counts.
		CompactTaskParamsCB taskCb{};
		taskCb.candidateCount = candCount;
		taskCb.groupCount = groupCount;
		taskCb.maxTasks = taskCapacity_;
		taskParamsCB_->Update(taskCb);

		ID3D11Buffer* p1CB[1]{ taskParamsCB_->CB() };
		ID3D11ShaderResourceView* p1SRVs[3]{
			candidatesBuf_->srv.get(),
			modelCountsSRV,
			groupRangesBuf_->srv.get()
		};
		ID3D11UnorderedAccessView* p1UAVs[4]{
			workTasksBuf_->uav.get(),
			dispatchArgsBuf_->uav.get(),
			groupScratchBuf_->uav.get(),
			groupDrawArgsBuf_->uav.get()
		};

		ctx->CSSetShader(tasksCS, nullptr, 0u);
		ctx->CSSetConstantBuffers(0u, 1u, p1CB);
		ctx->CSSetShaderResources(0u, 3u, p1SRVs);
		ctx->CSSetUnorderedAccessViews(0u, 4u, p1UAVs, nullptr);
		ctx->Dispatch((candCount + 63u) / 64u, 1u, 1u);

		ID3D11UnorderedAccessView* nullUAVs4[4]{ nullptr, nullptr, nullptr, nullptr };
		ID3D11ShaderResourceView* nullSRVs3[3]{ nullptr, nullptr, nullptr };
		ctx->CSSetUnorderedAccessViews(0u, 4u, nullUAVs4, nullptr);
		ctx->CSSetShaderResources(0u, 3u, nullSRVs3);

		// Pass 2: Expand work tasks into contiguous CompactedMeshChunk records via DispatchIndirect.
		CompactExpandParamsCB expandCb{};
		expandCb.maxTasks = taskCapacity_;
		expandParamsCB_->Update(expandCb);

		ID3D11Buffer* p2CB[1]{ expandParamsCB_->CB() };
		ID3D11ShaderResourceView* p2SRVs[3]{
			candidatesBuf_->srv.get(),
			workTasksBuf_->srv.get(),
			visibleIndicesSRV
		};
		ID3D11UnorderedAccessView* p2UAVs[1]{ compactedChunksBuf_->uav.get() };

		ctx->CSSetShader(chunksCS, nullptr, 0u);
		ctx->CSSetConstantBuffers(0u, 1u, p2CB);
		ctx->CSSetShaderResources(0u, 3u, p2SRVs);
		ctx->CSSetUnorderedAccessViews(0u, 1u, p2UAVs, nullptr);
		ctx->DispatchIndirect(dispatchArgsBuf_->resource.get(), 0u);

		ID3D11UnorderedAccessView* nullUAV1[1]{ nullptr };
		ctx->CSSetUnorderedAccessViews(0u, 1u, nullUAV1, nullptr);
		ctx->CSSetShaderResources(0u, 3u, nullSRVs3);
		ctx->CSSetShader(nullptr, nullptr, 0u);

		return true;
	}

	ID3D11Buffer* GpuMeshCompactor::UpdateGroupDrawCB(std::uint32_t groupChunkOffset)
	{
		if (!groupDrawCB_) {
			return nullptr;
		}
		CompactedGroupDrawCB cb{};
		cb.groupChunkOffset = groupChunkOffset;
		groupDrawCB_->Update(cb);
		return groupDrawCB_->CB();
	}

}  // namespace streamlod::adapter
