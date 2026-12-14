#pragma once

#include <d3d11.h>

#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

class Buffer;

namespace streamlod
{
	namespace adapter
	{
		class GpuCullPipeline;
		class GpuStaticObjectManager;
		class GpuTerrainManager;
	}  // namespace adapter

	/**
 * @brief Compact 32-byte world-space coarse geometry proxy primitive for GPU ray/sphere tracing.
 *
 * Byte layout matches HLSL `StructuredBuffer<WorldProxyPrimitive>` consumed by
 * `RadianceCascadesGI` (Phase 2A far-field world tracing) and Phase 3 DXR acceleration builders.
 */
	struct alignas(16) WorldProxyPrimitive
	{
		float4 centerRadius{ 0.0f, 0.0f, 0.0f, 0.0f };       ///< xyz = absolute Skyrim world position, w = bounding sphere radius
		float4 albedoEmissive{ 0.25f, 0.25f, 0.25f, 0.0f };  ///< rgb = linear macro albedo, w = emissive luminance scale
	};
	static_assert(sizeof(WorldProxyPrimitive) == 32u, "WorldProxyPrimitive must be 32 bytes (2 x float4)");
	static_assert(alignof(WorldProxyPrimitive) == 16u, "WorldProxyPrimitive must be 16-byte aligned");

	/**
 * @brief Read-only CPU/GPU mesh reference into StreamLOD's resident static Mega-VB/Mega-IB slabs.
 *
 * Allows Phase 3 DXR BLAS/TLAS builders to ingest resident static mountains, cliffs, and
 * architecture directly from GPU buffers (24-byte `PackedStaticVertex`, 32-bit uint indices)
 * without re-parsing NIF files or duplicating geometry VRAM.
 */
	struct WorldProxyMeshRef
	{
		ID3D11Buffer* vertexBuffer = nullptr;                   ///< Mega-VB slab (`PackedStaticVertex`, stride = 24)
		ID3D11Buffer* indexBuffer = nullptr;                    ///< Mega-IB slab (`DXGI_FORMAT_R32_UINT`, stride = 4)
		std::uint32_t vertexStride = 24u;                       ///< Byte stride of `PackedStaticVertex`
		std::uint32_t baseVertex = 0u;                          ///< Base vertex offset inside `vertexBuffer`
		std::uint32_t vertexCount = 0u;                         ///< Vertex count belonging to this submesh
		std::uint32_t startIndex = 0u;                          ///< Start index offset inside `indexBuffer`
		std::uint32_t indexCount = 0u;                          ///< Index count for the selected LOD tier
		std::uint32_t lodTier = 0u;                             ///< 0 = Near LOD0, 1 = Mid LOD1, 2 = Ultra-Far LOD2
		std::uint32_t variantId = 0xFFFFFFFFu;                  ///< Static variant identifier in active worldspace
		std::uint32_t materialFlags = 0u;                       ///< `StaticMeshMaterialFlags` bitmask
		float4 boundCenterRadius{ 0.0f, 0.0f, 0.0f, 0.0f };     ///< Local framing sphere (xyz = center, w = radius)
		float4 albedoEmissive{ 0.30f, 0.30f, 0.30f, 0.0f };     ///< Representative linear albedo (rgb) + emissive (w)
		ID3D11Buffer* instanceBuffer = nullptr;                 ///< Shared `GpuStaticInstanceData` (64B stride) buffer
		std::uint32_t instanceOffset = 0u;                      ///< Instance range start in static visible/instance pool
		std::uint32_t instanceCapacity = 0u;                    ///< Instance capacity for this variant
		float4x4 representativeTransform = float4x4::Identity;  ///< Representative world transform (Scale * RotXYZ * Trans)
		float4 worldBoundsMin{ 0.0f, 0.0f, 0.0f, 0.0f };        ///< Conservative world-space AABB minimum
		float4 worldBoundsMax{ 0.0f, 0.0f, 0.0f, 0.0f };        ///< Conservative world-space AABB maximum
	};

	/**
 * @brief Stable, zero-copy per-frame snapshot of StreamLOD's resident world geometry proxy.
 *
 * Returned by `StreamLOD::GetWorldSceneProxy()` for downstream consumers (`RadianceCascadesGI`,
 * Phase 3 DXR BLAS/TLAS). All raw D3D11 pointers and `meshRefs` remain valid on the render
 * thread for the duration of the current frame.
 */
	struct WorldSceneProxySnapshot
	{
		bool valid = false;

		// CDLOD terrain heightfield + macro/RVT surface albedo
		ID3D11ShaderResourceView* terrainHeightSRV = nullptr;    ///< `R16_UNORM` worldspace elevation atlas
		ID3D11ShaderResourceView* terrainAlbedoSRV = nullptr;    ///< RVT macro albedo (or stitched VCLR fallback)
		ID3D11ShaderResourceView* terrainNormalSRV = nullptr;    ///< `R8G8_UNORM` world-space terrain normals
		float4 terrainOriginAndScale{ 0.0f, 0.0f, 0.0f, 0.0f };  ///< `(originX, originY, invExtentX, invExtentY)` in world units
		float2 terrainHeightMinMax{ 0.0f, 0.0f };                ///< `(minHeight, maxHeight)` in world units

		// Coarse world-space proxy primitives (mountains, static architecture, tree canopies)
		ID3D11ShaderResourceView* proxyBoundsSRV = nullptr;  ///< `StructuredBuffer<WorldProxyPrimitive>` (32B/entry)
		std::uint32_t proxyPrimitiveCount = 0u;
		std::span<const WorldProxyPrimitive> proxyPrimitives{};  ///< CPU mirror of this revision, valid on this frame's render thread.
		float2 proxyCameraXY{};

		// Resident GPU mesh & instance stream references for Phase 3 DXR BLAS/TLAS
		ID3D11ShaderResourceView* staticInstancesSRV = nullptr;
		std::uint32_t staticInstanceCount = 0u;
		ID3D11ShaderResourceView* treeInstancesSRV = nullptr;
		std::uint32_t treeInstanceCount = 0u;
		std::span<const WorldProxyMeshRef> meshRefs{};

		// Monotonic revision counters for O(1) dirty detection by downstream passes
		std::uint64_t terrainRevision = 0u;
		std::uint64_t proxyRevision = 0u;
		std::uint64_t meshRevision = 0u;
		WorldspaceId worldspaceId = kInvalidFormId;
	};

	/**
 * @brief Diagnostic statistics for `WorldSceneProxy` surfaced in StreamLOD's Debug section.
 */
	struct WorldSceneProxyStats
	{
		bool valid = false;
		bool terrainReady = false;
		bool macroAlbedoReady = false;
		std::uint32_t proxyPrimitiveCount = 0u;
		std::uint32_t proxyCapacity = 0u;
		std::uint32_t staticPrimitiveCount = 0u;
		std::uint32_t treeCanopyPrimitiveCount = 0u;
		std::uint32_t meshRefCount = 0u;
		std::uint32_t totalIndexedStatics = 0u;
		std::uint32_t totalIndexedTreeClusters = 0u;
		std::uint64_t terrainRevision = 0u;
		std::uint64_t proxyRevision = 0u;
		std::uint64_t meshRevision = 0u;
		std::uint64_t gpuBytes = 0u;
	};

	namespace adapter
	{
		/**
 * @brief Incremental shared world geometry proxy manager owned by `StreamLOD`.
 *
 * Exposes StreamLOD's resident terrain heightfield/RVT albedo, camera-centered coarse proxy
 * spheres (`StructuredBuffer<WorldProxyPrimitive>`), and resident static Mega-VB/IB mesh
 * references with budgeted, zero-stall updates.
 */
		class WorldSceneProxy
		{
		public:
			static constexpr std::uint32_t kDefaultMaxPrimitives = 4096u;
			static constexpr std::uint32_t kMinPrimitives = 256u;
			static constexpr std::uint32_t kMaxPrimitives = 8192u;

			/** @brief Allocates the dynamic GPU `WorldProxyPrimitive` buffer. */
			void SetupResources(std::uint32_t maxPrimitives = kDefaultMaxPrimitives);

			/** @brief Releases all GPU and CPU proxy resources. */
			void Release();

			/** @brief Clears worldspace-specific proxy data (e.g., entering an interior). */
			void ResetWorldspace();

			/**
	 * @brief Incrementally updates terrain SRVs, coarse proxy buffer, and DXR mesh references.
	 *
	 * Rebuilds `proxyBoundsBuf_` only when the worldspace changes, the camera moves beyond
	 * the refresh threshold, or new streaming geometry/surfel albedos settle (budgeted,
	 * zero per-frame stall).
	 *
	 * @param modelMeanAlbedos Optional per-`modelIndex` linear canopy albedo table (`w > 0` = valid)
	 *                         supplied by `GpuSurfelBaker` once tree models are analytically baked.
	 * @param surfelAlbedoRevision Monotonic counter bumped when `modelMeanAlbedos` gains new entries.
	 */
			void Update(
				ID3D11Device* device,
				ID3D11DeviceContext* ctx,
				const Vec3& cameraPos,
				float queryRadius,
				std::uint32_t frameCount,
				bool enabled,
				const GpuTerrainManager& terrainManager,
				const GpuStaticObjectManager& staticManager,
				const GpuCullPipeline& treeCullPipeline,
				std::span<const Vec4> modelMeanAlbedos = {},
				std::uint64_t surfelAlbedoRevision = 0u);

			/** @brief Returns a zero-copy snapshot of the current world scene proxy state. */
			[[nodiscard]] WorldSceneProxySnapshot GetSnapshot() const noexcept;

			/** @brief Also gather resident mesh references for the DXR build on the render thread. */
			[[nodiscard]] WorldSceneProxySnapshot GetRayTracingSnapshot(const GpuStaticObjectManager& staticManager);

			/** @brief Returns diagnostic counts and VRAM metrics for the Debug section. */
			[[nodiscard]] WorldSceneProxyStats GetStats() const noexcept;

		private:
			struct IndexedProxyItem
			{
				float centerX = 0.0f;
				float centerY = 0.0f;
				float centerZ = 0.0f;
				float radius = 64.0f;
				float albedoR = 0.25f;
				float albedoG = 0.25f;
				float albedoB = 0.25f;
				float emissive = 0.0f;
				std::uint32_t modelIndex = 0xFFFFFFFFu;
				std::uint8_t kind = 0u;  // 0 = static/mountain, 1 = tree canopy cluster
				std::uint8_t isLandmark = 0u;
			};

			struct SpatialTileSpan
			{
				std::uint64_t tileKey = 0u;
				std::uint32_t firstItem = 0u;
				std::uint32_t itemCount = 0u;
			};

		public:
			struct SpatialIndex
			{
				std::vector<IndexedProxyItem> items;
				std::vector<SpatialTileSpan> tiles;
				std::uint32_t staticCount = 0u;
				std::uint32_t treeClusterCount = 0u;
			};

			/** @brief Indexes architecture and tree canopies without accessing any render state. */
			[[nodiscard]] static SpatialIndex BuildIndex(
				const WorldIndex& worldIndex,
				const WorldspaceSection& ws,
				std::span<const GpuInstanceData> treeInstances);
			void BeginWorldspace(WorldspaceId worldspaceId, SpatialIndex index);

		private:
			bool EnsureProxyBuffer(ID3D11Device* device, std::uint32_t capacity);
			void RebuildProxyPrimitives(
				ID3D11Device* device,
				ID3D11DeviceContext* ctx,
				const Vec3& cameraPos,
				float queryRadius,
				std::span<const Vec4> modelMeanAlbedos);
			void RefreshMeshRefs(const GpuStaticObjectManager& staticManager);

			bool initialized_ = false;
			WorldspaceId worldspaceId_ = kInvalidFormId;

			// Dynamic GPU StructuredBuffer<WorldProxyPrimitive>
			std::unique_ptr<Buffer> proxyBoundsBuf_;
			std::uint32_t proxyCapacity_ = kDefaultMaxPrimitives;

			// Flattened 2x2-cell (8192u) spatial index for O(local tiles) camera queries
			std::vector<IndexedProxyItem> indexedItems_;
			std::vector<SpatialTileSpan> spatialTiles_;
			std::uint32_t totalIndexedStatics_ = 0u;
			std::uint32_t totalIndexedTreeClusters_ = 0u;

			// Active GPU-mirrored primitives & DXR mesh references
			std::vector<WorldProxyPrimitive> primitivesCPU_;
			std::vector<WorldProxyMeshRef> meshRefsCPU_;
			std::uint32_t activeStaticPrimitives_ = 0u;
			std::uint32_t activeTreeCanopyPrimitives_ = 0u;

			// Incremental refresh & revision tracking
			bool proxyDirty_ = true;
			bool hasLastBuildCam_ = false;
			Vec3 lastBuildCamPos_{};
			float lastQueryRadius_ = 0.0f;
			std::uint32_t lastBuildFrame_ = 0u;
			std::uint64_t lastTerrainAtlasGen_ = 0u;
			bool lastMacroAlbedoReady_ = false;
			std::uint64_t lastStaticGeoRev_ = 0u;
			std::uint64_t lastProxySurfelRev_ = 0u;
			std::uint64_t proxySerial_ = 0u;  // Unique even across worldspace resets.

			WorldSceneProxySnapshot snapshot_{};
		};

	}  // namespace adapter
}  // namespace streamlod
