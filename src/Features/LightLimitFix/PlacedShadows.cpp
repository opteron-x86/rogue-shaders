#include "Common.h"
#include "ShaderCache.h"
#include "State.h"

#include <numbers>

namespace
{
	using LightFlags = LightLimitFix::LightFlags;
	constexpr uint32_t kPlacedShadowScanInterval = 15;
	constexpr float kMatchDistanceSq = 12.f * 12.f;

	constexpr uint32_t PlacedShadowBudget(uint32_t slots, uint32_t existing, int requested)
	{
		// Reserve at least four maps for game lights, including carried lights and spells.
		const auto reserve = std::max(existing, 4u);
		return std::min(slots - std::min(slots, reserve), static_cast<uint32_t>(std::clamp(requested, 0, LightLimitFix::kMaxPlacedShadows)));
	}

	// ISL recomputes reach from animated intensity. Give a projection a
	// little extra range so flicker does not invalidate a warm shadow map.
	constexpr float ProjectionRadius(float radius, bool inverseSquare)
	{
		return inverseSquare ? std::min(radius * 1.15f, 1600.f) : radius;
	}

	// Light creation and retirement can straddle an engine queue flush.
	// Never change either queue directly or submit the same removal twice.
	void ReleasePlacedShadow(RE::ShadowSceneNode& a_scene, const RE::NiPointer<RE::BSLight>& a_light)
	{
		if (!a_light || !a_light->light)
			return;
		const auto& scene = a_scene.GetRuntimeData();
		const bool active = a_scene.GetLight(a_light->light.get()) == a_light.get();
		{
			RE::BSSpinLockGuard lock{ scene.lightQueueLock };
			if (std::ranges::find(scene.lightQueueRemove, a_light) != scene.lightQueueRemove.end())
				return;
			if (!active && std::ranges::find(scene.lightQueueAdd, a_light) == scene.lightQueueAdd.end())
				return;
		}
		a_scene.RemoveLight(a_light);
	}

	RE::NiPointer<RE::BSLight> CreatePlacedShadowCaster(RE::ShadowSceneNode& a_scene, const RE::NiPoint3& a_center, float a_radius)
	{
		RE::NiPointer<RE::NiPointLight> point{ RE::NiPointLight::Create() };
		if (!point)
			return {};
		point->name = "Rogue placed shadow";
		point->local.translate = a_center;
		point->world = point->local;
		point->SetLightAttenuation(a_radius);
		auto* data = LLFCommon::RuntimeLightDataExt::Get(point.get());
		data->flags = LightFlags::Initialised;
		data->flags.set(LightFlags::DepthOnly);
		data->cutoffOverride = 0.125f;
		data->lighFormId = 0;
		data->radius = a_radius;
		data->size = 2.f;
		// The engine ranks projections by light output. DepthOnly excludes
		// this value from color uploads and gameplay luminance.
		data->fade = 1.f;
		data->diffuse = RE::NiColor{ 0.5f, 0.5f, 0.5f };
		RE::NiUpdateData update{};
		point->Update(update);
		RE::ShadowSceneNode::LIGHT_CREATE_PARAMS params{};
		params.dynamic = true;
		params.shadowLight = true;
		params.portalStrict = true;
		params.affectLand = true;
		params.affectWater = true;
		params.fov = 2.0f * std::numbers::pi_v<float>;
		params.falloff = 1.0f;
		params.nearDistance = 5.0f;
		params.depthBias = 1.0f;
		return RE::NiPointer<RE::BSLight>{ a_scene.AddLight(point.get(), params) };
	}
}

bool LightLimitFix::PlacedShadowsEnabled() const
{
	const auto* tes = RE::TES::GetSingleton();
	return tes && tes->interiorCell && settings.PlacedLightShadows > 0 && IsLocalShadowCacheActive() && !globals::state->isLoadingMenuOpen;
}

void LightLimitFix::Reset()
{
	// Reset runs each frame, even when the lighting prepass is suspended.
	if (!placedScene)
		return;
	const auto* state = globals::game::smState;
	if (!state || placedScene != state->shadowSceneNode[0] || !PlacedShadowsEnabled() ||
		!globals::shaderCache->IsEnabled() || globals::state->isMainMenuOpen ||
		placedShadowResetPending.load(std::memory_order_acquire) || placedShadowCell != RE::TES::GetSingleton()->interiorCell->GetFormID())
		ClearPlacedShadows();
}

// Auxiliary passes read the engine lists directly. Capsules also skip bulbs
// whose cached shadows were bound during the cluster upload.
bool LightLimitFix::SkipAuxiliaryLight(RE::BSLight* a_light, bool a_skipShadowed) const
{
	auto* point = a_light->light.get();
	if (LLFCommon::RuntimeLightDataExt::Get(point)->flags.any(LightFlags::DepthOnly))
		return true;
	if (a_skipShadowed && placedScene) {
		if (const auto* ref = point->GetUserData()) {
			const auto id = ref->GetFormID();
			return std::ranges::any_of(placedShadows, [id](const auto& slot) { return slot.inUse && slot.ref == id; });
		}
	}
	return false;
}

void LightLimitFix::ClearPlacedShadows()
{
	if (!placedScene)
		return;
	auto* state = globals::game::smState;
	if (state && placedScene == state->shadowSceneNode[0]) {
		for (const auto& slot : placedShadows)
			ReleasePlacedShadow(*placedScene, slot.light);
	}
	placedShadows = {};
	placedScene = nullptr;
	placedShadowScan = 0;
	placedShadowCell = 0;
	placedBudget = 0;
}

void LightLimitFix::BindPlacedShadow(RE::NiLight* a_light, LightData& a_data)
{
	const auto* ref = a_light->GetUserData();
	if (!ref || a_data.lightFlags.any(LightFlags::Disabled, LightFlags::DepthOnly))
		return;
	const auto id = ref->GetFormID();
	const auto base = LLFCommon::RuntimeLightDataExt::Get(a_light)->lighFormId;
	for (auto& slot : placedShadows) {
		if (!slot.light || slot.ref != id || slot.base != base || slot.inUse)
			continue;
		auto* caster = FindLocalShadowCaster(static_cast<RE::BSShadowLight*>(slot.light.get()));
		if (!caster || caster->hidden || !caster->lastRenderedFrame || !caster->niLight || caster->niLight != slot.light->light.get() ||
			caster->slice < 0 || static_cast<size_t>(caster->slice) >= localShadowSliceOwner.size() || localShadowSliceOwner[caster->slice] != slot.light.get() ||
			!(caster->renderedPosition.GetSquaredDistance(a_light->world.translate) <= kMatchDistanceSq))
			return;
		a_data.localShadowIndex = static_cast<uint32_t>(caster->slice);
		a_data.lightFlags.set(LightFlags::LocalShadow, LightFlags::ShadowCaster);
		slot.inUse = true;
		return;
	}
}

void LightLimitFix::PreparePlacedShadows(RE::ShadowSceneNode* a_scene)
{
	uint32_t budget = 0;
	if (a_scene && PlacedShadowsEnabled()) {
		const auto existing = std::ranges::count_if(a_scene->GetRuntimeData().activeShadowLights, [](const auto& entry) {
			return entry && entry->light && LLFCommon::RuntimeLightDataExt::Get(entry->light.get())->flags.none(LightFlags::DepthOnly);
		});
		budget = PlacedShadowBudget(localShadowCacheSlots, static_cast<uint32_t>(existing), settings.PlacedLightShadows);
	}
	UpdatePlacedShadows(a_scene, budget);
}

void LightLimitFix::UpdatePlacedShadows(RE::ShadowSceneNode* a_scene, uint32_t a_budget)
{
	if (!a_scene || !a_budget || !PlacedShadowsEnabled()) {
		ClearPlacedShadows();
		return;
	}
	const auto cell = RE::TES::GetSingleton()->interiorCell->GetFormID();
	if (placedShadowResetPending.exchange(false, std::memory_order_acq_rel) || a_scene != placedScene || cell != placedShadowCell)
		ClearPlacedShadows();
	for (auto& slot : placedShadows)
		slot.inUse = false;
	const auto frame = globals::state->frameCount;
	if (placedScene && placedBudget == a_budget && frame - placedShadowScan < kPlacedShadowScanInterval)
		return;
	placedScene = a_scene;
	placedShadowCell = cell;
	placedShadowScan = frame;
	placedBudget = a_budget;

	const auto* player = RE::PlayerCharacter::GetSingleton();
	const auto anchor = player ? player->GetPosition() : eyePositionCached;
	const auto& state = a_scene->GetRuntimeData();
	struct Source
	{
		RE::FormID ref;
		RE::FormID base;
		RE::NiPoint3 center;
		float radius;
		float projectionRadius;
		float score;
	};
	std::vector<Source> sources;
	for (const auto& entry : state.activeLights) {
		if (!entry || !entry->pointLight || entry->IsShadowLight() || !IsValidLight(entry.get()))
			continue;
		auto* point = entry->light.get();
		auto* ref = point->GetUserData();
		if (!ref || ref->IsDynamicForm() || ref->Is(RE::FormType::ActorCharacter))
			continue;
		const auto* base = ref->GetBaseObject() ? ref->GetBaseObject()->As<RE::TESObjectLIGH>() : nullptr;
		if (!base || base->data.flags.none(RE::TES_LIGHT_FLAGS::kFlicker, RE::TES_LIGHT_FLAGS::kFlickerSlow) ||
			base->data.flags.any(RE::TES_LIGHT_FLAGS::kNegative, RE::TES_LIGHT_FLAGS::kOffByDefault, RE::TES_LIGHT_FLAGS::kCanCarry))
			continue;
		const auto* data = LLFCommon::RuntimeLightDataExt::Get(point);
		const auto center = ref->GetPosition();
		if (data->lighFormId != base->GetFormID() || !std::isfinite(center.SqrLength()) || !(data->radius >= 64.f && data->radius <= 1600.f) ||
			data->flags.any(LightFlags::Disabled, LightFlags::DepthOnly) || !(point->world.translate.GetSquaredDistance(center) <= kMatchDistanceSq))
			continue;
		if (std::ranges::any_of(state.activeShadowLights, [&](const auto& shadow) {
				return shadow && shadow->light && shadow->light->world.translate.GetSquaredDistance(center) <= kMatchDistanceSq &&
				       LLFCommon::RuntimeLightDataExt::Get(shadow->light.get())->flags.none(LightFlags::DepthOnly);
			}))
			continue;

		const auto id = ref->GetFormID();
		// A fixed anchor (player position) and generous retention margin keep camera turns
		// and flame flicker from continuously reallocating the same maps.
		const auto retained = std::ranges::any_of(placedShadows, [id](const auto& s) { return s.ref == id; });
		const auto score = center.GetSquaredDistance(anchor) * (retained ? 0.64f : 1.f);
		if (std::isfinite(score))
			sources.push_back({ id, data->lighFormId, center, data->radius,
				ProjectionRadius(data->radius, data->flags.any(LightFlags::InverseSquare)), score });
	}
	std::ranges::sort(sources, [](const auto& a, const auto& b) {
		return a.score != b.score ? a.score < b.score : a.ref < b.ref;
	});
	// A ref can be present twice while a scene queue is changing over.
	sources.erase(std::ranges::unique(sources, {}, &Source::ref).begin(), sources.end());
	if (sources.size() > a_budget)
		sources.resize(a_budget);
	for (auto& slot : placedShadows) {
		if (!slot.light)
			continue;
		auto* point = slot.light->light.get();
		auto source = std::ranges::find(sources, slot.ref, &Source::ref);
		if (source != sources.end() && source->base == slot.base && point &&
			point->GetLightRuntimeData().radius.x + 1.f >= source->radius &&
			a_scene->GetShadowLight(point) == slot.light.get() && point->world.translate.GetSquaredDistance(source->center) <= 0.25f) {
			source->ref = 0;
			continue;
		}
		ReleasePlacedShadow(*a_scene, slot.light);
		slot = {};
	}
	for (const auto& source : sources) {
		if (!source.ref)
			continue;
		auto slot = std::ranges::find(placedShadows, 0u, &PlacedShadow::ref);
		if (slot == placedShadows.end())
			break;
		auto caster = CreatePlacedShadowCaster(*a_scene, source.center, source.projectionRadius);
		if (!caster || !caster->IsShadowLight()) {
			ReleasePlacedShadow(*a_scene, caster);
			continue;
		}
		*slot = { std::move(caster), source.ref, source.base };
	}
}
