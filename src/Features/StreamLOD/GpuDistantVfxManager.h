#pragma once

#include <d3d11.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "DistantTextureCache.h"
#include "HostBridge.h"
#include "StreamLodJobPool.h"
#include "streamlod/BosSwapCatalog.h"
#include "streamlod/BsaArchive.h"
#include "streamlod/NifLoader.h"
#include "streamlod/RuleCatalog.h"
#include "streamlod/SeasonSwapCatalog.h"
#include "streamlod/StaticObjectTypes.h"
#include "streamlod/Types.h"
#include "streamlod/WorldIndex.h"

namespace streamlod::adapter
{
class SeasonalModels;

// Byte-for-byte match with `DistantVfxVertex` in `DistantVfx.hlsl` (28 bytes).
struct DistantVfxVertex
{
	float posX = 0.0f;
	float posY = 0.0f;
	float posZ = 0.0f;
	std::uint32_t packedNormal = 0u; // Octahedral snorm16x2 (for BSEffectShaderProperty Fresnel falloff)
	float uvX = 0.0f;
	float uvY = 0.0f;
	std::uint32_t packedColor = 0xFFFFFFFFu;
};
static_assert(sizeof(DistantVfxVertex) == 28);

namespace DistantVfxMaterialFlags
{
constexpr std::uint32_t None = 0u;
constexpr std::uint32_t VertexColors = 1u << 0;
constexpr std::uint32_t DoubleSided = 1u << 1;
constexpr std::uint32_t Additive = 1u << 2;
constexpr std::uint32_t GreyscaleColor = 1u << 3;
constexpr std::uint32_t GreyscaleAlpha = 1u << 4;
constexpr std::uint32_t HasGreyscaleTex = 1u << 5;
constexpr std::uint32_t AlphaTest = 1u << 6;
constexpr std::uint32_t WaterSurface = 1u << 7; // Flat horizontal river rapids/foam sheets (Z-lift + active-cell pixel cut)
constexpr std::uint32_t UseFalloff = 1u << 8;   // SLSF1_Falloff Fresnel silhouette edge fade
constexpr std::uint32_t PureAdditive = 1u << 9; // NiAlphaProperty src=ONE (0), dst=ONE (0)
} // namespace DistantVfxMaterialFlags

// Byte-for-byte match with `cbuffer DistantVfxDrawParams : register(b1)` in `DistantVfx.hlsl` (96 bytes).
struct alignas(16) DistantVfxDrawCB
{
	std::uint32_t firstInstance = 0u;
	std::uint32_t materialFlags = 0u;
	std::uint32_t activeMaskLo = 0u;
	std::uint32_t activeMaskHi = 0u;

	float baseColor[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
	float scrollAndParams[4]{ 0.0f, 0.0f, 1.0f, 0.5f }; // xy=uvScroll, z=baseColorScale, w=lightingInfluence
	float rangeAndFade[4]{ 160000.0f, 2048.0f, 0.0f, 1.0f };
	float falloffData[4]{ 1.0f, 0.0f, 1.0f, 1.0f };     // x=startAngle, y=stopAngle, z=startOp, w=stopOp
	std::uint32_t cullFlags[3]{ 0u, 0u, 0u };
	float alphaTestThreshold = 0.5f;
};
static_assert(sizeof(DistantVfxDrawCB) == 96);
STATIC_ASSERT_ALIGNAS_16(DistantVfxDrawCB);

struct DistantVfxRenderInput
{
	ID3D11Buffer* renderParamsCB = nullptr; // StreamLOD::RenderParamsCB (b0)
	ID3D11Buffer* cellFadeCB = nullptr;     // StreamLOD::CellFadeCB (b2)
	ID3D11Buffer* perFrameCBOverride = nullptr;
	ActiveCellGrid activeCells{};
	FrustumPlanes frustum{};
	bool enableFrustumCull = true;
	bool enableActiveCellCull = true;
	bool reverseZ = false;
	bool forceManualReverseDS = false; // Bind depthTestRevZ_ directly when host ReverseZ auto-flip is inactive on current shadowState camera
	float maxDistance = 160000.0f;
	float minDistance = 2048.0f;
	float globalAlphaScale = 1.0f;
};

struct DistantVfxStats
{
	std::uint32_t totalInstances = 0u;
	std::uint32_t totalModels = 0u;
	std::uint32_t residentModels = 0u;
	std::uint32_t residentSubmeshes = 0u;
	std::uint32_t lastSubmittedDraws = 0u;
};

// Milestone 5B — Async-streamed distant VFX renderer (waterfalls, rapids, campfires, smoke plumes).
// Sorts instances contiguously by model so each resident VFX submesh submits 1 direct instanced draw
// with zero compute culling or indirect-args overhead (< 0.12 ms total GPU cost).
class GpuDistantVfxManager
{
public:
	/// The shared job pool must outlive this manager.
	explicit GpuDistantVfxManager(StreamLodJobPool& pool) :
		lane_(pool, 1u, [this] { return RunOne(); })
	{}
	~GpuDistantVfxManager();

	/** Inject before starting workers. The owner must outlive this manager. */
	void SetSharedTextureCache(DistantTextureCache* cache) { textureCache_ = cache ? cache : &privateTextureCache_; }

	void SetupResources();
	void ClearShaderCache();
	void Release();
	/** Discard queued uploads before the shared texture cache is retired. */
	void PauseForCacheClear() { StopWorker(); }

	bool BeginWorldspace(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		const WorldIndex& worldIndex,
		WorldspaceId worldspaceId,
		SeasonalModels& seasonalModels,
		std::span<const WorldPlacement> hybridFires,
		std::shared_ptr<const RuleCatalog> ruleCatalog = nullptr,
		const WorldspaceSection* worldspaceOverride = nullptr,
		const BosWorldspaceEvaluator* bosEval = nullptr);

	// Drains budgeted ready VFX mesh uploads and polls live EnableParent/disabled bits.
	bool Tick(ID3D11Device* device, ID3D11DeviceContext* ctx, float currentTimer, std::uint32_t maxUploads = 4u);

	// Renders all resident distant VFX submeshes (alpha-blended bucket, then additive bucket).
	bool Render(ID3D11DeviceContext* ctx, const DistantVfxRenderInput& input);

	[[nodiscard]] bool IsReady() const noexcept
	{
		return initialized_ && totalInstances_ > 0u && instancesBuf_ != nullptr;
	}
	[[nodiscard]] std::uint32_t GetTotalInstances() const noexcept { return totalInstances_; }
	[[nodiscard]] std::uint32_t GetResidentModels() const noexcept
	{
		return residentModels_.load(std::memory_order_relaxed);
	}
	[[nodiscard]] DistantVfxStats GetStats() const noexcept;

private:
	struct VfxEnableLink
	{
		std::uint32_t instanceIndex = 0u;
		FormId refFormId = kInvalidFormId;
		FormId enableParentFormId = kInvalidFormId;
		bool opposite = false;
		bool initiallyDisabled = false;
	};

	struct VfxPreparedSubmesh
	{
		std::vector<DistantVfxVertex> vertices;
		std::vector<std::uint32_t> indices;
		std::string sourceTexPath;
		std::string greyscaleTexPath;
		DistantTextureCache::Pending sourceDds;
		DistantTextureCache::Pending greyscaleDds;
		std::array<float, 4> baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
		std::array<float, 4> falloffData{ 1.0f, 0.0f, 1.0f, 1.0f };
		float uvScrollU = 0.0f;
		float uvScrollV = 0.0f;
		float baseColorScale = 1.0f;
		float lightingInfluence = 0.5f;
		float alphaTestThreshold = 0.5f;
		std::uint32_t materialFlags = DistantVfxMaterialFlags::None;
	};

	struct VfxPrepareJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t groupIndex = 0u;
		std::string modelPath;
		bool isHybridStatic = false;
		std::optional<float> uvScrollUOverride;
		std::optional<float> uvScrollVOverride;
	};

	struct VfxReadyJob
	{
		std::uint64_t generation = 0u;
		std::uint32_t groupIndex = 0u;
		std::vector<VfxPreparedSubmesh> submeshes;
	};

	struct ResidentVfxSubmesh
	{
		std::uint32_t groupIndex = 0u;
		std::uint32_t firstInstance = 0u;
		std::uint32_t instanceCount = 0u;
		std::uint32_t indexCount = 0u;
		float readyTime = 0.0f;
		Aabb worldBox{};
		std::unique_ptr<Buffer> vertexBuf;
		winrt::com_ptr<ID3D11Buffer> indexBuf;
		winrt::com_ptr<ID3D11ShaderResourceView> sourceSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> greyscaleSRV;
		std::array<float, 4> baseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
		std::array<float, 4> falloffData{ 1.0f, 0.0f, 1.0f, 1.0f };
		float uvScrollU = 0.0f;
		float uvScrollV = 0.0f;
		float baseColorScale = 1.0f;
		float lightingInfluence = 0.5f;
		float alphaTestThreshold = 0.5f;
		std::uint32_t materialFlags = DistantVfxMaterialFlags::None;
	};

	struct VfxModelGroup
	{
		std::string modelPath;
		std::uint32_t firstInstance = 0u;
		std::uint32_t instanceCount = 0u;
		bool isHybridStatic = false;
		Aabb worldBox{};
		std::optional<float> uvScrollUOverride;
		std::optional<float> uvScrollVOverride;
	};

	void StopWorker();
	bool RunOne();
	void UpdateVisibilityBitset(ID3D11DeviceContext* ctx, bool forceAll);
	ID3D11VertexShader* GetVfxVS(bool reverseZ);
	ID3D11PixelShader* GetVfxPS(bool reverseZ);

	bool initialized_ = false;
	bool cachedReverseZ_ = false;
	std::shared_ptr<const VirtualFileSystem> vfs_;
	std::uint32_t totalInstances_ = 0u;
	std::vector<VfxModelGroup> modelGroups_;
	std::vector<ResidentVfxSubmesh> residentSubmeshes_;

	std::unique_ptr<Buffer> instancesBuf_;
	std::unique_ptr<Buffer> visibilityBitsBuf_;
	std::vector<std::uint32_t> visibilityBitsCPU_;
	std::vector<VfxEnableLink> enableLinks_;
	std::size_t pollCursor_ = 0u;
	bool needsInitialSync_ = false;

	std::unique_ptr<ConstantBuffer> drawParamsCB_;
	winrt::com_ptr<ID3D11BlendState> alphaBlendState_;
	winrt::com_ptr<ID3D11BlendState> additiveBlendState_;
	winrt::com_ptr<ID3D11DepthStencilState> depthTestStdZ_;
	winrt::com_ptr<ID3D11DepthStencilState> depthTestRevZ_;
	winrt::com_ptr<ID3D11RasterizerState> rsSolid_;
	winrt::com_ptr<ID3D11RasterizerState> rsDoubleSided_;
	winrt::com_ptr<ID3D11SamplerState> linearWrapSampler_;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler_;
	winrt::com_ptr<ID3D11ShaderResourceView> fallbackWhiteSRV_;
	DistantTextureCache privateTextureCache_;
	DistantTextureCache* textureCache_ = &privateTextureCache_;

	ID3D11VertexShader* vfxVS_ = nullptr;
	ID3D11PixelShader* vfxPS_ = nullptr;

	mutable std::mutex queueMutex_;
	std::deque<VfxPrepareJob> prepareQueue_;
	std::deque<VfxReadyJob> readyQueue_;
	StreamLodJobPool::WorkLane lane_;
	std::atomic<std::uint64_t> generation_{ 0u };
	std::atomic<std::uint32_t> residentModels_{ 0u };
	std::atomic<std::uint32_t> lastSubmittedDraws_{ 0u };
};

} // namespace streamlod::adapter
