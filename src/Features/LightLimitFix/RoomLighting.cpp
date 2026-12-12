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
				LLFCommon::RuntimeLightDataExt::Get(light)->flags.any(LightLimitFix::LightFlags::NativeFixture))
				return false;
			// A passing torch must not evict a static light.
			if (auto* ref = light->GetUserData()) {
				if (ref->IsDynamicForm() || ref->Is(RE::FormType::ActorCharacter))
					return false;
				if (auto* base = ref->GetBaseObject()) {
					if (const auto* bulb = base->As<RE::TESObjectLIGH>(); bulb && bulb->CanBeCarried())
						return false;
				}
			}
			return true;
		};
		return std::ranges::any_of(state.activeLights, occupied) || std::ranges::any_of(state.activeShadowLights, occupied);
	}

	// Use a fixed radius and anchor. Vary the GPU intensity, never the
	// projection, so flicker does not invalidate the cached depth.
	RE::NiPointer<RE::BSLight> CreateFixture(RE::ShadowSceneNode& a_scene, const LightLimitFix::NativeEmitter& a_fire)
	{
		RE::NiPointer<RE::NiPointLight> point{ RE::NiPointLight::Create() };
		if (!point)
			return {};
		point->name = "Rogue Native brazier";
		point->local.translate = a_fire.center;
		point->world = point->local;
		constexpr float size = 2.0f;
		constexpr float fade = 1.4f;
		constexpr float cutoff = 0.125f;
		const auto radius = LightLimitFix::CalculateRadius(4.0f * fade, true, cutoff, size);
		point->SetLightAttenuation(radius);
		auto* data = LLFCommon::RuntimeLightDataExt::Get(point.get());
		data->flags = LightLimitFix::LightFlags::Initialised;
		data->flags.set(LightLimitFix::LightFlags::InverseSquare, LightLimitFix::LightFlags::NativeFixture);
		data->cutoffOverride = cutoff;
		data->lighFormId = 0;
		data->radius = radius;
		data->size = size;
		data->fade = fade;
		const auto rgb = a_fire.fixture.color;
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
	if (managedInterior) {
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
	if (!managedInterior || cell != areaLightLastCell || reset)
		placedLightRoles.clear();
	if (!FixtureShadowsEnabled() || reset ||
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
		{
			const float strength = SanitizeFloat(settings.NativeCandleIntensity, 0.f, 1.f, 1.f);
			a_light.fade *= strength * strength;
			a_light.radius = RoomLighting::CandleReach(a_light.radius, strength);
			a_light.invRadius = a_light.radius > 0.f ? 1.f / a_light.radius : 0.f;
			break;
		}
	default:
		break;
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
	if (fixtureScene && (!globals::shaderCache->IsEnabled() || globals::state->isMainMenuOpen || globals::state->isLoadingMenuOpen))
		ClearFixtureLights();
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

void LightLimitFix::UpdateFixtureLights()
{
	if (!FixtureShadowsEnabled())
		return;
	auto* scene = globals::game::smState->shadowSceneNode[0];
	if (!scene)
		return;
	fixtureScene = scene;
	const auto frame = globals::state->frameCount;
	const auto budget = RoomLighting::ShadowBudget(localShadowCacheSlots);
	std::array<const NativeEmitter*, RoomLighting::StairFires.size()> sources{};
	for (const auto& e : nativeEmitters) {
		if (e.fixtureSlot < budget && !e.merged && e.bulbTransmission >= 1.f && e.strength > 0.f && e.fixture.intensity > 0.f)
			sources[e.fixtureSlot] = &e;
	}
	for (size_t i = 0; i < fixtureLights.size(); ++i) {
		auto& slot = fixtureLights[i];
		const auto* source = sources[i];
		if (source && HasOtherLight(*scene, source->center))
			source = nullptr;
		if (slot.light) {
			auto* point = slot.light->light.get();
			const bool lost = !point || (frame - slot.lastAttempt >= 4 && scene->GetShadowLight(point) != slot.light.get());
			if (!source || lost || point->world.translate.GetSquaredDistance(source->center) > 0.25f) {
				ReleaseFixture(*scene, slot.light);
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
			auto light = CreateFixture(*scene, *source);
			if (!light || !light->IsShadowLight()) {
				ReleaseFixture(*scene, light);
				continue;
			}
			slot.light = std::move(light);
		}
		// Calibrated against the area-light preset. Per-source overrides
		// still control both paths and a custom offset moves the shadow.
		slot.intensity = source->strength * source->fixture.intensity / 1.27f;
		slot.flicker = source->fixture.flicker;
		slot.phase = source->fixture.flickerPhase;
	}
}
