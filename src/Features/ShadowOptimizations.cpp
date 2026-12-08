#include "ShadowOptimizations.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.shadow_optimizations."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ShadowOptimizations::Settings,
	Enabled,
	EnableCascadeCaching,
	EnableTexelSnapping,
	EnableCasterMicroCulling,
	Cascade1Interval,
	Cascade2Interval,
	SunAngleThresholdDeg,
	CameraMoveThresholdScale,
	MinCasterTexels)

namespace
{
	constexpr uint32_t kUtilityTechniqueBase = 0x2Bu;
	constexpr float kMinCameraMoveUnits = 16.0f;
	constexpr float kMaxCameraMoveUnits = 1024.0f;
	constexpr float kMaxSafeMicroCullRadius = 32.0f;
	constexpr float kTelemetryEmaAlpha = 0.1f;

	void ClampFloatSetting(float& a_value, float a_min, float a_max, float a_default) noexcept
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	bool IsFiniteVec3(const RE::NiPoint3& a_v) noexcept
	{
		return std::isfinite(a_v.x) && std::isfinite(a_v.y) && std::isfinite(a_v.z);
	}

	bool IsFiniteMatrix(const DirectX::XMFLOAT4X4& a_m) noexcept
	{
		for (int r = 0; r < 4; ++r) {
			for (int c = 0; c < 4; ++c) {
				if (!std::isfinite(a_m.m[r][c]))
					return false;
			}
		}
		return true;
	}

	bool IsHardInvalidation(ShadowOptimizations::InvalidationReason a_reason) noexcept
	{
		return a_reason != ShadowOptimizations::InvalidationReason::None &&
		       a_reason != ShadowOptimizations::InvalidationReason::StaggerIntervalExpired;
	}

	RE::TESObjectREFR* FindOwnerReference(const RE::NiAVObject* a_object) noexcept
	{
		const RE::NiAVObject* cursor = a_object;
		for (int depth = 0; depth < 3 && cursor; ++depth) {
			if (auto* ref = cursor->GetUserData())
				return ref;
			cursor = cursor->parent;
		}
		return nullptr;
	}

	bool IsProtectedFormType(RE::FormType a_type) noexcept
	{
		switch (a_type) {
		case RE::FormType::NPC:
		case RE::FormType::ActorCharacter:
		case RE::FormType::LeveledNPC:
		case RE::FormType::Tree:
		case RE::FormType::Door:
		case RE::FormType::Land:
			return true;
		default:
			return false;
		}
	}
}

thread_local ShadowOptimizations::ActiveCascadeRenderContext ShadowOptimizations::s_activeRender{};

ShadowOptimizations::ShadowOptimizations()
{
	s_instance = this;
}

ShadowOptimizations::~ShadowOptimizations()
{
	if (s_instance == this) {
		ShadowmapRasterizerFix::SetCascadeCallbacks(nullptr, nullptr);
		ShadowmapCascadeCullingFix::SetPostBuildCascadeCullingCallback(nullptr);
		s_instance = nullptr;
	}
	ReleaseGpuCaches();
}

void ShadowOptimizations::SetExtensionHooks(const ExtensionHooks& a_hooks) noexcept
{
	extensionHooks_ = a_hooks;
}

bool ShadowOptimizations::GetCascadeSnapshot(uint32_t a_cascade, CascadeSnapshot& a_out) const noexcept
{
	if (a_cascade >= kMaxCascades)
		return false;
	a_out = cascadeSnapshots_[a_cascade];
	return true;
}

void ShadowOptimizations::ForceRefreshCascades(InvalidationReason a_reason) noexcept
{
	const auto reasonByte = static_cast<uint8_t>(a_reason);
	if (reasonByte != 0u)
		pendingInvalidation_.store(reasonByte, std::memory_order_release);
}

void ShadowOptimizations::ClampSettings() noexcept
{
	const Settings defaults{};
	settings.Cascade1Interval = std::clamp(settings.Cascade1Interval, 1, 8);
	settings.Cascade2Interval = std::clamp(settings.Cascade2Interval, 1, 12);
	ClampFloatSetting(settings.SunAngleThresholdDeg, 0.05f, 2.0f, defaults.SunAngleThresholdDeg);
	ClampFloatSetting(settings.CameraMoveThresholdScale, 0.005f, 0.15f, defaults.CameraMoveThresholdScale);
	ClampFloatSetting(settings.MinCasterTexels, 0.5f, 6.0f, defaults.MinCasterTexels);
}

void ShadowOptimizations::LoadSettings(json& o_json)
{
	settings = o_json;
	ClampSettings();
	ForceRefreshCascades(InvalidationReason::SettingsChanged);
}

void ShadowOptimizations::SaveSettings(json& o_json)
{
	o_json = settings;
}

void ShadowOptimizations::RestoreDefaultSettings()
{
	settings = {};
	ForceRefreshCascades(InvalidationReason::SettingsChanged);
}

void ShadowOptimizations::ReleaseGpuCaches() noexcept
{
	for (auto& entry : cascadeCaches_) {
		entry.cachedTexture = nullptr;
		entry.hasValidGpuSlice = false;
		entry.hasValidSnapshot = false;
		entry.sourceTexturePtr = nullptr;
	}
	for (auto& snap : cascadeSnapshots_) {
		snap.cachedDepthTexture = nullptr;
		snap.hasValidCache = false;
	}
}

void ShadowOptimizations::ClearCascadeCacheMetadata(InvalidationReason a_reason) noexcept
{
	for (uint32_t c = 1; c < kMaxCascades; ++c) {
		cascadeCaches_[c].hasValidSnapshot = false;
		cascadeCaches_[c].hasValidGpuSlice = false;
		cascadeSnapshots_[c].hasValidCache = false;
		liveTelemetry_[c].hasGpuCache = false;
		liveTelemetry_[c].lastInvalidation = a_reason;
	}
	lastGlobalInvalidation_ = a_reason;
}

void ShadowOptimizations::ConsumePendingInvalidation() noexcept
{
	const auto raw = pendingInvalidation_.exchange(static_cast<uint8_t>(InvalidationReason::None), std::memory_order_acq_rel);
	if (raw != static_cast<uint8_t>(InvalidationReason::None)) {
		ClearCascadeCacheMetadata(static_cast<InvalidationReason>(raw));
	}
}

void ShadowOptimizations::SetupResources()
{
	ReleaseGpuCaches();
	ForceRefreshCascades(InvalidationReason::ShadowTargetChanged);
}

void ShadowOptimizations::Reset()
{
	const uint32_t microCulled = currentFrameMicroCulledDraws_.exchange(0u, std::memory_order_relaxed);
	const uint32_t cachedSkipped = currentFrameCachedSkippedDraws_.exchange(0u, std::memory_order_relaxed);

	totalMicroCulledDraws_ += microCulled;
	totalCachedSkippedDraws_ += cachedSkipped;
	smoothMicroCulledDraws_ = smoothMicroCulledDraws_ * (1.0f - kTelemetryEmaAlpha) + static_cast<float>(microCulled) * kTelemetryEmaAlpha;
	smoothCachedSkippedDraws_ = smoothCachedSkippedDraws_ * (1.0f - kTelemetryEmaAlpha) + static_cast<float>(cachedSkipped) * kTelemetryEmaAlpha;

	for (uint32_t c = 0; c < kMaxCascades; ++c) {
		auto& ct = liveTelemetry_[c];
		const uint64_t total = ct.liveRenders + ct.cachedSkips;
		ct.hitRatePercent = total > 0 ? (100.0f * static_cast<float>(ct.cachedSkips) / static_cast<float>(total)) : 0.0f;
	}

	std::scoped_lock lock(telemetryMutex_);
	publishedTelemetry_.activeCascades = activeCascadesCount_;
	publishedTelemetry_.lastFrameMicroCulledDraws = microCulled;
	publishedTelemetry_.lastFrameCachedSkippedDraws = cachedSkipped;
	publishedTelemetry_.smoothMicroCulledDraws = smoothMicroCulledDraws_;
	publishedTelemetry_.smoothCachedSkippedDraws = smoothCachedSkippedDraws_;
	publishedTelemetry_.totalSkippedCascadeRenders = totalSkippedCascadeRenders_;
	publishedTelemetry_.totalMicroCulledDraws = totalMicroCulledDraws_;
	publishedTelemetry_.totalCachedSkippedDraws = totalCachedSkippedDraws_;
	publishedTelemetry_.lastGlobalInvalidation = lastGlobalInvalidation_;
	publishedTelemetry_.cascades = liveTelemetry_;
}

void ShadowOptimizations::PostPostLoad()
{
	s_instance = this;
	if (hooksInstalled_)
		return;
	hooksInstalled_ = true;

	stl::write_vfunc<0x10, BSShadowDirectionalLight_UpdateCamera>(RE::VTABLE_BSShadowDirectionalLight[0]);
	stl::write_vfunc<0x0A, BSShadowDirectionalLight_Render>(RE::VTABLE_BSShadowDirectionalLight[0]);

	stl::detour_thunk<BSBatchRenderer_RenderPassImmediately>(REL::RelocationID(100854, 107644));
	if (BSBatchRenderer_RenderPassImmediately::func.address() == 0) {
		stl::write_thunk_call<BSBatchRenderer_RenderPassImmediately_CallSite>(
			REL::RelocationID(100852, 107642).address() + REL::Relocate(0x29E, 0x28F));
		logger::info("[Shadow Optimizations] Installed call-site fallback hook on BSBatchRenderer::RenderPassImmediately");
	}

	ShadowmapRasterizerFix::SetCascadeCallbacks(&OnPreRenderCascadeStatic, &OnPostRenderCascadeStatic);
	ShadowmapCascadeCullingFix::SetPostBuildCascadeCullingCallback(&OnPostBuildCascadeCullingStatic);

	logger::info("[Shadow Optimizations] Installed directional cascade caching and micro-culling hooks");
}

void ShadowOptimizations::DataLoaded()
{
	if (eventSinksRegistered_)
		return;
	eventSinksRegistered_ = true;

	if (auto* ui = globals::game::ui ? globals::game::ui : RE::UI::GetSingleton()) {
		if (auto* menuSource = ui->GetEventSource<RE::MenuOpenCloseEvent>())
			menuSource->AddEventSink(&eventHandler_);
	}

	if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
		if (auto* fastTravel = holder->GetEventSource<RE::TESFastTravelEndEvent>())
			fastTravel->AddEventSink(&eventHandler_);
		if (auto* waitStop = holder->GetEventSource<RE::TESWaitStopEvent>())
			waitStop->AddEventSink(&eventHandler_);
		if (auto* sleepStop = holder->GetEventSource<RE::TESSleepStopEvent>())
			sleepStop->AddEventSink(&eventHandler_);
	}
}

void ShadowOptimizations::GameReset()
{
	ForceRefreshCascades(InvalidationReason::GameResetOrLoad);
}

void ShadowOptimizations::GameLoaded()
{
	ForceRefreshCascades(InvalidationReason::GameResetOrLoad);
}

RE::BSEventNotifyControl ShadowOptimizations::InvalidationEventHandler::ProcessEvent(
	const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	if (a_event && s_instance) {
		if (a_event->menuName == RE::LoadingMenu::MENU_NAME ||
			a_event->menuName == RE::MainMenu::MENU_NAME ||
			a_event->menuName == RE::MapMenu::MENU_NAME) {
			s_instance->ForceRefreshCascades(InvalidationReason::LoadingOrMainMenu);
		} else if (a_event->menuName == RE::SleepWaitMenu::MENU_NAME && !a_event->opening) {
			s_instance->ForceRefreshCascades(InvalidationReason::FastTravelOrTimeJump);
		}
	}
	return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl ShadowOptimizations::InvalidationEventHandler::ProcessEvent(
	const RE::TESFastTravelEndEvent*, RE::BSTEventSource<RE::TESFastTravelEndEvent>*)
{
	if (s_instance)
		s_instance->ForceRefreshCascades(InvalidationReason::FastTravelOrTimeJump);
	return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl ShadowOptimizations::InvalidationEventHandler::ProcessEvent(
	const RE::TESWaitStopEvent*, RE::BSTEventSource<RE::TESWaitStopEvent>*)
{
	if (s_instance)
		s_instance->ForceRefreshCascades(InvalidationReason::FastTravelOrTimeJump);
	return RE::BSEventNotifyControl::kContinue;
}

RE::BSEventNotifyControl ShadowOptimizations::InvalidationEventHandler::ProcessEvent(
	const RE::TESSleepStopEvent*, RE::BSTEventSource<RE::TESSleepStopEvent>*)
{
	if (s_instance)
		s_instance->ForceRefreshCascades(InvalidationReason::FastTravelOrTimeJump);
	return RE::BSEventNotifyControl::kContinue;
}

bool ShadowOptimizations::IsSunDirectionalLight(const RE::BSShadowDirectionalLight* a_light) const noexcept
{
	if (!a_light || !globals::game::smState)
		return false;
	const auto* shadowSceneNode = globals::game::smState->shadowSceneNode[0];
	return shadowSceneNode && shadowSceneNode->GetRuntimeData().sunShadowDirLight == a_light;
}

bool ShadowOptimizations::BSShadowDirectionalLight_UpdateCamera::thunk(RE::BSShadowDirectionalLight* a_this, const RE::NiCamera* a_viewCamera)
{
	auto* self = s_instance;
	const bool track = self && self->loaded && !REL::Module::IsVR() &&
	                   (!globals::state || !globals::state->activeReflections) &&
	                   self->IsSunDirectionalLight(a_this);

	if (track) {
		self->updatingDirLight_ = a_this;
		self->cullingCascadeCounter_ = 0;
		for (auto& obs : self->cullingObserved_)
			obs = {};
	}

	const bool result = func(a_this, a_viewCamera);

	if (track) {
		if (result)
			self->OnPostUpdateCamera(a_this, a_viewCamera);
		self->updatingDirLight_ = nullptr;
	}

	return result;
}

void ShadowOptimizations::BSShadowDirectionalLight_Render::thunk(RE::BSShadowDirectionalLight* a_this, std::uint32_t& a_index)
{
	auto* self = s_instance;
	const bool track = self && self->loaded && !REL::Module::IsVR() &&
	                   (!globals::state || !globals::state->activeReflections) &&
	                   self->IsSunDirectionalLight(a_this);

	if (track)
		self->renderingDirLight_ = a_this;

	func(a_this, a_index);

	if (track) {
		s_activeRender = {};
		self->renderingDirLight_ = nullptr;
	}
}

void ShadowOptimizations::BSBatchRenderer_RenderPassImmediately::thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
{
	if (s_activeRender.inDirectionalCascade && s_instance && s_instance->ShouldSkipRenderPass(a_pass, a_technique))
		return;
	func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

void ShadowOptimizations::BSBatchRenderer_RenderPassImmediately_CallSite::thunk(RE::BSRenderPass* a_pass, uint32_t a_technique, bool a_alphaTest, uint32_t a_renderFlags)
{
	if (s_activeRender.inDirectionalCascade && s_instance && s_instance->ShouldSkipRenderPass(a_pass, a_technique))
		return;
	func(a_pass, a_technique, a_alphaTest, a_renderFlags);
}

bool ShadowOptimizations::OnPreRenderCascadeStatic(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, void*, void*, uint32_t)
{
	return s_instance ? s_instance->OnPreRenderCascade(a_light, a_cascade) : true;
}

void ShadowOptimizations::OnPostRenderCascadeStatic(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, bool a_rendered, void*, void*, uint32_t)
{
	if (s_instance)
		s_instance->OnPostRenderCascade(a_light, a_cascade, a_rendered);
}

void ShadowOptimizations::OnPostBuildCascadeCullingStatic(ShadowmapCascadeCullingFix::CascadeCullingCallbackContext& a_ctx)
{
	if (s_instance)
		s_instance->OnPostBuildCascadeCulling(a_ctx);
}

void ShadowOptimizations::OnPostBuildCascadeCulling(ShadowmapCascadeCullingFix::CascadeCullingCallbackContext& a_ctx)
{
	if (!updatingDirLight_ || a_ctx.dirLight != updatingDirLight_)
		return;
	if (cullingCascadeCounter_ >= kMaxCascades)
		return;

	auto& obs = cullingObserved_[cullingCascadeCounter_++];
	obs.observed = true;
	obs.lightDir = a_ctx.lightDir;
	obs.cameraPos = a_ctx.cameraPos;

	RE::NiPoint3 minPt = a_ctx.frustumSplit.nearFace[0];
	RE::NiPoint3 maxPt = minPt;
	for (uint32_t i = 0; i < 4; ++i) {
		for (const auto& pt : { a_ctx.frustumSplit.nearFace[i], a_ctx.frustumSplit.farFace[i] }) {
			minPt.x = std::min(minPt.x, pt.x);
			minPt.y = std::min(minPt.y, pt.y);
			minPt.z = std::min(minPt.z, pt.z);
			maxPt.x = std::max(maxPt.x, pt.x);
			maxPt.y = std::max(maxPt.y, pt.y);
			maxPt.z = std::max(maxPt.z, pt.z);
		}
	}
	obs.splitWorldSpan = (maxPt - minPt).Length();
}

ID3D11Texture2D* ShadowOptimizations::ResolveDescriptorTexture(const RE::BSShadowLight::ShadowmapDescriptor& a_desc, D3D11_TEXTURE2D_DESC& a_outDesc) const noexcept
{
	auto* renderer = globals::game::renderer;
	if (!renderer)
		return nullptr;

	const auto targetIndex = static_cast<int32_t>(a_desc.renderTarget);
	if (targetIndex < 0 || targetIndex >= static_cast<int32_t>(RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL))
		return nullptr;

	const auto& depthStencil = renderer->GetDepthStencilData().depthStencils[targetIndex];
	if (!depthStencil.texture)
		return nullptr;

	depthStencil.texture->GetDesc(&a_outDesc);
	return depthStencil.texture;
}

bool ShadowOptimizations::ApplyTexelSnapping(RE::BSShadowLight::ShadowmapDescriptor& a_desc, uint32_t a_texW, uint32_t a_texH) const noexcept
{
	auto* camera = a_desc.camera.get();
	if (!camera || a_texW == 0 || a_texH == 0)
		return false;

	const auto& vf = camera->GetRuntimeData2().viewFrustum;
	if (!vf.bOrtho)
		return false;

	DirectX::XMFLOAT4X4 m{};
	std::memcpy(&m, &a_desc.lightTransform, sizeof(m));
	if (!IsFiniteMatrix(m))
		return false;

	// Verify strictly orthographic projection matrix layout before adjusting translation.
	if (std::abs(m._44 - 1.0f) > 1e-4f || std::abs(m._14) > 1e-5f || std::abs(m._24) > 1e-5f || std::abs(m._34) > 1e-5f)
		return false;

	const RE::NiPoint3 gradU{ m._11, m._21, m._31 };
	const RE::NiPoint3 gradV{ m._12, m._22, m._32 };
	const float lenSqU = gradU.Dot(gradU);
	const float lenSqV = gradV.Dot(gradV);
	if (lenSqU <= 1e-14f || lenSqV <= 1e-14f)
		return false;

	const float lenU = std::sqrt(lenSqU);
	const float lenV = std::sqrt(lenSqV);
	if (std::abs(gradU.Dot(gradV)) > 1e-2f * lenU * lenV)
		return false;

	// Self-verify alignment with NiCamera's orthonormal right (col 2) and up (col 1) axes and frustum extents.
	const auto& rot = camera->world.rotate.entry;
	const RE::NiPoint3 camUp{ rot[0][1], rot[1][1], rot[2][1] };
	const RE::NiPoint3 camRight{ rot[0][2], rot[1][2], rot[2][2] };
	const float frustW = std::abs(vf.fRight - vf.fLeft);
	const float frustH = std::abs(vf.fTop - vf.fBottom);
	if (frustW <= 1e-3f || frustH <= 1e-3f)
		return false;
	if (std::abs(gradU.Dot(camRight)) < 0.99f * lenU || std::abs(gradV.Dot(camUp)) < 0.99f * lenV)
		return false;
	if (std::abs(frustW * lenU - 1.0f) > 0.05f || std::abs(frustH * lenV - 1.0f) > 0.05f)
		return false;

	const float texW = static_cast<float>(a_texW);
	const float texH = static_cast<float>(a_texH);
	const float du = std::round(m._41 * texW) / texW - m._41;
	const float dv = std::round(m._42 * texH) / texH - m._42;
	if (std::abs(du) < 1e-7f && std::abs(dv) < 1e-7f)
		return true;

	const RE::NiPoint3 deltaCam = gradU * (-du / lenSqU) + gradV * (-dv / lenSqV);
	if (!IsFiniteVec3(deltaCam))
		return false;

	const float maxTexelWorldSize = std::max(1.0f / (lenU * texW), 1.0f / (lenV * texH));
	if (deltaCam.Length() > maxTexelWorldSize * 1.05f)
		return false;

	// Apply identical sub-texel shift to lightTransform, shadow camera, worldToCam, and culling planes.
	m._41 += du;
	m._42 += dv;
	std::memcpy(&a_desc.lightTransform, &m, sizeof(m));

	camera->world.translate += deltaCam;
	if (!camera->parent)
		camera->local.translate += deltaCam;

	auto& w2c = camera->GetRuntimeData().worldToCam;
	if (std::abs(w2c[3][3] - 1.0f) < 1e-3f && std::abs(w2c[3][0]) < 1e-4f && std::abs(w2c[3][1]) < 1e-4f && std::abs(w2c[3][2]) < 1e-4f) {
		for (int r = 0; r < 3; ++r)
			w2c[r][3] -= w2c[r][0] * deltaCam.x + w2c[r][1] * deltaCam.y + w2c[r][2] * deltaCam.z;
	}

	const auto activeMask = a_desc.clipPlanes.activePlanes.underlying();
	for (uint32_t p = 0; p < RE::NiFrustumPlanes::Planes::kTotal; ++p) {
		if ((activeMask & (1u << p)) != 0u)
			a_desc.clipPlanes.cullingPlanes[p].constant += a_desc.clipPlanes.cullingPlanes[p].normal.Dot(deltaCam);
	}

	return true;
}

void ShadowOptimizations::RestoreCachedDescriptor(RE::BSShadowLight::ShadowmapDescriptor& a_desc, const CascadeCacheEntry& a_cache) const noexcept
{
	std::memcpy(&a_desc.lightTransform, &a_cache.lightTransform, sizeof(a_desc.lightTransform));
	a_desc.clipPlanes = a_cache.clipPlanes;
	a_desc.port = a_cache.port;

	if (auto* camera = a_desc.camera.get()) {
		camera->world = a_cache.cameraWorld;
		if (!camera->parent)
			camera->local = a_cache.cameraLocal;
		std::memcpy(camera->GetRuntimeData().worldToCam, a_cache.cameraWorldToCam, sizeof(a_cache.cameraWorldToCam));
		camera->GetRuntimeData2().viewFrustum = a_cache.cameraFrustum;
	}
}

void ShadowOptimizations::CaptureDescriptorMetadata(uint32_t a_cascade, const RE::BSShadowLight::ShadowmapDescriptor& a_desc,
	const RE::NiPoint3& a_sunDir, const RE::NiPoint3& a_cameraPos, RE::FormID a_cellFormId,
	RE::FormID a_worldspaceFormId, bool a_isInterior, uint32_t a_celestialGen,
	ID3D11Texture2D* a_engineTex, const D3D11_TEXTURE2D_DESC& a_engineDesc, uint32_t a_frame) noexcept
{
	auto& cache = cascadeCaches_[a_cascade];
	std::memcpy(&cache.lightTransform, &a_desc.lightTransform, sizeof(cache.lightTransform));
	cache.clipPlanes = a_desc.clipPlanes;
	cache.port = a_desc.port;

	if (auto* camera = a_desc.camera.get()) {
		cache.cameraWorld = camera->world;
		cache.cameraLocal = camera->local;
		std::memcpy(cache.cameraWorldToCam, camera->GetRuntimeData().worldToCam, sizeof(cache.cameraWorldToCam));
		cache.cameraFrustum = camera->GetRuntimeData2().viewFrustum;
	}

	cache.sunDir = a_sunDir;
	cache.cameraPos = a_cameraPos;
	cache.cellFormId = a_cellFormId;
	cache.worldspaceFormId = a_worldspaceFormId;
	cache.isInterior = a_isInterior;
	cache.celestialGeneration = a_celestialGen;

	cache.renderTarget = a_desc.renderTarget;
	cache.shadowmapSlice = a_desc.shadowmapIndex;
	cache.sourceTexturePtr = a_engineTex;
	cache.texWidth = a_engineDesc.Width;
	cache.texHeight = a_engineDesc.Height;
	cache.texMipLevels = std::max(a_engineDesc.MipLevels, 1u);
	cache.texFormat = a_engineDesc.Format;
	cache.texSampleDesc = a_engineDesc.SampleDesc;

	cache.worldWidth = framePlans_[a_cascade].worldWidth;
	cache.worldHeight = framePlans_[a_cascade].worldHeight;
	cache.texelsPerWorldUnit = framePlans_[a_cascade].texelsPerWorldUnit;
	cache.lastRenderedFrame = a_frame;
	cache.hasValidSnapshot = true;
}

void ShadowOptimizations::OnPostUpdateCamera(RE::BSShadowDirectionalLight* a_dirLight, const RE::NiCamera* a_viewCamera)
{
	for (auto& plan : framePlans_)
		plan = {};

	if (!loaded || !settings.Enabled) {
		ClearCascadeCacheMetadata(InvalidationReason::SettingsChanged);
		return;
	}

	// Ignore auxiliary cameras (e.g. map or reflection cameras) when the world root camera is active.
	if (auto* worldCam = RE::Main::WorldRootCamera(); worldCam && a_viewCamera && a_viewCamera != worldCam)
		return;

	auto& lightData = a_dirLight->GetRuntimeData();
	auto& dirData = a_dirLight->GetShadowDirectionalLightRuntimeData();

	if (extensionHooks_.onSplitOverride) {
		extensionHooks_.onSplitOverride(a_dirLight, dirData.startSplitDistances, dirData.endSplitDistances, extensionHooks_.userData);
	}

	const uint32_t descriptorCount = std::min(lightData.shadowmapDescriptors.size(), kMaxCascades);
	frameActiveCascadeCount_ = descriptorCount;
	activeCascadesCount_ = descriptorCount;
	if (descriptorCount == 0)
		return;

	const auto* state = globals::state;
	const uint32_t currentFrame = state ? state->frameCount : 0u;
	const bool inMenuOrLoading = !state || state->IsMainOrLoadingMenuOpen() || state->isMapMenuOpen;

	const auto* tes = globals::game::tes ? globals::game::tes : RE::TES::GetSingleton();
	frameIsInterior_ = tes && tes->interiorCell != nullptr;
	frameWorldspaceFormId_ = (!frameIsInterior_ && tes && tes->GetRuntimeData2().worldSpace) ?
	                             tes->GetRuntimeData2().worldSpace->GetFormID() :
	                             0u;
	frameCellFormId_ = 0u;
	if (frameIsInterior_) {
		frameCellFormId_ = tes->interiorCell->GetFormID();
	} else if (auto* player = globals::game::player ? globals::game::player : RE::PlayerCharacter::GetSingleton()) {
		if (auto* parentCell = player->GetParentCell())
			frameCellFormId_ = parentCell->GetFormID();
	}

	frameCelestialGeneration_ = Util::GetCompletedCelestialTransitionGeneration();

	frameSunDir_ = -dirData.sunVector;
	if (const float len = frameSunDir_.Length(); len > 1e-6f)
		frameSunDir_ /= len;
	else
		frameSunDir_ = { 0.0f, 0.0f, 1.0f };

	frameCameraPos_ = a_viewCamera ? a_viewCamera->world.translate : Util::GetEyePosition();

	ConsumePendingInvalidation();

	const float sunAngleThresholdCos = std::cos(settings.SunAngleThresholdDeg * (DirectX::XM_PI / 180.0f));

	std::array<bool, kMaxCascades> hardDirty{};
	std::array<bool, kMaxCascades> softDue{};
	std::array<uint32_t, kMaxCascades> softOverdue{};
	std::array<ID3D11Texture2D*, kMaxCascades> resolvedTextures{};
	std::array<D3D11_TEXTURE2D_DESC, kMaxCascades> resolvedDescs{};
	uint32_t hardDirtyFarCount = 0;

	// Resolve every cascade's backing texture up front so we can detect aliased (texture, slice) pairs before caching.
	for (uint32_t c = 0; c < descriptorCount; ++c) {
		resolvedTextures[c] = ResolveDescriptorTexture(lightData.shadowmapDescriptors[c], resolvedDescs[c]);
	}

	// Evaluate per-cascade geometry metrics and dirty criteria. Cascade 0 is always 100% live.
	for (uint32_t c = 0; c < descriptorCount; ++c) {
		auto& desc = lightData.shadowmapDescriptors[c];
		auto& plan = framePlans_[c];
		plan.valid = true;

		ID3D11Texture2D* engineTex = resolvedTextures[c];
		const D3D11_TEXTURE2D_DESC& engineDesc = resolvedDescs[c];

		bool sliceAliased = false;
		if (c >= 1 && engineTex) {
			for (uint32_t other = 0; other < descriptorCount; ++other) {
				if (other == c)
					continue;
				if (resolvedTextures[other] == engineTex &&
					lightData.shadowmapDescriptors[other].shadowmapIndex == desc.shadowmapIndex) {
					sliceAliased = true;
					break;
				}
			}
		}
		plan.sliceAliased = sliceAliased;

		const int32_t portW = desc.port.GetWidth();
		const int32_t portH = desc.port.GetHeight();
		plan.width = portW > 0 ? static_cast<uint32_t>(portW) : engineDesc.Width;
		plan.height = portH > 0 ? static_cast<uint32_t>(portH) : engineDesc.Height;
		if (engineDesc.Width > 0 && plan.width > engineDesc.Width)
			plan.width = engineDesc.Width;
		if (engineDesc.Height > 0 && plan.height > engineDesc.Height)
			plan.height = engineDesc.Height;

		DirectX::XMFLOAT4X4 m{};
		std::memcpy(&m, &desc.lightTransform, sizeof(m));
		const RE::NiPoint3 gradU{ m._11, m._21, m._31 };
		const RE::NiPoint3 gradV{ m._12, m._22, m._32 };
		const float lenU = gradU.Length();
		const float lenV = gradV.Length();
		plan.worldWidth = lenU > 1e-7f ? (1.0f / lenU) : 0.0f;
		plan.worldHeight = lenV > 1e-7f ? (1.0f / lenV) : 0.0f;
		plan.texelsPerWorldUnit = std::max(lenU * static_cast<float>(plan.width), lenV * static_cast<float>(plan.height));
		plan.maxRadiusToCull = (c >= 1 && plan.texelsPerWorldUnit > 1e-5f) ?
		                           std::min(settings.MinCasterTexels / (2.0f * plan.texelsPerWorldUnit), kMaxSafeMicroCullRadius) :
		                           0.0f;

		liveTelemetry_[c].resolutionWidth = plan.width;
		liveTelemetry_[c].resolutionHeight = plan.height;
		liveTelemetry_[c].worldWidth = plan.worldWidth;

		if (c == 0) {
			plan.renderLive = true;
			plan.reason = InvalidationReason::None;
			continue;
		}

		if (!settings.EnableCascadeCaching) {
			plan.renderLive = true;
			plan.reason = InvalidationReason::None;
			hardDirty[c] = true;
			continue;
		}

		const auto& cache = cascadeCaches_[c];
		InvalidationReason reason = InvalidationReason::None;

		if (inMenuOrLoading) {
			reason = InvalidationReason::LoadingOrMainMenu;
		} else if (!engineTex || desc.shadowmapIndex >= engineDesc.ArraySize || sliceAliased) {
			reason = InvalidationReason::ShadowTargetChanged;
			if (sliceAliased) {
				cascadeCaches_[c].hasValidGpuSlice = false;
				cascadeCaches_[c].hasValidSnapshot = false;
			}
		} else if (!cache.hasValidSnapshot || !cache.hasValidGpuSlice || !cache.cachedTexture) {
			reason = InvalidationReason::Uninitialized;
		} else if (cache.isInterior != frameIsInterior_) {
			reason = InvalidationReason::InteriorSwitch;
		} else if (cache.worldspaceFormId != frameWorldspaceFormId_) {
			reason = InvalidationReason::WorldspaceChanged;
		} else if (cache.cellFormId != frameCellFormId_) {
			reason = InvalidationReason::CellChanged;
		} else if (cache.celestialGeneration != frameCelestialGeneration_) {
			reason = InvalidationReason::FastTravelOrTimeJump;
		} else if (cache.sourceTexturePtr != engineTex ||
				   cache.renderTarget != desc.renderTarget ||
				   cache.shadowmapSlice != desc.shadowmapIndex ||
				   cache.texWidth != engineDesc.Width ||
				   cache.texHeight != engineDesc.Height ||
				   cache.texFormat != engineDesc.Format ||
				   cache.texMipLevels != std::max(engineDesc.MipLevels, 1u)) {
			reason = InvalidationReason::ShadowTargetChanged;
		} else if (frameSunDir_.Dot(cache.sunDir) < sunAngleThresholdCos) {
			reason = InvalidationReason::SunAngleExceeded;
		} else {
			const float moveThreshold = std::clamp(
				std::max(plan.worldWidth, cache.worldWidth) * settings.CameraMoveThresholdScale,
				kMinCameraMoveUnits,
				kMaxCameraMoveUnits);
			const float camMove = (frameCameraPos_ - cache.cameraPos).Length();
			if (!std::isfinite(camMove) || camMove >= moveThreshold) {
				reason = InvalidationReason::CameraMoveExceeded;
			} else if (std::abs(plan.worldWidth - cache.worldWidth) > std::max(cache.worldWidth * 0.05f, 1.0f) ||
					   std::abs(plan.worldHeight - cache.worldHeight) > std::max(cache.worldHeight * 0.05f, 1.0f)) {
				reason = InvalidationReason::FrustumBoundsChanged;
			}
		}

		if (IsHardInvalidation(reason)) {
			hardDirty[c] = true;
			plan.renderLive = true;
			plan.reason = reason;
			++hardDirtyFarCount;
			lastGlobalInvalidation_ = reason;
		} else {
			const uint32_t interval = static_cast<uint32_t>(c == 1 ? settings.Cascade1Interval : settings.Cascade2Interval);
			if (interval <= 1u) {
				plan.renderLive = true;
				plan.reason = InvalidationReason::StaggerIntervalExpired;
				softDue[c] = true;
			} else {
				const uint32_t age = currentFrame - cache.lastRenderedFrame;
				if (age >= interval) {
					softDue[c] = true;
					softOverdue[c] = age - interval;
				}
				plan.renderLive = false;
				plan.reason = InvalidationReason::None;
			}
		}
	}

	// Enforce staggered alternation: at most one non-forced far cascade renders per frame unless starved.
	if (settings.EnableCascadeCaching && descriptorCount > 1) {
		uint32_t selectedSoftCascade = kMaxCascades;
		uint32_t bestOverdue = 0;

		for (uint32_t c = 1; c < descriptorCount; ++c) {
			if (hardDirty[c] || !softDue[c])
				continue;
			const uint32_t interval = static_cast<uint32_t>(c == 1 ? settings.Cascade1Interval : settings.Cascade2Interval);
			if (interval <= 1u || softOverdue[c] >= 2u) {
				framePlans_[c].renderLive = true;
				framePlans_[c].reason = InvalidationReason::StaggerIntervalExpired;
				continue;
			}
			if (hardDirtyFarCount == 0 && (selectedSoftCascade == kMaxCascades || softOverdue[c] >= bestOverdue)) {
				selectedSoftCascade = c;
				bestOverdue = softOverdue[c];
			}
		}

		if (selectedSoftCascade < descriptorCount) {
			framePlans_[selectedSoftCascade].renderLive = true;
			framePlans_[selectedSoftCascade].reason = InvalidationReason::StaggerIntervalExpired;
		}
	}

	// Apply texel snapping to live far cascades, or restore cached projection/camera state on cache hits.
	for (uint32_t c = 0; c < descriptorCount; ++c) {
		auto& desc = lightData.shadowmapDescriptors[c];
		auto& plan = framePlans_[c];

		if (c >= 1) {
			if (plan.renderLive) {
				if (settings.EnableTexelSnapping)
					ApplyTexelSnapping(desc, plan.width, plan.height);
			} else {
				RestoreCachedDescriptor(desc, cascadeCaches_[c]);
				plan.restoredFromCache = true;
			}
		}

		auto& snap = cascadeSnapshots_[c];
		snap.cascadeIndex = c;
		snap.shadowmapSlice = desc.shadowmapIndex;
		snap.renderTarget = desc.renderTarget;
		snap.resolutionWidth = plan.width;
		snap.resolutionHeight = plan.height;
		snap.worldWidth = plan.renderLive ? plan.worldWidth : cascadeCaches_[c].worldWidth;
		snap.worldHeight = plan.renderLive ? plan.worldHeight : cascadeCaches_[c].worldHeight;
		snap.texelsPerWorldUnit = plan.renderLive ? plan.texelsPerWorldUnit : cascadeCaches_[c].texelsPerWorldUnit;
		std::memcpy(&snap.lightTransform, &desc.lightTransform, sizeof(snap.lightTransform));
		snap.renderedLiveThisFrame = plan.renderLive;
		snap.hasValidCache = c >= 1 && cascadeCaches_[c].hasValidGpuSlice;
		snap.cachedDepthTexture = c >= 1 ? cascadeCaches_[c].cachedTexture.get() : nullptr;

		if (extensionHooks_.onCascadeEvaluated)
			extensionHooks_.onCascadeEvaluated(snap, extensionHooks_.userData);
	}
}

bool ShadowOptimizations::EnsureCacheTexture(uint32_t a_cascade, const D3D11_TEXTURE2D_DESC& a_engineDesc) noexcept
{
	if (a_cascade == 0 || a_cascade >= kMaxCascades || !globals::d3d::device)
		return false;

	auto& cache = cascadeCaches_[a_cascade];
	const uint32_t mipLevels = std::max(a_engineDesc.MipLevels, 1u);

	if (cache.cachedTexture) {
		D3D11_TEXTURE2D_DESC existing{};
		cache.cachedTexture->GetDesc(&existing);
		if (existing.Width == a_engineDesc.Width &&
			existing.Height == a_engineDesc.Height &&
			existing.MipLevels == mipLevels &&
			existing.Format == a_engineDesc.Format &&
			existing.SampleDesc.Count == a_engineDesc.SampleDesc.Count &&
			existing.SampleDesc.Quality == a_engineDesc.SampleDesc.Quality) {
			return true;
		}
		cache.cachedTexture = nullptr;
		cache.hasValidGpuSlice = false;
	}

	const UINT depthAndSrvFlags = a_engineDesc.BindFlags & (D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
	const UINT depthOnlyFlags = a_engineDesc.BindFlags & D3D11_BIND_DEPTH_STENCIL;

	D3D11_TEXTURE2D_DESC cacheDesc{};
	cacheDesc.Width = a_engineDesc.Width;
	cacheDesc.Height = a_engineDesc.Height;
	cacheDesc.MipLevels = mipLevels;
	cacheDesc.ArraySize = 1;
	cacheDesc.Format = a_engineDesc.Format;
	cacheDesc.SampleDesc = a_engineDesc.SampleDesc;
	cacheDesc.Usage = D3D11_USAGE_DEFAULT;
	// Preserve D3D11_BIND_DEPTH_STENCIL so DXVK/Vulkan creates the cache with VK_IMAGE_ASPECT_DEPTH_BIT
	// for zero-conversion depth-to-depth CopySubresourceRegion / vkCmdCopyImage copies.
	cacheDesc.BindFlags = depthAndSrvFlags;
	cacheDesc.CPUAccessFlags = 0;
	cacheDesc.MiscFlags = 0;

	winrt::com_ptr<ID3D11Texture2D> created;
	HRESULT hr = globals::d3d::device->CreateTexture2D(&cacheDesc, nullptr, created.put());
	if (FAILED(hr) && cacheDesc.BindFlags != depthOnlyFlags) {
		cacheDesc.BindFlags = depthOnlyFlags;
		hr = globals::d3d::device->CreateTexture2D(&cacheDesc, nullptr, created.put());
	}
	if (FAILED(hr) && cacheDesc.BindFlags != 0) {
		cacheDesc.BindFlags = 0;
		hr = globals::d3d::device->CreateTexture2D(&cacheDesc, nullptr, created.put());
	}
	if (FAILED(hr) || !created) {
		logger::warn("[Shadow Optimizations] Failed to create cached depth texture for cascade {} ({}x{}, format {}, HRESULT 0x{:08X})",
			a_cascade, a_engineDesc.Width, a_engineDesc.Height, static_cast<uint32_t>(a_engineDesc.Format), static_cast<uint32_t>(hr));
		return false;
	}

	Util::SetResourceName(created.get(), "ShadowOptimizations::CachedCascade%u", a_cascade);
	cache.cachedTexture = std::move(created);
	return true;
}

bool ShadowOptimizations::CopyCascadeDepthSlice(uint32_t a_cascade, ID3D11Texture2D* a_engineTex, const D3D11_TEXTURE2D_DESC& a_engineDesc,
	uint32_t a_slice, bool a_copyToCache) noexcept
{
	auto* context = globals::d3d::context;
	if (!context || !a_engineTex || a_cascade == 0 || a_cascade >= kMaxCascades || a_slice >= a_engineDesc.ArraySize)
		return false;

	if (a_copyToCache) {
		if (!EnsureCacheTexture(a_cascade, a_engineDesc))
			return false;
	}

	ID3D11Texture2D* cacheTex = cascadeCaches_[a_cascade].cachedTexture.get();
	if (!cacheTex)
		return false;

	// Temporarily unbind OM targets if the active DSV aliases the shadowmap texture so D3D11 and DXVK see clean resource transitions.
	std::array<winrt::com_ptr<ID3D11RenderTargetView>, D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT> prevRTVs{};
	ID3D11RenderTargetView* rawRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
	winrt::com_ptr<ID3D11DepthStencilView> prevDSV;
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rawRTVs, prevDSV.put());
	for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
		prevRTVs[i].attach(rawRTVs[i]);

	bool dsvAliasesTarget = false;
	if (prevDSV) {
		winrt::com_ptr<ID3D11Resource> dsvRes;
		prevDSV->GetResource(dsvRes.put());
		dsvAliasesTarget = (dsvRes.get() == static_cast<ID3D11Resource*>(a_engineTex));
	}

	if (dsvAliasesTarget)
		context->OMSetRenderTargets(0, nullptr, nullptr);

	const uint32_t mipLevels = std::max(a_engineDesc.MipLevels, 1u);
	for (uint32_t mip = 0; mip < mipLevels; ++mip) {
		const UINT engineSubresource = D3D11CalcSubresource(mip, a_slice, mipLevels);
		const UINT cacheSubresource = D3D11CalcSubresource(mip, 0, mipLevels);
		if (a_copyToCache)
			context->CopySubresourceRegion(cacheTex, cacheSubresource, 0, 0, 0, a_engineTex, engineSubresource, nullptr);
		else
			context->CopySubresourceRegion(a_engineTex, engineSubresource, 0, 0, 0, cacheTex, cacheSubresource, nullptr);
	}

	if (dsvAliasesTarget) {
		ID3D11RenderTargetView* restoreRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i)
			restoreRTVs[i] = prevRTVs[i].get();
		context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, restoreRTVs, prevDSV.get());
	}

	return true;
}

bool ShadowOptimizations::OnPreRenderCascade(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade)
{
	s_activeRender = {};

	if (!loaded || !settings.Enabled || REL::Module::IsVR() || !renderingDirLight_ || a_light != renderingDirLight_ || a_cascade >= kMaxCascades)
		return true;

	auto& descriptors = renderingDirLight_->GetRuntimeData().shadowmapDescriptors;
	if (a_cascade >= descriptors.size())
		return true;

	// Cascade 0 stays 100% live with zero caching and zero micro-culling.
	if (a_cascade == 0) {
		++liveTelemetry_[0].liveRenders;
		liveTelemetry_[0].lastFrameLive = true;
		liveTelemetry_[0].lastInvalidation = InvalidationReason::None;
		return true;
	}

	auto& plan = framePlans_[a_cascade];
	if (!plan.valid)
		return true;

	auto& desc = descriptors[a_cascade];

	if (!plan.renderLive && !plan.sliceAliased && plan.restoredFromCache && cascadeCaches_[a_cascade].hasValidGpuSlice && cascadeCaches_[a_cascade].cachedTexture) {
		// Suppress all draws in RenderPassImmediately while letting BSBatchRenderer natively recycle accumulated BSRenderPasses.
		plan.savedClearRenderTarget = desc.clearRenderTarget;
		plan.modifiedClearRenderTarget = true;
		desc.clearRenderTarget = false;

		s_activeRender.inDirectionalCascade = true;
		s_activeRender.suppressAllDraws = true;
		s_activeRender.allowMicroCulling = false;
		s_activeRender.cascadeIndex = a_cascade;
		s_activeRender.maxRadiusToCull = 0.0f;
		return true;
	}

	s_activeRender.inDirectionalCascade = true;
	s_activeRender.suppressAllDraws = false;
	s_activeRender.allowMicroCulling = settings.EnableCasterMicroCulling && plan.maxRadiusToCull > 0.0f;
	s_activeRender.cascadeIndex = a_cascade;
	s_activeRender.maxRadiusToCull = plan.maxRadiusToCull;
	return true;
}

void ShadowOptimizations::OnPostRenderCascade(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, bool a_rendered)
{
	s_activeRender = {};

	if (!loaded || !settings.Enabled || REL::Module::IsVR() || !renderingDirLight_ || a_light != renderingDirLight_ || a_cascade >= kMaxCascades)
		return;

	auto& descriptors = renderingDirLight_->GetRuntimeData().shadowmapDescriptors;
	if (a_cascade >= descriptors.size())
		return;

	if (a_cascade == 0) {
		if (extensionHooks_.onPostCascadeDepth && globals::d3d::context)
			extensionHooks_.onPostCascadeDepth(cascadeSnapshots_[0], globals::d3d::context, extensionHooks_.userData);
		return;
	}

	auto& plan = framePlans_[a_cascade];
	if (!plan.valid)
		return;

	auto& desc = descriptors[a_cascade];
	if (plan.modifiedClearRenderTarget) {
		desc.clearRenderTarget = plan.savedClearRenderTarget;
		plan.modifiedClearRenderTarget = false;
	}

	D3D11_TEXTURE2D_DESC engineDesc{};
	ID3D11Texture2D* engineTex = ResolveDescriptorTexture(desc, engineDesc);
	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0u;

	if (!plan.renderLive && !plan.sliceAliased && plan.restoredFromCache) {
		// Always restore cached depth slice in case Skyrim cleared the shadowmap atlas outside clearRenderTarget.
		const bool restored = engineTex && CopyCascadeDepthSlice(a_cascade, engineTex, engineDesc, desc.shadowmapIndex, false);
		std::memcpy(&desc.lightTransform, &cascadeCaches_[a_cascade].lightTransform, sizeof(desc.lightTransform));

		if (restored) {
			++liveTelemetry_[a_cascade].cachedSkips;
			++totalSkippedCascadeRenders_;
			liveTelemetry_[a_cascade].lastFrameLive = false;
			liveTelemetry_[a_cascade].hasGpuCache = true;
		} else {
			cascadeCaches_[a_cascade].hasValidGpuSlice = false;
			liveTelemetry_[a_cascade].hasGpuCache = false;
			liveTelemetry_[a_cascade].lastInvalidation = InvalidationReason::ShadowTargetChanged;
		}
	} else {
		++liveTelemetry_[a_cascade].liveRenders;
		liveTelemetry_[a_cascade].lastFrameLive = true;
		if (plan.reason != InvalidationReason::None)
			liveTelemetry_[a_cascade].lastInvalidation = plan.reason;

		if (a_rendered && !plan.sliceAliased && settings.EnableCascadeCaching && engineTex && desc.shadowmapIndex < engineDesc.ArraySize) {
			if (CopyCascadeDepthSlice(a_cascade, engineTex, engineDesc, desc.shadowmapIndex, true)) {
				CaptureDescriptorMetadata(a_cascade, desc, frameSunDir_, frameCameraPos_,
					frameCellFormId_, frameWorldspaceFormId_, frameIsInterior_, frameCelestialGeneration_,
					engineTex, engineDesc, currentFrame);
				cascadeCaches_[a_cascade].hasValidGpuSlice = true;
				liveTelemetry_[a_cascade].hasGpuCache = true;
				cascadeSnapshots_[a_cascade].hasValidCache = true;
				cascadeSnapshots_[a_cascade].cachedDepthTexture = cascadeCaches_[a_cascade].cachedTexture.get();
			} else {
				cascadeCaches_[a_cascade].hasValidGpuSlice = false;
				liveTelemetry_[a_cascade].hasGpuCache = false;
			}
		} else if (plan.sliceAliased) {
			cascadeCaches_[a_cascade].hasValidGpuSlice = false;
			liveTelemetry_[a_cascade].hasGpuCache = false;
		}
	}

	if (extensionHooks_.onPostCascadeDepth && globals::d3d::context)
		extensionHooks_.onPostCascadeDepth(cascadeSnapshots_[a_cascade], globals::d3d::context, extensionHooks_.userData);
}

bool ShadowOptimizations::IsCasterProtectedFromMicroCulling(const RE::BSRenderPass* a_pass, uint32_t a_utilFlags) noexcept
{
	using UtilityFlags = SIE::ShaderCache::UtilityShaderFlags;
	constexpr uint32_t kProtectedUtilityMask =
		static_cast<uint32_t>(UtilityFlags::Skinned) |
		static_cast<uint32_t>(UtilityFlags::LodLandscape) |
		static_cast<uint32_t>(UtilityFlags::LodObject) |
		static_cast<uint32_t>(UtilityFlags::TreeAnim) |
		static_cast<uint32_t>(UtilityFlags::RenderShadowmapPb);

	if ((a_utilFlags & kProtectedUtilityMask) != 0u)
		return true;

	const auto* geom = a_pass->geometry;
	if (!geom || geom->GetGeometryRuntimeData().skinInstance != nullptr)
		return true;

	if (const auto* prop = a_pass->shaderProperty) {
		using enum RE::BSShaderProperty::EShaderPropertyFlag;
		if (prop->flags.any(
				kSkinned,
				kFace,
				kFaceGenRGBTint,
				kHairTint,
				kCharacterLighting,
				kEyeReflect,
				kMultiTextureLandscape,
				kLODLandscape,
				kLODObjects,
				kHDLODObjects,
				kTreeAnim)) {
			return true;
		}
	}

	if (const auto* ref = FindOwnerReference(geom)) {
		if (ref->Is(RE::FormType::ActorCharacter) || ref->As<RE::Actor>() != nullptr)
			return true;
		if (const auto* base = ref->GetBaseObject()) {
			if (IsProtectedFormType(base->GetFormType()))
				return true;
		}
	}

	return false;
}

bool ShadowOptimizations::ShouldSkipRenderPass(RE::BSRenderPass* a_pass, uint32_t a_technique)
{
	if (!s_activeRender.inDirectionalCascade || s_activeRender.cascadeIndex == 0)
		return false;

	if (s_activeRender.suppressAllDraws) {
		currentFrameCachedSkippedDraws_.fetch_add(1u, std::memory_order_relaxed);
		return true;
	}

	if (!s_activeRender.allowMicroCulling || !a_pass || !a_pass->shader || !a_pass->geometry)
		return false;

	if (a_pass->shader->shaderType.get() != RE::BSShader::Type::Utility || a_technique < kUtilityTechniqueBase)
		return false;

	const uint32_t utilFlags = a_technique - kUtilityTechniqueBase;
	if ((utilFlags & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmap)) == 0u)
		return false;

	const float radius = a_pass->geometry->worldBound.radius;
	if (!std::isfinite(radius) || radius <= 0.0f || radius >= s_activeRender.maxRadiusToCull)
		return false;

	if (IsCasterProtectedFromMicroCulling(a_pass, utilFlags))
		return false;

	currentFrameMicroCulledDraws_.fetch_add(1u, std::memory_order_relaxed);
	return true;
}

const char* ShadowOptimizations::GetInvalidationReasonLabel(InvalidationReason a_reason)
{
	switch (a_reason) {
	case InvalidationReason::None:
		return T(TKEY("reason_none"), "None");
	case InvalidationReason::Uninitialized:
		return T(TKEY("reason_uninitialized"), "Initial Cache Fill");
	case InvalidationReason::ManualRefresh:
		return T(TKEY("reason_manual"), "Manual Refresh");
	case InvalidationReason::SettingsChanged:
		return T(TKEY("reason_settings"), "Settings Changed");
	case InvalidationReason::GameResetOrLoad:
		return T(TKEY("reason_game_load"), "Save Load / Reset");
	case InvalidationReason::LoadingOrMainMenu:
		return T(TKEY("reason_loading"), "Loading / Menu");
	case InvalidationReason::FastTravelOrTimeJump:
		return T(TKEY("reason_time_jump"), "Fast Travel / Time Jump");
	case InvalidationReason::InteriorSwitch:
		return T(TKEY("reason_interior_switch"), "Interior / Exterior Switch");
	case InvalidationReason::WorldspaceChanged:
		return T(TKEY("reason_worldspace"), "Worldspace Changed");
	case InvalidationReason::CellChanged:
		return T(TKEY("reason_cell"), "Cell Changed");
	case InvalidationReason::ShadowTargetChanged:
		return T(TKEY("reason_target"), "Shadow Target Changed");
	case InvalidationReason::SunAngleExceeded:
		return T(TKEY("reason_sun_angle"), "Sun Angle Threshold");
	case InvalidationReason::CameraMoveExceeded:
		return T(TKEY("reason_camera_move"), "Camera Move Threshold");
	case InvalidationReason::FrustumBoundsChanged:
		return T(TKEY("reason_frustum_bounds"), "Frustum Bounds Changed");
	case InvalidationReason::StaggerIntervalExpired:
		return T(TKEY("reason_stagger"), "Stagger Interval");
	default:
		return T(TKEY("reason_unknown"), "Unknown");
	}
}

void ShadowOptimizations::DrawSettings()
{
	bool settingsChanged = false;

	if (ImGui::Checkbox(T(TKEY("enabled"), "Enable Shadow Optimizations"), &settings.Enabled))
		settingsChanged = true;
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enabled_tooltip"),
							  "Optimizes directional sun shadow cascades by caching stable far cascades (1-2), snapping far bounds to shadow texels, and culling sub-pixel far clutter casters. Cascade 0 always stays live every frame."));
	}

	{
		auto enabledGuard = Util::DisableGuard(!settings.Enabled);

		ImGui::Spacing();
		if (ImGui::Checkbox(T(TKEY("enable_cascade_caching"), "Enable Far-Cascade Caching"), &settings.EnableCascadeCaching))
			settingsChanged = true;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_cascade_caching_tooltip"),
								  "Reuses cached GPU depth slices and locked projections for far cascades (1-2) while alternating updates so at most one far cascade renders per frame. Automatically refreshes on sun movement, large camera moves, cell changes, and loading screens."));
		}

		{
			auto cacheGuard = Util::DisableGuard(!settings.EnableCascadeCaching);

			if (ImGui::SliderInt(T(TKEY("cascade1_interval"), "Cascade 1 Update Interval"), &settings.Cascade1Interval, 1, 8,
					T(TKEY("frames_format"), "%d frames"), ImGuiSliderFlags_AlwaysClamp))
				settingsChanged = true;
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("cascade1_interval_tooltip"),
									  "Maximum number of frames between Cascade 1 refreshes when sun angle and camera position remain within thresholds. Default: 2 frames."));
			}

			if (ImGui::SliderInt(T(TKEY("cascade2_interval"), "Cascade 2 Update Interval"), &settings.Cascade2Interval, 1, 12,
					T(TKEY("frames_format"), "%d frames"), ImGuiSliderFlags_AlwaysClamp))
				settingsChanged = true;
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("cascade2_interval_tooltip"),
									  "Maximum number of frames between Cascade 2 refreshes when using 3 shadow splits. Alternates with Cascade 1 to keep frame pacing smooth. Default: 4 frames."));
			}

			if (ImGui::SliderFloat(T(TKEY("sun_angle_threshold"), "Sun Angle Invalidation"), &settings.SunAngleThresholdDeg, 0.05f, 2.0f,
					T(TKEY("degrees_format"), "%.2f deg"), ImGuiSliderFlags_AlwaysClamp))
				settingsChanged = true;
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("sun_angle_threshold_tooltip"),
									  "Forces an immediate far-cascade refresh whenever the sun direction rotates past this angle since the last cached frame."));
			}

			if (ImGui::SliderFloat(T(TKEY("camera_move_threshold"), "Camera Move Invalidation Scale"), &settings.CameraMoveThresholdScale, 0.005f, 0.15f,
					"%.3f", ImGuiSliderFlags_AlwaysClamp))
				settingsChanged = true;
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("camera_move_threshold_tooltip"),
									  "Fraction of a far cascade's world span the camera can move before forcing an immediate cascade refresh."));
			}
		}

		ImGui::Spacing();
		if (ImGui::Checkbox(T(TKEY("enable_texel_snapping"), "Enable Far-Cascade Texel Snapping"), &settings.EnableTexelSnapping))
			settingsChanged = true;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_texel_snapping_tooltip"),
								  "Aligns live far-cascade orthographic shadow cameras and projection matrices to exact shadow-texel increments to eliminate shadow edge crawl and shimmer."));
		}

		ImGui::Spacing();
		if (ImGui::Checkbox(T(TKEY("enable_micro_culling"), "Enable Far-Cascade Caster Micro-Culling"), &settings.EnableCasterMicroCulling))
			settingsChanged = true;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_micro_culling_tooltip"),
								  "Skips tiny static clutter and debris draw calls in far cascades (1-2) whose bounding sphere projects smaller than the minimum shadow-texel threshold. Never culls Cascade 0, characters, trees, landscape, or large architecture."));
		}

		{
			auto cullGuard = Util::DisableGuard(!settings.EnableCasterMicroCulling);

			if (ImGui::SliderFloat(T(TKEY("min_caster_texels"), "Min Far Caster Size"), &settings.MinCasterTexels, 0.5f, 6.0f,
					T(TKEY("texels_format"), "%.2f texels"), ImGuiSliderFlags_AlwaysClamp))
				settingsChanged = true;
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("min_caster_texels_tooltip"),
									  "Minimum projected bounding-sphere diameter (in shadowmap texels) required for small static clutter to cast shadows into far cascades. Default: 1.75 texels."));
			}
		}
	}

	if (settingsChanged) {
		ClampSettings();
		ForceRefreshCascades(InvalidationReason::SettingsChanged);
	}
}

void ShadowOptimizations::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"),
		"Inspect per-cascade live vs. cached hit rates, skipped cascade renders, far-cascade micro-culled draw calls, and trigger a full cascade refresh."));

	if (Util::Button(T(TKEY("debug_force_refresh"), "Force Refresh Cascades"))) {
		ForceRefreshCascades(InvalidationReason::ManualRefresh);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("debug_force_refresh_tooltip"),
							  "Immediately invalidates all cached far shadow cascades so every cascade renders live on the next frame."));
	}

	TelemetrySnapshot snap{};
	{
		std::scoped_lock lock(telemetryMutex_);
		snap = publishedTelemetry_;
	}

	const auto& statusPalette = Menu::GetSingleton()->GetTheme().StatusPalette;
	const float sectionGap = ThemeManager::Constants::BUTTON_SPACING * Util::GetUIScale();

	ImGui::Dummy(ImVec2(0.0f, sectionGap * 0.5f));
	ImGui::Text(T(TKEY("debug_summary"), "Active Cascades: %u | Skipped Cascade Renders: %llu | Last Invalidation: %s"),
		snap.activeCascades,
		static_cast<unsigned long long>(snap.totalSkippedCascadeRenders),
		GetInvalidationReasonLabel(snap.lastGlobalInvalidation));

	ImGui::Text(T(TKEY("debug_draw_savings"), "Draw Calls Saved / Frame — Cached Cascades: %u (avg %.1f) | Micro-Culled: %u (avg %.1f)"),
		snap.lastFrameCachedSkippedDraws,
		snap.smoothCachedSkippedDraws,
		snap.lastFrameMicroCulledDraws,
		snap.smoothMicroCulledDraws);

	ImGui::Dummy(ImVec2(0.0f, sectionGap * 0.5f));

	constexpr ImGuiTableFlags kTableFlags =
		ImGuiTableFlags_Borders |
		ImGuiTableFlags_RowBg |
		ImGuiTableFlags_SizingStretchProp;

	if (ImGui::BeginTable("##ShadowOptCascadeTelemetry", 6, kTableFlags)) {
		ImGui::TableSetupColumn(T(TKEY("col_cascade"), "Cascade"));
		ImGui::TableSetupColumn(T(TKEY("col_state"), "State"));
		ImGui::TableSetupColumn(T(TKEY("col_hit_rate"), "Cache Hit Rate"));
		ImGui::TableSetupColumn(T(TKEY("col_renders_skips"), "Live / Cached"));
		ImGui::TableSetupColumn(T(TKEY("col_bounds"), "Res / Span"));
		ImGui::TableSetupColumn(T(TKEY("col_invalidation"), "Last Invalidation"));
		ImGui::TableHeadersRow();

		const uint32_t rowCount = std::max(snap.activeCascades, 1u);
		for (uint32_t c = 0; c < std::min(rowCount, kMaxCascades); ++c) {
			const auto& ct = snap.cascades[c];
			ImGui::TableNextRow();

			ImGui::TableNextColumn();
			ImGui::Text(T(TKEY("cascade_row_label"), "Cascade %u"), c);

			ImGui::TableNextColumn();
			if (c == 0) {
				ImGui::TextColored(statusPalette.SuccessColor, "%s", T(TKEY("state_always_live"), "Always Live"));
			} else if (!ct.lastFrameLive) {
				ImGui::TextColored(statusPalette.InfoColor, "%s", T(TKEY("state_cached"), "Cached"));
			} else {
				ImGui::TextColored(statusPalette.Warning, "%s", T(TKEY("state_live"), "Live"));
			}

			ImGui::TableNextColumn();
			ImGui::Text("%.1f%%", ct.hitRatePercent);

			ImGui::TableNextColumn();
			ImGui::Text("%llu / %llu",
				static_cast<unsigned long long>(ct.liveRenders),
				static_cast<unsigned long long>(ct.cachedSkips));

			ImGui::TableNextColumn();
			ImGui::Text("%ux%u / %.0fu", ct.resolutionWidth, ct.resolutionHeight, ct.worldWidth);

			ImGui::TableNextColumn();
			ImGui::TextUnformatted(GetInvalidationReasonLabel(ct.lastInvalidation));
		}

		ImGui::EndTable();
	}
}

#undef I18N_KEY_PREFIX
