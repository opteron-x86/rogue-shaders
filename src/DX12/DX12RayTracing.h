#pragma once

#include <array>
#include <cstdint>
#include <d3d11.h>
#include <d3d12.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <winrt/base.h>

#include "../Features/StreamLOD/WorldSceneProxy.h"
#include "TLASFrame.h"

/**
 * @brief Lightweight DXR 1.1 Inline Ray Tracing (RayQuery) acceleration structure manager.
 *
 * Builds and incrementally updates bottom-level acceleration structures (BLASes) and a
 * camera-relative top-level acceleration structure (TLAS) over:
 *   1. Dynamic near-field depth-surface proxy mesh (64x64 frustum grid built on DX12 compute
 *      from the current frame's R32_FLOAT depth, ensuring real ray-traceable geometry in
 *      both Skyrim interiors and exteriors with depth-discontinuity culling).
 *   2. Dynamic LOD WorldSceneProxy terrain heightfield patch (camera-snapped 64x64 grid
 *      displaced on DX12 compute from the resident R16_UNORM terrain heightmap).
 *   3. Dynamic LOD WorldSceneProxy static meshes (budgeted, incrementally cached BLASes
 *      ingested from Mega-VB/Mega-IB WorldProxyMeshRef slices).
 *   4. Dynamic LOD WorldSceneProxy coarse primitives (instanced unit icosahedron BLAS for
 *      distant mountains, architecture, and tree canopy clusters).
 *
 * All TLAS instance transforms are expressed in camera-relative world space (subtracting
 * CameraPosAbs) to eliminate floating-point precision loss across large worldspaces while
 * keeping BLAS geometry static in local/snapped space.
 *
 * Degrades gracefully with IsAvailable() == false on non-DXR GPUs or when dxcompiler.dll
 * is unavailable.
 */
class DX12RayTracing
{
public:
	static constexpr uint32_t kProxyGridDim = 64u;
	static constexpr uint32_t kProxyQuadDim = kProxyGridDim - 1u;
	static constexpr uint32_t kMaxTLASInstances = 512u;
	static constexpr uint32_t kMaxCoarseProxyInstances = 384u;
	static constexpr uint32_t kMaxStaticBlasCache = 96u;
	static constexpr uint32_t kMaxStaticBuildsPerFrame = 2u;
	static constexpr uint32_t kMaxStaticTrianglesPerMesh = 16384u;
	static constexpr uint32_t kDefaultBudgetMB = 64u;
	static constexpr uint32_t kMinBudgetMB = 16u;
	static constexpr uint32_t kMaxBudgetMB = 256u;
	static constexpr uint32_t kFrameRingSize = 3u;

	/** @brief Instance category stored in RTInstanceInfo::kind (mirrored in RayTracedGI_SM66.hlsli). */
	enum InstanceKind : uint32_t
	{
		kKindNearFieldProxy = 0u,
		kKindTerrain = 1u,
		kKindStaticMesh = 2u,
		kKindCoarseProxy = 3u
	};

	/** @brief Bit flags stored in RTInstanceInfo::flags (mirrored in RayTracedGI_SM66.hlsli). */
	enum InstanceFlags : uint32_t
	{
		kFlagNone = 0u,
		kFlagDoubleSided = 1u << 0,
		kFlagFoliage = 1u << 1,
		kFlagEmissive = 1u << 2
	};

	/**
	 * @brief Per-TLAS-instance material & geometry metadata indexed by RayQuery::CommittedInstanceID().
	 *
	 * Byte layout MUST match `RTInstanceInfo` in `RayTracedGI/RayTracedGI_SM66.hlsli` (32 bytes).
	 */
	struct alignas(16) RTInstanceInfo
	{
		float albedoR = 0.25f;
		float albedoG = 0.25f;
		float albedoB = 0.25f;
		float emissive = 0.0f;

		uint32_t kind = kKindNearFieldProxy;
		uint32_t flags = kFlagNone;
		float roughness = 0.8f;
		float boundingRadius = 64.0f;
	};
	static_assert(sizeof(RTInstanceInfo) == 32u, "RTInstanceInfo must be 32 bytes");
	static_assert(alignof(RTInstanceInfo) == 16u, "RTInstanceInfo must be 16-byte aligned");

	/** @brief Constant buffer layout mirrored in BuildProxyGeometry_SM66.cs.hlsl (register b0, 144 bytes). */
	struct alignas(16) ProxyBuildCB
	{
		float4x4 CameraViewProjInverse;  // 64B

		float4 CameraData;  // 16B (x=far, y=near, z=far-near, w=far*near)

		float2 FrameDim;  // 16B
		float2 RcpFrameDim;

		float4 TerrainOriginAndScale;  // 16B (originX, originY, invExtentX, invExtentY)

		float2 TerrainHeightMinMax;  // 16B
		float2 TerrainSnapOriginXY;

		uint32_t Mode;  // 16B (0 = NearFieldDepth, 1 = TerrainHeightfield)
		uint32_t GridDim;
		uint32_t ReverseZ;
		float TerrainHalfExtent;
	};
	static_assert(sizeof(ProxyBuildCB) == 144u, "ProxyBuildCB must be 144 bytes");
	static_assert(alignof(ProxyBuildCB) == 16u, "ProxyBuildCB must be 16-byte aligned");

	/** @brief Per-frame scene data provided by the first GI or reflection pass to request a TLAS. */
	struct FrameSceneInput
	{
		ID3D11DeviceContext* d3d11Context = nullptr;
		ID3D12Resource* depthR32Resource12 = nullptr;  ///< Single-plane R32_FLOAT shared scene depth (must be in NON_PIXEL_SHADER_RESOURCE)
		uint32_t depthWidth = 0u;
		uint32_t depthHeight = 0u;
		float2 frameDim{ 0.0f, 0.0f };
		float4 cameraPosAbs{ 0.0f, 0.0f, 0.0f, 0.0f };
		float4 cameraData{ 0.0f, 0.0f, 0.0f, 0.0f };
		float4x4 cameraViewProjInverse{};
		bool reverseZ = false;
		bool isInterior = false;
		bool useWorldSceneProxy = true;
		uint32_t frameIndex = 0u;
		uint32_t memoryBudgetMB = kDefaultBudgetMB;
		streamlod::WorldSceneProxySnapshot worldProxy{};
		ID3D12Resource* terrainHeightResource12 = nullptr;  ///< Optional shared R16_UNORM terrain heightmap
		uint32_t terrainHeightWidth = 0u;
		uint32_t terrainHeightHeight = 0u;
	};

	/** @brief Live memory, triangle, and instance diagnostics surfaced in RayTracedGI's Debug section. */
	struct Stats
	{
		bool dxrAvailable = false;
		bool tlasValid = false;
		bool hasNearFieldBlas = false;
		bool hasTerrainBlas = false;
		bool worldProxyValid = false;
		bool inInterior = false;
		uint32_t blasCount = 0u;
		uint32_t staticBlasCount = 0u;
		uint32_t cachedStaticMeshCount = 0u;
		uint32_t instanceCount = 0u;
		uint32_t nearFieldInstances = 0u;
		uint32_t terrainInstances = 0u;
		uint32_t staticInstances = 0u;
		uint32_t nearFieldTriangles = 0u;
		uint32_t terrainTriangles = 0u;
		uint32_t staticTriangles = 0u;
		uint32_t proxySphereInstances = 0u;
		uint64_t blasBytes = 0u;
		uint64_t tlasBytes = 0u;
		uint64_t scratchBytes = 0u;
		uint64_t geometryBytes = 0u;
		uint64_t budgetBytes = static_cast<uint64_t>(kDefaultBudgetMB) * 1024ull * 1024ull;
		uint64_t totalBuilds = 0u;
	};

	/** @brief Returns the process-wide DX12RayTracing singleton. */
	static DX12RayTracing* GetSingleton();

	/**
	 * @brief Probes DX12Bridge for ID3D12Device5 + DXR 1.1 capability and builds base geometry resources.
	 * @return True if DXR 1.1 inline ray tracing acceleration structures are ready, false on graceful fallback.
	 */
	bool Initialize();

	/** @brief Releases all DXR buffers, BLAS/TLAS caches, and compute pipelines. */
	void Shutdown(bool a_waitForGpu = true);

	/** @brief Clears cached worldspace BLASes (e.g. on worldspace change or explicit cache reset). */
	void ResetScene(bool a_waitForGpu = true);

	/** @brief Releases and invalidates DX12 proxy-geometry compute shaders for hot-reload. */
	void ClearShaderCache();

	/** @brief Returns true when DX12Bridge reports DXR 1.1 support and base RT resources initialized cleanly. */
	bool IsAvailable() const;

	/** @brief Returns true when a valid TLAS was built and is safe to bind for RayQuery. */
	bool IsTLASValid() const;

	/** @brief True when another consumer has already built the current camera-relative TLAS. */
	bool HasTLASForFrame(uint32_t a_frame) const;

	/** @brief Discard a recorded frame if queue submission or interop synchronization failed. */
	void InvalidateTLAS(uint32_t a_frame);

	/** @brief Updates the maximum GPU memory budget (in megabytes) for acceleration structures and geometry. */
	void SetMemoryBudgetMB(uint32_t a_budgetMB);

	/**
	 * @brief Caches Dynamic LOD proxy bounds and stages budgeted mesh copies prior to DX12 sync.
	 *
	 * Must be called on the render thread BEFORE DX12Bridge::ExecuteComputePass() opens the DX12 command list.
	 */
	void PrepareStageFromD3D11(const FrameSceneInput& a_input);

	/**
	 * @brief Records proxy-mesh generation, BLAS builds, UAV barriers, and TLAS rebuild onto an open DX12 command list.
	 *
	 * Assumes `depthR32Resource12` (and optional `terrainHeightResource12`) are already in
	 * `D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE`. Inserts all required `D3D12_RESOURCE_BARRIER_TYPE_UAV`
	 * barriers between BLAS builds, TLAS build, and subsequent `RayQuery` dispatches.
	 *
	 * @return True if the TLAS is valid and ready for `RayQuery` in the same command list.
	 */
	bool RecordBuildAccelerationStructures(ID3D12GraphicsCommandList4* a_cmdList, const FrameSceneInput& a_input);

	/** @brief Returns the GPU virtual address of the active TLAS, or 0 if invalid. */
	D3D12_GPU_VIRTUAL_ADDRESS GetTLASGPUAddress() const;

	/** @brief Returns the backing D3D12 resource for the active TLAS, or nullptr if invalid. */
	ID3D12Resource* GetTLASResource() const;

	/** @brief Returns the active frame's StructuredBuffer<RTInstanceInfo> D3D12 resource, or nullptr if invalid. */
	ID3D12Resource* GetInstanceInfoResource() const;

	/** @brief Returns the number of valid entries in GetInstanceInfoResource(). */
	uint32_t GetInstanceInfoCount() const;

	/** @brief Returns a thread-safe snapshot of live acceleration structure and VRAM telemetry. */
	Stats GetStats() const;

	/** @brief Returns the most recent initialization or TLAS build failure reason, or empty when healthy. */
	std::string GetLastError() const;

private:
	DX12RayTracing() = default;
	~DX12RayTracing();

	DX12RayTracing(const DX12RayTracing&) = delete;
	DX12RayTracing& operator=(const DX12RayTracing&) = delete;

	struct StaticMeshKey
	{
		uint32_t worldspaceId = 0u;
		uint32_t variantId = 0u;
		uint32_t lodTier = 0u;
		uint32_t vertexCount = 0u;
		uint32_t indexCount = 0u;

		bool operator==(const StaticMeshKey&) const = default;
	};

	struct StaticMeshKeyHash
	{
		size_t operator()(const StaticMeshKey& k) const noexcept
		{
			size_t h = std::hash<uint32_t>{}(k.worldspaceId);
			h ^= std::hash<uint32_t>{}(k.variantId) + 0x9e3779b9u + (h << 6) + (h >> 2);
			h ^= std::hash<uint32_t>{}(k.lodTier) + 0x9e3779b9u + (h << 6) + (h >> 2);
			h ^= std::hash<uint32_t>{}(k.vertexCount) + 0x9e3779b9u + (h << 6) + (h >> 2);
			h ^= std::hash<uint32_t>{}(k.indexCount) + 0x9e3779b9u + (h << 6) + (h >> 2);
			return h;
		}
	};

	struct StaticBlasEntry
	{
		StaticMeshKey key{};
		winrt::com_ptr<ID3D12Resource> vertexBuffer;
		winrt::com_ptr<ID3D12Resource> indexBuffer;
		winrt::com_ptr<ID3D12Resource> blasBuffer;
		winrt::com_ptr<ID3D12Resource> uploadBuffer;  // Retained until GPU finishes initial build
		uint32_t vertexCount = 0u;
		uint32_t indexCount = 0u;
		uint32_t triangleCount = 0u;
		uint64_t geometryBytes = 0u;
		uint64_t blasBytes = 0u;
		uint32_t lastUsedFrame = 0u;
		uint32_t lastTlasFrame = 0u;
		uint32_t builtFrame = 0u;
		bool built = false;
		bool needsBuild = false;
		float4x4 representativeTransform{};
		float4 albedoEmissive{ 0.25f, 0.25f, 0.25f, 0.0f };
		uint32_t materialFlags = 0u;
		float boundingRadius = 64.0f;
	};

	struct PendingStaticUpload
	{
		StaticMeshKey key{};
		std::vector<float3> positions;
		std::vector<uint32_t> indices;
		float4x4 representativeTransform{};
		float4 albedoEmissive{ 0.25f, 0.25f, 0.25f, 0.0f };
		uint32_t materialFlags = 0u;
		float boundingRadius = 64.0f;
	};

	struct CachedCoarseProxy
	{
		float centerX = 0.0f;
		float centerY = 0.0f;
		float centerZ = 0.0f;
		float radius = 64.0f;
		float albedoR = 0.25f;
		float albedoG = 0.25f;
		float albedoB = 0.25f;
		float emissive = 0.0f;
	};

	bool EnsureProxyComputePipeline(ID3D12Device5* a_device);
	bool CreateStaticResources(ID3D12Device5* a_device);
	bool EnsureScratchBuffer(ID3D12Device5* a_device, uint64_t a_requiredBytes);
	bool EnsureBuffer12(
		ID3D12Device* a_device,
		winrt::com_ptr<ID3D12Resource>& a_outBuf,
		uint64_t a_byteSize,
		D3D12_HEAP_TYPE a_heapType,
		D3D12_RESOURCE_FLAGS a_flags,
		D3D12_RESOURCE_STATES a_initialState,
		const wchar_t* a_debugName);
	bool EnsureStagingBuffer11(ID3D11Device* a_device11, uint32_t a_byteSize);
	void StageCoarsePrimitives(const FrameSceneInput& a_input);
	void StageStaticMeshesFromD3D11(const FrameSceneInput& a_input);
	void EvictStaticBlasToBudget(uint32_t a_currentFrame, uint64_t a_extraBytesNeeded);
	void RecomputeMemoryStatsLocked();
	void WaitForIdle();

	mutable std::mutex stateMutex;

	bool initAttempted = false;
	bool available = false;
	TLASFrame tlasFrame;
	bool proxyPipelineAttempted = false;
	bool proxyPipelineReady = false;

	uint64_t memoryBudgetBytes = static_cast<uint64_t>(kDefaultBudgetMB) * 1024ull * 1024ull;
	uint32_t activeWorldspaceId = 0u;
	uint64_t lastProxyRevision = 0u;
	uint64_t lastTerrainRevision = 0u;
	bool terrainBlasBuilt = false;
	float2 lastTerrainSnapOriginXY{ 0.0f, 0.0f };
	bool hasLastTerrainSnap = false;
	bool icosahedronBlasBuilt = false;
	bool nearFieldBlasBuilt = false;
	uint32_t currentRingIndex = 0u;
	uint32_t activeInstanceCount = 0u;

	// Proxy geometry compute pipeline (near-field depth surface + terrain heightfield)
	winrt::com_ptr<ID3D12RootSignature> proxyRootSig;
	winrt::com_ptr<ID3D12PipelineState> proxyPSO;
	winrt::com_ptr<ID3D12DescriptorHeap> proxyDescHeap;
	UINT descStride = 0u;
	winrt::com_ptr<ID3D12Resource> proxyCbUploadRing;
	uint8_t* proxyCbMapped = nullptr;
	uint32_t proxyCbSlotStride = 0u;

	// Near-field depth-surface proxy (63*63*2 triangles unindexed float3 soup)
	static constexpr uint32_t kNearFieldTriangleCount = kProxyQuadDim * kProxyQuadDim * 2u;
	static constexpr uint32_t kNearFieldVertexCount = kNearFieldTriangleCount * 3u;
	winrt::com_ptr<ID3D12Resource> nearFieldVB;
	D3D12_RESOURCE_STATES nearFieldVBState = D3D12_RESOURCE_STATE_COMMON;
	winrt::com_ptr<ID3D12Resource> nearFieldBlas;
	uint64_t nearFieldBlasBytes = 0u;

	// Dynamic LOD terrain heightfield patch (64x64 indexed grid)
	static constexpr uint32_t kTerrainVertexCount = kProxyGridDim * kProxyGridDim;
	static constexpr uint32_t kTerrainIndexCount = kProxyQuadDim * kProxyQuadDim * 6u;
	static constexpr uint32_t kTerrainTriangleCount = kProxyQuadDim * kProxyQuadDim * 2u;
	winrt::com_ptr<ID3D12Resource> terrainVB;
	D3D12_RESOURCE_STATES terrainVBState = D3D12_RESOURCE_STATE_COMMON;
	winrt::com_ptr<ID3D12Resource> terrainIB;
	winrt::com_ptr<ID3D12Resource> terrainIBUpload;
	bool terrainIBUploaded = false;
	winrt::com_ptr<ID3D12Resource> terrainBlas;
	uint64_t terrainBlasBytes = 0u;

	// Shared unit icosahedron BLAS (20 triangles) instanced for WorldProxyPrimitive spheres
	static constexpr uint32_t kIcoVertexCount = 12u;
	static constexpr uint32_t kIcoIndexCount = 60u;
	static constexpr uint32_t kIcoTriangleCount = 20u;
	winrt::com_ptr<ID3D12Resource> icoVB;
	winrt::com_ptr<ID3D12Resource> icoIB;
	winrt::com_ptr<ID3D12Resource> icoUpload;
	bool icoGeoUploaded = false;
	winrt::com_ptr<ID3D12Resource> icoBlas;
	uint64_t icoBlasBytes = 0u;

	// Shared reusable scratch buffer for BLAS and TLAS builds
	winrt::com_ptr<ID3D12Resource> scratchBuffer;
	uint64_t scratchBytes = 0u;

	// TLAS + triple-buffered upload instance descriptor & material info buffers
	winrt::com_ptr<ID3D12Resource> tlasBuffer;
	uint64_t tlasBytes = 0u;
	std::array<winrt::com_ptr<ID3D12Resource>, kFrameRingSize> tlasInstanceUploadRing{};
	std::array<D3D12_RAYTRACING_INSTANCE_DESC*, kFrameRingSize> tlasInstanceMapped{};
	std::array<winrt::com_ptr<ID3D12Resource>, kFrameRingSize> instanceInfoUploadRing{};
	std::array<RTInstanceInfo*, kFrameRingSize> instanceInfoMapped{};
	uint32_t lastSubmittedRingIndex = 0u;

	// Cached Dynamic LOD static mesh BLASes & CPU staging helpers
	std::unordered_map<StaticMeshKey, StaticBlasEntry, StaticMeshKeyHash> staticBlasCache;
	std::vector<PendingStaticUpload> pendingStaticUploads;
	std::vector<CachedCoarseProxy> cachedCoarseProxies;
	winrt::com_ptr<ID3D11Buffer> d3d11StagingBuf;
	uint32_t d3d11StagingCapacity = 0u;

	std::string lastError;
	Stats stats{};
};
