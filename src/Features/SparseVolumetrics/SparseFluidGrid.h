#pragma once

#include "Buffer.h"
#include "EmitterCatalog.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include <winrt/base.h>

/**
 * @brief Clean-room sparse active-brick 3D Eulerian combustion, smoke, steam, and mist fluid solver.
 *
 * Manages a virtual world-snapped 32x32x16 brick indirection table backed by a compact physical pool
 * of 128-512 active 16x16x16 voxel bricks packed into 3D atlases:
 *   - Velocity + Divergence ping-pong (R16G16B16A16_FLOAT)
 *   - Density / Temperature / Fuel / MediumTint ping-pong (R16G16B16A16_FLOAT)
 *   - Pressure ping-pong (R16_FLOAT)
 *
 * Dynamic LRU brick allocation ensures zero GPU compute is spent on empty air, dispatching strictly
 * over active bricks via DispatchIndirect (DX11 SM 5.0) or ExecuteIndirect on DX12Bridge's Async
 * Compute Queue (DX12 SM 6.6 via runtime DXC) with automatic seamless fallback.
 */
class SparseFluidGrid
{
public:
	static constexpr uint32_t kBrickSize = 16u;
	static constexpr uint32_t kVirtualBricksX = 32u;
	static constexpr uint32_t kVirtualBricksY = 32u;
	static constexpr uint32_t kVirtualBricksZ = 16u;
	static constexpr uint32_t kVirtualBrickCount = kVirtualBricksX * kVirtualBricksY * kVirtualBricksZ;
	static constexpr uint16_t kEmptyBrickId = 0xFFFFu;
	static constexpr uint32_t kBrickFlagClear = 1u << 16u;

	static constexpr uint32_t kMinBrickBudget = 128u;
	static constexpr uint32_t kMaxBrickBudget = 512u;
	static constexpr uint32_t kAtlasBricksX = 8u;
	static constexpr uint32_t kAtlasBricksY = 8u;
	static constexpr uint32_t kBricksPerLayer = kAtlasBricksX * kAtlasBricksY;  // 64

	/**
	 * @brief External 3D Wind Field descriptor matching TreeWind::GetWindFieldCBData() layout.
	 *
	 * Call SetExternalWindField(treeWind.GetWindFieldSRV(), params) each frame (or from integration hook)
	 * to couple fluid smoke, flames, and mist directly to Skyrim's live 3D curl-noise wind field.
	 */
	struct WindFieldParams
	{
		float4 originAndStrength{ 0.0f, 0.0f, 0.0f, 0.0f };    ///< xyz: wind volume world min corner, w: strength multiplier
		float4 invExtentAndEnabled{ 0.0f, 0.0f, 0.0f, 0.0f };  ///< xyz: 1.0 / wind volume world extent, w: 1.0 when active
		float4 globalWind{ 0.0f, 0.0f, 0.0f, 0.0f };           ///< xyz: live global wind velocity (m/s), w: gust intensity
	};

	/** @brief Simulation tuning parameters passed from SparseVolumetrics::Settings each frame. */
	struct SimParams
	{
		uint32_t brickBudget = 256u;
		float voxelSize = 10.0f;
		float fireIntensity = 1.35f;
		float smokeDensity = 1.15f;
		float selfShadowStrength = 0.85f;
		float windCoupling = 1.0f;
		float buoyancy = 135.0f;
		float vorticity = 1.8f;
		float dissipationRate = 0.55f;
		float coolingRate = 1.85f;
		uint32_t jacobiIterations = 6u;
		bool preferDX12AsyncCompute = true;
		bool hearthSmoke = false;
	};

	/** @brief Scene camera, depth, and lighting parameters for half-res volumetric raymarching. */
	struct RenderFrameInputs
	{
		ID3D11ShaderResourceView* depthSRV = nullptr;
		uint32_t fullWidth = 0u;
		uint32_t fullHeight = 0u;
		uint32_t activeWidth = 0u;
		uint32_t activeHeight = 0u;
		float3 eyePosWS{ 0.0f, 0.0f, 0.0f };
		float4x4 cameraViewProjInverse{};
		float4 cameraData{};
		float3 dirLightDirWS{ 0.0f, 0.0f, 1.0f };
		float3 dirLightColor{ 1.0f, 1.0f, 1.0f };
		float3 ambientColor{ 0.15f, 0.18f, 0.22f };
		float preExposure = 1.0f;
		float deltaTime = 1.0f / 60.0f;
		uint32_t frameIndex = 0u;
		bool inInterior = false;
		bool paused = false;
	};

	/** @brief Read-only diagnostic telemetry displayed in UI and Debug sections. */
	struct Telemetry
	{
		uint32_t brickCapacity = 0u;
		uint32_t activeBrickCount = 0u;
		uint32_t allocatedBrickCount = 0u;
		uint32_t newlyClearedCount = 0u;
		uint32_t evictedCount = 0u;
		uint32_t halfWidth = 0u;
		uint32_t halfHeight = 0u;
		float3 gridOriginWS{ 0.0f, 0.0f, 0.0f };
		float brickWorldSize = 160.0f;
		bool dx12AsyncActive = false;
		bool dx12ComputeQueueUsed = false;
		bool dx11ShadersOk = false;
		bool externalWindBound = false;
		std::string dx11CompileError;
		std::string dx12StatusDetail;
	};

	/** @brief Mirrors ActiveBrickGPU in Common.hlsli and DX12/FluidStep_SM66.cs.hlsl (16 bytes). */
	struct alignas(16) ActiveBrickGPU
	{
		uint32_t virtualX = 0u;
		uint32_t virtualY = 0u;
		uint32_t virtualZ = 0u;
		uint32_t physicalIdAndFlags = 0u;
	};
	static_assert(sizeof(ActiveBrickGPU) == 16);

	/** @brief Mirrors FluidEmitterGPU in Common.hlsli and DX12/FluidStep_SM66.cs.hlsl (64 bytes). */
	struct alignas(16) FluidEmitterGPU
	{
		float4 posGridAndRadius{};
		float4 velAndHeight{};
		float4 fuelTempDensityTint{};
		float4 turbKindPhaseFlags{};
	};
	static_assert(sizeof(FluidEmitterGPU) == 64);

	/** @brief Mirrors FluidColliderGPU in Common.hlsli and DX12/FluidStep_SM66.cs.hlsl (32 bytes). */
	struct alignas(16) FluidColliderGPU
	{
		float4 baseGridAndRadius{};
		float4 velAndHeight{};
	};
	static_assert(sizeof(FluidColliderGPU) == 32);

	/** @brief Mirrors FluidSimCB in Common.hlsli and DX12/FluidStep_SM66.cs.hlsl (192 bytes). */
	struct alignas(16) FluidSimCB
	{
		uint32_t gridBricks[4]{ kVirtualBricksX, kVirtualBricksY, kVirtualBricksZ, 0u };
		uint32_t atlasBricks[4]{ kAtlasBricksX, kAtlasBricksY, 4u, 256u };
		float4 voxelAndTime{};
		float4 emitterAndColliderCounts{};
		float4 combustionParams{};
		float4 decayParams{};
		float4 scaleParams{};
		float4 gridToWindOffset{};
		float4 windInvExtentAndStrength{};
		float4 globalWindAndGust{};
		uint32_t passParams[4]{ 0u, 0u, 0u, 0u };
		float4 gridExtentAndBrickSize{};
	};
	STATIC_ASSERT_ALIGNAS_16(FluidSimCB);
	static_assert(sizeof(FluidSimCB) == 192);

	/** @brief Mirrors FluidRaymarchCB in Common.hlsli and DX12/FluidRaymarch_SM66.cs.hlsl (256 bytes). */
	struct alignas(16) FluidRaymarchCB
	{
		float4x4 cameraViewProjInverse{};
		float4 cameraOriginGridAndVoxel{};
		float4 gridExtentAndInvVoxel{};
		uint32_t gridBricksAndActive[4]{ kVirtualBricksX, kVirtualBricksY, kVirtualBricksZ, 0u };
		uint32_t atlasBricksAndFrame[4]{ kAtlasBricksX, kAtlasBricksY, 4u, 0u };
		float4 halfDimAndFullDim{};
		float4 invHalfDimAndInvFullDim{};
		float4 cameraData{};
		float4 dirLightDirAndShadow{};
		float4 dirLightColorAndFire{};
		float4 ambientColorAndSmoke{};
		float4 renderParams{};
		float4 dynResAndFlags{};
	};
	STATIC_ASSERT_ALIGNAS_16(FluidRaymarchCB);
	static_assert(sizeof(FluidRaymarchCB) == 256);

	SparseFluidGrid();
	~SparseFluidGrid();

	SparseFluidGrid(const SparseFluidGrid&) = delete;
	SparseFluidGrid& operator=(const SparseFluidGrid&) = delete;

	/** @brief Allocates persistent samplers, constant buffers, and compiles SM 5.0 compute shaders. */
	void SetupResources();

	/** @brief Releases all compiled shaders and DX12 PSOs, then recompiles SM 5.0 compute shaders. */
	void ClearShaderCache();

	/** @brief Clears all active bricks and fluid history (e.g. on save load, teleport, or debug reset). */
	void ResetGrid();

	/** @brief Releases GPU pools when the feature is disabled to reclaim VRAM. */
	void ReleaseGPUResources();

	/** @brief Binds the external 3D Wind Field SRV and world-space parameters (e.g. from TreeWind). */
	void SetExternalWindField(ID3D11ShaderResourceView* a_windSRV, const WindFieldParams& a_params);

	/**
	 * @brief Advances sparse brick allocation, steps the 3D fluid solver, and raymarches half-res volumetrics.
	 * @return True if valid half-res volumetric output was produced for compositing this frame.
	 */
	bool StepAndRaymarch(
		const SimParams& a_simParams,
		const RenderFrameInputs& a_inputs,
		const std::vector<VolumetricEmitterCatalog::ActiveEmitter>& a_emitters,
		const std::vector<VolumetricEmitterCatalog::ActiveCollider>& a_colliders);

	/** @brief Returns true when all required DX11 SM 5.0 simulation and raymarch shaders compiled. */
	[[nodiscard]] bool ShadersOK() const;

	/** @brief Returns the half-res volumetric raymarch output SRV (RGBA16F: rgb=radiance, a=transmittance). */
	[[nodiscard]] ID3D11ShaderResourceView* GetVolumetricOutputSRV() const;
	[[nodiscard]] bool ContainsSmokeSource(const float3& a_world) const;
	[[nodiscard]] const WindFieldParams& GetWindParams() const { return externalWindParams; }
	[[nodiscard]] ID3D11ShaderResourceView* GetWindSRV() const { return externalWindSRV; }

	/** @brief Returns the half-res linear/native depth SRV paired with the volumetric raymarch output. */
	[[nodiscard]] ID3D11ShaderResourceView* GetHalfDepthSRV() const;

	/** @brief Returns the Texture2D wrapper for BUFFER_VIEWER_NODE_TITLE preview in DrawDebugSection(). */
	[[nodiscard]] Texture2D* GetPreviewTexture() const { return texPreview.get(); }

	/** @brief Returns the latest simulation and backend telemetry. */
	[[nodiscard]] Telemetry GetTelemetry() const { return telemetry; }

	/** @brief Quantizes a user brick budget into a valid multiple of 64 in [128, 512]. */
	static uint32_t QuantizeBrickBudget(uint32_t a_requested);

	/**
	 * @brief Diagnoses why a DX11 SM 5.0 Util::CompileShader call failed (missing file or exact FXC error line).
	 *
	 * Intended only for the error path when Util::CompileShader returns nullptr so debug UI can surface
	 * the failing shader filename and compiler message directly.
	 */
	[[nodiscard]] static std::string DescribeDX11CompileFailure(
		const wchar_t* a_path,
		const std::vector<std::pair<const char*, const char*>>& a_defines);

private:
	struct BrickSlot
	{
		uint16_t virtualX = 0u;
		uint16_t virtualY = 0u;
		uint16_t virtualZ = 0u;
		bool allocated = false;
		bool needsClear = false;
		uint64_t lastTouchedFrame = 0u;
	};

	struct DX12Resources;

	void CompileDX11Shaders();
	bool EnsureDX11PoolResources(uint32_t a_brickCapacity);
	bool EnsureHalfResTextures(uint32_t a_halfW, uint32_t a_halfH);
	void UpdateBrickAllocation(
		const float3& a_anchorWS,
		float a_voxelSize,
		uint32_t a_brickCapacity,
		const std::vector<VolumetricEmitterCatalog::ActiveEmitter>& a_emitters,
		const float3& a_windWorldVel,
		uint64_t a_simStep,
		bool a_simWillRun);
	uint16_t TouchOrAllocateBrick(int32_t a_vx, int32_t a_vy, int32_t a_vz, uint64_t a_simStep, const float3& a_playerBrickCoord);
	void FreeBrickSlot(uint16_t a_physId);
	void BuildGPUUploadLists(
		const std::vector<VolumetricEmitterCatalog::ActiveEmitter>& a_emitters,
		const std::vector<VolumetricEmitterCatalog::ActiveCollider>& a_colliders);
	bool ExecuteDX11StepAndRaymarch(
		const SimParams& a_simParams,
		const RenderFrameInputs& a_inputs,
		const FluidSimCB& a_simCB,
		const FluidRaymarchCB& a_rayCB);
	bool TryExecuteDX12AsyncStepAndRaymarch(
		const SimParams& a_simParams,
		const RenderFrameInputs& a_inputs,
		const FluidSimCB& a_simCB,
		const FluidRaymarchCB& a_rayCB);
	void CopyHalfResDepthDX11(
		ID3D11DeviceContext* a_context,
		ID3D11ShaderResourceView* a_fullDepthSRV,
		ID3D11UnorderedAccessView* a_outHalfDepthUAV,
		const FluidRaymarchCB& a_rayCB);
	void ReleaseDX12Resources(bool a_waitForGpu);

	// CPU-side sparse virtual indirection table and LRU brick pool
	std::array<uint16_t, kVirtualBrickCount> indirectionCPU{};
	std::vector<BrickSlot> brickSlots;
	std::vector<uint16_t> freeBrickStack;
	std::vector<ActiveBrickGPU> activeBricksCPU;
	std::vector<FluidEmitterGPU> emittersCPU;
	std::vector<FluidColliderGPU> collidersCPU;

	bool hasGridOrigin = false;
	int32_t originBrickX = 0;
	int32_t originBrickY = 0;
	int32_t originBrickZ = 0;
	float lastVoxelSize = 10.0f;
	uint32_t poolCapacity = 0u;
	uint64_t simStepCounter = 0u;
	double simClockSec = 0.0;
	bool lastFrameUsedDX12 = false;
	bool forceResetAllBricks = true;

	// External 3D Wind Field binding (non-owning SRV refreshed per frame or persistent)
	ID3D11ShaderResourceView* externalWindSRV = nullptr;
	WindFieldParams externalWindParams{};

	// DX11 SM 5.0 3D sparse brick pools
	std::array<std::unique_ptr<Texture3D>, 2> texVelocity;
	std::array<std::unique_ptr<Texture3D>, 2> texState;
	std::array<std::unique_ptr<Texture3D>, 2> texPressure;
	std::unique_ptr<Texture3D> texIndirection;
	uint32_t velReadIdx = 0u;
	uint32_t stateReadIdx = 0u;
	uint32_t pressReadIdx = 0u;

	// DX11 dynamic structured buffers & DispatchIndirect args buffer
	std::unique_ptr<Buffer> bufActiveBricks;
	std::unique_ptr<Buffer> bufSmokeBounds;
	std::unique_ptr<Buffer> bufEmitters;
	std::unique_ptr<Buffer> bufColliders;
	std::unique_ptr<Buffer> bufDispatchArgs;
	std::unique_ptr<ConstantBuffer> cbSim;
	std::unique_ptr<ConstantBuffer> cbRaymarch;

	// Half-res raymarch output & depth (DX11 path + Debug preview copy)
	std::unique_ptr<Texture2D> texHalfVolumetric;
	std::unique_ptr<Texture2D> texHalfDepth;
	std::unique_ptr<Texture2D> texPreview;
	uint32_t allocatedHalfW = 0u;
	uint32_t allocatedHalfH = 0u;

	winrt::com_ptr<ID3D11SamplerState> pointClampSampler;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;

	// DX11 SM 5.0 compute shaders
	winrt::com_ptr<ID3D11ComputeShader> injectCS;
	winrt::com_ptr<ID3D11ComputeShader> advectCombustCS;
	winrt::com_ptr<ID3D11ComputeShader> divergenceCS;
	winrt::com_ptr<ID3D11ComputeShader> jacobiCS;
	winrt::com_ptr<ID3D11ComputeShader> projectCS;
	winrt::com_ptr<ID3D11ComputeShader> raymarchCS;
	winrt::com_ptr<ID3D11ComputeShader> smokeBoundsCS;
	winrt::com_ptr<ID3D11ComputeShader> copyDepthCS;

	// Optional DX12 SM 6.6 Async Compute backend resources
	std::unique_ptr<DX12Resources> dx12;
	ID3D11ShaderResourceView* activeVolOutputSRV = nullptr;
	ID3D11ShaderResourceView* activeHalfDepthSRV = nullptr;

	Telemetry telemetry{};
};
