#include "RoomLighting.h"
#include "AreaLightCommon.h"
#include "Common.h"

#include "Features/LinearLighting.h"
#include "Shadercache.h"
#include "State.h"
#include "Utils/ColorSpace.h"
#include "Utils/WeatherContext.h"

namespace
{
	using LLFArea::SanitizeFloat;

	// Light creation and retirement can straddle an engine queue flush.
	// Never change either queue directly or submit the same removal twice.
	void ReleaseFixture(RE::ShadowSceneNode& a_scene, const RE::NiPointer<RE::BSLight>& a_light)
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

	bool HasOtherLight(const RE::ShadowSceneNode& a_scene, const RE::NiPoint3& a_center)
	{
		const auto& state = a_scene.GetRuntimeData();
		const auto occupied = [&](const auto& a_entry) {
			if (!a_entry || !a_entry->light)
				return false;
			auto* light = a_entry->light.get();
			if (light->world.translate.GetSquaredDistance(a_center) >= 90.f * 90.f ||
				light->GetFlags().any(RE::NiAVObject::Flag::kHidden) ||
				LLFCommon::RuntimeLightDataExt::Get(light)->flags.any(LightLimitFix::LightFlags::NativeFixture, LightLimitFix::LightFlags::Disabled))
				return false;
			// A passing torch must not evict a static light.
			if (auto* ref = light->GetUserData()) {
				if (ref->IsDynamicForm() || ref->Is(RE::FormType::ActorCharacter))
					return false;
				if (auto* base = ref->GetBaseObject()) {
					if (const auto* bulb = base->template As<RE::TESObjectLIGH>(); bulb && bulb->CanBeCarried())
						return false;
				}
			}
			return true;
		};
		return std::ranges::any_of(state.activeLights, occupied) || std::ranges::any_of(state.activeShadowLights, occupied);
	}

	// A placed light only needs a depth projection. It never contributes a
	// second color or luminance. For a missing brazier we own both parts.
	RE::NiPointer<RE::BSLight> CreateCaster(RE::ShadowSceneNode& a_scene, const RE::NiPoint3& a_center, float a_radius,
		const LightLimitFix::NativeEmitter* a_fire = nullptr)
	{
		RE::NiPointer<RE::NiPointLight> point{ RE::NiPointLight::Create() };
		if (!point)
			return {};
		point->name = a_fire ? "Rogue Native brazier" : "Rogue placed shadow";
		point->local.translate = a_center;
		point->world = point->local;
		constexpr float size = 2.0f;
		constexpr float fade = 1.4f;
		constexpr float cutoff = 0.125f;
		const auto radius = a_fire ? LightLimitFix::CalculateRadius(4.0f * fade, true, cutoff, size) : a_radius;
		point->SetLightAttenuation(radius);
		auto* data = LLFCommon::RuntimeLightDataExt::Get(point.get());
		data->flags = LightLimitFix::LightFlags::Initialised;
		data->flags.set(LightLimitFix::LightFlags::NativeFixture);
		if (a_fire)
			data->flags.set(LightLimitFix::LightFlags::InverseSquare);
		else
			data->flags.set(LightLimitFix::LightFlags::DepthOnly);
		data->cutoffOverride = cutoff;
		data->lighFormId = 0;
		data->radius = radius;
		data->size = size;
		// The engine ranks potential shadow projections by light output.
		// A black source can pass visibility yet never get a depth target.
		// BindFixtureLight discards unpaired projections before GPU upload.
		data->fade = a_fire ? fade : 1.f;
		const auto rgb = a_fire ? a_fire->fixture.color : float3{ 0.5f, 0.5f, 0.5f };
		data->diffuse = RE::NiColor{ rgb.x, rgb.y, rgb.z };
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

void LightLimitFix::PrepareRoomLighting()
{
	const auto* tes = RE::TES::GetSingleton();
	const bool enabled = settings.EnableNativeEmitters && settings.EnableLTCAreaLights && areaLights && areaLightCB && HasLTCLuts() &&
	                     SanitizeFloat(settings.LTCAreaLightIntensity, 0.f, 3.f, 1.f) > 1e-4f &&
	                     !areaLightCatalog.nativeRules.empty() && !globals::state->isLoadingMenuOpen;
	auto* cell = enabled && tes ? tes->interiorCell : nullptr;
	managedInterior = cell ? cell->GetFormID() : 0;
	if (managedInterior && !settings.PreservePlacedLighting) {
		const auto& sky = WeatherContext::GetDaylight();
		roomDaylightBlend = sky.valid ? SanitizeFloat(settings.NativeDaylightBlend, 0.f, 1.f, 0.f) : 0.f;
		float rgb[]{ sky.r, sky.g, sky.b };
		const auto& linear = globals::features::linearLighting;
		if (linear.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(rgb);
		else if (!linear.IsLinearLightingActive())
			Util::ColorSpace::LinearToSRGB(rgb);
		roomDaylight = { rgb[0], rgb[1], rgb[2] };
	}
	const bool reset = areaLightResetPending.load(std::memory_order_acquire);
	const bool changed = !managedInterior || cell != areaLightLastCell || reset || settings.PreservePlacedLighting != preservePlacedLighting;
	if (changed)
		placedLightRoles.clear();
	if (!PlacedShadowsEnabled() || changed || placedScene != globals::game::smState->shadowSceneNode[0])
		ClearPlacedShadows();
	for (auto& s : placedShadows)
		s.inUse = false;
	if (!FixtureShadowsEnabled() || changed ||
		fixtureScene != globals::game::smState->shadowSceneNode[0])
		ClearFixtureLights();
	for (auto& s : fixtureLights)
		s.inUse = false;
}

void LightLimitFix::ApplyRoomLighting(RE::NiLight* a_niLight, RE::FormID a_base, LightData& a_light) const
{
	if (!a_base || placedLightRoles.empty())
		return;
	const auto* ref = a_niLight->GetUserData();
	if (!ref)
		return;
	const auto it = placedLightRoles.find(ref->GetFormID());
	if (it == placedLightRoles.end() || it->second.base != a_base)
		return;
	const auto type = it->second.source;
	const float fill = SanitizeFloat(settings.NativeRoomFill, 0.f, 1.f, 1.f);
	switch (type) {
	case RoomLighting::Source::Daylight:
		if (roomDaylightBlend > 0.f) {
			a_light.color.x *= std::lerp(1.f, roomDaylight.x, roomDaylightBlend);
			a_light.color.y *= std::lerp(1.f, roomDaylight.y, roomDaylightBlend);
			a_light.color.z *= std::lerp(1.f, roomDaylight.z, roomDaylightBlend);
		}
		break;
	case RoomLighting::Source::SkyFill:
	case RoomLighting::Source::Window:
		{
			const float peak = std::max({ a_light.color.x, a_light.color.y, a_light.color.z });
			const float cap = std::max({ roomDaylight.x, roomDaylight.y, roomDaylight.z });
			a_light.fade *= RoomLighting::WindowScale(peak, cap, roomDaylightBlend);
			if (type == RoomLighting::Source::SkyFill)
				a_light.fade *= fill;
			break;
		}
	case RoomLighting::Source::Fill:
		a_light.fade *= fill;
		break;
	case RoomLighting::Source::Unlit:
		a_light.fade *= fill * fill;
		break;
	case RoomLighting::Source::Candle:
	case RoomLighting::Source::PracticalCandle:
		{
			const float strength = SanitizeFloat(settings.NativeCandleIntensity, 0.f, 1.f, 1.f);
			if (strength == 1.f)
				break;
			a_light.fade *= strength * strength;
			a_light.radius = RoomLighting::CandleReach(a_light.radius, strength);
			a_light.invRadius = a_light.radius > 0.f ? 1.f / a_light.radius : 0.f;
			break;
		}
	default:
		break;
	}
	if (settings.FocusCandlelight && (type == RoomLighting::Source::PracticalCandle || type == RoomLighting::Source::Chandelier) &&
		a_light.radius >= 64.f && a_light.radius <= 1024.f) {
		// Only modify the GPU copy. Keep Lux's animated fade and color, and
		// normalize at the center rather than applying a second power boost.
		a_light.lightFlags.set(LightFlags::InverseSquare);
		a_light.sizeBias = RoomLighting::CandleBias(a_light.radius, type == RoomLighting::Source::Chandelier);
		a_light.fade *= 1.15f * a_light.sizeBias / ScaledUnitsSq;
		a_light.fadeZone = 1.f / (0.55f * a_light.radius);
	}
}

bool LightLimitFix::FixtureShadowsEnabled() const
{
	return managedInterior == RoomLighting::Dragonsreach && IsLocalShadowCacheActive() && settings.EnableNativeFixtureShadows &&
	       SanitizeFloat(settings.NativeFireIntensity, 0.f, 3.f, 1.f) > 0.f;
}

void LightLimitFix::Reset()
{
	// Disabling the shader cache also disables Prepass. Do not strand any
	// lights in the game when there will be no next lighting pass.
	if ((fixtureScene || placedScene) && (!globals::shaderCache->IsEnabled() || globals::state->isMainMenuOpen || globals::state->isLoadingMenuOpen)) {
		ClearFixtureLights();
		ClearPlacedShadows();
	}
}

void LightLimitFix::ClearFixtureLights()
{
	const auto* state = globals::game::smState;
	auto* scene = state ? state->shadowSceneNode[0] : nullptr;
	if (scene && fixtureScene == scene) {
		for (const auto& slot : fixtureLights)
			ReleaseFixture(*scene, slot.light);
	}
	fixtureLights = {};
	fixtureScene = nullptr;
}

bool LightLimitFix::BindFixtureLight(RE::BSLight* a_light, LightData& a_data)
{
	// Let the mesh emitter cover a cold or evicted shadow map. A retired
	// engine light may remain in the active array until the next frame.
	if (a_data.lightFlags.none(LightFlags::LocalShadow, LightFlags::Shadow))
		return false;
	for (auto& slot : fixtureLights) {
		if (slot.light.get() != a_light)
			continue;
		const float timer = globals::state->timer;
		const float fire = SanitizeFloat(settings.NativeFireIntensity, 0.f, 3.f, 1.f);
		const float gain = SanitizeFloat(settings.LTCAreaLightIntensity, 0.f, 3.f, 1.f);
		a_data.fade *= slot.intensity * fire * gain * RoomLighting::Flicker(timer, slot.phase, slot.flicker);
		slot.inUse = true;
		return true;
	}
	return false;
}

void LightLimitFix::UpdateRoomShadows()
{
	auto* scene = globals::game::smState->shadowSceneNode[0];
	const bool stairs = FixtureShadowsEnabled();
	const bool placed = PlacedShadowsEnabled();
	if (!scene || (!stairs && !placed))
		return;
	// A carried light can change available capacity between room scans.
	const auto existing = static_cast<uint32_t>(std::ranges::count_if(scene->GetRuntimeData().activeShadowLights, [](const auto& e) {
		return e && e->light && LLFCommon::RuntimeLightDataExt::Get(e->light.get())->flags.none(LightFlags::NativeFixture);
	}));
	if (stairs)
		UpdateFixtureLights(scene, RoomLighting::ShadowBudget(localShadowCacheSlots, existing));
	if (placed) {
		const auto used = static_cast<uint32_t>(std::ranges::count_if(fixtureLights, [](const auto& e) { return e.light.get() != nullptr; }));
		UpdatePlacedShadows(scene, RoomLighting::PlacedBudget(localShadowCacheSlots, existing, used, settings.PlacedLightShadows));
	}
}

void LightLimitFix::UpdateFixtureLights(RE::ShadowSceneNode* a_scene, uint32_t a_budget)
{
	fixtureScene = a_scene;
	const auto frame = globals::state->frameCount;
	std::array<const NativeEmitter*, RoomLighting::StairFires.size()> sources{};
	for (const auto& e : nativeEmitters) {
		if (e.fixtureSlot < sources.size() && !e.merged && e.bulbTransmission >= 1.f && e.strength > 0.f && e.fixture.intensity > 0.f)
			sources[e.fixtureSlot] = &e;
	}
	for (size_t i = 0; i < fixtureLights.size(); ++i) {
		auto& slot = fixtureLights[i];
		const auto* source = sources[i];
		if (source && (!a_budget || HasOtherLight(*a_scene, source->center)))
			source = nullptr;
		if (slot.light) {
			auto* point = slot.light->light.get();
			const bool lost = !point || (frame - slot.lastAttempt >= 4 && a_scene->GetShadowLight(point) != slot.light.get());
			if (!source || lost || point->world.translate.GetSquaredDistance(source->center) > 0.25f) {
				ReleaseFixture(*a_scene, slot.light);
				slot.light.reset();
				slot.inUse = false;
			}
		}
		if (!source)
			continue;
		if (!slot.light) {
			if (slot.lastAttempt && frame - slot.lastAttempt < AREA_LIGHT_SCAN_INTERVAL)
				continue;
			slot.lastAttempt = frame;
			auto light = CreateCaster(*a_scene, source->center, 0.f, source);
			if (!light || !light->IsShadowLight()) {
				ReleaseFixture(*a_scene, light);
				continue;
			}
			slot.light = std::move(light);
		}
		--a_budget;
		// Calibrated against the area-light preset. Per-source overrides
		// still control both paths and a custom offset moves the shadow.
		slot.intensity = source->strength * source->fixture.intensity / 1.27f;
		slot.flicker = source->fixture.flicker;
		slot.phase = source->fixture.flickerPhase;
	}
}

bool LightLimitFix::PlacedShadowsEnabled() const
{
	return managedInterior && settings.PreservePlacedLighting && settings.PlacedLightShadows > 0 && IsLocalShadowCacheActive();
}

bool LightLimitFix::IgnoreWindowLight(RE::BSLight* a_light) const
{
	return managedInterior && settings.PreservePlacedLighting && settings.IgnoreCSLightWindows &&
	       !a_light->IsShadowLight() && !a_light->light->name.empty() && RoomLighting::IsCSLightWindow(a_light->light->name.c_str());
}

// These passes read the engine list directly, bypassing the cluster upload.
// Keep depth projections and suppressed windows out of both. Capsules also
// skip the original bulb when the cluster already has its shadow.
bool LightLimitFix::SkipAuxiliaryLight(RE::BSLight* a_light, bool a_skipShadowed) const
{
	auto* point = a_light->light.get();
	if (LLFCommon::RuntimeLightDataExt::Get(point)->flags.any(LightFlags::DepthOnly) || IgnoreWindowLight(a_light))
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
			ReleaseFixture(*placedScene, slot.light);
	}
	placedShadows = {};
	placedScene = nullptr;
	placedShadowScan = 0;
}

void LightLimitFix::BindPlacedShadow(RE::NiLight* a_light, LightData& a_data)
{
	const auto* ref = a_light->GetUserData();
	if (!ref || a_data.lightFlags.any(LightFlags::Disabled, LightFlags::NativeFixture))
		return;
	const auto id = ref->GetFormID();
	const auto base = LLFCommon::RuntimeLightDataExt::Get(a_light)->lighFormId;
	const auto it = placedLightRoles.find(id);
	if (it == placedLightRoles.end() || it->second.base != base || !RoomLighting::IsPractical(it->second.source))
		return;
	for (auto& slot : placedShadows) {
		if (!slot.light || slot.ref != id || slot.base != base || slot.inUse)
			continue;
		auto* caster = FindLocalShadowCaster(static_cast<RE::BSShadowLight*>(slot.light.get()));
		if (!caster || caster->slice < 0 || !caster->lastRenderedFrame || caster->niLight != slot.light->light.get() ||
			caster->renderedPosition.GetSquaredDistance(a_light->world.translate) > 12.f * 12.f)
			return;
		a_data.localShadowIndex = static_cast<uint32_t>(caster->slice);
		a_data.lightFlags.set(LightFlags::LocalShadow, LightFlags::ShadowCaster);
		slot.inUse = true;
		return;
	}
}

void LightLimitFix::UpdatePlacedShadows(RE::ShadowSceneNode* a_scene, uint32_t a_budget)
{
	if (a_scene == placedScene && placedShadowScan == areaLightScanFrame && placedBudget == a_budget)
		return;
	if (!a_budget) {
		ClearPlacedShadows();
		return;
	}
	placedScene = a_scene;
	placedShadowScan = areaLightScanFrame;
	placedBudget = a_budget;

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
		const auto* ref = point->GetUserData();
		if (!ref)
			continue;
		const auto id = ref->GetFormID();
		const auto it = placedLightRoles.find(id);
		if (it == placedLightRoles.end() || it->second.alreadyShadowed || !RoomLighting::IsPractical(it->second.source))
			continue;
		const auto* data = LLFCommon::RuntimeLightDataExt::Get(point);
		const auto center = ref->GetPosition();
		if (data->lighFormId != it->second.base || !std::isfinite(center.SqrLength()) || !(data->radius >= 64.f && data->radius <= 1600.f) ||
			data->flags.any(LightFlags::Disabled, LightFlags::NativeFixture) || point->world.translate.GetSquaredDistance(center) > 12.f * 12.f)
			continue;
		// A fixed anchor and generous retention margin keep camera turns
		// and flame flicker from continuously reallocating the same maps.
		const auto retained = std::ranges::any_of(placedShadows, [id](const auto& s) { return s.ref == id; });
		const auto score = center.GetSquaredDistance(areaLightLastScanPos) * (retained ? 0.64f : 1.f);
		if (std::isfinite(score))
			sources.push_back({ id, data->lighFormId, center, data->radius,
				RoomLighting::ProjectionRadius(data->radius, data->flags.any(LightFlags::InverseSquare)), score });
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
		ReleaseFixture(*a_scene, slot.light);
		slot = {};
	}
	for (const auto& source : sources) {
		if (!source.ref)
			continue;
		auto slot = std::ranges::find(placedShadows, 0u, &PlacedShadow::ref);
		if (slot == placedShadows.end())
			break;
		auto caster = CreateCaster(*a_scene, source.center, source.projectionRadius);
		if (!caster || !caster->IsShadowLight()) {
			ReleaseFixture(*a_scene, caster);
			continue;
		}
		*slot = { std::move(caster), source.ref, source.base };
	}
}
