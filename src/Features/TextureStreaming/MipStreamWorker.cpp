#include "MipStreamWorker.h"

#include <DirectXTex.h>
#include <algorithm>
#include <cmath>
#include <limits>

#include "Globals.h"
#include "RE/B/BSEffectShaderMaterial.h"
#include "RE/B/BSEffectShaderProperty.h"
#include "RE/B/BSGeometry.h"
#include "RE/B/BSLightingShaderMaterialBase.h"
#include "RE/B/BSLightingShaderMaterialEnvmap.h"
#include "RE/B/BSLightingShaderMaterialEye.h"
#include "RE/B/BSLightingShaderMaterialFacegen.h"
#include "RE/B/BSLightingShaderMaterialGlowmap.h"
#include "RE/B/BSLightingShaderMaterialLODLandscape.h"
#include "RE/B/BSLightingShaderMaterialLandscape.h"
#include "RE/B/BSLightingShaderMaterialMultiLayerParallax.h"
#include "RE/B/BSLightingShaderMaterialParallax.h"
#include "RE/B/BSLightingShaderMaterialParallaxOcc.h"
#include "RE/B/BSLightingShaderProperty.h"
#include "RE/B/BSResourceNiBinaryStream.h"
#include "RE/B/BSTextureSet.h"
#include "RE/B/BSWaterShaderMaterial.h"
#include "RE/B/BSWaterShaderProperty.h"
#include "RE/N/NiAVObject.h"
#include "RE/N/NiNode.h"
#include "RE/N/NiSourceTexture.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TES.h"
#include "RE/T/TESObjectREFR.h"
#include "Utils/D3D.h"

namespace texture_streaming
{
	namespace
	{
		thread_local bool g_inInternalCall = false;

		constexpr uint64_t kBytesPerMB = 1024ull * 1024ull;
		constexpr uint64_t kMaxDdsFileBytes = 256ull * kBytesPerMB;
		constexpr uint32_t kMinDdsHeaderBytes = 128u;
		constexpr uint64_t kSceneScanIntervalFrames = 12u;
		constexpr uint32_t kMaxRefsPerScan = 96u;
		constexpr uint32_t kMaxNodeTraversalDepth = 16u;
		constexpr float kProximityScanRadius = 2560.0f;
		constexpr float kClosePromotionRadiusSq = 1024.0f * 1024.0f;
		constexpr uint64_t kColdTextureAgeFrames = 90u;
		constexpr uint32_t kMaxFailedAttempts = 2u;
		constexpr uint32_t kMinDemotedMaxDimension = 1024u;
		constexpr uint32_t kMaxRuntimeMipBias = 2u;
		constexpr size_t kMaxJobsPerScheduleTick = 2u;

		void ReportTiledTextureOnce()
		{
			static std::atomic_flag reported{};
			if (!reported.test_and_set(std::memory_order_relaxed))
				logger::info("[TextureStreaming] Skipping D3D11 tiled textures. Their owner manages residency. Use one texture streamer to avoid overlapping hooks.");
		}

		bool IsProtectedCharacterFeature(RE::BSShaderMaterial::Feature a_feature) noexcept
		{
			switch (a_feature) {
			case RE::BSShaderMaterial::Feature::kFaceGen:
			case RE::BSShaderMaterial::Feature::kFaceGenRGBTint:
			case RE::BSShaderMaterial::Feature::kHairTint:
			case RE::BSShaderMaterial::Feature::kEye:
				return true;
			default:
				return false;
			}
		}

		std::string_view SafeTextureSetPath(RE::BSTextureSet* a_set, RE::BSTextureSet::Texture a_slot) noexcept
		{
			if (a_set == nullptr) {
				return {};
			}
			const char* raw = a_set->GetTexturePath(a_slot);
			if (raw == nullptr || raw[0] == '\0') {
				return {};
			}
			return std::string_view(raw);
		}
	}  // namespace

	ScopedInternalCallGuard::ScopedInternalCallGuard() noexcept :
		previous_(g_inInternalCall)
	{
		g_inInternalCall = true;
	}

	ScopedInternalCallGuard::~ScopedInternalCallGuard() noexcept
	{
		g_inInternalCall = previous_;
	}

	bool ScopedInternalCallGuard::IsActive() noexcept
	{
		return g_inInternalCall;
	}

	MipStreamWorker::WorkerState::~WorkerState()
	{
		const bool leak = leakedForExit.load(std::memory_order_acquire) ||
		                  globals::game::quitGame.load(std::memory_order_acquire);
		if (leak) {
			for (auto& swap : completedQueue) {
				(void)swap.newTexture.detach();
				(void)swap.newSRV.detach();
			}
			completedQueue.clear();
			// Intentionally leak the device COM reference during process exit rather than invoking Release() on a torn-down runtime.
		} else {
			completedQueue.clear();
			if (auto* dev = device.exchange(nullptr, std::memory_order_acq_rel)) {
				dev->Release();
			}
		}
	}

	MipStreamWorker::~MipStreamWorker()
	{
		Shutdown(true);
	}

	void MipStreamWorker::BindBudgetManager(TextureBudgetManager* a_budgetManager) noexcept
	{
		if (workerState_) {
			workerState_->budgetManager.store(a_budgetManager, std::memory_order_release);
		}
	}

	void MipStreamWorker::Initialize(ID3D11Device* a_device, TextureBudgetManager* a_budgetManager)
	{
		if (a_device == nullptr ||
			!workerState_ ||
			globals::game::quitGame.load(std::memory_order_acquire) ||
			workerState_->leakedForExit.load(std::memory_order_acquire)) {
			return;
		}

		if (a_budgetManager != nullptr) {
			workerState_->budgetManager.store(a_budgetManager, std::memory_order_release);
		}

		if (initialized_.exchange(true, std::memory_order_acq_rel)) {
			return;
		}

		workerState_->stopRequested.store(false, std::memory_order_release);
		workerState_->leakedForExit.store(false, std::memory_order_release);

		// Keep an owned COM reference on the shared state so a detached worker on process exit never observes a null device.
		a_device->AddRef();
		if (auto* prevDevice = workerState_->device.exchange(a_device, std::memory_order_acq_rel)) {
			prevDevice->Release();
		}

		auto state = workerState_;
		workerThread_ = std::thread([workerState = std::move(state)]() {
			SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
			WorkerLoop(workerState);
		});
	}

	void MipStreamWorker::Shutdown(bool a_fromDestructor)
	{
		const bool detachForExit = a_fromDestructor || globals::game::quitGame.load(std::memory_order_acquire);
		auto state = workerState_;
		if (state) {
			if (detachForExit) {
				state->leakedForExit.store(true, std::memory_order_release);
			}
			state->stopRequested.store(true, std::memory_order_release);
			state->queueCv.notify_all();
		}

		if (!initialized_.exchange(false, std::memory_order_acq_rel)) {
			return;
		}

		if (workerThread_.joinable()) {
			if (detachForExit) {
				// Never join() during DLL_PROCESS_DETACH or process exit while the Windows loader lock may be held.
				workerThread_.detach();
			} else {
				workerThread_.join();
			}
		}

		if (state) {
			std::scoped_lock lock(state->queueMutex);
			state->requestQueue.clear();
		}

		if (detachForExit) {
			// Process is exiting (possibly under DLL_PROCESS_DETACH): leak remaining COM handles to the OS
			// instead of invoking D3D11 Release() against a potentially torn-down runtime, and keep state->device
			// and state->budgetManager intact for any detached worker still unwinding.
			if (state) {
				std::scoped_lock lock(state->completedMutex);
				for (auto& swap : state->completedQueue) {
					(void)swap.newTexture.detach();
					(void)swap.newSRV.detach();
				}
				state->completedQueue.clear();
			}
			for (auto& slot : deferredReleaseRing_) {
				for (auto& item : slot) {
					(void)item.texture.detach();
					(void)item.srv.detach();
				}
				slot.clear();
			}
			deferredReleaseCount_.store(0u, std::memory_order_release);
		} else {
			if (state) {
				{
					std::scoped_lock lock(state->completedMutex);
					state->completedQueue.clear();
				}
				{
					std::scoped_lock lock(state->registryMutex);
					state->registry.clear();
					state->rendererTexIndex.clear();
				}
				if (auto* dev = state->device.exchange(nullptr, std::memory_order_acq_rel)) {
					dev->Release();
				}
				state->budgetManager.store(nullptr, std::memory_order_release);
			}
			{
				std::scoped_lock lock(pendingMutex_);
				pendingCreated_.clear();
				pendingOrder_.clear();
				trimmedRecordCount_.store(0u, std::memory_order_release);
			}
			for (auto& slot : deferredReleaseRing_) {
				slot.clear();
			}
			deferredReleaseCount_.store(0u, std::memory_order_release);
		}
	}

	void MipStreamWorker::OnGameReset()
	{
		if (auto state = workerState_) {
			{
				std::scoped_lock lock(state->queueMutex);
				state->requestQueue.clear();
			}
			{
				std::scoped_lock lock(state->completedMutex);
				state->completedQueue.clear();
			}
			{
				std::scoped_lock lock(state->registryMutex);
				for (auto& [ptr, entry] : state->registry) {
					entry.pendingJob = false;
					entry.nearestDistanceSq = 1.0e20f;
				}
			}
		}
		manualDemoteRequested_.store(false, std::memory_order_relaxed);
	}

	void MipStreamWorker::RecordLoadTimePathMatch(PathMatchSource a_source)
	{
		if (a_source == PathMatchSource::None) {
			loadTimeUntaggedTotal_.fetch_add(1u, std::memory_order_relaxed);
		} else {
			loadTimeTaggedTotal_.fetch_add(1u, std::memory_order_relaxed);
			switch (a_source) {
			case PathMatchSource::HashMatch:
				loadTimeHashMatchTotal_.fetch_add(1u, std::memory_order_relaxed);
				break;
			case PathMatchSource::ThreadLocal:
				loadTimeThreadMatchTotal_.fetch_add(1u, std::memory_order_relaxed);
				break;
			case PathMatchSource::HeaderMatch:
				loadTimeHeaderMatchTotal_.fetch_add(1u, std::memory_order_relaxed);
				break;
			default:
				break;
			}
		}

		const uint64_t tagged = loadTimeTaggedTotal_.load(std::memory_order_relaxed);
		const uint64_t untagged = loadTimeUntaggedTotal_.load(std::memory_order_relaxed);
		const uint64_t total = tagged + untagged;

		uint32_t expectedStage = 0u;
		if (total >= 100u && pathSummaryLogStage_.compare_exchange_strong(expectedStage, 1u, std::memory_order_acq_rel)) {
			logger::info(
				"[TextureStreaming] Load-time DDS path tagging (first 100 eligible): tagged={} (hash={}, thread={}, header={}) | untagged={} | backfill={}",
				tagged,
				loadTimeHashMatchTotal_.load(std::memory_order_relaxed),
				loadTimeThreadMatchTotal_.load(std::memory_order_relaxed),
				loadTimeHeaderMatchTotal_.load(std::memory_order_relaxed),
				untagged,
				retroactivelyTaggedTotal_.load(std::memory_order_relaxed));
		} else {
			expectedStage = 1u;
			if (total >= 1000u && pathSummaryLogStage_.compare_exchange_strong(expectedStage, 2u, std::memory_order_acq_rel)) {
				logger::info(
					"[TextureStreaming] Load-time DDS path tagging (1000 eligible): tagged={} (hash={}, thread={}, header={}) | untagged={} | backfill={} | pinnedRestored={}",
					tagged,
					loadTimeHashMatchTotal_.load(std::memory_order_relaxed),
					loadTimeThreadMatchTotal_.load(std::memory_order_relaxed),
					loadTimeHeaderMatchTotal_.load(std::memory_order_relaxed),
					untagged,
					retroactivelyTaggedTotal_.load(std::memory_order_relaxed),
					pinnedRestoredCount_.load(std::memory_order_relaxed));
			}
		}
	}

	void MipStreamWorker::InvalidateEventLogTextureTag(ID3D11Texture2D* a_texture)
	{
		if (a_texture == nullptr) {
			return;
		}
		std::scoped_lock lock(eventMutex_);
		for (auto& ev : eventLog_) {
			if (ev.texture == a_texture) {
				ev.texture = nullptr;
			}
		}
	}

	void MipStreamWorker::BackfillPendingAndEvents(ID3D11Texture2D* a_texture, std::string_view a_normalizedPath, TextureCategory a_category, bool a_pinned)
	{
		if (a_texture == nullptr || a_normalizedPath.empty()) {
			return;
		}

		bool newlyTagged = false;
		{
			std::scoped_lock lock(pendingMutex_);
			if (const auto it = pendingCreated_.find(a_texture); it != pendingCreated_.end()) {
				if (it->second.normalizedPath.empty()) {
					it->second.normalizedPath = std::string(a_normalizedPath);
					it->second.category = a_category;
					it->second.pinned = it->second.pinned || a_pinned;
					newlyTagged = true;
				} else if (a_pinned && !it->second.pinned) {
					it->second.pinned = true;
					it->second.category = a_category;
				}
			}
		}

		{
			std::scoped_lock lock(eventMutex_);
			for (auto& ev : eventLog_) {
				if (ev.texture == a_texture && ev.path == "<untagged>") {
					ev.path = std::string(a_normalizedPath);
					newlyTagged = true;
				}
			}
		}

		if (newlyTagged) {
			retroactivelyTaggedTotal_.fetch_add(1u, std::memory_order_relaxed);
		}
	}

	void MipStreamWorker::ObserveNiSourceTexturePath(RE::NiSourceTexture* a_tex, std::string_view a_fallbackPath, bool a_forcePin)
	{
		if (a_tex == nullptr || a_tex->GetRefCount() == 0u || globals::game::quitGame.load(std::memory_order_acquire)) {
			return;
		}

		std::string normPath;
		if (a_tex->name.c_str() != nullptr && a_tex->name.c_str()[0] != '\0') {
			normPath = NormalizeResourcePath(a_tex->name.c_str());
		} else if (!a_fallbackPath.empty()) {
			normPath = NormalizeResourcePath(a_fallbackPath);
		}

		if (normPath.empty() && !a_forcePin) {
			return;
		}

		auto* rt = a_tex->rendererTexture;
		if (rt == nullptr || rt->UAV != nullptr) {
			return;
		}
		auto* rawTex = rt->texture;
		if (rawTex == nullptr) {
			return;
		}

		winrt::com_ptr<ID3D11Texture2D> tex2d;
		if (FAILED(rawTex->QueryInterface(tex2d.put())) || !tex2d || ExcludeTiledTexture(tex2d.get())) {
			return;
		}

		auto* bm = workerState_ ? workerState_->budgetManager.load(std::memory_order_acquire) : nullptr;
		const BudgetConfig cfg = (bm != nullptr) ? bm->GetConfig() : BudgetConfig{};
		bool pathPinned = false;
		const TextureCategory category = a_forcePin ? TextureCategory::Pinned : ClassifyTexturePath(normPath, cfg, pathPinned);
		const bool pinned = a_forcePin || pathPinned;

		if (!normPath.empty()) {
			BackfillPendingAndEvents(tex2d.get(), normPath, category, pinned);
		}

		bool alreadyTracked = false;
		if (workerState_) {
			std::scoped_lock lock(workerState_->registryMutex);
			auto it = workerState_->registry.find(a_tex);
			if (it == workerState_->registry.end()) {
				if (const auto rtIt = workerState_->rendererTexIndex.find(rt); rtIt != workerState_->rendererTexIndex.end()) {
					it = workerState_->registry.find(rtIt->second);
				}
			}
			if (it != workerState_->registry.end()) {
				alreadyTracked = true;
				if (it->second.resourcePath.empty() && !normPath.empty()) {
					it->second.resourcePath = normPath;
					it->second.category = it->second.pinned ? TextureCategory::Pinned : category;
					it->second.pinned = it->second.pinned || pinned;
				} else if (pinned && !it->second.pinned) {
					it->second.pinned = true;
					it->second.category = category;
				}
			}
		}

		// If a trimmed texture turned out to be pinned (e.g. character/weapon/normal/UI trimmed while untagged),
		// register it immediately so the next frame promotes it straight back to native Mip 0.
		if (!alreadyTracked && pinned && !normPath.empty() && rt->resourceView != nullptr && initialized_.load(std::memory_order_acquire)) {
			bool wasTrimmed = false;
			{
				std::scoped_lock lock(pendingMutex_);
				if (const auto pIt = pendingCreated_.find(tex2d.get()); pIt != pendingCreated_.end() && pIt->second.mipSkip > 0u) {
					wasTrimmed = true;
				}
			}
			if (wasTrimmed) {
				TouchOrRegisterNiTexture(a_tex, 0.0f, true, cfg, normPath);
			}
		}
	}

	void MipStreamWorker::RecordCreatedTexture(ID3D11Texture2D* a_texture, const CreatedTextureRecord& a_record)
	{
		if (a_texture == nullptr) {
			return;
		}

		// Clear any old eventLog correlation tag referencing a reused ID3D11Texture2D address before recording this new texture.
		InvalidateEventLogTextureTag(a_texture);

		if (a_record.mipSkip > 0u) {
			loadTimeTrimmedTotal_.fetch_add(1u, std::memory_order_relaxed);
			loadTimeBytesSaved_.fetch_add(a_record.savedBytes, std::memory_order_relaxed);
			PushEvent(StreamEvent{
				.frame = currentFrame_.load(std::memory_order_relaxed),
				.action = StreamAction::LoadTrim,
				.path = a_record.normalizedPath.empty() ? "<untagged>" : a_record.normalizedPath,
				.oldWidth = a_record.originalWidth,
				.oldHeight = a_record.originalHeight,
				.newWidth = a_record.actualWidth,
				.newHeight = a_record.actualHeight,
				.deltaBytes = -static_cast<int64_t>(a_record.savedBytes),
				.texture = a_texture,
			});
		}

		std::scoped_lock lock(pendingMutex_);
		if (const auto existing = pendingCreated_.find(a_texture); existing != pendingCreated_.end()) {
			const bool wasTrimmed = existing->second.mipSkip > 0u;
			const bool isTrimmed = a_record.mipSkip > 0u;
			existing->second = a_record;
			if (!wasTrimmed && isTrimmed) {
				trimmedRecordCount_.fetch_add(1u, std::memory_order_release);
			} else if (wasTrimmed && !isTrimmed) {
				trimmedRecordCount_.fetch_sub(1u, std::memory_order_release);
			}
			return;
		}

		pendingCreated_.emplace(a_texture, a_record);
		pendingOrder_.push_back(a_texture);
		if (a_record.mipSkip > 0u) {
			trimmedRecordCount_.fetch_add(1u, std::memory_order_release);
		}
		while (pendingOrder_.size() > kMaxPendingCreatedRecords) {
			ID3D11Texture2D* oldest = pendingOrder_.front();
			pendingOrder_.pop_front();
			if (const auto oldIt = pendingCreated_.find(oldest); oldIt != pendingCreated_.end()) {
				if (oldIt->second.mipSkip > 0u) {
					trimmedRecordCount_.fetch_sub(1u, std::memory_order_release);
				}
				pendingCreated_.erase(oldIt);
			}
		}
	}

	bool MipStreamWorker::ExcludeTiledTexture(ID3D11Texture2D* a_texture, const D3D11_TEXTURE2D_DESC* a_liveDesc)
	{
		if (!a_texture)
			return false;
		D3D11_TEXTURE2D_DESC desc{};
		if (!a_liveDesc) {
			a_texture->GetDesc(&desc);
			a_liveDesc = &desc;
		}
		if (!IsTiledTexture(*a_liveDesc))
			return false;

		ReportTiledTextureOnce();
		ErasePendingCreatedTexture(a_texture, true);
		return true;
	}

	void MipStreamWorker::ErasePendingCreatedTexture(ID3D11Texture2D* a_texture, bool a_includeUntrimmed)
	{
		if (a_texture == nullptr) {
			return;
		}

		InvalidateEventLogTextureTag(a_texture);

		if (!a_includeUntrimmed && !HasTrimmedPendingRecords()) {
			return;
		}

		std::scoped_lock lock(pendingMutex_);
		if (const auto it = pendingCreated_.find(a_texture); it != pendingCreated_.end()) {
			if (it->second.mipSkip > 0u) {
				trimmedRecordCount_.fetch_sub(1u, std::memory_order_release);
			}
			pendingCreated_.erase(it);
		}
	}

	bool MipStreamWorker::TryGetTrimmedMipLevels(ID3D11Resource* a_resource, uint32_t& a_outMipLevels) const
	{
		if (a_resource == nullptr || trimmedRecordCount_.load(std::memory_order_acquire) == 0u) {
			return false;
		}

		auto* tex2d = static_cast<ID3D11Texture2D*>(a_resource);
		std::scoped_lock lock(pendingMutex_);
		const auto it = pendingCreated_.find(tex2d);
		if (it == pendingCreated_.end() || it->second.mipSkip == 0u) {
			return false;
		}

		a_outMipLevels = it->second.actualMipLevels;
		return true;
	}

	void MipStreamWorker::OnNiSourceTextureDestroyed(RE::NiSourceTexture* a_texture)
	{
		if (a_texture == nullptr || !workerState_) {
			return;
		}

		ID3D11Texture2D* oldTexPtr = nullptr;
		{
			std::scoped_lock lock(workerState_->registryMutex);
			const auto it = workerState_->registry.find(a_texture);
			if (it == workerState_->registry.end()) {
				return;
			}
			oldTexPtr = it->second.currentTexture;
			if (it->second.rendererTexture != nullptr) {
				if (const auto rtIt = workerState_->rendererTexIndex.find(it->second.rendererTexture);
					rtIt != workerState_->rendererTexIndex.end() && rtIt->second == a_texture) {
					workerState_->rendererTexIndex.erase(rtIt);
				}
			}
			workerState_->registry.erase(it);
		}

		// Clean up any stale pending created record and eventLog correlation tag for the destroyed GPU texture pointer.
		if (oldTexPtr != nullptr) {
			{
				std::scoped_lock pendingLock(pendingMutex_);
				if (const auto pIt = pendingCreated_.find(oldTexPtr); pIt != pendingCreated_.end()) {
					if (pIt->second.mipSkip > 0u) {
						trimmedRecordCount_.fetch_sub(1u, std::memory_order_release);
					}
					pendingCreated_.erase(pIt);
				}
			}
			InvalidateEventLogTextureTag(oldTexPtr);
		}
	}

	void MipStreamWorker::RequestManualDemoteSweep()
	{
		manualDemoteRequested_.store(true, std::memory_order_release);
	}

	void MipStreamWorker::ClearEventLog()
	{
		std::scoped_lock lock(eventMutex_);
		eventLog_.clear();
	}

	void MipStreamWorker::PushEvent(StreamEvent a_event)
	{
		std::scoped_lock lock(eventMutex_);
		eventLog_.push_front(std::move(a_event));
		while (eventLog_.size() > kMaxStreamLogEntries) {
			eventLog_.pop_back();
		}
	}

	void MipStreamWorker::AdvanceDeferredReleaseRing()
	{
		const uint64_t frame = currentFrame_.fetch_add(1u, std::memory_order_relaxed) + 1u;
		const size_t retireSlot = static_cast<size_t>(frame % kDeferredReleaseFrames);
		if (!deferredReleaseRing_[retireSlot].empty()) {
			const uint64_t releasedNow = static_cast<uint64_t>(deferredReleaseRing_[retireSlot].size());
			deferredReleaseRing_[retireSlot].clear();
			const uint64_t prev = deferredReleaseCount_.load(std::memory_order_relaxed);
			deferredReleaseCount_.store((prev >= releasedNow) ? (prev - releasedNow) : 0u, std::memory_order_relaxed);
		}
	}

	void MipStreamWorker::ClearShadowStateReferences(ID3D11ShaderResourceView* a_oldSRV)
	{
		if (a_oldSRV == nullptr) {
			return;
		}

		if (auto* shadowState = globals::game::shadowState) {
			auto& rd = shadowState->GetRuntimeData();
			for (size_t i = 0; i < 16; ++i) {
				if (rd.PSTexture[i] == a_oldSRV) {
					rd.PSTexture[i] = nullptr;
				}
				if (rd.CSTexture[i] == a_oldSRV) {
					rd.CSTexture[i] = nullptr;
				}
			}
		}

		if (auto* context = globals::d3d::context) {
			std::array<ID3D11ShaderResourceView*, 16> boundSRVs{};
			context->PSGetShaderResources(0u, static_cast<UINT>(boundSRVs.size()), boundSRVs.data());
			for (UINT slot = 0u; slot < static_cast<UINT>(boundSRVs.size()); ++slot) {
				if (boundSRVs[slot] == a_oldSRV) {
					ID3D11ShaderResourceView* nullSRV = nullptr;
					context->PSSetShaderResources(slot, 1u, &nullSRV);
				}
				if (boundSRVs[slot] != nullptr) {
					boundSRVs[slot]->Release();
				}
			}
		}
	}

	void MipStreamWorker::MarkExternallyReplacedLocked(WorkerState& a_state, TrackedTexture& a_entry, RE::BSGraphics::Texture* a_liveRt)
	{
		if (a_entry.rendererTexture != nullptr && a_entry.rendererTexture != a_liveRt) {
			if (const auto rtIt = a_state.rendererTexIndex.find(a_entry.rendererTexture);
				rtIt != a_state.rendererTexIndex.end() && rtIt->second == a_entry.sourceTexture) {
				a_state.rendererTexIndex.erase(rtIt);
			}
		}
		a_entry.rendererTexture = a_liveRt;
		if (a_liveRt != nullptr && a_entry.sourceTexture != nullptr) {
			a_state.rendererTexIndex.try_emplace(a_liveRt, a_entry.sourceTexture);
		}

		a_entry.currentTexture = (a_liveRt != nullptr && a_liveRt->texture != nullptr) ?
		                             static_cast<ID3D11Texture2D*>(a_liveRt->texture) :
		                             nullptr;
		a_entry.currentSRV = (a_liveRt != nullptr) ? a_liveRt->resourceView : nullptr;
		if (a_liveRt != nullptr && a_liveRt->width > 0u && a_liveRt->height > 0u) {
			const uint32_t liveMips = ComputeEffectiveMipLevels(a_liveRt->width, a_liveRt->height, a_liveRt->mips);
			a_entry.currentWidth = a_liveRt->width;
			a_entry.currentHeight = a_liveRt->height;
			a_entry.currentMipLevels = liveMips;
			a_entry.originalWidth = a_liveRt->width;
			a_entry.originalHeight = a_liveRt->height;
			a_entry.originalMipLevels = liveMips;
			a_entry.currentBytes = EstimateTexture2DBytes(a_entry.currentWidth, a_entry.currentHeight, a_entry.currentMipLevels, a_entry.textureFormat);
			a_entry.originalBytes = a_entry.currentBytes;
		}
		a_entry.currentMipBias = 0u;
		a_entry.pendingJob = false;
		a_entry.externallyReplaced = true;
	}

	void MipStreamWorker::ApplyCompletedSwaps(const BudgetConfig& a_cfg)
	{
		auto state = workerState_;
		if (!state) {
			return;
		}

		std::deque<CompletedSwap> readyBatch;
		{
			std::scoped_lock lock(state->completedMutex);
			if (state->completedQueue.empty()) {
				return;
			}
			const uint64_t maxUploadBytes = static_cast<uint64_t>(std::max(1u, a_cfg.maxUploadMBPerFrame)) * kBytesPerMB;
			uint64_t budgetUsed = 0u;
			while (!state->completedQueue.empty()) {
				const uint64_t itemBytes = state->completedQueue.front().newBytes;
				if (!readyBatch.empty() && (budgetUsed + itemBytes) > maxUploadBytes) {
					break;
				}
				budgetUsed += itemBytes;
				readyBatch.push_back(std::move(state->completedQueue.front()));
				state->completedQueue.pop_front();
			}
		}

		const uint64_t frame = currentFrame_.load(std::memory_order_relaxed);
		const size_t currentSlot = static_cast<size_t>(frame % kDeferredReleaseFrames);

		for (auto& swap : readyBatch) {
			if (!swap.succeeded || !swap.newTexture || !swap.newSRV) {
				failedLoadsCount_.fetch_add(1u, std::memory_order_relaxed);
				std::scoped_lock lock(state->registryMutex);
				if (const auto it = state->registry.find(swap.sourceTexture);
					it != state->registry.end() && it->second.generation == swap.generation) {
					it->second.pendingJob = false;
					++it->second.failedAttempts;
				}
				continue;
			}

			ID3D11Resource* oldTexRaw = nullptr;
			ID3D11ShaderResourceView* oldSrvRaw = nullptr;
			uint32_t oldW = 0u;
			uint32_t oldH = 0u;
			int64_t deltaBytes = 0;
			bool swapped = false;
			bool externallyReplaced = false;

			{
				// Leaf lock: verify NiSourceTexture is still alive and unchanged before swapping pointers.
				std::scoped_lock lock(state->registryMutex);
				const auto it = state->registry.find(swap.sourceTexture);
				if (it != state->registry.end() && it->second.generation == swap.generation) {
					if (swap.sourceTexture != nullptr && swap.sourceTexture->GetRefCount() > 0u) {
						auto* rt = swap.sourceTexture->rendererTexture;
						if (rt != nullptr &&
							rt == swap.rendererTexture &&
							rt->UAV == nullptr &&
							rt->texture == swap.expectedOldTexture &&
							rt->resourceView == swap.expectedOldSRV) {
							oldTexRaw = rt->texture;
							oldSrvRaw = rt->resourceView;
							oldW = it->second.currentWidth;
							oldH = it->second.currentHeight;
							deltaBytes = static_cast<int64_t>(swap.newBytes) - static_cast<int64_t>(it->second.currentBytes);

							ID3D11Texture2D* newTexRaw = swap.newTexture.detach();
							ID3D11ShaderResourceView* newSrvRaw = swap.newSRV.detach();

							// Transfer ownership of the newly built D3D11 objects into Skyrim's BSGraphics::Texture.
							rt->texture = newTexRaw;
							rt->resourceView = newSrvRaw;
							rt->width = static_cast<uint16_t>(std::min<uint32_t>(swap.newWidth, 65535u));
							rt->height = static_cast<uint16_t>(std::min<uint32_t>(swap.newHeight, 65535u));
							rt->mips = static_cast<uint8_t>(std::min<uint32_t>(swap.newMipLevels, 255u));

							it->second.currentTexture = newTexRaw;
							it->second.currentSRV = newSrvRaw;
							it->second.currentWidth = swap.newWidth;
							it->second.currentHeight = swap.newHeight;
							it->second.currentMipLevels = swap.newMipLevels;
							it->second.currentMipBias = swap.newMipBias;
							it->second.currentBytes = swap.newBytes;
							it->second.pendingJob = false;
							swapped = true;
						} else {
							// Skyrim or another mod replaced the renderer texture externally; sync live pointers and stop re-queuing.
							MarkExternallyReplacedLocked(*state, it->second, rt);
							externallyReplaced = true;
						}
					} else {
						it->second.pendingJob = false;
						it->second.currentMipBias = 0u;
						it->second.externallyReplaced = true;
					}
				}
			}

			if (externallyReplaced) {
				logger::debug("[TextureStreaming] Skipping swap for '{}' because rendererTexture changed externally", swap.resourcePath);
			}

			if (swapped) {
				// Clear any stale SRV cache pointers on the render thread before defer-releasing.
				ClearShadowStateReferences(oldSrvRaw);

				// Take ownership of Skyrim's previous COM references and hold them alive for 3 frames.
				DeferredReleaseItem retired;
				retired.texture.attach(oldTexRaw);
				retired.srv.attach(oldSrvRaw);
				deferredReleaseRing_[currentSlot].push_back(std::move(retired));
				deferredReleaseCount_.fetch_add(1u, std::memory_order_relaxed);

				runtimeNetBytesDelta_.fetch_add(deltaBytes, std::memory_order_relaxed);
				if (swap.isPromotion) {
					promotedCount_.fetch_add(1u, std::memory_order_relaxed);
					if (swap.isPinnedRestore) {
						pinnedRestoredCount_.fetch_add(1u, std::memory_order_relaxed);
					}
				} else {
					demotedCount_.fetch_add(1u, std::memory_order_relaxed);
				}

				PushEvent(StreamEvent{
					.frame = frame,
					.action = swap.isPromotion ? StreamAction::Promote : StreamAction::Demote,
					.path = swap.resourcePath,
					.oldWidth = oldW,
					.oldHeight = oldH,
					.newWidth = swap.newWidth,
					.newHeight = swap.newHeight,
					.deltaBytes = deltaBytes,
				});
			}
			// If not swapped, swap.newTexture and swap.newSRV drop cleanly here outside registryMutex_.
		}
	}

	void MipStreamWorker::TouchOrRegisterNiTexture(RE::NiSourceTexture* a_tex, float a_distSq, bool a_forcePin, const BudgetConfig& a_cfg, std::string_view a_fallbackPath)
	{
		if (a_tex == nullptr || a_tex->GetRefCount() == 0u || !workerState_) {
			return;
		}
		auto* rt = a_tex->rendererTexture;
		if (rt == nullptr || rt->UAV != nullptr) {
			return;
		}
		auto* rawTex = rt->texture;
		auto* rawSrv = rt->resourceView;
		if (rawTex == nullptr || rawSrv == nullptr) {
			return;
		}

		const uint64_t frame = currentFrame_.load(std::memory_order_relaxed);
		std::string observedNormPath;
		if (a_tex->name.c_str() != nullptr && a_tex->name.c_str()[0] != '\0') {
			observedNormPath = NormalizeResourcePath(a_tex->name.c_str());
		} else if (!a_fallbackPath.empty()) {
			observedNormPath = NormalizeResourcePath(a_fallbackPath);
		}

		// Fast path: already tracked — update LRU frame, closest distance, and backfill missing path/pinning.
		{
			ID3D11Texture2D* backfillTex = nullptr;
			TextureCategory backfillCat = TextureCategory::Other;
			bool backfillPinned = false;
			bool foundExisting = false;

			{
				std::scoped_lock lock(workerState_->registryMutex);
				auto it = workerState_->registry.find(a_tex);
				if (it == workerState_->registry.end()) {
					if (const auto rtIt = workerState_->rendererTexIndex.find(rt); rtIt != workerState_->rendererTexIndex.end()) {
						it = workerState_->registry.find(rtIt->second);
					}
				}
				if (it != workerState_->registry.end()) {
					// Descriptors are immutable. Only reuse a checked registration for the same texture and view.
					if (it->second.externallyReplaced || it->second.currentTexture != rawTex || it->second.currentSRV != rawSrv)
						return;
					foundExisting = true;
					it->second.lastUsedFrame = frame;
					it->second.nearestDistanceSq = std::min(it->second.nearestDistanceSq, a_distSq);
					if (a_forcePin) {
						it->second.pinned = true;
						it->second.category = TextureCategory::Pinned;
					}
					if (it->second.resourcePath.empty() && !observedNormPath.empty()) {
						bool pathPinned = false;
						const TextureCategory pathCat = ClassifyTexturePath(observedNormPath, a_cfg, pathPinned);
						it->second.resourcePath = observedNormPath;
						if (!it->second.pinned) {
							it->second.category = pathCat;
							it->second.pinned = pathPinned;
						}
						backfillTex = it->second.currentTexture;
						backfillCat = it->second.category;
						backfillPinned = it->second.pinned;
					}
				}
			}

			if (foundExisting) {
				if (backfillTex != nullptr && !observedNormPath.empty()) {
					BackfillPendingAndEvents(backfillTex, observedNormPath, backfillCat, backfillPinned);
				}
				return;
			}
		}

		// Query live D3D11 descriptors outside registryMutex.
		winrt::com_ptr<ID3D11Texture2D> tex2d;
		if (FAILED(rawTex->QueryInterface(tex2d.put())) || !tex2d) {
			return;
		}

		D3D11_TEXTURE2D_DESC texDesc{};
		tex2d->GetDesc(&texDesc);
		// A matching creation record may bypass the normal size test, never the live ownership check.
		if (ExcludeTiledTexture(tex2d.get(), &texDesc))
			return;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		rawSrv->GetDesc(&srvDesc);
		if (srvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
			return;
		}

		const uint32_t currentMips = ComputeEffectiveMipLevels(texDesc.Width, texDesc.Height, texDesc.MipLevels);

		// Correlate with any load-time CreateTexture2D trim metadata (verify dimensions/mips/format to prevent pointer-reuse ABA).
		bool hasCreatedRecord = false;
		CreatedTextureRecord createdRec{};
		{
			std::scoped_lock pendingLock(pendingMutex_);
			if (const auto pIt = pendingCreated_.find(tex2d.get()); pIt != pendingCreated_.end()) {
				const auto& rec = pIt->second;
				if (rec.actualWidth == texDesc.Width &&
					rec.actualHeight == texDesc.Height &&
					rec.actualMipLevels == currentMips &&
					AreBcFormatsCompatible(rec.textureFormat, texDesc.Format)) {
					createdRec = rec;
					hasCreatedRecord = true;
				}
			}
		}

		// Skip textures that are neither trimmed nor eligible 1K+ BCn candidates.
		if (!hasCreatedRecord && !IsDescEligibleForStreaming(texDesc, false, nullptr)) {
			return;
		}

		std::string normPath = std::move(observedNormPath);
		if (normPath.empty() && hasCreatedRecord && !createdRec.normalizedPath.empty()) {
			normPath = createdRec.normalizedPath;
		}

		bool pinned = a_forcePin;
		TextureCategory category = TextureCategory::Pinned;
		if (!a_forcePin) {
			category = ClassifyTexturePath(normPath, a_cfg, pinned);
		}
		if (hasCreatedRecord && createdRec.pinned) {
			pinned = true;
		}

		if (!normPath.empty() && hasCreatedRecord && (createdRec.normalizedPath.empty() || (pinned && !createdRec.pinned))) {
			BackfillPendingAndEvents(tex2d.get(), normPath, category, pinned);
		}

		const uint64_t currentBytes = EstimateTexture2DBytes(texDesc.Width, texDesc.Height, currentMips, texDesc.Format);

		TrackedTexture entry{};
		entry.sourceTexture = a_tex;
		entry.rendererTexture = rt;
		entry.currentTexture = tex2d.get();
		entry.currentSRV = rawSrv;
		entry.resourcePath = std::move(normPath);
		entry.category = category;
		entry.pinned = pinned;
		entry.currentWidth = texDesc.Width;
		entry.currentHeight = texDesc.Height;
		entry.currentMipLevels = currentMips;
		entry.textureFormat = texDesc.Format;
		entry.srvFormat = srvDesc.Format;
		entry.currentBytes = currentBytes;
		entry.lastUsedFrame = frame;
		entry.nearestDistanceSq = a_distSq;

		if (hasCreatedRecord && createdRec.mipSkip > 0u) {
			entry.originalWidth = createdRec.originalWidth;
			entry.originalHeight = createdRec.originalHeight;
			entry.originalMipLevels = createdRec.originalMipLevels;
			entry.currentMipBias = createdRec.mipSkip;
			entry.originalBytes = createdRec.originalBytes;
		} else {
			entry.originalWidth = texDesc.Width;
			entry.originalHeight = texDesc.Height;
			entry.originalMipLevels = currentMips;
			entry.currentMipBias = 0u;
			entry.originalBytes = currentBytes;
		}

		std::scoped_lock lock(workerState_->registryMutex);
		if (workerState_->registry.contains(a_tex) || workerState_->rendererTexIndex.contains(rt)) {
			return;
		}
		entry.generation = workerState_->nextGeneration++;
		workerState_->registry.emplace(a_tex, std::move(entry));
		workerState_->rendererTexIndex.emplace(rt, a_tex);
	}

	void MipStreamWorker::CollectTexturesFromObject(RE::NiAVObject* a_obj, float a_distSq, bool a_forcePin, const BudgetConfig& a_cfg, uint32_t a_depth)
	{
		if (a_obj == nullptr || a_depth > kMaxNodeTraversalDepth) {
			return;
		}

		if (auto* geom = a_obj->AsGeometry()) {
			auto* shaderProp = geom->GetGeometryRuntimeData().shaderProperty.get();
			if (shaderProp != nullptr) {
				const auto* rtti = shaderProp->GetRTTI();
				if (rtti == globals::rtti::BSLightingShaderPropertyRTTI.get()) {
					auto* lightProp = static_cast<RE::BSLightingShaderProperty*>(shaderProp);
					if (auto* baseMat = static_cast<RE::BSLightingShaderMaterialBase*>(lightProp->material)) {
						const auto feature = baseMat->GetFeature();
						const bool pinMaterial = a_forcePin || (a_cfg.protectCharactersAndWeapons && IsProtectedCharacterFeature(feature));
						auto* texSet = baseMat->textureSet.get();

						TouchOrRegisterNiTexture(baseMat->diffuseTexture.get(), a_distSq, pinMaterial, a_cfg,
							SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kDiffuse));
						TouchOrRegisterNiTexture(baseMat->normalTexture.get(), a_distSq, pinMaterial || a_cfg.protectNormalMaps, a_cfg,
							SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kNormal));
						TouchOrRegisterNiTexture(baseMat->rimSoftLightingTexture.get(), a_distSq, pinMaterial, a_cfg,
							SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kSubsurfaceTint));
						TouchOrRegisterNiTexture(baseMat->specularBackLightingTexture.get(), a_distSq, pinMaterial, a_cfg,
							SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kSpecular));

						if (feature == RE::BSShaderMaterial::Feature::kGlowMap) {
							auto* glowMat = static_cast<RE::BSLightingShaderMaterialGlowmap*>(baseMat);
							TouchOrRegisterNiTexture(glowMat->glowTexture.get(), a_distSq, pinMaterial, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kGlowMap));
						} else if (feature == RE::BSShaderMaterial::Feature::kParallax) {
							auto* parallaxMat = static_cast<RE::BSLightingShaderMaterialParallax*>(baseMat);
							TouchOrRegisterNiTexture(parallaxMat->heightTexture.get(), a_distSq, pinMaterial, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kHeight));
						} else if (feature == RE::BSShaderMaterial::Feature::kParallaxOcc) {
							auto* parallaxOccMat = static_cast<RE::BSLightingShaderMaterialParallaxOcc*>(baseMat);
							TouchOrRegisterNiTexture(parallaxOccMat->heightTexture.get(), a_distSq, pinMaterial, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kHeight));
						} else if (feature == RE::BSShaderMaterial::Feature::kEnvironmentMap) {
							auto* envMat = static_cast<RE::BSLightingShaderMaterialEnvmap*>(baseMat);
							TouchOrRegisterNiTexture(envMat->envTexture.get(), a_distSq, pinMaterial || a_cfg.protectSkyWaterAndLUTs, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kEnvironment));
							TouchOrRegisterNiTexture(envMat->envMaskTexture.get(), a_distSq, pinMaterial, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kEnvironmentMask));
						} else if (feature == RE::BSShaderMaterial::Feature::kFaceGen) {
							auto* faceMat = static_cast<RE::BSLightingShaderMaterialFacegen*>(baseMat);
							const bool pinFace = pinMaterial || a_cfg.protectCharactersAndWeapons;
							TouchOrRegisterNiTexture(faceMat->tintTexture.get(), a_distSq, pinFace, a_cfg);
							TouchOrRegisterNiTexture(faceMat->detailTexture.get(), a_distSq, pinFace, a_cfg);
							TouchOrRegisterNiTexture(faceMat->subsurfaceTexture.get(), a_distSq, pinFace, a_cfg);
						} else if (feature == RE::BSShaderMaterial::Feature::kEye) {
							auto* eyeMat = static_cast<RE::BSLightingShaderMaterialEye*>(baseMat);
							const bool pinEye = pinMaterial || a_cfg.protectCharactersAndWeapons;
							TouchOrRegisterNiTexture(eyeMat->envTexture.get(), a_distSq, pinEye || a_cfg.protectSkyWaterAndLUTs, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kEnvironment));
							TouchOrRegisterNiTexture(eyeMat->envMaskTexture.get(), a_distSq, pinEye, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kEnvironmentMask));
						} else if (feature == RE::BSShaderMaterial::Feature::kMultilayerParallax) {
							auto* mlpMat = static_cast<RE::BSLightingShaderMaterialMultiLayerParallax*>(baseMat);
							TouchOrRegisterNiTexture(mlpMat->layerTexture.get(), a_distSq, pinMaterial, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kMultilayer));
							TouchOrRegisterNiTexture(mlpMat->envTexture.get(), a_distSq, pinMaterial || a_cfg.protectSkyWaterAndLUTs, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kEnvironment));
							TouchOrRegisterNiTexture(mlpMat->envMaskTexture.get(), a_distSq, pinMaterial, a_cfg,
								SafeTextureSetPath(texSet, RE::BSTextureSet::Texture::kEnvironmentMask));
						} else if (feature == RE::BSShaderMaterial::Feature::kMultiTexLand ||
								   feature == RE::BSShaderMaterial::Feature::kMultiTexLandLODBlend) {
							auto* landMat = static_cast<RE::BSLightingShaderMaterialLandscape*>(baseMat);
							const uint32_t count = std::min<uint32_t>(landMat->numLandscapeTextures, 5u);
							for (uint32_t i = 0u; i < count; ++i) {
								TouchOrRegisterNiTexture(landMat->landscapeDiffuseTexture[i].get(), a_distSq, pinMaterial, a_cfg);
								TouchOrRegisterNiTexture(landMat->landscapeNormalTexture[i].get(), a_distSq, pinMaterial || a_cfg.protectNormalMaps, a_cfg);
							}
						} else if (feature == RE::BSShaderMaterial::Feature::kLODLand ||
								   feature == RE::BSShaderMaterial::Feature::kLODLandNoise) {
							auto* lodLandMat = static_cast<RE::BSLightingShaderMaterialLODLandscape*>(baseMat);
							TouchOrRegisterNiTexture(lodLandMat->parentDiffuseTexture.get(), a_distSq, pinMaterial, a_cfg);
							TouchOrRegisterNiTexture(lodLandMat->parentNormalTexture.get(), a_distSq, pinMaterial || a_cfg.protectNormalMaps, a_cfg);
							TouchOrRegisterNiTexture(lodLandMat->landscapeNoiseTexture.get(), a_distSq, pinMaterial, a_cfg);
						}
					}
				} else if (rtti == globals::rtti::BSEffectShaderPropertyRTTI.get()) {
					auto* effectProp = static_cast<RE::BSEffectShaderProperty*>(shaderProp);
					if (auto* effectMat = static_cast<RE::BSEffectShaderMaterial*>(effectProp->material)) {
						TouchOrRegisterNiTexture(effectMat->sourceTexture.get(), a_distSq, a_forcePin, a_cfg);
						TouchOrRegisterNiTexture(effectMat->greyscaleTexture.get(), a_distSq, a_forcePin, a_cfg);
					}
				} else if (rtti == globals::rtti::BSWaterShaderPropertyRTTI.get()) {
					auto* waterProp = static_cast<RE::BSWaterShaderProperty*>(shaderProp);
					if (auto* waterMat = static_cast<RE::BSWaterShaderMaterial*>(waterProp->material)) {
						const bool pinWater = a_forcePin || a_cfg.protectSkyWaterAndLUTs;
						TouchOrRegisterNiTexture(waterMat->staticReflectionTexture.get(), a_distSq, pinWater, a_cfg);
						TouchOrRegisterNiTexture(waterMat->normalTexture1.get(), a_distSq, pinWater || a_cfg.protectNormalMaps, a_cfg);
						TouchOrRegisterNiTexture(waterMat->normalTexture2.get(), a_distSq, pinWater || a_cfg.protectNormalMaps, a_cfg);
						TouchOrRegisterNiTexture(waterMat->normalTexture3.get(), a_distSq, pinWater || a_cfg.protectNormalMaps, a_cfg);
						TouchOrRegisterNiTexture(waterMat->normalTexture4.get(), a_distSq, pinWater || a_cfg.protectNormalMaps, a_cfg);
					}
				}
			}
			return;
		}

		if (auto* node = a_obj->AsNode()) {
			const auto& children = node->GetChildren();
			for (const auto& child : children) {
				if (child) {
					CollectTexturesFromObject(child.get(), a_distSq, a_forcePin, a_cfg, a_depth + 1u);
				}
			}
		}
	}

	void MipStreamWorker::ScanNearbySceneTextures(const BudgetConfig& a_cfg)
	{
		const uint64_t frame = currentFrame_.load(std::memory_order_relaxed);
		if ((frame - lastScanFrame_) < kSceneScanIntervalFrames) {
			return;
		}
		lastScanFrame_ = frame;

		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		if (player == nullptr || tes == nullptr) {
			return;
		}

		// Reset nearest distances before refreshing from the current player neighborhood.
		if (workerState_) {
			std::scoped_lock lock(workerState_->registryMutex);
			for (auto& [ptr, entry] : workerState_->registry) {
				entry.nearestDistanceSq = 1.0e20f;
			}
		}

		// Always scan the player's own 1st/3rd-person character & weapon textures (strictly pinned when enabled).
		if (auto* thirdPerson = player->Get3D(false)) {
			CollectTexturesFromObject(thirdPerson, 0.0f, a_cfg.protectCharactersAndWeapons, a_cfg, 0u);
		}
		if (auto* firstPerson = player->Get3D(true)) {
			CollectTexturesFromObject(firstPerson, 0.0f, a_cfg.protectCharactersAndWeapons, a_cfg, 0u);
		}

		const RE::NiPoint3 playerPos = player->GetPosition();
		uint32_t visitedRefs = 0u;
		tes->ForEachReferenceInRange(player, kProximityScanRadius, [&](RE::TESObjectREFR* a_ref) {
			if (visitedRefs >= kMaxRefsPerScan) {
				return RE::BSContainer::ForEachResult::kStop;
			}
			if (a_ref == nullptr || a_ref == player || a_ref->IsDisabled() || a_ref->IsDeleted()) {
				return RE::BSContainer::ForEachResult::kContinue;
			}
			auto* obj3d = a_ref->Get3D();
			if (obj3d == nullptr) {
				return RE::BSContainer::ForEachResult::kContinue;
			}

			++visitedRefs;
			const RE::NiPoint3 delta = a_ref->GetPosition() - playerPos;
			const float distSq = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
			const bool isActor = a_ref->Is(RE::FormType::ActorCharacter);
			const bool forcePin = isActor && a_cfg.protectCharactersAndWeapons;
			CollectTexturesFromObject(obj3d, distSq, forcePin, a_cfg, 0u);
			return RE::BSContainer::ForEachResult::kContinue;
		});
	}

	void MipStreamWorker::ScheduleStreamingWork(const VramSnapshot& a_vram, const BudgetConfig& a_cfg)
	{
		auto state = workerState_;
		auto* bm = state ? state->budgetManager.load(std::memory_order_acquire) : nullptr;
		auto* dev = state ? state->device.load(std::memory_order_acquire) : nullptr;
		if (!a_cfg.enabled ||
			!a_cfg.enableAsyncRestream ||
			!state ||
			bm == nullptr ||
			dev == nullptr ||
			state->stopRequested.load(std::memory_order_acquire)) {
			return;
		}

		size_t currentQueueDepth = 0u;
		{
			std::scoped_lock lock(state->queueMutex);
			currentQueueDepth = state->requestQueue.size();
		}

		const bool allowRegularWork = currentQueueDepth < kMaxQueuedRequests;
		const bool allowPinnedRestore = currentQueueDepth < (kMaxQueuedRequests + 8u);
		if (!allowPinnedRestore) {
			return;
		}

		const uint64_t frame = currentFrame_.load(std::memory_order_relaxed);
		const bool manualSweep = manualDemoteRequested_.exchange(false, std::memory_order_acq_rel);
		const bool shouldDemote = allowRegularWork && (manualSweep || (a_vram.valid && a_vram.pressure == PressureState::Critical));
		const bool shouldPromote = allowRegularWork && !shouldDemote && (!a_vram.valid || a_vram.pressure == PressureState::Recovery || a_vram.pressure == PressureState::Normal);

		std::vector<StreamRequest> pinnedRestores;
		std::vector<StreamRequest> newRequests;
		const uint64_t maxBudgetBytes = static_cast<uint64_t>(std::max(1u, a_cfg.maxUploadMBPerFrame)) * kBytesPerMB;

		{
			std::scoped_lock lock(state->registryMutex);

			auto isLiveAndUnchanged = [&](TrackedTexture& a_entry) -> bool {
				if (a_entry.externallyReplaced) {
					return false;
				}
				if (a_entry.sourceTexture == nullptr || a_entry.sourceTexture->GetRefCount() == 0u) {
					a_entry.externallyReplaced = true;
					a_entry.currentMipBias = 0u;
					return false;
				}
				auto* rt = a_entry.sourceTexture->rendererTexture;
				if (rt == nullptr ||
					rt != a_entry.rendererTexture ||
					rt->UAV != nullptr ||
					rt->texture != a_entry.currentTexture ||
					rt->resourceView != a_entry.currentSRV) {
					MarkExternallyReplacedLocked(*state, a_entry, rt);
					return false;
				}
				return true;
			};

			// Priority 0: Immediately restore any pinned texture (character skin/face/weapons/UI/sky/normal maps)
			// that was trimmed while untagged back to full native Mip 0 regardless of VRAM pressure.
			{
				std::vector<TrackedTexture*> pinnedCandidates;
				for (auto& [ptr, entry] : state->registry) {
					if (!entry.pinned || entry.pendingJob || entry.currentMipBias == 0u || entry.resourcePath.empty() || entry.failedAttempts >= kMaxFailedAttempts) {
						continue;
					}
					if (!isLiveAndUnchanged(entry)) {
						continue;
					}
					pinnedCandidates.push_back(&entry);
				}

				if (!pinnedCandidates.empty()) {
					std::sort(pinnedCandidates.begin(), pinnedCandidates.end(), [](const TrackedTexture* a_lhs, const TrackedTexture* a_rhs) {
						if (std::abs(a_lhs->nearestDistanceSq - a_rhs->nearestDistanceSq) > 1.0f) {
							return a_lhs->nearestDistanceSq < a_rhs->nearestDistanceSq;
						}
						return a_lhs->lastUsedFrame > a_rhs->lastUsedFrame;
					});

					uint64_t queuedRestoreBytes = 0u;
					for (auto* entry : pinnedCandidates) {
						if (pinnedRestores.size() >= kMaxJobsPerScheduleTick) {
							break;
						}
						const uint64_t fullBytes = EstimateTexture2DBytes(entry->originalWidth, entry->originalHeight, entry->originalMipLevels, entry->textureFormat);
						if (!pinnedRestores.empty() && (queuedRestoreBytes + fullBytes) > maxBudgetBytes) {
							continue;
						}

						entry->pendingJob = true;
						queuedRestoreBytes += fullBytes;
						pinnedRestores.push_back(StreamRequest{
							.generation = entry->generation,
							.sourceTexture = entry->sourceTexture,
							.rendererTexture = entry->rendererTexture,
							.expectedOldTexture = entry->currentTexture,
							.expectedOldSRV = entry->currentSRV,
							.resourcePath = entry->resourcePath,
							.originalWidth = entry->originalWidth,
							.originalHeight = entry->originalHeight,
							.originalMipLevels = entry->originalMipLevels,
							.textureFormat = entry->textureFormat,
							.srvFormat = entry->srvFormat,
							.targetMipBias = 0u,
							.estimatedUploadBytes = fullBytes,
							.isPromotion = true,
							.isPinnedRestore = true,
						});
					}
				}
			}

			if (pinnedRestores.size() < kMaxJobsPerScheduleTick && shouldDemote) {
				// Select coldest, largest non-pinned 4K/8K textures to demote by 1 mip level.
				std::vector<TrackedTexture*> candidates;
				candidates.reserve(64);
				for (auto& [ptr, entry] : state->registry) {
					if (entry.pinned || entry.pendingJob || entry.resourcePath.empty() || entry.failedAttempts >= kMaxFailedAttempts) {
						continue;
					}
					if (entry.currentMipBias >= kMaxRuntimeMipBias) {
						continue;
					}
					const uint32_t currentMaxDim = std::max(entry.currentWidth, entry.currentHeight);
					if (currentMaxDim < 2048u || (currentMaxDim >> 1u) < kMinDemotedMaxDimension) {
						continue;
					}
					if (!manualSweep && (frame - entry.lastUsedFrame) < kColdTextureAgeFrames && entry.nearestDistanceSq < kClosePromotionRadiusSq) {
						continue;
					}
					if (!isLiveAndUnchanged(entry)) {
						continue;
					}
					candidates.push_back(&entry);
				}

				std::sort(candidates.begin(), candidates.end(), [](const TrackedTexture* a_lhs, const TrackedTexture* a_rhs) {
					if (a_lhs->lastUsedFrame != a_rhs->lastUsedFrame) {
						return a_lhs->lastUsedFrame < a_rhs->lastUsedFrame;
					}
					return a_lhs->currentBytes > a_rhs->currentBytes;
				});

				uint64_t queuedBytes = 0u;
				const size_t remainingSlots = kMaxJobsPerScheduleTick - pinnedRestores.size();
				for (auto* entry : candidates) {
					if (newRequests.size() >= remainingSlots) {
						break;
					}
					const uint32_t nextBias = entry->currentMipBias + 1u;
					const uint32_t nextW = entry->originalWidth >> nextBias;
					const uint32_t nextH = entry->originalHeight >> nextBias;
					if (nextW < 4u || nextH < 4u || (nextW % 4u) != 0u || (nextH % 4u) != 0u || nextBias >= entry->originalMipLevels) {
						continue;
					}
					const uint64_t estBytes = EstimateTexture2DBytes(nextW, nextH, entry->originalMipLevels - nextBias, entry->textureFormat);
					if (!newRequests.empty() && (queuedBytes + estBytes) > maxBudgetBytes) {
						continue;
					}

					entry->pendingJob = true;
					queuedBytes += estBytes;
					newRequests.push_back(StreamRequest{
						.generation = entry->generation,
						.sourceTexture = entry->sourceTexture,
						.rendererTexture = entry->rendererTexture,
						.expectedOldTexture = entry->currentTexture,
						.expectedOldSRV = entry->currentSRV,
						.resourcePath = entry->resourcePath,
						.originalWidth = entry->originalWidth,
						.originalHeight = entry->originalHeight,
						.originalMipLevels = entry->originalMipLevels,
						.textureFormat = entry->textureFormat,
						.srvFormat = entry->srvFormat,
						.targetMipBias = nextBias,
						.estimatedUploadBytes = estBytes,
						.isPromotion = false,
						.isPinnedRestore = false,
					});
				}
			} else if (pinnedRestores.size() < kMaxJobsPerScheduleTick && shouldPromote) {
				// Promote trimmed textures back toward Mip 0 when VRAM has recovered or the player is close by.
				std::vector<TrackedTexture*> candidates;
				candidates.reserve(64);
				for (auto& [ptr, entry] : state->registry) {
					if (entry.pinned || entry.pendingJob || entry.currentMipBias == 0u || entry.resourcePath.empty() || entry.failedAttempts >= kMaxFailedAttempts) {
						continue;
					}
					const uint32_t minBias = bm->ComputeCategoryMinMipBias(entry.originalWidth, entry.originalHeight, entry.category, a_cfg);
					if (entry.currentMipBias <= minBias) {
						continue;
					}
					const bool isNearby = entry.nearestDistanceSq <= kClosePromotionRadiusSq;
					if (a_vram.valid && a_vram.pressure == PressureState::Normal && !isNearby) {
						continue;
					}
					if (!isLiveAndUnchanged(entry)) {
						continue;
					}
					candidates.push_back(&entry);
				}

				std::sort(candidates.begin(), candidates.end(), [](const TrackedTexture* a_lhs, const TrackedTexture* a_rhs) {
					if (std::abs(a_lhs->nearestDistanceSq - a_rhs->nearestDistanceSq) > 1.0f) {
						return a_lhs->nearestDistanceSq < a_rhs->nearestDistanceSq;
					}
					return a_lhs->lastUsedFrame > a_rhs->lastUsedFrame;
				});

				uint64_t queuedUploadBytes = 0u;
				uint64_t projectedAdditionalVram = 0u;
				const size_t remainingSlots = kMaxJobsPerScheduleTick - pinnedRestores.size();
				for (auto* entry : candidates) {
					if (newRequests.size() >= remainingSlots) {
						break;
					}
					const uint32_t nextBias = entry->currentMipBias - 1u;
					const uint32_t nextW = entry->originalWidth >> nextBias;
					const uint32_t nextH = entry->originalHeight >> nextBias;
					const uint64_t nextBytes = EstimateTexture2DBytes(nextW, nextH, entry->originalMipLevels - nextBias, entry->textureFormat);
					const uint64_t deltaBytes = (nextBytes > entry->currentBytes) ? (nextBytes - entry->currentBytes) : 0u;

					if (!bm->CanAffordPromotion(projectedAdditionalVram + deltaBytes)) {
						continue;
					}
					if (!newRequests.empty() && (queuedUploadBytes + nextBytes) > maxBudgetBytes) {
						continue;
					}

					entry->pendingJob = true;
					queuedUploadBytes += nextBytes;
					projectedAdditionalVram += deltaBytes;
					newRequests.push_back(StreamRequest{
						.generation = entry->generation,
						.sourceTexture = entry->sourceTexture,
						.rendererTexture = entry->rendererTexture,
						.expectedOldTexture = entry->currentTexture,
						.expectedOldSRV = entry->currentSRV,
						.resourcePath = entry->resourcePath,
						.originalWidth = entry->originalWidth,
						.originalHeight = entry->originalHeight,
						.originalMipLevels = entry->originalMipLevels,
						.textureFormat = entry->textureFormat,
						.srvFormat = entry->srvFormat,
						.targetMipBias = nextBias,
						.estimatedUploadBytes = nextBytes,
						.isPromotion = true,
						.isPinnedRestore = false,
					});
				}
			}
		}

		if (!pinnedRestores.empty() || !newRequests.empty()) {
			{
				std::scoped_lock lock(state->queueMutex);
				// Preempt normal work with pinned Mip 0 restores in priority order.
				for (auto it = pinnedRestores.rbegin(); it != pinnedRestores.rend(); ++it) {
					state->requestQueue.push_front(std::move(*it));
				}
				for (auto& req : newRequests) {
					state->requestQueue.push_back(std::move(req));
				}
			}
			state->queueCv.notify_one();
		}
	}

	void MipStreamWorker::ProcessFrame(const VramSnapshot& a_vram)
	{
		if (globals::game::quitGame.load(std::memory_order_acquire)) {
			Shutdown(true);
			return;
		}

		// Always advance the 3-frame deferred release ring so already-swapped old COM pointers never leak when disabled.
		AdvanceDeferredReleaseRing();

		auto* bm = workerState_ ? workerState_->budgetManager.load(std::memory_order_acquire) : nullptr;
		if (!initialized_.load(std::memory_order_acquire) || bm == nullptr) {
			return;
		}

		const BudgetConfig cfg = bm->GetConfig();
		ApplyCompletedSwaps(cfg);

		if (!cfg.enabled) {
			return;
		}

		ScanNearbySceneTextures(cfg);
		ScheduleStreamingWork(a_vram, cfg);
	}

	MipStreamWorker::CompletedSwap MipStreamWorker::ExecuteStreamRequest(const StreamRequest& a_req, const std::shared_ptr<WorkerState>& a_state, std::vector<uint8_t>& a_scratchBytes)
	{
		CompletedSwap result{};
		result.generation = a_req.generation;
		result.sourceTexture = a_req.sourceTexture;
		result.rendererTexture = a_req.rendererTexture;
		result.expectedOldTexture = a_req.expectedOldTexture;
		result.expectedOldSRV = a_req.expectedOldSRV;
		result.resourcePath = a_req.resourcePath;
		result.newMipBias = a_req.targetMipBias;
		result.isPromotion = a_req.isPromotion;
		result.isPinnedRestore = a_req.isPinnedRestore;
		result.succeeded = false;

		if (!a_state) {
			return result;
		}

		auto isStopping = [&]() noexcept {
			return a_state->stopRequested.load(std::memory_order_acquire) ||
			       globals::game::quitGame.load(std::memory_order_acquire);
		};

		auto shouldLeakOnExit = [&]() noexcept {
			return a_state->leakedForExit.load(std::memory_order_acquire) ||
			       globals::game::quitGame.load(std::memory_order_acquire);
		};

		auto* dev = a_state->device.load(std::memory_order_acquire);
		if (dev == nullptr || a_req.resourcePath.empty() || isStopping()) {
			return result;
		}

		// Prevent our BSResource stream hooks and CreateTexture2D/SRV hooks from recursing on this worker thread.
		ScopedInternalCallGuard internalGuard;

		auto tryReadDds = [&](const std::string& a_path) -> bool {
			if (isStopping()) {
				return false;
			}
			RE::BSResourceNiBinaryStream stream(a_path);
			if (!stream.good() || !stream.stream) {
				return false;
			}

			const uint32_t totalSize = stream.stream->totalSize;
			if (totalSize < kMinDdsHeaderBytes || static_cast<uint64_t>(totalSize) > kMaxDdsFileBytes) {
				return false;
			}

			a_scratchBytes.resize(totalSize);
			return stream.read(a_scratchBytes.data(), totalSize);
		};

		bool readOk = tryReadDds(a_req.resourcePath);
		if (!readOk && !isStopping() && !a_req.resourcePath.starts_with("textures\\")) {
			readOk = tryReadDds("textures\\" + a_req.resourcePath);
		}
		if (!readOk || isStopping()) {
			return result;
		}

		DirectX::TexMetadata meta{};
		DirectX::ScratchImage scratch;
		if (FAILED(DirectX::LoadFromDDSMemory(a_scratchBytes.data(), a_scratchBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, scratch))) {
			return result;
		}

		if (isStopping()) {
			return result;
		}

		if (meta.dimension != DirectX::TEX_DIMENSION_TEXTURE2D ||
			meta.arraySize != 1u ||
			meta.IsCubemap() ||
			!IsBlockCompressedFormat(meta.format)) {
			if (!isStopping()) {
				logger::warn(
					"[TextureStreaming] Rejecting streamed DDS '{}' due to unsupported metadata (dim={}, array={}, cube={}, fmt={})",
					a_req.resourcePath,
					static_cast<uint32_t>(meta.dimension),
					meta.arraySize,
					meta.IsCubemap(),
					static_cast<uint32_t>(meta.format));
			}
			return result;
		}

		// Strictly validate loaded DDS dimensions, mip chain, and exact BC format family + signedness before creating GPU objects.
		const uint32_t ddsW = static_cast<uint32_t>(meta.width);
		const uint32_t ddsH = static_cast<uint32_t>(meta.height);
		const uint32_t ddsEffectiveMips = ComputeEffectiveMipLevels(ddsW, ddsH, static_cast<uint32_t>(meta.mipLevels));
		if (a_req.originalWidth == 0u ||
			a_req.originalHeight == 0u ||
			a_req.originalMipLevels == 0u ||
			ddsW != a_req.originalWidth ||
			ddsH != a_req.originalHeight ||
			ddsEffectiveMips < a_req.originalMipLevels ||
			a_req.targetMipBias >= a_req.originalMipLevels ||
			a_req.targetMipBias >= meta.mipLevels) {
			if (!isStopping()) {
				logger::warn(
					"[TextureStreaming] Rejecting streamed DDS '{}' due to dimension/mip mismatch (dds={}x{} mips={}, expected={}x{} mips={}, bias={})",
					a_req.resourcePath,
					ddsW,
					ddsH,
					ddsEffectiveMips,
					a_req.originalWidth,
					a_req.originalHeight,
					a_req.originalMipLevels,
					a_req.targetMipBias);
			}
			return result;
		}

		if (!AreBcFormatsCompatible(meta.format, a_req.textureFormat) ||
			!AreBcFormatsCompatible(meta.format, a_req.srvFormat) ||
			IsTypelessBcFormat(a_req.srvFormat)) {
			if (!isStopping()) {
				logger::warn(
					"[TextureStreaming] Rejecting streamed DDS '{}' due to BC format mismatch (ddsFmt={}, expectedTexFmt={}, expectedSrvFmt={})",
					a_req.resourcePath,
					static_cast<uint32_t>(meta.format),
					static_cast<uint32_t>(a_req.textureFormat),
					static_cast<uint32_t>(a_req.srvFormat));
			}
			return result;
		}

		const uint32_t newMips = a_req.originalMipLevels - a_req.targetMipBias;
		const uint32_t newW = a_req.originalWidth >> a_req.targetMipBias;
		const uint32_t newH = a_req.originalHeight >> a_req.targetMipBias;
		if (newMips == 0u || newMips > 16u ||
			static_cast<size_t>(a_req.targetMipBias + newMips) > meta.mipLevels ||
			newW < 4u || newH < 4u || (newW % 4u) != 0u || (newH % 4u) != 0u ||
			newW > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION || newH > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
			return result;
		}

		const DXGI_FORMAT texFormat = a_req.textureFormat;
		const DXGI_FORMAT srvFormat = a_req.srvFormat;

		std::array<D3D11_SUBRESOURCE_DATA, 16> subData{};
		for (uint32_t mip = 0u; mip < newMips; ++mip) {
			const DirectX::Image* img = scratch.GetImage(static_cast<size_t>(a_req.targetMipBias + mip), 0u, 0u);
			if (img == nullptr || img->pixels == nullptr || img->rowPitch == 0u) {
				return result;
			}
			subData[mip].pSysMem = img->pixels;
			subData[mip].SysMemPitch = static_cast<UINT>(img->rowPitch);
			subData[mip].SysMemSlicePitch = static_cast<UINT>(img->slicePitch);
		}

		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = newW;
		texDesc.Height = newH;
		texDesc.MipLevels = newMips;
		texDesc.ArraySize = 1u;
		texDesc.Format = texFormat;
		texDesc.SampleDesc.Count = 1u;
		texDesc.SampleDesc.Quality = 0u;
		texDesc.Usage = D3D11_USAGE_IMMUTABLE;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

		if (isStopping()) {
			return result;
		}

		winrt::com_ptr<ID3D11Texture2D> newTex;
		if (FAILED(dev->CreateTexture2D(&texDesc, subData.data(), newTex.put())) || !newTex) {
			return result;
		}
		if (isStopping()) {
			if (shouldLeakOnExit()) {
				(void)newTex.detach();
			}
			return result;
		}

		// A chained CreateTexture2D hook can substitute a tiled object even for our immutable request.
		D3D11_TEXTURE2D_DESC actual{};
		newTex->GetDesc(&actual);
		if (IsTiledTexture(actual)) {
			ReportTiledTextureOnce();
			return result;
		}
		Util::SetResourceName(newTex.get(), "TextureStreaming::StreamedTex");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = srvFormat;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0u;
		srvDesc.Texture2D.MipLevels = newMips;

		winrt::com_ptr<ID3D11ShaderResourceView> newSRV;
		if (FAILED(dev->CreateShaderResourceView(newTex.get(), &srvDesc, newSRV.put())) || !newSRV) {
			if (shouldLeakOnExit()) {
				(void)newTex.detach();
			}
			return result;
		}
		Util::SetResourceName(newSRV.get(), "TextureStreaming::StreamedSRV");

		if (isStopping()) {
			if (shouldLeakOnExit()) {
				(void)newTex.detach();
				(void)newSRV.detach();
			}
			return result;
		}

		result.newTexture = std::move(newTex);
		result.newSRV = std::move(newSRV);
		result.newWidth = newW;
		result.newHeight = newH;
		result.newMipLevels = newMips;
		result.newBytes = EstimateTexture2DBytes(newW, newH, newMips, texFormat);
		result.succeeded = true;
		return result;
	}

	void MipStreamWorker::WorkerLoop(std::shared_ptr<WorkerState> a_state)
	{
		if (!a_state) {
			return;
		}

		std::vector<uint8_t> scratchBytes;
		scratchBytes.reserve(4u * kBytesPerMB);

		while (!a_state->stopRequested.load(std::memory_order_acquire) && !globals::game::quitGame.load(std::memory_order_acquire)) {
			StreamRequest req{};
			{
				std::unique_lock lock(a_state->queueMutex);
				a_state->queueCv.wait(lock, [&a_state]() {
					return a_state->stopRequested.load(std::memory_order_acquire) ||
					       globals::game::quitGame.load(std::memory_order_acquire) ||
					       !a_state->requestQueue.empty();
				});
				if (a_state->stopRequested.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire)) {
					break;
				}
				req = std::move(a_state->requestQueue.front());
				a_state->requestQueue.pop_front();
			}

			// Skip work early if the entry was already destroyed or externally replaced before we started reading disk.
			{
				std::scoped_lock lock(a_state->registryMutex);
				const auto it = a_state->registry.find(req.sourceTexture);
				if (it == a_state->registry.end() || it->second.generation != req.generation || it->second.externallyReplaced) {
					continue;
				}
			}

			CompletedSwap completed = ExecuteStreamRequest(req, a_state, scratchBytes);
			if (a_state->stopRequested.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire)) {
				if (a_state->leakedForExit.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire)) {
					(void)completed.newTexture.detach();
					(void)completed.newSRV.detach();
				}
				break;
			}
			{
				std::scoped_lock lock(a_state->completedMutex);
				if (a_state->stopRequested.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire)) {
					if (a_state->leakedForExit.load(std::memory_order_acquire) || globals::game::quitGame.load(std::memory_order_acquire)) {
						(void)completed.newTexture.detach();
						(void)completed.newSRV.detach();
					}
					break;
				}
				a_state->completedQueue.push_back(std::move(completed));
			}
		}
	}

	StreamTelemetry MipStreamWorker::GetTelemetry() const
	{
		StreamTelemetry out{};
		out.loadTimeTrimmedTotal = loadTimeTrimmedTotal_.load(std::memory_order_relaxed);
		out.loadTimePinnedTotal = loadTimePinnedTotal_.load(std::memory_order_relaxed);
		out.loadTimeBytesSaved = loadTimeBytesSaved_.load(std::memory_order_relaxed);
		out.loadTimeTaggedTotal = loadTimeTaggedTotal_.load(std::memory_order_relaxed);
		out.loadTimeUntaggedTotal = loadTimeUntaggedTotal_.load(std::memory_order_relaxed);
		out.loadTimeHashMatchTotal = loadTimeHashMatchTotal_.load(std::memory_order_relaxed);
		out.loadTimeThreadMatchTotal = loadTimeThreadMatchTotal_.load(std::memory_order_relaxed);
		out.loadTimeHeaderMatchTotal = loadTimeHeaderMatchTotal_.load(std::memory_order_relaxed);
		out.retroactivelyTaggedTotal = retroactivelyTaggedTotal_.load(std::memory_order_relaxed);
		out.pinnedRestoredCount = pinnedRestoredCount_.load(std::memory_order_relaxed);
		out.runtimeNetBytesDelta = runtimeNetBytesDelta_.load(std::memory_order_relaxed);
		out.promotedCount = promotedCount_.load(std::memory_order_relaxed);
		out.demotedCount = demotedCount_.load(std::memory_order_relaxed);
		out.failedLoadsCount = failedLoadsCount_.load(std::memory_order_relaxed);
		out.deferredReleaseCount = deferredReleaseCount_.load(std::memory_order_relaxed);
		out.frameIndex = currentFrame_.load(std::memory_order_relaxed);

		if (auto state = workerState_) {
			{
				std::scoped_lock lock(state->registryMutex);
				out.totalTracked = static_cast<uint64_t>(state->registry.size());
				for (const auto& [ptr, entry] : state->registry) {
					out.activeTrackedBytes += entry.currentBytes;
					out.activeOriginalBytes += entry.originalBytes;
					if (entry.pinned) {
						++out.pinnedTrackedCount;
					} else if (entry.currentMipBias > 0u) {
						++out.trimmedCount;
					} else {
						++out.residentCount;
					}
				}
			}

			{
				std::scoped_lock lock(state->queueMutex);
				out.asyncQueueDepth = static_cast<uint64_t>(state->requestQueue.size());
			}

			{
				std::scoped_lock lock(state->completedMutex);
				out.readySwapDepth = static_cast<uint64_t>(state->completedQueue.size());
			}
		}

		{
			std::scoped_lock lock(eventMutex_);
			out.recentEvents.assign(eventLog_.begin(), eventLog_.end());
		}

		return out;
	}
}  // namespace texture_streaming
