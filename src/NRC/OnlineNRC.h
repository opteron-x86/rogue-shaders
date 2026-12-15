#pragma once

#include "Utils/AsyncShaderSet.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "Buffer.h"

namespace nrc
{
	// Shared neural architecture constants (mirrored in NRCCommon.hlsli and DX12 SM 6.6 shaders)
	inline constexpr uint32_t kHashLevels = 4u;
	inline constexpr uint32_t kHashBucketsPerLevel = 16384u;
	inline constexpr uint32_t kHashFeaturesPerLevel = 2u;
	inline constexpr uint32_t kTotalHashBuckets = kHashLevels * kHashBucketsPerLevel;        // 65,536 float2 entries
	inline constexpr uint32_t kTotalHashFloats = kTotalHashBuckets * kHashFeaturesPerLevel;  // 131,072 scalars

	inline constexpr uint32_t kMlpInputDim = 16u;
	inline constexpr uint32_t kMlpHiddenDim = 32u;
	inline constexpr uint32_t kMlpOutputDim = 3u;
	inline constexpr uint32_t kOffsetW0 = 0u;
	inline constexpr uint32_t kOffsetW1 = 512u;
	inline constexpr uint32_t kOffsetW2 = 1536u;
	inline constexpr uint32_t kOffsetB2 = 1632u;
	inline constexpr uint32_t kMlpWeightCount = 1635u;  // 16*32 + 32*32 + 32*3 + 3

	inline constexpr uint32_t kMinTrainingSamples = 1024u;
	inline constexpr uint32_t kMaxTrainingSamples = 8192u;
	inline constexpr uint32_t kTelemetryRingSize = 3u;
	inline constexpr size_t kLossHistorySize = 128u;

	// NRCParamsCB::Flags bitmask (mirrored in NRCCommon.hlsli and DX12 SM 6.6 shaders)
	inline constexpr uint32_t kFlagLinearLighting = 1u << 0u;
	inline constexpr uint32_t kFlagACEScg = 1u << 1u;
	inline constexpr uint32_t kFlagInterior = 1u << 2u;

	// Practical local multi-bounce distance fade bounds in Skyrim world units (~70 units = 1 meter)
	inline constexpr float kDistanceFadeStart = 4096.0f;
	inline constexpr float kDistanceFadeEnd = 16384.0f;
	inline constexpr float kMaxInputLuminance = 4.0f;
	inline constexpr float kDefaultMultiBounceStrength = 0.25f;
	inline constexpr float kMaxMultiBounceStrength = 1.5f;

	/** @brief Active compute execution tier for Online Neural Radiance Cache. */
	enum class BackendTier : uint32_t
	{
		None = 0u,
		DX11_SM50 = 1u,
		DX12_SM66_FP16 = 2u,
		DX12_CoopVec_SM69 = 3u
	};

	/** @brief Per-frame runtime parameters passed from NeuralRadianceCache feature settings. */
	struct Config
	{
		bool enabled = true;
		bool preferDX12 = true;
		bool fullResInference = false;
		bool generateErrorHeatmap = true;
		uint32_t trainingSamplesPerFrame = 2048u;
		float learningRate = 0.01f;
		float hashScale = 1.0f;
		float multiBounceStrength = kDefaultMultiBounceStrength;
	};

	/** @brief Thread-safe snapshot of live Online NRC capabilities, training convergence, and hash utilization. */
	struct Telemetry
	{
		BackendTier activeTier = BackendTier::None;
		BackendTier hardwareMaxTier = BackendTier::DX11_SM50;

		bool initialized = false;
		bool d3d11PipelineReady = false;
		bool dx12BridgeReady = false;
		bool dx12Sm66 = false;
		bool dx12CoopVec = false;
		bool dxcAvailable = false;
		bool dx12PipelineReady = false;
		uint32_t maxShaderModel = 0u;
		std::string adapterName;

		uint32_t trainingStep = 0u;
		uint32_t validSamplesLastFrame = 0u;
		uint32_t touchedHashBucketsLastFrame = 0u;
		uint32_t activeHashBucketsTotal = 0u;
		uint32_t totalHashBuckets = kTotalHashBuckets;
		uint32_t outputWidth = 0u;
		uint32_t outputHeight = 0u;

		float currentLoss = 0.0f;
		float rollingLoss = 0.0f;
		float initialLoss = 0.0f;
		float convergencePercent = 0.0f;

		std::array<float, kLossHistorySize> lossHistory{};
		uint32_t lossHistoryCount = 0u;
		uint32_t lossHistoryWriteIndex = 0u;
	};

	/** @brief Constant buffer layout mirrored byte-for-byte in NRCCommon.hlsli and DX12 SM 6.6 shaders (register b0). */
	struct alignas(16) NRCParamsCB
	{
		Matrix CameraViewProjInverse;    // 0..63
		Matrix CameraViewInverse;        // 64..127
		float4 CameraPosAdjust;          // 128..143
		float4 CameraData;               // 144..159  (far, near, far-near, far*near)
		float2 FrameDim;                 // 160..167
		float2 RcpFrameDim;              // 168..175
		float2 OutputDim;                // 176..183
		float2 RcpOutputDim;             // 184..191
		DirectX::XMUINT2 SampleGridDim;  // 192..199
		uint32_t SampleCount;            // 200..203
		uint32_t FrameIndex;             // 204..207
		uint32_t TrainingStep;           // 208..211
		float LearningRate;              // 212..215
		float HashScale;                 // 216..219
		float RcpPreExposure;            // 220..223
		uint32_t ReverseZ;               // 224..227
		uint32_t EnableErrorHeatmap;     // 228..231
		float MultiBounceStrength;       // 232..235
		uint32_t Flags;                  // 236..239
		float DistanceFadeStart;         // 240..243
		float DistanceFadeEnd;           // 244..247
		float BounceReflectanceScale;    // 248..251
		float MaxInputLuminance;         // 252..255
	};
	STATIC_ASSERT_ALIGNAS_16(NRCParamsCB);
	static_assert(sizeof(NRCParamsCB) == 256u);

	/**
	 * @brief Real-time online-trained Neural Radiance Cache (NRC) GPU compute engine.
	 *
	 * Runs a 3-pass per-frame online learning loop directly on the GPU:
	 *   1. Stratified Training Sample Gather + Forward + Analytical Relative-L2 Backpropagation
	 *      into fixed-point atomic gradient buffers (MLP weights + 4-level spatial hash grid).
	 *   2. In-place GPU Adam Optimizer updating all 1,635 MLP weights and touched hash buckets
	 *      with NaN/Inf guards and non-blocking 3-frame staging ring telemetry readback.
	 *   3. Half-res (or configurable full-res) Tiny-MLP Inference producing Predicted Multi-Bounce
	 *      Radiance (R16G16B16A16_FLOAT) and an optional Residual Error Heatmap for Debug inspection.
	 *
	 * Automatically executes on DX12 SM 6.6 FP16 wave-cooperative VALU compute
	 * via DX12Bridge + DX12ShaderCache, falling back seamlessly to DX11 SM 5.0.
	 */
	class OnlineNRC
	{
	public:
		/** @brief Returns the process-wide OnlineNRC singleton. */
		static OnlineNRC* GetSingleton();

		/** @brief Queues shader preparation and returns true once all D3D11 resources are ready. */
		bool Initialize();

		/** @brief Releases all D3D11 and DX12 resources safely. */
		void Shutdown();

		/** @brief Re-probes DX12Bridge and DX12ShaderCache hardware capabilities. */
		void RefreshCapabilities();

		/** @brief Drops compiled D3D11 and DX12 compute shaders so they recompile cleanly. */
		void ClearShaderCache();

		/** @brief Queues immediate GPU re-initialization of MLP weights, spatial hash grid, Adam moments, and loss history. */
		void ResetWeights();

		/**
		 * @brief Executes one frame of online training, Adam optimization, and radiance inference.
		 *
		 * Expects kMAIN, Depth, NormalRoughness, and Albedo to be populated for the current frame
		 * (e.g. immediately after DeferredComposite). Never stalls the CPU thread.
		 */
		void ExecuteFrame(const Config& a_config);

		/** @brief Returns the smooth Predicted Multi-Bounce Radiance SRV (R16G16B16A16_FLOAT), or nullptr if unavailable. */
		ID3D11ShaderResourceView* GetPredictedRadianceSRV() const;

		/** @brief Returns the Residual Error Heatmap SRV (R16G16B16A16_FLOAT), or nullptr if unavailable. */
		ID3D11ShaderResourceView* GetErrorHeatmapSRV() const;

		/** @brief Returns the owning Predicted Multi-Bounce Radiance texture wrapper for BUFFER_VIEWER_NODE_TITLE. */
		Texture2D* GetPredictedRadianceTexture() const { return texPredictedRadiance.get(); }

		/** @brief Returns the owning Error Heatmap texture wrapper for BUFFER_VIEWER_NODE_TITLE. */
		Texture2D* GetErrorHeatmapTexture() const { return texErrorHeatmap.get(); }

		/** @brief Returns true when at least one valid predicted radiance frame has been produced. */
		bool HasValidOutput() const { return outputReady.load(std::memory_order_acquire); }

		/** @brief Returns a thread-safe snapshot of active backend tier, loss convergence, and hash utilization. */
		Telemetry GetTelemetry() const;

		/** @brief Returns the canonical English label for a BackendTier. */
		static const char* GetTierLabel(BackendTier a_tier);

	private:
		OnlineNRC() = default;
		~OnlineNRC();

		OnlineNRC(const OnlineNRC&) = delete;
		OnlineNRC& operator=(const OnlineNRC&) = delete;

		struct DX12State;

		bool EnsureD3D11Resources();
		bool CompileD3D11Shaders();
		bool EnsureOutputTextures(uint32_t a_outW, uint32_t a_outH);
		void UploadInitialD3D11Weights();
		void PollD3D11Telemetry();
		void RecordTelemetrySample(float a_meanLoss, uint32_t a_validSamples, uint32_t a_touchedBuckets, uint32_t a_activeBuckets);

		void BeginTrainingStep(NRCParamsCB& a_cb, BackendTier a_backend);
		bool ExecuteD3D11Frame(
			NRCParamsCB& a_cb,
			ID3D11ShaderResourceView* a_mainSrv,
			ID3D11ShaderResourceView* a_depthSrv,
			ID3D11ShaderResourceView* a_normalRoughnessSrv,
			ID3D11ShaderResourceView* a_albedoSrv);

		bool TryExecuteDX12Frame(
			NRCParamsCB& a_cb,
			ID3D11Texture2D* a_mainTex,
			ID3D11ShaderResourceView* a_depthSrv,
			ID3D11Texture2D* a_normalRoughnessTex,
			ID3D11Texture2D* a_albedoTex);

		void CopyDepthToSharedR32F(
			const NRCParamsCB& a_cb,
			ID3D11ShaderResourceView* a_depthSrv,
			ID3D11UnorderedAccessView* a_outDepthR32FUav);

		mutable std::mutex stateMutex;
		mutable std::mutex telemetryMutex;

		std::atomic<bool> initialized{ false };
		Util::AsyncShaderSet pendingD3D11;
		bool d3d11ShadersCompiled = false;
		bool d3d11CompileAttempted = false;
		std::atomic<bool> queuedResetD3D11{ true };
		std::atomic<bool> queuedResetDX12{ true };
		std::atomic<bool> outputReady{ false };

		uint32_t outputWidth = 0u;
		uint32_t outputHeight = 0u;
		std::atomic<uint32_t> trainingStep{ 0u };
		BackendTier weightBackend = BackendTier::None;
		uint32_t lastExecutedFrame = UINT32_MAX;

		// Output textures (exposed to GI features and BUFFER_VIEWER_NODE_TITLE)
		eastl::unique_ptr<Texture2D> texPredictedRadiance;
		eastl::unique_ptr<Texture2D> texErrorHeatmap;

		// D3D11 SM 5.0 compute resources
		eastl::unique_ptr<ConstantBuffer> paramsCB;
		eastl::unique_ptr<Buffer> d3d11MlpWeights;
		eastl::unique_ptr<Buffer> d3d11MlpAdamMV;
		eastl::unique_ptr<Buffer> d3d11MlpGradInt;
		eastl::unique_ptr<Buffer> d3d11HashFeatures;
		eastl::unique_ptr<Buffer> d3d11HashAdamMV;
		eastl::unique_ptr<Buffer> d3d11HashGradInt;
		eastl::unique_ptr<Buffer> d3d11TrainStatsInt;
		eastl::unique_ptr<Buffer> d3d11TelemetryOut;

		std::array<winrt::com_ptr<ID3D11Buffer>, kTelemetryRingSize> d3d11TelemetryStaging{};
		std::array<bool, kTelemetryRingSize> d3d11TelemetryPending{};
		uint32_t d3d11TelemetryWriteSlot = 0u;

		winrt::com_ptr<ID3D11ComputeShader> d3d11SampleTrainCS;
		winrt::com_ptr<ID3D11ComputeShader> d3d11OptimizeCS;
		winrt::com_ptr<ID3D11ComputeShader> d3d11InferCS;
		winrt::com_ptr<ID3D11ComputeShader> d3d11CopyDepthCS;

		// DX12 SM 6.6 compute resources (isolated pImpl)
		std::unique_ptr<DX12State> dx12State;

		// Live telemetry snapshot (guarded by telemetryMutex)
		Telemetry telemetry{};
	};
}  // namespace nrc
