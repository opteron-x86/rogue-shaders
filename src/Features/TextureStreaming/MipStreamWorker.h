#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <d3d11.h>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>
#include <winrt/base.h>

#include <ankerl/unordered_dense.h>

#include "TextureBudgetManager.h"

namespace RE
{
	class NiAVObject;
	class NiSourceTexture;
	namespace BSGraphics
	{
		class Texture;
	}
}  // namespace RE

namespace texture_streaming
{
	/** @brief RAII re-entrancy guard preventing our own D3D11/BSResource calls from recursing into hooks. */
	class ScopedInternalCallGuard
	{
	public:
		ScopedInternalCallGuard() noexcept;
		~ScopedInternalCallGuard() noexcept;

		ScopedInternalCallGuard(const ScopedInternalCallGuard&) = delete;
		ScopedInternalCallGuard& operator=(const ScopedInternalCallGuard&) = delete;

		/** @brief Returns true if the current thread is inside TextureStreaming's own D3D11/BSResource calls. */
		static bool IsActive() noexcept;

	private:
		bool previous_ = false;
	};

	/** @brief Metadata captured when CreateTexture2D trims or observes an eligible BCn texture at load time. */
	struct CreatedTextureRecord
	{
		std::string normalizedPath;
		TextureCategory category = TextureCategory::Other;
		bool pinned = false;
		uint32_t originalWidth = 0;
		uint32_t originalHeight = 0;
		uint32_t originalMipLevels = 0;
		uint32_t actualWidth = 0;
		uint32_t actualHeight = 0;
		uint32_t actualMipLevels = 0;
		uint32_t mipSkip = 0;
		DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
		uint64_t originalBytes = 0;
		uint64_t actualBytes = 0;
		uint64_t savedBytes = 0;
	};

	/** @brief Mechanism that resolved a texture path at CreateTexture2D load time. */
	enum class PathMatchSource : uint8_t
	{
		None = 0,
		HashMatch,    ///< Cross-thread DDS header + Mip 0 block hash match
		ThreadLocal,  ///< Same-thread parsed DDS header path match
		HeaderMatch   ///< Unambiguous cross-thread parsed DDS header match
	};

	/** @brief Action recorded in the recent stream activity ring buffer for Debug telemetry. */
	enum class StreamAction : uint8_t
	{
		LoadTrim = 0,
		Promote,
		Demote
	};

	/** @brief Single human-readable entry in the recent streaming activity log. */
	struct StreamEvent
	{
		uint64_t frame = 0;
		StreamAction action = StreamAction::LoadTrim;
		std::string path;
		uint32_t oldWidth = 0;
		uint32_t oldHeight = 0;
		uint32_t newWidth = 0;
		uint32_t newHeight = 0;
		int64_t deltaBytes = 0;              ///< Negative = VRAM saved, positive = VRAM restored
		ID3D11Texture2D* texture = nullptr;  ///< Opaque correlation key for retroactive path backfill (never dereferenced)
	};

	/** @brief Live thread-safe telemetry snapshot rendered in Settings and Debug UI. */
	struct StreamTelemetry
	{
		uint64_t totalTracked = 0;
		uint64_t residentCount = 0;
		uint64_t trimmedCount = 0;
		uint64_t pinnedTrackedCount = 0;

		uint64_t loadTimeTrimmedTotal = 0;
		uint64_t loadTimePinnedTotal = 0;
		uint64_t loadTimeBytesSaved = 0;

		uint64_t loadTimeTaggedTotal = 0;
		uint64_t loadTimeUntaggedTotal = 0;
		uint64_t loadTimeHashMatchTotal = 0;
		uint64_t loadTimeThreadMatchTotal = 0;
		uint64_t loadTimeHeaderMatchTotal = 0;
		uint64_t retroactivelyTaggedTotal = 0;
		uint64_t pinnedRestoredCount = 0;

		int64_t runtimeNetBytesDelta = 0;  ///< Net runtime bytes change (negative = saved via demotions)
		uint64_t promotedCount = 0;
		uint64_t demotedCount = 0;
		uint64_t failedLoadsCount = 0;

		uint64_t asyncQueueDepth = 0;
		uint64_t readySwapDepth = 0;
		uint64_t deferredReleaseCount = 0;
		uint64_t activeTrackedBytes = 0;
		uint64_t activeOriginalBytes = 0;
		uint64_t frameIndex = 0;

		std::vector<StreamEvent> recentEvents;
	};

	/**
	 * @brief Background async DDS mip re-streamer, LRU pressure demoter, and 3-frame deferred-release manager.
	 *
	 * Tracks live RE::NiSourceTexture instances safely across destruction (via NiSourceTexture dtor hook),
	 * reads full DDS payloads asynchronously through RE::BSResourceNiBinaryStream within a per-frame upload
	 * budget, builds upgraded/demoted ID3D11Texture2D + ID3D11ShaderResourceView pairs off the render thread,
	 * and atomically swaps RE::BSGraphics::Texture pointers on the render thread while retiring old COM objects
	 * through a 3-frame deferred-release ring so in-flight GPU draws never fault.
	 */
	class MipStreamWorker
	{
	public:
		static constexpr size_t kDeferredReleaseFrames = 3;
		static constexpr size_t kMaxStreamLogEntries = 24;
		static constexpr size_t kMaxPendingCreatedRecords = 16384;
		static constexpr size_t kMaxQueuedRequests = 16;

		MipStreamWorker() = default;
		~MipStreamWorker();

		MipStreamWorker(const MipStreamWorker&) = delete;
		MipStreamWorker& operator=(const MipStreamWorker&) = delete;

		/** @brief Binds the budget manager early so load-time hooks can consult user pinning config before SetupResources. */
		void BindBudgetManager(TextureBudgetManager* a_budgetManager) noexcept;

		/** @brief Starts the background streaming worker thread bound to the given D3D11 device and budget manager. */
		void Initialize(ID3D11Device* a_device, TextureBudgetManager* a_budgetManager);

		/**
		 * @brief Stops the worker thread cleanly, cancels queued jobs, and drains deferred releases.
		 * @param a_fromDestructor When true (or when globals::game::quitGame is set), detaches the worker
		 *                         instead of calling join() so DLL_PROCESS_DETACH never deadlocks on the loader lock.
		 */
		void Shutdown(bool a_fromDestructor = false);

		/** @brief Resets transient proximity/job state on save load or new game without leaking live GPU objects. */
		void OnGameReset();

		/** @brief Records a CreateTexture2D observation/trim so CreateShaderResourceView and NiSourceTexture discovery can correlate it. */
		void RecordCreatedTexture(ID3D11Texture2D* a_texture, const CreatedTextureRecord& a_record);

		/** @brief Lock-free check indicating whether any load-trimmed records currently reside in the pending table. */
		bool HasTrimmedPendingRecords() const noexcept { return trimmedRecordCount_.load(std::memory_order_acquire) > 0u; }

		/** @brief Removes any stale pending record for a_texture when D3D11 allocates a non-trimmed texture at a reused address. */
		void ErasePendingCreatedTexture(ID3D11Texture2D* a_texture, bool a_includeUntrimmed = false);

		/** @brief Reject a live tiled resource even when a prior texture at this address matched a DDS. */
		bool ExcludeTiledTexture(ID3D11Texture2D* a_texture, const D3D11_TEXTURE2D_DESC* a_liveDesc = nullptr);

		/** @brief Increments pinned texture load counter without allocating a map entry. */
		void RecordLoadTimePinned() noexcept { loadTimePinnedTotal_.fetch_add(1u, std::memory_order_relaxed); }

		/** @brief Records whether an eligible load-time CreateTexture2D resolved its DDS path and via which tier. */
		void RecordLoadTimePathMatch(PathMatchSource a_source);

		/**
		 * @brief Retroactively backfills texture path/pinning when a NiSourceTexture is observed (thread-safe).
		 *
		 * Updates matching pending CreateTexture2D records, untagged StreamEvent log entries, and TrackedTexture
		 * entries; if a trimmed texture is discovered to be pinned, registers it immediately for Mip 0 restoration.
		 */
		void ObserveNiSourceTexturePath(RE::NiSourceTexture* a_tex, std::string_view a_fallbackPath, bool a_forcePin);

		/**
		 * @brief Fast lookup used by ID3D11Device::CreateShaderResourceView hook to clamp MipLevels on trimmed textures.
		 * @return True if a_resource was trimmed at load time and a_outMipLevels was written.
		 */
		bool TryGetTrimmedMipLevels(ID3D11Resource* a_resource, uint32_t& a_outMipLevels) const;

		/** @brief Immediately unregisters a destroyed NiSourceTexture before its destructor body runs. */
		void OnNiSourceTextureDestroyed(RE::NiSourceTexture* a_texture);

		/**
		 * @brief Render-thread per-frame driver (called from TextureStreaming::Prepass).
		 *
		 * Advances the 3-frame deferred-release ring, applies completed async mip swaps within the per-frame
		 * upload budget, incrementally scans nearby scene textures, and schedules promotions or LRU demotions.
		 */
		void ProcessFrame(const VramSnapshot& a_vram);

		/** @brief Requests an immediate one-shot LRU demotion sweep of cold 4K/8K textures on the next frame (Debug UI button). */
		void RequestManualDemoteSweep();

		/** @brief Clears the recent streaming activity log ring buffer. */
		void ClearEventLog();

		/** @brief Returns a consistent telemetry snapshot for Settings and Debug UI rendering. */
		StreamTelemetry GetTelemetry() const;

	private:
		struct TrackedTexture
		{
			uint64_t generation = 0;
			RE::NiSourceTexture* sourceTexture = nullptr;
			RE::BSGraphics::Texture* rendererTexture = nullptr;
			ID3D11Texture2D* currentTexture = nullptr;
			ID3D11ShaderResourceView* currentSRV = nullptr;

			std::string resourcePath;
			TextureCategory category = TextureCategory::Other;
			bool pinned = false;

			uint32_t originalWidth = 0;
			uint32_t originalHeight = 0;
			uint32_t originalMipLevels = 0;
			uint32_t currentWidth = 0;
			uint32_t currentHeight = 0;
			uint32_t currentMipLevels = 0;
			uint32_t currentMipBias = 0;

			DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;

			uint64_t originalBytes = 0;
			uint64_t currentBytes = 0;
			uint64_t lastUsedFrame = 0;
			float nearestDistanceSq = 1.0e20f;

			bool pendingJob = false;
			bool externallyReplaced = false;
			uint32_t failedAttempts = 0;
		};

		struct StreamRequest
		{
			uint64_t generation = 0;
			RE::NiSourceTexture* sourceTexture = nullptr;
			RE::BSGraphics::Texture* rendererTexture = nullptr;
			ID3D11Texture2D* expectedOldTexture = nullptr;
			ID3D11ShaderResourceView* expectedOldSRV = nullptr;

			std::string resourcePath;
			uint32_t originalWidth = 0;
			uint32_t originalHeight = 0;
			uint32_t originalMipLevels = 0;
			DXGI_FORMAT textureFormat = DXGI_FORMAT_UNKNOWN;
			DXGI_FORMAT srvFormat = DXGI_FORMAT_UNKNOWN;
			uint32_t targetMipBias = 0;
			uint64_t estimatedUploadBytes = 0;
			bool isPromotion = true;
			bool isPinnedRestore = false;
		};

		struct CompletedSwap
		{
			uint64_t generation = 0;
			RE::NiSourceTexture* sourceTexture = nullptr;
			RE::BSGraphics::Texture* rendererTexture = nullptr;
			ID3D11Texture2D* expectedOldTexture = nullptr;
			ID3D11ShaderResourceView* expectedOldSRV = nullptr;

			winrt::com_ptr<ID3D11Texture2D> newTexture;
			winrt::com_ptr<ID3D11ShaderResourceView> newSRV;

			std::string resourcePath;
			uint32_t newWidth = 0;
			uint32_t newHeight = 0;
			uint32_t newMipLevels = 0;
			uint32_t newMipBias = 0;
			uint64_t newBytes = 0;
			bool isPromotion = true;
			bool isPinnedRestore = false;
			bool succeeded = false;
		};

		struct DeferredReleaseItem
		{
			winrt::com_ptr<ID3D11Resource> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
		};

		/** @brief Shared worker state outliving MipStreamWorker when detached during DLL_PROCESS_DETACH or process exit. */
		struct WorkerState
		{
			std::atomic<bool> stopRequested{ false };
			std::atomic<bool> leakedForExit{ false };
			std::atomic<ID3D11Device*> device{ nullptr };
			std::atomic<TextureBudgetManager*> budgetManager{ nullptr };

			mutable std::mutex queueMutex;
			std::condition_variable queueCv;
			std::deque<StreamRequest> requestQueue;

			mutable std::mutex completedMutex;
			std::deque<CompletedSwap> completedQueue;

			// Leaf lock protecting registry and rendererTexIndex; NEVER call D3D or engine functions while holding it.
			mutable std::mutex registryMutex;
			ankerl::unordered_dense::map<RE::NiSourceTexture*, TrackedTexture> registry;
			ankerl::unordered_dense::map<RE::BSGraphics::Texture*, RE::NiSourceTexture*> rendererTexIndex;
			uint64_t nextGeneration = 1u;

			~WorkerState();
		};

		static void WorkerLoop(std::shared_ptr<WorkerState> a_state);
		static CompletedSwap ExecuteStreamRequest(const StreamRequest& a_req, const std::shared_ptr<WorkerState>& a_state, std::vector<uint8_t>& a_scratchBytes);
		static void MarkExternallyReplacedLocked(WorkerState& a_state, TrackedTexture& a_entry, RE::BSGraphics::Texture* a_liveRt);

		void AdvanceDeferredReleaseRing();
		void ApplyCompletedSwaps(const BudgetConfig& a_cfg);
		void ScanNearbySceneTextures(const BudgetConfig& a_cfg);
		void CollectTexturesFromObject(RE::NiAVObject* a_obj, float a_distSq, bool a_forcePin, const BudgetConfig& a_cfg, uint32_t a_depth);
		void TouchOrRegisterNiTexture(RE::NiSourceTexture* a_tex, float a_distSq, bool a_forcePin, const BudgetConfig& a_cfg, std::string_view a_fallbackPath = {});
		void BackfillPendingAndEvents(ID3D11Texture2D* a_texture, std::string_view a_normalizedPath, TextureCategory a_category, bool a_pinned);
		void InvalidateEventLogTextureTag(ID3D11Texture2D* a_texture);
		void ScheduleStreamingWork(const VramSnapshot& a_vram, const BudgetConfig& a_cfg);
		void ClearShadowStateReferences(ID3D11ShaderResourceView* a_oldSRV);
		void PushEvent(StreamEvent a_event);

		std::atomic<bool> initialized_{ false };
		std::atomic<bool> manualDemoteRequested_{ false };
		const std::shared_ptr<WorkerState> workerState_ = std::make_shared<WorkerState>();
		std::thread workerThread_;

		// Fast guard so CreateShaderResourceView hook avoids locking when nothing has been trimmed.
		std::atomic<uint64_t> trimmedRecordCount_{ 0 };

		mutable std::mutex pendingMutex_;
		ankerl::unordered_dense::map<ID3D11Texture2D*, CreatedTextureRecord> pendingCreated_;
		std::deque<ID3D11Texture2D*> pendingOrder_;

		// Render-thread owned 3-frame deferred-release ring.
		std::array<std::vector<DeferredReleaseItem>, kDeferredReleaseFrames> deferredReleaseRing_{};
		std::atomic<uint64_t> currentFrame_{ 0 };
		uint64_t lastScanFrame_ = 0;

		mutable std::mutex eventMutex_;
		std::deque<StreamEvent> eventLog_;

		std::atomic<uint64_t> loadTimeTrimmedTotal_{ 0 };
		std::atomic<uint64_t> loadTimePinnedTotal_{ 0 };
		std::atomic<uint64_t> loadTimeBytesSaved_{ 0 };
		std::atomic<uint64_t> loadTimeTaggedTotal_{ 0 };
		std::atomic<uint64_t> loadTimeUntaggedTotal_{ 0 };
		std::atomic<uint64_t> loadTimeHashMatchTotal_{ 0 };
		std::atomic<uint64_t> loadTimeThreadMatchTotal_{ 0 };
		std::atomic<uint64_t> loadTimeHeaderMatchTotal_{ 0 };
		std::atomic<uint64_t> retroactivelyTaggedTotal_{ 0 };
		std::atomic<uint64_t> pinnedRestoredCount_{ 0 };
		std::atomic<uint32_t> pathSummaryLogStage_{ 0 };
		std::atomic<int64_t> runtimeNetBytesDelta_{ 0 };
		std::atomic<uint64_t> promotedCount_{ 0 };
		std::atomic<uint64_t> demotedCount_{ 0 };
		std::atomic<uint64_t> failedLoadsCount_{ 0 };
		std::atomic<uint64_t> deferredReleaseCount_{ 0 };
	};
}  // namespace texture_streaming
