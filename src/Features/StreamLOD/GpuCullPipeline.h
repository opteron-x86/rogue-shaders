#pragma once

#include <d3d11.h>

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>

#include "HostBridge.h"
#include "streamlod/Types.h"

namespace streamlod::adapter
{
	// Constant buffer layout shared byte-for-byte with `CullInstances.cs.hlsl` (`cbuffer CullParams : register(b0)`).
	struct alignas(16) GpuCullParamsCB
	{
		float frustumPlanes[6][4]{};  // World-space planes: dot(n, p) - d >= -radius

		float maxDistSq = 0.0f;
		float minDistSq = 0.0f;
		float projScale = 1080.0f;
		float minPixelSize = 1.5f;

		float hiZEnabled = 0.0f;
		float hiZWidth = 0.0f;
		float hiZHeight = 0.0f;
		float hiZTexelPixels = 4.0f;

		float hiZMipCount = 1.0f;
		float occlusionBias = 0.001f;
		float hiZUVScaleX = 1.0f;
		float hiZUVScaleY = 1.0f;

		std::int32_t activeGridOriginX = 0;
		std::int32_t activeGridOriginY = 0;
		std::uint32_t activeGridLength = 0u;
		std::uint32_t activeGridEnabled = 0u;

		std::uint32_t activeMaskLo = 0u;
		std::uint32_t activeMaskHi = 0u;
		std::uint32_t instanceCount = 0u;
		std::uint32_t flags = 0u;  // bit 0=frustum, bit 1=reverseZ, bit 2=checkModelMeta, bit 3=checkVisibilityBits, bit 4=mesh3DEnabled, bit 5=impostorsEnabled

		float mesh3DMaxDist = 0.0f;
		float mesh3DFadeStart = 0.0f;
		std::uint32_t mesh3DBucketCount = 0u;
		std::uint32_t mesh3DReserved = 0u;
	};
	STATIC_ASSERT_ALIGNAS_16(GpuCullParamsCB);

	struct CullDispatchInput
	{
		FrustumPlanes frustum{};
		ActiveCellGrid activeCells{};
		host::HiZSnapshot hiZ{};
		ID3D11ShaderResourceView* modelMetaSRV = nullptr;
		ID3D11ShaderResourceView* enableVisibilitySRV = nullptr;
		ID3D11ShaderResourceView* tree3DBucketsSRV = nullptr;
		ID3D11UnorderedAccessView* mesh3DVisibleIndicesUAV = nullptr;
		ID3D11UnorderedAccessView* mesh3DModelCountsUAV = nullptr;
		ID3D11Buffer* perFrameOverride = nullptr;
		std::uint32_t mesh3DBucketCount = 0u;
		float mesh3DMaxDist = 0.0f;
		float mesh3DFadeWidth = 4096.0f;
		bool enableImpostors = true;
		bool enableMesh3D = false;
		float maxRenderDistance = 120000.0f;
		float minRenderDistance = 0.0f;
		float projScale = 1080.0f;
		float minPixelSize = 1.5f;
		float occlusionBias = 0.001f;
		bool enableFrustumCull = true;
		bool enableActiveCellCull = true;
		bool reverseZ = false;
	};

	// Manages GPU instance upload, compute culling (frustum + distance + 5x5 cell bitmask + Hi-Z +
	// M1a model residency + EnableParent visibility bitset), visible index compaction, and
	// DrawIndexedInstancedIndirect argument generation.
	class GpuCullPipeline
	{
	public:
		void SetupResources();
		void ClearShaderCache();
		void Release();

		// Uploads a flat array of GpuInstanceData and allocates matching visible-index & indirect-args buffers.
		bool UploadInstances(
			ID3D11Device* device,
			std::span<const GpuInstanceData> instances,
			std::uint32_t meshIndexCount);

		// Dispatches `CullInstances.cs.hlsl` to populate visibleIndicesSRV and indirectArgsBuffer.
		bool DispatchCull(ID3D11DeviceContext* ctx, const CullDispatchInput& input);

		[[nodiscard]] std::uint32_t GetInstanceCount() const noexcept { return instanceCount_; }
		[[nodiscard]] ID3D11ShaderResourceView* GetInstancesSRV() const noexcept
		{
			return instancesBuf_ ? instancesBuf_->srv.get() : nullptr;
		}
		[[nodiscard]] ID3D11ShaderResourceView* GetVisibleIndicesSRV() const noexcept
		{
			return visibleIndicesBuf_ ? visibleIndicesBuf_->srv.get() : nullptr;
		}
		[[nodiscard]] ID3D11Buffer* GetIndirectArgsBuffer() const noexcept
		{
			return indirectArgsBuf_ ? indirectArgsBuf_->resource.get() : nullptr;
		}

	private:
		ID3D11ComputeShader* GetCullCS(bool reverseZ);
		bool CreateIndirectArgsBuffer(ID3D11Device* device, std::uint32_t indexCount);

		std::unique_ptr<ConstantBuffer> cullParamsCB_;
		std::unique_ptr<Buffer> instancesBuf_;
		std::unique_ptr<Buffer> visibleIndicesBuf_;
		std::unique_ptr<Buffer> indirectArgsBuf_;
		winrt::com_ptr<ID3D11UnorderedAccessView> instanceCountUAV_;

		ID3D11ComputeShader* cullCSStandardZ_ = nullptr;
		ID3D11ComputeShader* cullCSReverseZ_ = nullptr;

		std::uint32_t instanceCount_ = 0u;
		std::uint32_t capacity_ = 0u;
		std::uint32_t meshIndexCount_ = 0u;
	};

	// ============================================================================
	// GPU Multi-Draw Mesh Chunk Compaction Pipeline (shared by Static & Tree3D)
	// ============================================================================

	inline constexpr std::uint32_t kMeshChunkTriangles = 64u;
	inline constexpr std::uint32_t kMeshChunkIndices = kMeshChunkTriangles * 3u;  // 192 indices
	inline constexpr std::uint32_t kMaxCompactGroups = 128u;

	// Byte-for-byte match with `CompactMeshCandidate` in `CompactMeshTasks.cs.hlsl` & `CompactMeshChunks.cs.hlsl` (32 bytes).
	struct alignas(16) CompactMeshCandidate
	{
		std::uint32_t bucketIndex = 0u;
		std::uint32_t instanceOffset = 0u;
		std::uint32_t instanceCapacity = 0u;
		std::uint32_t baseVertex = 0u;

		std::uint32_t startIndex = 0u;
		std::uint32_t indexCount = 0u;
		std::uint32_t groupIndex = 0u;
		std::uint32_t payloadId = 0u;
	};
	static_assert(sizeof(CompactMeshCandidate) == 32u);
	STATIC_ASSERT_ALIGNAS_16(CompactMeshCandidate);

	// Byte-for-byte match with `CompactGroupRange` in `CompactMeshTasks.cs.hlsl` (16 bytes).
	struct alignas(16) CompactGroupRange
	{
		std::uint32_t dstOffset = 0u;
		std::uint32_t dstCapacity = 0u;
		std::uint32_t pad0 = 0u;
		std::uint32_t pad1 = 0u;
	};
	static_assert(sizeof(CompactGroupRange) == 16u);
	STATIC_ASSERT_ALIGNAS_16(CompactGroupRange);

	// Byte-for-byte match with `CompactWorkTask` in `CompactMeshTasks.cs.hlsl` & `CompactMeshChunks.cs.hlsl` (16 bytes).
	struct alignas(16) CompactWorkTask
	{
		std::uint32_t candIdx = 0u;
		std::uint32_t firstChunk = 0u;
		std::uint32_t chunkCount = 0u;
		std::uint32_t dstBase = 0u;
	};
	static_assert(sizeof(CompactWorkTask) == 16u);
	STATIC_ASSERT_ALIGNAS_16(CompactWorkTask);

	// Byte-for-byte match with `CompactedMeshChunk` in `CompactMeshChunks.cs.hlsl`, `StaticObject3D.hlsl`, & `Tree3D.hlsl` (16 bytes).
	struct alignas(16) CompactedMeshChunk
	{
		std::uint32_t baseVertex = 0u;
		std::uint32_t realInstIdx = 0u;
		std::uint32_t startIndex = 0u;
		std::uint32_t indexCountAndId = 0u;
	};
	static_assert(sizeof(CompactedMeshChunk) == 16u);
	STATIC_ASSERT_ALIGNAS_16(CompactedMeshChunk);

	// Byte-for-byte match with `CompactedDrawParams` (`register(b1)`) in `StaticObject3D.hlsl` & `Tree3D.hlsl` (16 bytes).
	struct alignas(16) CompactedGroupDrawCB
	{
		std::uint32_t groupChunkOffset = 0u;
		std::uint32_t pad[3]{};
	};
	static_assert(sizeof(CompactedGroupDrawCB) == 16u);
	STATIC_ASSERT_ALIGNAS_16(CompactedGroupDrawCB);

	// Reusable 2-pass GPU compute compactor that packs visible (submesh, instance) geometry into
	// contiguous 64-triangle chunks partitioned per draw group, emitting one DrawInstancedIndirect
	// args record per group.
	class GpuMeshCompactor
	{
	public:
		void SetupResources(std::uint32_t maxChunks = 524288u, const char* debugPrefix = "StreamLOD::Compact");
		void ClearShaderCache();
		void Release();

		// Runs CompactMeshTasks -> DispatchIndirect(CompactMeshChunks) to populate CompactedChunks & GroupDrawArgs.
		bool Execute(
			ID3D11Device* device,
			ID3D11DeviceContext* ctx,
			std::span<const CompactMeshCandidate> candidates,
			std::span<const CompactGroupRange> groupRanges,
			ID3D11ShaderResourceView* modelCountsSRV,
			ID3D11ShaderResourceView* visibleIndicesSRV);

		// Updates the 16-byte group chunk offset CB1 prior to issuing DrawInstancedIndirect for a group.
		[[nodiscard]] ID3D11Buffer* UpdateGroupDrawCB(std::uint32_t groupChunkOffset);

		[[nodiscard]] std::uint32_t GetMaxChunks() const noexcept { return maxChunks_; }
		[[nodiscard]] ID3D11ShaderResourceView* GetCompactedChunksSRV() const noexcept
		{
			return compactedChunksBuf_ ? compactedChunksBuf_->srv.get() : nullptr;
		}
		[[nodiscard]] ID3D11Buffer* GetGroupDrawArgsBuffer() const noexcept
		{
			return groupDrawArgsBuf_ ? groupDrawArgsBuf_->resource.get() : nullptr;
		}

	private:
		struct alignas(16) CompactTaskParamsCB
		{
			std::uint32_t candidateCount = 0u;
			std::uint32_t groupCount = 0u;
			std::uint32_t maxTasks = 0u;
			std::uint32_t pad = 0u;
		};
		STATIC_ASSERT_ALIGNAS_16(CompactTaskParamsCB);

		struct alignas(16) CompactExpandParamsCB
		{
			std::uint32_t maxTasks = 0u;
			std::uint32_t pad[3]{};
		};
		STATIC_ASSERT_ALIGNAS_16(CompactExpandParamsCB);

		ID3D11ComputeShader* GetTasksCS();
		ID3D11ComputeShader* GetChunksCS();
		bool EnsureStaticBuffers(ID3D11Device* device, std::uint32_t neededChunks, std::uint32_t neededTasks);
		bool EnsureCandidateBuffer(ID3D11Device* device, std::uint32_t neededCandidates);
		bool EnsureGroupBuffers(ID3D11Device* device, std::uint32_t neededGroups);

		std::string debugPrefix_{ "StreamLOD::Compact" };
		std::uint32_t maxChunks_ = 524288u;
		std::uint32_t candidateCapacity_ = 0u;
		std::uint32_t groupCapacity_ = 0u;
		std::uint32_t chunkCapacity_ = 0u;
		std::uint32_t taskCapacity_ = 0u;

		std::unique_ptr<ConstantBuffer> taskParamsCB_;
		std::unique_ptr<ConstantBuffer> expandParamsCB_;
		std::unique_ptr<ConstantBuffer> groupDrawCB_;

		std::unique_ptr<Buffer> candidatesBuf_;
		std::unique_ptr<Buffer> groupRangesBuf_;
		std::unique_ptr<Buffer> groupScratchBuf_;
		std::unique_ptr<Buffer> groupDrawArgsBuf_;
		std::unique_ptr<Buffer> workTasksBuf_;
		std::unique_ptr<Buffer> dispatchArgsBuf_;
		std::unique_ptr<Buffer> compactedChunksBuf_;

		ID3D11ComputeShader* tasksCS_ = nullptr;
		ID3D11ComputeShader* chunksCS_ = nullptr;
	};

}  // namespace streamlod::adapter
