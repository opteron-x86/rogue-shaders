#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <vector>

#include "HostBridge.h"
#include "StreamLodJobPool.h"
#include "TreeVariant.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/DiskCache.h"
#include "streamlod/NifLoader.h"
#include "streamlod/PbrCatalog.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
	// Material bit flags stored in upper 8 bits of `GpuGaussianSurfel::packedMaterial`.
	// MUST match `features/Stream LOD/Shaders/StreamLOD/GaussianSurfel.hlsl`.
	namespace SurfelMaterialFlags
	{
		inline constexpr std::uint32_t None = 0u;
		inline constexpr std::uint32_t Foliage = 1u << 0;
		inline constexpr std::uint32_t DoubleSided = 1u << 1;
		inline constexpr std::uint32_t TruePbr = 1u << 2;
		inline constexpr std::uint32_t WoodTrunk = 1u << 3;
	}  // namespace SurfelMaterialFlags

	// Compact 32-byte oriented 2D Gaussian Surfel uploaded to `StructuredBuffer<GpuGaussianSurfel>`.
	// Byte layout MUST match `features/Stream LOD/Shaders/StreamLOD/GaussianSurfel.hlsl`.
	struct alignas(16) GpuGaussianSurfel
	{
		float posX = 0.0f;      ///< Model-space surfel center X (NIF units)
		float posY = 0.0f;      ///< Model-space surfel center Y (NIF units)
		float posZ = 0.0f;      ///< Model-space surfel center Z (NIF units)
		float radiusU = 16.0f;  ///< Major semi-axis radius along tangent U (NIF units)

		std::uint32_t packedNormalOct = 0u;               ///< Unit normal N packed as octahedral snorm16x2
		std::uint32_t packedTangentAspect = 0u;           ///< Low 16: tangent angle phi [0, 2pi) in Duff ONB; High 16: aspect radiusV/radiusU
		std::uint32_t packedAlbedoOpacity = 0xFFFFFFFFu;  ///< RGBA8_UNORM: sRGB albedo (RGB) + peak Gaussian opacity (A)
		std::uint32_t packedMaterial = 0u;                ///< R8=roughness, G8=translucency, B8=canopyAO, A8=SurfelMaterialFlags
	};
	static_assert(sizeof(GpuGaussianSurfel) == 32u, "GpuGaussianSurfel must be 32 bytes (2 x float4)");
	STATIC_ASSERT_ALIGNAS_16(GpuGaussianSurfel);

	// Per-model GPU surfel metadata uploaded to `StructuredBuffer<GpuSurfelModelMeta>`.
	// Intentionally binary-compatible with `GpuImpostorModelMeta` at `boundCenterAndRadius`,
	// `readyTime`, and `flags` (bit 0 = STREAMLOD_META_READY) so `CullInstances.cs.hlsl` and
	// `Tree3D.hlsl` work seamlessly with zero shader divergence.
	struct alignas(16) GpuSurfelModelMeta
	{
		float boundCenterX = 0.0f;
		float boundCenterY = 0.0f;
		float boundCenterZ = 0.0f;
		float boundRadius = 1.0f;

		std::uint32_t surfelOffset = 0u;  ///< Start element in global `StructuredBuffer<GpuGaussianSurfel>`
		std::uint32_t surfelCount = 0u;   ///< Active surfel count for this tree model
		float readyTime = 0.0f;           ///< `SharedData::Timer` when model became resident
		std::uint32_t flags = 0u;         ///< bit 0 = ready, bit 1 = truePbr, bit 2 = hasWoodTrunk
	};
	static_assert(sizeof(GpuSurfelModelMeta) == 32u, "GpuSurfelModelMeta must be 32 bytes (2 x float4)");
	STATIC_ASSERT_ALIGNAS_16(GpuSurfelModelMeta);

	// Constant buffer bound to `cbuffer SurfelDrawParams : register(b1)` in `GaussianSurfel.hlsl`.
	struct alignas(16) SurfelDrawParamsCB
	{
		float surfelScale = 1.0f;           ///< User radius scale multiplier (0.5..2.0)
		float alphaBoost = 1.15f;           ///< Opacity multiplier for stochastic coverage tuning
		float lodThinStartDist = 28000.0f;  ///< Distance where vertex-shader importance thinning starts
		float lodThinEndDist = 140000.0f;   ///< Distance where thinning reaches minimum macro surfel floor

		std::uint32_t maxSurfelsPerTree = 256u;  ///< Per-tree surfel budget ceiling
		std::uint32_t minFarSurfels = 24u;       ///< Horizon macro surfel floor (preserves skyline silhouettes)
		std::uint32_t drawFlags = 0u;            ///< bit 0 = hybridSkipNearWood, bit 1 = temporalStochasticJitter
		float grazingTiltStrength = 0.45f;       ///< Grazing-angle tangent stabilization for thin edge-on foliage

		float minScreenRadiusPx = 0.85f;  ///< Sub-pixel screen radius floor to prevent distant sparkle/holes
		float projScale = 1080.0f;        ///< Vertical projection scale (pixels)
		float pad0 = 0.0f;
		float pad1 = 0.0f;
	};
	static_assert(sizeof(SurfelDrawParamsCB) == 48u, "SurfelDrawParamsCB must be 48 bytes (3 x float4)");
	STATIC_ASSERT_ALIGNAS_16(SurfelDrawParamsCB);

	// Binary DDC format (`StreamLOD/DDC/surfels/<hh>/<hash>.srf`) storing analytically distilled
	// 2D Gaussian Surfels + trunk/foliage split diagnostics with distinct magic ("SSRF").
	struct SurfelAssetBlob
	{
		static constexpr std::uint32_t kMagic = 0x46525353u;  // "SSRF"
		static constexpr std::uint32_t kVersion = 1u;

		BoundingSphere framingSphere{};
		bool isTruePbr = false;
		bool hasWoodTrunk = false;
		std::uint32_t foliageSurfelCount = 0u;
		std::uint32_t woodSurfelCount = 0u;
		std::uint32_t simplifiedTrunkTriangles = 0u;
		std::array<float, 3> meanLinearAlbedo{ 0.12f, 0.17f, 0.08f };
		std::vector<GpuGaussianSurfel> surfels;

		[[nodiscard]] std::vector<std::uint8_t> Serialize() const;
		[[nodiscard]] static std::optional<SurfelAssetBlob> Deserialize(std::span<const std::uint8_t> bytes);
	};

	struct SurfelBakeConfig
	{
		std::uint32_t targetSurfelsPerTree = 256u;  ///< 128 (Performance), 256 (Balanced), 512 (High)
		std::uint32_t maxModels = 512u;             ///< Max unique tree species resident in surfel pool
		std::uint32_t maxUploadsPerFrame = 8u;      ///< Budgeted render-thread GPU upload cap
		float minTreeSpan = 200.0f;                 ///< Skip tiny <200u harvestable shrubs/flora
		std::filesystem::path ddcRoot = "Data\\SKSE\\Plugins\\StreamLOD\\DDC";
	};

	struct SurfelBakerStats
	{
		std::uint32_t totalModelsQueued = 0u;
		std::uint32_t residentModels = 0u;
		std::uint32_t totalSurfelsResident = 0u;
		std::uint32_t totalFoliageSurfels = 0u;
		std::uint32_t totalWoodSurfels = 0u;
		std::uint32_t cacheHits = 0u;
		std::uint32_t bakedOnCpu = 0u;
		std::uint32_t skippedSmallOrEmpty = 0u;
		std::uint32_t pendingPrepare = 0u;
		std::uint32_t pendingUpload = 0u;
		std::uint32_t surfelPoolCapacity = 0u;
		std::uint32_t targetSurfelsPerTree = 0u;
		float avgBakeMs = 0.0f;
		std::uint64_t gpuBytes = 0u;
	};

	/**
 * @brief Background CPU analytical Mesh-to-2D-Gaussian-Surfel baker + GPU pool & DDC manager.
 *
 * Mirrors `GpuImpostorBaker`'s streaming lane and content-addressed DDC
 * architecture (`StreamLOD/DDC/surfels/<hh>/<hash>.srf`), distilling Skyrim tree NIFs +
 * diffuse/RMAOS textures into compact 32-byte oriented 2D Gaussian surfels in ~10-50 ms
 * on CPU with zero offline DynDOLOD or ML dependencies.
 */
	class GpuSurfelBaker
	{
	public:
		/// The shared job pool must outlive this manager.
		explicit GpuSurfelBaker(StreamLodJobPool& pool) :
			lane_(pool, 1u, [this] { return RunOne(); })
		{}
		~GpuSurfelBaker();

		/** @brief Initializes DiskCache and persistent GPU buffers/constant buffers. */
		void SetupResources(const SurfelBakeConfig& config = {});

		/** @brief Clears any cached shaders (none owned directly; kept for uniform lifecycle). */
		void ClearShaderCache();

		/** @brief Stops background worker and releases all GPU and CPU allocations. */
		void Release();

		/** @brief Stops worker and flushes queues before clearing DDC files on disk. */
		void PauseForCacheClear();

		/**
	 * @brief Starts async DDC lookup / analytical CPU surfel distillation for active worldspace trees.
	 *
	 * Shares a surfel slice only when both the NIF path and MODS textures match.
	 */
		bool BeginWorldspaceModels(
			ID3D11Device* device,
			std::shared_ptr<const VirtualFileSystem> vfs,
			std::shared_ptr<const TruePbrCatalog> pbrCatalog,
			const std::vector<IndexedBaseModel>& allModels,
			const std::vector<StaticModelExtra>& staticExtras,
			TreeTextureSets textureSets,
			const std::vector<std::uint32_t>& activeModelIndices,
			const SurfelBakeConfig& config);

		/**
	 * @brief Drains budgeted ready surfel blobs onto the GPU pool on the render thread.
	 * @return True if at least one new tree model became resident this frame.
	 */
		bool Tick(
			ID3D11Device* device,
			ID3D11DeviceContext* ctx,
			float currentTimer,
			std::uint32_t maxUploadsThisFrame);

		/**
	 * @brief Prepares `DrawInstancedIndirect` args by copying `InstanceCount` on the GPU from
	 *        `treeCullIndirectArgsBuf` (byte offset 4) and setting `VertexCountPerInstance = maxSurfels * 6`.
	 */
		bool PrepareIndirectDrawArgs(
			ID3D11DeviceContext* ctx,
			ID3D11Buffer* treeCullIndirectArgsBuf,
			std::uint32_t activeSurfelBudget);

		/** @brief Updates the `SurfelDrawParams` constant buffer (`b1`). */
		void UpdateDrawParams(const SurfelDrawParamsCB& params);

		[[nodiscard]] bool IsReady() const noexcept
		{
			return initialized_ && surfelPoolCapacity_ > 0u && surfelPoolBuf_ && modelMetaBuf_ && indirectArgsBuf_;
		}
		[[nodiscard]] std::uint32_t GetResidentModelCount() const noexcept
		{
			return residentModels_.load(std::memory_order_relaxed);
		}
		[[nodiscard]] ID3D11ShaderResourceView* GetSurfelPoolSRV() const noexcept
		{
			return surfelPoolBuf_ ? surfelPoolBuf_->srv.get() : nullptr;
		}
		[[nodiscard]] ID3D11ShaderResourceView* GetModelMetaSRV() const noexcept
		{
			return modelMetaBuf_ ? modelMetaBuf_->srv.get() : nullptr;
		}
		[[nodiscard]] ID3D11Buffer* GetIndirectArgsBuffer() const noexcept
		{
			return indirectArgsBuf_.get();
		}
		[[nodiscard]] ID3D11Buffer* GetDrawParamsCB() const noexcept
		{
			return drawParamsCB_ ? drawParamsCB_->CB() : nullptr;
		}
		[[nodiscard]] std::span<const Vec4> GetModelMeanAlbedos() const noexcept
		{
			return modelMeanAlbedosCPU_;
		}
		[[nodiscard]] std::uint64_t GetAlbedoRevision() const noexcept
		{
			return albedoRevision_;
		}
		[[nodiscard]] SurfelBakerStats GetStats() const;

	private:
		// Each in-flight job owns its generation's immutable inputs. Replacing
		// the queue never invalidates data being read by an in-flight bake.
		struct BakeInputs
		{
			SurfelBakeConfig config;
			std::shared_ptr<const VirtualFileSystem> vfs;
			std::shared_ptr<const TruePbrCatalog> pbr;
			DiskCache cache;
			std::stop_token stop;
		};

		struct PrepareJob
		{
			std::shared_ptr<const BakeInputs> inputs;
			std::uint64_t generation = 0u;
			std::uint32_t slotIndex = 0u;
			std::string modelPath;
			TreeTextureOverrides overrides;
			std::vector<std::uint32_t> targetModelIndices;
		};

		struct ReadyUploadJob
		{
			std::uint64_t generation = 0u;
			std::uint32_t slotIndex = 0u;
			std::vector<std::uint32_t> targetModelIndices;
			SurfelAssetBlob blob;
			bool fromCache = false;
			double bakeMs = 0.0;
		};

		void StopWorker();
		bool RunOne();
		void ProcessPrepareJob(PrepareJob&& job);

		bool AllocatePoolBuffers(ID3D11Device* device, std::uint32_t modelCount, std::uint32_t slotCount, std::uint32_t surfelsPerSlot);
		void UploadModelMetaBuffer(ID3D11DeviceContext* ctx);
		bool UploadReadyModel(ID3D11DeviceContext* ctx, const ReadyUploadJob& job, float currentTimer);

		SurfelBakeConfig config_{};
		std::stop_source bakeStop_;

		bool initialized_ = false;
		bool metaDirty_ = false;
		std::uint32_t slotCapacity_ = 0u;
		std::uint32_t surfelsPerSlot_ = 256u;
		std::uint32_t surfelPoolCapacity_ = 0u;
		std::uint32_t lastArgsVertexCount_ = 0u;

		std::unique_ptr<Buffer> surfelPoolBuf_;
		std::vector<GpuSurfelModelMeta> modelMetaCPU_;
		std::unique_ptr<Buffer> modelMetaBuf_;
		winrt::com_ptr<ID3D11Buffer> indirectArgsBuf_;
		std::unique_ptr<ConstantBuffer> drawParamsCB_;

		// Per-model linear mean albedo table (`w = 1.0f` when baked) consumed by `WorldSceneProxy`
		std::vector<Vec4> modelMeanAlbedosCPU_;
		std::uint64_t albedoRevision_ = 0u;

		mutable std::mutex queueMutex_;
		std::deque<PrepareJob> prepareQueue_;
		std::deque<ReadyUploadJob> uploadQueue_;
		StreamLodJobPool::WorkLane lane_;
		std::atomic<std::uint64_t> generation_{ 0u };

		std::atomic<std::uint32_t> totalModelsQueued_{ 0u };
		std::atomic<std::uint32_t> residentModels_{ 0u };
		std::atomic<std::uint32_t> totalSurfelsResident_{ 0u };
		std::atomic<std::uint32_t> totalFoliageSurfels_{ 0u };
		std::atomic<std::uint32_t> totalWoodSurfels_{ 0u };
		std::atomic<std::uint32_t> cacheHits_{ 0u };
		std::atomic<std::uint32_t> bakedOnCpu_{ 0u };
		std::atomic<std::uint32_t> skippedSmall_{ 0u };
		std::atomic<std::uint64_t> totalBakeUs_{ 0u };
		std::atomic<bool> warnedDdcWriteFail_{ false };
	};

}  // namespace streamlod::adapter
