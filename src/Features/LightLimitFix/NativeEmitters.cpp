#include "AreaLightCommon.h"
#include "InteriorEffects.h"
#include "NativeOverrideFile.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Features/DynamicCubemaps.h"
#include "Features/LinearLighting.h"
#include "Features/SparseVolumetrics.h"
#include "State.h"
#include "Utils/ColorSpace.h"
#include "Utils/FileSystem.h"
#include "Utils/Form.h"
#include "Utils/Game.h"
#include "Utils/Lighting.h"
#include "Utils/WeatherContext.h"

#include <RE/B/BSMultiBoundAABB.h>
#include <RE/B/BSMultiBoundOBB.h>
#include <RE/B/BSMultiBoundRoom.h>
#include <RE/B/BSPortalGraph.h>

RE::NiNode* GetParentRoomNode(RE::NiAVObject* object);

namespace
{
	using LLFArea::CanonicalKey;
	using LLFArea::ContainsAnySubstring;
	using LLFArea::NormalizeLower;
	using LLFArea::SanitizeFloat;
	using NativeRoom = LightLimitFix::NativeRoom;
	using NativeEmitter = LightLimitFix::NativeEmitter;
	using NativeOverrides = LightLimitFix::NativeOverrides;

	std::filesystem::path OverridePath()
	{
		return Util::PathHelpers::GetUserSettingsRoot() / "NativeEmitters.json";
	}

	bool ValidOffset(RE::NiPoint3 a_offset)
	{
		return std::isfinite(a_offset.x) && std::isfinite(a_offset.y) && std::isfinite(a_offset.z) &&
		       std::abs(a_offset.x) <= 1024.0f && std::abs(a_offset.y) <= 1024.0f && std::abs(a_offset.z) <= 1024.0f;
	}

	// Do not require LookupByID to succeed. An override can refer to a different, currently unloaded cell.
	RE::FormID ResolveKey(const std::string& a_key)
	{
		auto* handler = RE::TESDataHandler::GetSingleton();
		if (!handler)
			return 0;
		const auto id = Util::ParseSpid(a_key);
		const auto* plugin = handler->LookupModByName(id.pluginName);
		if (!plugin || (plugin->IsLight() && id.localFormId > 0xFFFu))
			return 0;
		return handler->LookupFormID(id.localFormId, id.pluginName);
	}

	bool ReadUserOverrides(NativeOverrides& a_out)
	{
		const auto path = OverridePath();
		std::error_code ec;
		if (!std::filesystem::exists(path, ec))
			return !ec;
		const auto doc = Util::FileHelpers::ReadJsonObject(path, "native light overrides", NativeOverrideFile::MaxBytes);
		if (!doc || !doc->contains("overrides") || !doc->at("overrides").is_object() ||
			(doc->contains("version") && doc->at("version") != 1))
			return false;
		NativeOverrides parsed;
		for (const auto& [key, value] : doc->at("overrides").items()) {
			const auto size = parsed.size();
			if (!LLFArea::ReadOverride(parsed, key, value) || parsed.size() == size)
				return false;
		}
		a_out = std::move(parsed);
		return true;
	}
}

std::string LLFArea::CanonicalKey(const std::string& a_key)
{
	const auto id = Util::ParseSpid(a_key);
	if (!id.localFormId || id.localFormId > 0xFFFFFFu || id.pluginName.empty() ||
		id.pluginName.find_first_of("/\\:*?\"<>|") != std::string::npos)
		return {};
	return Util::FormatSpid(id.localFormId, NormalizeLower(id.pluginName));
}

bool LLFArea::ReadOverride(LightLimitFix::NativeOverrides& a_out, const std::string& a_key, const json& a_value)
{
	const auto key = CanonicalKey(a_key);
	if (key.empty() || !a_value.is_object() || (!a_value.contains("strength") && !a_value.contains("offset")))
		return false;
	LightLimitFix::NativeOverride value{};
	if (auto it = a_value.find("strength"); it != a_value.end()) {
		if (!it->is_number())
			return false;
		value.strength = it->get<float>();
		if (!std::isfinite(value.strength) || value.strength < 0.0f || value.strength > 4.0f)
			return false;
	}
	if (auto it = a_value.find("offset"); it != a_value.end()) {
		if (!it->is_array() || it->size() != 3 || !std::ranges::all_of(*it, [](const auto& v) { return v.is_number(); }))
			return false;
		value.offset = { (*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>() };
		if (!ValidOffset(value.offset))
			return false;
	}
	a_out.insert_or_assign(key, value);
	return true;
}

bool LightLimitFix::SetNativeEmitterOverride(uint32_t a_refID, float a_strength, RE::NiPoint3 a_offset)
{
	if (!settings.EnableNativeEmitters || settings.PreservePlacedLighting || !nativeOverridesWritable || !std::isfinite(a_strength) ||
		a_strength < 0.0f || a_strength > 4.0f || !ValidOffset(a_offset) || a_refID >= 0xFF000000u)
		return false;
	const auto key = CanonicalKey(Util::FormIdToSpid(a_refID));
	if (key.empty() || ResolveKey(key) != a_refID)
		return false;
	const auto existing = nativeUserOverrides.find(key);
	if (existing != nativeUserOverrides.end() && existing->second.strength == a_strength && existing->second.offset == a_offset)
		return true;
	const NativeOverride value{ a_strength, a_offset };
	nativeUserOverrides.insert_or_assign(key, value);
	nativeResolvedOverrides.insert_or_assign(a_refID, value);
	nativeOverridesDirty = true;
	// A brightness drag should not rescan every object or repeat plugin lookups. Moving or
	// muting a fixture does require a fresh room, overlap and pane check on the next frame.
	auto current = std::ranges::find(nativeEmitters, a_refID, &NativeEmitter::refID);
	if (current != nativeEmitters.end() && current->offset == a_offset && (current->strength > 0.0f) == (a_strength > 0.0f))
		current->strength = a_strength;
	else
		nativePlacementDirty = true;
	return true;
}

bool LightLimitFix::ResetNativeEmitterOverride(uint32_t a_refID)
{
	if (!settings.EnableNativeEmitters || settings.PreservePlacedLighting || !nativeOverridesWritable || a_refID >= 0xFF000000u)
		return false;
	const auto key = CanonicalKey(Util::FormIdToSpid(a_refID));
	if (key.empty() || ResolveKey(key) != a_refID)
		return false;
	if (!nativeUserOverrides.erase(key))
		return true;
	nativeOverridesDirty = true;
	areaLightCatalogDirty = true;
	return true;
}

bool LightLimitFix::SaveNativeEmitterOverrides()
{
	if (!settings.EnableNativeEmitters || settings.PreservePlacedLighting || !nativeOverridesLoaded || !nativeOverridesWritable)
		return false;
	json doc{ { "version", 1 }, { "overrides", json::object() } };
	for (const auto& [key, value] : nativeUserOverrides) {
		doc["overrides"][key] = {
			{ "strength", value.strength },
			{ "offset", { value.offset.x, value.offset.y, value.offset.z } }
		};
	}
	const auto target = OverridePath();
	auto temporary = target;
	temporary += std::format(".{}.{}.tmp", ::GetCurrentProcessId(), ::GetCurrentThreadId());
	if (const auto ec = NativeOverrideFile::Save(target, temporary, doc)) {
		logger::error("[LLF] Could not save native light overrides '{}': {}", Util::PathHelpers::ToUtf8(target), ec.message());
		return false;
	}
	nativeOverridesDirty = false;
	return true;
}

void LightLimitFix::PrepareNativeCatalog(RE::FormID a_cellID, bool a_interior)
{
	if (!preservePlacedLighting && !nativeOverridesLoaded) {
		nativeOverridesWritable = ReadUserOverrides(nativeUserOverrides);
		nativeOverridesLoaded = true;
		if (!nativeOverridesWritable)
			logger::warn("[LLF] Invalid native overrides. Save disabled to preserve {}", OverridePath().string());
	}
	nativeResolvedOverrides.clear();
	const auto resolve = [&](const NativeOverrides& overrides) {
		for (const auto& [key, value] : overrides) {
			if (const auto id = ResolveKey(key))
				nativeResolvedOverrides.insert_or_assign(id, value);
		}
	};
	// The Native editor is hidden in the Lux mode. Its saved offsets and
	// mutes must not change which placed lights are matched to a fixture.
	if (!preservePlacedLighting) {
		resolve(areaLightCatalog.nativeOverrides);
		resolve(nativeUserOverrides);
	}

	nativePlacedRules.clear();
	if (a_interior && a_cellID && !preservePlacedLighting) {
		for (const auto& rule : areaLightCatalog.placedRules) {
			if (ResolveKey(rule.cell) != a_cellID)
				continue;
			const auto base = ResolveKey(rule.base);
			if (!base)
				continue;
			for (const auto& key : rule.refs) {
				if (const auto id = ResolveKey(key))
					nativePlacedRules.try_emplace(id, PlacedLightRole{ base, rule.source });
			}
		}
	}

	areaLightBaseCache.clear();
	nativeAnchors.clear();
	nativeModelRules.clear();
	const auto& rules = areaLightCatalog.nativeRules;
	for (uint32_t i = 0; i < rules.size(); ++i) {
		const auto& rule = rules[i];
		if (preservePlacedLighting && rule.group != "fire" && rule.group != "candle" && rule.group != "dwemer")
			continue;
		if ((rule.scope == NativePolicy::Scope::Interior && !a_interior) ||
			(rule.scope == NativePolicy::Scope::Exterior && a_interior))
			continue;
		if (!rule.matchCells.empty() && (!a_cellID || std::ranges::none_of(rule.matchCells, [&](const auto& key) { return ResolveKey(key) == a_cellID; })))
			continue;
		if (rule.matchRefs.empty())
			nativeModelRules.push_back(i);
		else {
			for (const auto& key : rule.matchRefs) {
				if (const auto id = ResolveKey(key)) {
					auto [it, inserted] = nativeAnchors.emplace(id, i);
					if (!inserted && rule.priority > rules[it->second].priority)
						it->second = i;
				}
			}
		}
	}
	// An explicitly scoped model can refine the generic catalog without global filename ordering tricks.
	std::stable_sort(nativeModelRules.begin(), nativeModelRules.end(), [&](uint32_t a, uint32_t b) {
		if (rules[a].matchCells.empty() != rules[b].matchCells.empty())
			return !rules[a].matchCells.empty();
		return rules[a].priority > rules[b].priority;
	});
}

namespace
{
	// Keep plugin-owned materials and emittance sources in charge. The two supported FX records
	// originate in Skyrim.esm. Update.esm supplies the official white-sunlight correction.
	bool IsOfficial(const RE::TESForm& a_form)
	{
		const auto* file = a_form.GetFile();
		if (!file)
			return false;
		const auto name = file->GetFilename();
		using LLFInteriorEffects::PathEquals;
		return PathEquals(name, "skyrim.esm") || PathEquals(name, "update.esm") || PathEquals(name, "dawnguard.esm") ||
		       PathEquals(name, "hearthfires.esm") || PathEquals(name, "dragonborn.esm");
	}

	bool IsStockLightingCell(const RE::TESObjectCELL& a_cell)
	{
		if (IsOfficial(a_cell))
			return true;
		// Fishing touches the Winking Skeever and Proudspire Manor. Let
		// original lights in these cells qualify, never a Fishing light.
		const auto* winner = a_cell.GetFile();
		return winner && LLFInteriorEffects::PathEquals(winner->GetFilename(), "ccbgssse001-fish.esm");
	}

	bool IsStockSunlight(const RE::TESForm* a_region)
	{
		if (!a_region || a_region->GetFormType() != RE::FormType::Region || !IsOfficial(*a_region))
			return false;
		const auto weatherID = NativePolicy::StockWindowWeather(a_region->GetFormID());
		if (!weatherID)
			return false;
		const auto* weather = RE::TESForm::LookupByID<RE::TESWeather>(weatherID);
		return weather && IsOfficial(*weather);
	}

	float4 WindowDelta(float a_r, float a_g, float a_b)
	{
		float rgb[]{ NativePolicy::PaneTransmission(a_r), NativePolicy::PaneTransmission(a_g), NativePolicy::PaneTransmission(a_b) };
		const auto& linear = globals::features::linearLighting;
		if (linear.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(rgb);
		else if (!linear.IsLinearLightingActive())
			Util::ColorSpace::LinearToSRGB(rgb);
		return { rgb[0] - 1.0f, rgb[1] - 1.0f, rgb[2] - 1.0f, 0.0f };
	}

	// Keep the node only in the stack-local scan. Deferred lighting receives a copy of the box.
	struct RoomBox
	{
		RE::BSMultiBoundRoom* node;
		NativeRoom room;
	};

	bool ReadBounds(RE::BSMultiBoundRoom& a_node, NativeRoom& a_room)
	{
		const auto& bound = a_node.GetRuntimeData().multiBound;
		if (!bound || !bound->data)
			return false;
		auto* shape = bound->data.get();
		const auto type = shape->GetType();
		if (type != 1 && type != 2)
			return false;
		const auto* box = static_cast<RE::BSMultiBoundAABB*>(shape);
		const float size[3]{ box->size.x, box->size.y, box->size.z };
		for (float extent : size) {
			if (!std::isfinite(extent) || extent < 4.0f || extent > 131072.0f)
				return false;
		}
		a_room.center = box->center;
		if (!std::isfinite(a_room.center.SqrLength()) || !shape->GetWithinPoint(a_room.center))
			return false;
		const RE::NiMatrix3 rotation = type == 2 ? static_cast<RE::BSMultiBoundOBB*>(shape)->rotation : RE::NiMatrix3{};
		// Validate the transform against the engine's own containment test. This also handles
		// transposed OBB bases and bounds expressed as full dimensions instead of half extents.
		for (int transpose = 0; transpose < (type == 2 ? 2 : 1); ++transpose) {
			for (float scale : { 1.0f, 0.5f }) {
				bool valid = true;
				for (int i = 0; i < 3; ++i) {
					const auto& m = rotation.entry;
					const auto axis = transpose ? RE::NiPoint3{ m[i][0], m[i][1], m[i][2] } : RE::NiPoint3{ m[0][i], m[1][i], m[2][i] };
					const float extent = size[i] * scale;
					if (!(std::abs(axis.SqrLength() - 1.0f) < 0.01f) ||
						!shape->GetWithinPoint(a_room.center + axis * (0.98f * extent)) ||
						shape->GetWithinPoint(a_room.center + axis * (1.02f * extent))) {
						valid = false;
						break;
					}
					a_room.axes[i] = axis * (1.0f / extent);
				}
				if (valid)
					return true;
			}
		}
		return false;
	}

	std::vector<RoomBox> GetRooms(LightLimitFix::NativeScanStats& a_stats, std::vector<NativeRoom>& a_probes)
	{
		a_probes.clear();
		std::vector<RoomBox> result;
		const auto* sm = globals::game::smState;
		auto* scene = sm ? sm->shadowSceneNode[0] : nullptr;
		if (!scene)
			return result;
		if (const auto* graph = scene->GetRuntimeData().portalGraph) {
			a_stats.roomNodes = graph->rooms.size();
			result.reserve(graph->rooms.size());
			a_probes.reserve(graph->rooms.size());
			for (const auto& node : graph->rooms) {
				NativeRoom room{};
				if (node && ReadBounds(*node, room)) {
					room.id = static_cast<uint32_t>(result.size() + 1);
					result.push_back({ node.get(), room });
					a_probes.push_back(room);
				}
			}
		}
		a_stats.validBounds = static_cast<uint32_t>(result.size());
		return result;
	}

	NativeRoom FindRoom(std::span<const RoomBox> a_rooms, RE::NiNode* a_parent, RE::NiPoint3 a_center)
	{
		// Usually the parent is authoritative. For a shared portal node or a translated anchor
		// choose the box containing the fixture, preferring the point farthest from the edge.
		const NativeRoom* best = nullptr;
		float bestDistance = 1.01f;
		for (const auto& [node, room] : a_rooms) {
			const auto p = a_center - room.center;
			const float distance = std::max({ std::abs(p.Dot(room.axes[0])), std::abs(p.Dot(room.axes[1])), std::abs(p.Dot(room.axes[2])) });
			if (node == a_parent && distance < 1.1f)
				return room;
			if (distance < bestDistance) {
				bestDistance = distance;
				best = &room;
			}
		}
		return best ? *best : NativeRoom{};
	}

	// The existing area-light scan already visits these statics. Store only a finite,
	// emitter-facing plane from approved opaque architecture, never a live scene pointer.
	struct StaticPanel
	{
		RE::FormID refID;
		RE::NiPoint3 center;
		RE::NiPoint3 n, u, v;
		float thickness, halfU, halfV, opacity;
		bool floor;
	};

	constexpr size_t MaxStaticPanels = 256;

	void GatherPanel(std::vector<StaticPanel>& a_panels, RE::TESObjectREFR& a_ref, RE::TESBoundObject& a_base)
	{
		const auto* definition = NativePolicy::LookupPanel(a_base.GetFormID());
		if (!definition || !IsOfficial(a_base) || !IsOfficial(a_ref))
			return;
		const auto* root = a_ref.Get3D();
		if (!root || root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || !(root->world.scale > 0.0f && root->world.scale <= 4.0f))
			return;
		const auto* model = a_base.As<RE::TESModel>();
		if (!model || !model->GetModel())
			return;
		const auto path = NormalizeLower(model->GetModel(), true);
		if (std::string_view(path).substr(path.find_last_of('\\') + 1) != definition->filename)
			return;
		const auto& lo = a_base.boundData.boundMin;
		const auto& hi = a_base.boundData.boundMax;
		const float halfScale = root->world.scale * 0.5f;
		const float radii[]{ (hi.x - lo.x - 2.0f * definition->trimX) * halfScale, (hi.y - lo.y) * halfScale, (hi.z - lo.z) * halfScale };
		const auto shortest = static_cast<int>(std::min_element(radii, radii + 3) - radii);
		const int u = (shortest + 1) % 3, v = (shortest + 2) % 3;
		if (radii[shortest] < 0.0f || radii[u] < 48.0f || radii[v] < 48.0f)
			return;
		const auto& rotation = root->world.rotate;
		const RE::NiPoint3 local{ float(hi.x + lo.x), float(hi.y + lo.y), float(hi.z + lo.z) };
		const auto center = root->world.translate + rotation * local * halfScale;
		if (!std::isfinite(center.SqrLength()))
			return;
		const auto axis = [&](int i) { return RE::NiPoint3{ rotation.entry[0][i], rotation.entry[1][i], rotation.entry[2][i] }; };
		a_panels.push_back({ a_ref.GetFormID(), center, axis(shortest), axis(u), axis(v), radii[shortest], radii[u], radii[v], definition->opacity, shortest == 2 });
	}

	bool ProjectPanel(NativeEmitter& a_light, std::span<const StaticPanel> a_panels)
	{
		if (a_light.room.id || a_light.merged || a_light.strength <= 0.0f || a_light.bulbTransmission <= 0.0f)
			return false;
		const StaticPanel* best = nullptr;
		float score = 0.0f;
		const auto& light = a_light.fixture;
		for (const auto& p : a_panels) {
			if (p.refID == a_light.refID)
				continue;
			const auto delta = p.center - a_light.center;
			const auto candidate = NativePolicy::PanelScore(delta.Dot(p.n), delta.Dot(p.u), delta.Dot(p.v), p.thickness, p.halfU, p.halfV, light.maxDistance, p.floor);
			if (candidate > score || (best && candidate == score && p.refID < best->refID)) {
				best = &p;
				score = candidate;
			}
		}
		if (!best)
			return false;
		const auto delta = best->center - a_light.center;
		const float distance = delta.Dot(best->n);
		const auto n = best->n * (1.0f / distance);
		// U and V are the coordinates of the ray-plane intersection multiplied by q.
		// Inset the rectangle from the edge of the mesh to leave doorways and posts clear.
		const auto u = (best->u - n * delta.Dot(best->u)) * (1.0f / (0.95f * best->halfU));
		const auto v = (best->v - n * delta.Dot(best->v)) * (1.0f / (0.95f * best->halfV));
		const float radius = light.boundingRadius - light.maxDistance;
		const float width = std::clamp(radius / std::min(best->halfU, best->halfV), 0.04f, 0.32f);
		a_light.panel[0] = { n.x, n.y, n.z, width };
		a_light.panel[1] = { u.x, u.y, u.z, std::abs(distance) * 0.125f };
		a_light.panel[2] = { v.x, v.y, v.z, best->opacity };
		return true;
	}

	bool IsLoadedBowl(uint8_t a_slot, RE::TESObjectREFR& a_fire, bool a_allowMovedPair)
	{
		auto* bowl = RE::TESForm::LookupByID<RE::TESObjectREFR>(RoomLighting::StairBowls[a_slot]);
		if (!bowl || bowl->GetParentCell() != a_fire.GetParentCell() || bowl->IsDisabled() || bowl->IsDeleted())
			return false;
		const auto* base = bowl->GetBaseObject();
		const auto* root = bowl->Get3D();
		if (!base || base->GetFormID() != 0x8278C || !root || root->GetFlags().any(RE::NiAVObject::Flag::kHidden) ||
			(!a_allowMovedPair && !IsOfficial(*bowl)) || !IsOfficial(*base))
			return false;
		if (a_allowMovedPair && (bowl->extraList.HasType(RE::ExtraDataType::kEnableStateParent) ||
									a_fire.extraList.HasType(RE::ExtraDataType::kEnableStateParent)))
			return false;
		const auto delta = a_fire.GetPosition() - bowl->GetPosition();
		return delta.x * delta.x + delta.y * delta.y < 16.f * 16.f && delta.z > 4.f && delta.z < 48.f;
	}

	struct GameBulb
	{
		RE::NiPoint3 center;
		float radius;
		uint32_t room;
		RE::FormID refID;
		RE::FormID baseID;
		RoomLighting::Source source;
		bool needsFixture;
		bool omniShadow = false;
		std::string_view steadyGroup{};
	};

	// Prefer placed lights to the frustum-dependent active light list. A camera turn must not
	// change how much the mesh emitter contributes merely because the bulb went off screen.
	void GatherBulb(const LightLimitFix& a_llf, std::vector<GameBulb>& a_bulbs, std::span<const RoomBox> a_rooms, RE::TESObjectREFR& a_ref, const RE::TESObjectLIGH& a_light, bool a_stockRoom)
	{
		if (!a_light.data.radius || a_light.fade <= 0.0f || a_light.CanBeCarried() ||
			a_light.data.flags.any(RE::TES_LIGHT_FLAGS::kNegative, RE::TES_LIGHT_FLAGS::kOffByDefault))
			return;
		const auto pos = a_ref.GetPosition();
		auto& bulb = a_bulbs.emplace_back(GameBulb{ pos, static_cast<float>(a_light.data.radius), FindRoom(a_rooms, nullptr, pos).id,
			a_ref.GetFormID(), a_light.GetFormID(), RoomLighting::Source::Unmanaged, false });
		if (a_ref.IsDynamicForm() || a_ref.extraList.HasType(RE::ExtraDataType::kEnableStateParent))
			return;
		if (a_llf.preservePlacedLighting) {
			using Flags = RE::TES_LIGHT_FLAGS;
			// Lux also uses region emittance to switch candles on at night.
			// The original bulb still owns that curve and its visibility.
			bulb.omniShadow = a_light.data.flags.any(Flags::kOmniShadow);
			if (a_light.data.flags.none(Flags::kFlicker, Flags::kFlickerSlow)) {
				bulb.steadyGroup = RoomLighting::SteadyFixtureGroup(bulb.baseID);
				if (bulb.steadyGroup.empty() || !IsOfficial(a_light))
					return;
			}
			if (a_light.data.flags.none(Flags::kSpotlight, Flags::kSpotShadow, Flags::kHemiShadow) &&
				std::isfinite(pos.SqrLength()) && bulb.radius >= 64.f && bulb.radius <= 1024.f)
				bulb.source = RoomLighting::Source::Practical;
			return;
		}
		if (const auto rule = a_llf.nativePlacedRules.find(bulb.refID); rule != a_llf.nativePlacedRules.end()) {
			// A changed base or a later overhaul invalidates the match. Allow
			// new plugin-owned lights only when explicitly named by the catalog.
			if (rule->second.base != bulb.baseID)
				return;
			const auto original = [](const RE::TESForm& form) { return form.GetFile() && form.GetFile() == form.GetFile(0); };
			if (IsOfficial(a_ref) ? a_stockRoom && IsOfficial(a_light) : original(a_ref) && (IsOfficial(a_light) || original(a_light)))
				bulb.source = rule->second.source;
			return;
		}
		if (!a_stockRoom || !IsOfficial(a_ref) || !IsOfficial(a_light))
			return;
		const auto nearby = RoomLighting::NearbySource(bulb.baseID);
		if (nearby == RoomLighting::Source::Unmanaged)
			return;
		const auto* external = a_ref.extraList.GetByType<RE::ExtraEmittanceSource>();
		if (external && (nearby != RoomLighting::Source::Window || !IsStockSunlight(external->source)))
			return;
		bulb.source = nearby;
		bulb.needsFixture = true;
	}

	void MatchPlacedLights(LightLimitFix& a_llf, std::span<const GameBulb> a_bulbs)
	{
		a_llf.placedLightRoles.clear();
		for (const auto& bulb : a_bulbs) {
			if (bulb.source == RoomLighting::Source::Unmanaged)
				continue;
			if (bulb.source == RoomLighting::Source::Practical) {
				// Choose the closest live fixture. A nearby table candle must
				// never turn a closer hearth into a dimmed candle source.
				const NativeEmitter* nearest = nullptr;
				float best = std::numeric_limits<float>::max();
				for (const auto& e : a_llf.nativeEmitters) {
					if (e.merged || e.window || e.strength <= 0.f)
						continue;
					const auto d2 = bulb.center.GetSquaredDistance(e.center);
					if (!(d2 < best))
						continue;
					const auto& rule = a_llf.areaLightCatalog.nativeRules[e.ruleIndex];
					const float dz = bulb.center.z - e.center.z;
					const bool aboveFire = (rule.id == "brazier_flame" || rule.id == "low_brazier_flame") &&
					                       RoomLighting::AboveFire(bulb.room, e.room.id, d2, dz);
					if (!bulb.steadyGroup.empty() && (rule.group != bulb.steadyGroup || (rule.group == "fire" && !aboveFire)))
						continue;
					if (aboveFire || RoomLighting::MatchesFixture(bulb.room, e.room.id, d2, dz) ||
						(bulb.omniShadow && rule.group == "candle" && rule.halfWidth > 20.f &&
							RoomLighting::BelowChandelier(bulb.room, e.room.id, d2, dz))) {
						best = d2;
						nearest = &e;
					}
				}
				if (nearest) {
					const auto& rule = a_llf.areaLightCatalog.nativeRules[nearest->ruleIndex];
					auto source = RoomLighting::Source::Practical;
					if (rule.group == "candle")
						source = rule.halfWidth <= 20.f ? RoomLighting::Source::PracticalCandle : RoomLighting::Source::Chandelier;
					a_llf.placedLightRoles.emplace(bulb.refID, LightLimitFix::PlacedLightRole{ bulb.baseID, source, bulb.omniShadow });
				}
				continue;
			}
			if (bulb.needsFixture) {
				const bool window = bulb.source == RoomLighting::Source::Window;
				const float reach = window ? 256.f : 152.f;
				const bool matched = std::ranges::any_of(a_llf.nativeEmitters, [&](const auto& e) {
					if (e.merged || e.strength <= 0.f || e.window != window || (bulb.room && e.room.id && bulb.room != e.room.id))
						return false;
					if (!window && a_llf.areaLightCatalog.nativeRules[e.ruleIndex].group != "candle")
						return false;
					return bulb.center.GetSquaredDistance(e.center) < reach * reach;
				});
				if (!matched)
					continue;
			}
			a_llf.placedLightRoles.emplace(bulb.refID, LightLimitFix::PlacedLightRole{ bulb.baseID, bulb.source });
		}
	}

	void FilterFixtures(LightLimitFix& a_llf, std::span<const GameBulb> a_bulbs)
	{
		auto& emitters = a_llf.nativeEmitters;
		const auto& rules = a_llf.areaLightCatalog.nativeRules;
		a_llf.nativeRoomCount = a_llf.nativeMergedCount = a_llf.nativeBulbCount = 0;
		// Selection is invariant to cell list order and camera motion. Anchors win over ambient mesh matches.
		std::sort(emitters.begin(), emitters.end(), [&](const NativeEmitter& a, const NativeEmitter& b) {
			const auto& lhs = rules[a.ruleIndex];
			const auto& rhs = rules[b.ruleIndex];
			if (lhs.matchRefs.empty() != rhs.matchRefs.empty())
				return !lhs.matchRefs.empty();
			return lhs.priority != rhs.priority ? lhs.priority > rhs.priority : a.refID < b.refID;
		});
		for (auto& emitter : emitters) {
			a_llf.nativeRoomCount += emitter.room.id != 0;
			const auto& rule = rules[emitter.ruleIndex];
			const float fixtureRadius = emitter.fixture.boundingRadius - emitter.fixture.maxDistance;
			for (const auto& bulb : a_bulbs) {
				if (bulb.room && emitter.room.id && bulb.room != emitter.room.id)
					continue;
				const float distanceSq = bulb.center.GetSquaredDistance(emitter.center);
				if (distanceSq < 72.0f * 72.0f)
					emitter.bulbTransmission = std::min(emitter.bulbTransmission, NativePolicy::BulbTransmission(distanceSq, bulb.radius, fixtureRadius));
			}
			a_llf.nativeBulbCount += emitter.bulbTransmission < 1.0f;
			for (const auto& prior : emitters) {
				if (&prior == &emitter)
					break;
				if (prior.merged || (prior.room.id && emitter.room.id && prior.room.id != emitter.room.id))
					continue;
				const auto& winner = rules[prior.ruleIndex];
				const float threshold = std::max(rule.mergeRadius, winner.mergeRadius);
				if (prior.refID == emitter.refID ||
					(prior.center.GetSquaredDistance(emitter.center) < threshold * threshold && winner.group == rule.group)) {
					emitter.merged = true;
					++a_llf.nativeMergedCount;
					break;
				}
			}
		}
	}
}

bool LightLimitFix::HideDecorativeEffect(const RE::BSRenderPass& a_pass) const
{
	if (!a_pass.geometry || !a_pass.shaderProperty || a_pass.shaderProperty->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
		return false;
	auto* property = static_cast<RE::BSEffectShaderProperty*>(a_pass.shaderProperty);
	auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->GetMaterial());
	if (!material || material->sourceTexturePath.empty())
		return false;
	const auto layer = static_cast<uint8_t>(decorativeEffectsMask & LLFInteriorEffects::TextureLayers(material->sourceTexturePath));
	if (!layer)
		return false;

	// Check the current owner on each matching draw. Neither the scene pointer
	// nor the reference survives a room rebuild or save load.
	const auto* tes = RE::TES::GetSingleton();
	if (!tes)
		return false;
	const auto* geometry = a_pass.geometry;
	if (layer == LLFInteriorEffects::FireDisc) {
		const auto* parent = geometry->parent;
		if (!parent || parent->GetRTTI() != globals::rtti::NiBillboardNodeRTTI.get() ||
			parent->name.empty() || geometry->name.empty() || geometry->GetType().get() == RE::BSGeometry::Type::kParticles)
			return false;
		auto* owner = a_pass.geometry->GetUserData();
		// A placed campfire can have a temporary reference. The stable base
		// form, model and exact billboard below identify the effect.
		if (!owner || !owner->GetParentCell() ||
			(tes->interiorCell && owner->GetParentCell() != tes->interiorCell))
			return false;
		auto* source = owner->GetBaseObject();
		if (!source || source->GetFormType() != RE::FormType::MovableStatic || source->IsDynamicForm())
			return false;
		const auto* origin = source->GetFile(0);
		const auto* model = source->As<RE::TESModel>();
		const auto* path = model ? model->GetModel() : nullptr;
		return origin && path && LLFInteriorEffects::EmbersFireDisc(origin->GetFilename(), source->GetLocalFormID(), path, parent->name.c_str(), geometry->name.c_str());
	}
	if (!tes->interiorCell)
		return false;
	// The stock candle add-on batches its glow separately from the wick.
	// A shared particle system has no single placing reference.
	if (layer == LLFInteriorEffects::Glow && geometry->GetType().get() == RE::BSGeometry::Type::kParticles)
		return !geometry->name.empty() && LLFInteriorEffects::CandleGlow(material->sourceTexturePath, geometry->name.c_str());
	auto* ref = a_pass.geometry->GetUserData();
	if (!ref || ref->GetParentCell() != tes->interiorCell)
		return false;
	auto* base = ref->GetBaseObject();
	const bool fire = layer == LLFInteriorEffects::Glow &&
	                  LLFInteriorEffects::PathEquals(material->sourceTexturePath, "textures/effects/glowslightflash.dds");
	const auto type = layer == LLFInteriorEffects::Glow && !fire ? RE::FormType::Static : RE::FormType::MovableStatic;
	if (!base || base->GetFormType() != type || ref->IsDynamicForm())
		return false;
	const auto* model = base->As<RE::TESModel>();
	const auto* path = model ? model->GetModel() : nullptr;
	if (!path || !IsOfficial(*base))
		return false;
	if (fire)
		return !a_pass.geometry->name.empty() && LLFInteriorEffects::FireGlow(base->GetFormID(), path, a_pass.geometry->name.c_str()) &&
		       (preservePlacedLighting || IsOfficial(*ref));
	return LLFInteriorEffects::IsStockEffect(layer, base->GetFormID(), path) && IsOfficial(*ref);
}

bool LightLimitFix::TagNativePanes(RE::TESObjectREFR& a_ref, RE::NiAVObject& a_root)
{
	auto& stats = nativeScanStats;
	++stats.windowRefs;
	const bool official = IsOfficial(a_ref) && IsOfficial(*a_ref.GetBaseObject());
	stats.officialRefs += official;
	const auto* external = a_ref.extraList.GetByType<RE::ExtraEmittanceSource>();
	const auto* source = external ? external->source : nullptr;
	const bool eligible = official && (!external || IsStockSunlight(source));
	stats.sourceMatches += eligible;
	if (!eligible)
		return false;
	const auto sourceID = source ? source->GetFormID() : 0;
	bool found = false;
	RE::BSVisit::TraverseScenegraphGeometries(&a_root, [&](RE::BSGeometry* geometry) {
		constexpr auto next = RE::BSVisit::BSVisitControl::kContinue;
		auto* property = netimmerse_cast<RE::BSLightingShaderProperty*>(geometry->GetGeometryRuntimeData().shaderProperty.get());
		if (!property || !property->material)
			return next;
		// Stock Whiterun panes use external emittance and a glow map without OwnEmit.
		using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!property->emissiveColor || !(property->emissiveMult > 0.0f) ||
			!property->flags.any(Flag::kOwnEmit, Flag::kGlowMap, Flag::kExternalEmittance))
			return next;
		const auto* material = static_cast<const RE::BSLightingShaderMaterialBase*>(property->material);
		const char* path = material->diffuseTexture ? material->diffuseTexture->name.c_str() : nullptr;
		if ((!path || !*path) && material->textureSet)
			path = material->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse);
		if (!path || !NativePolicy::IsWindowTexture(NormalizeLower(path, true)))
			return next;
		// Addresses are identity tokens only. Never dereference scene resources from an earlier scan.
		nativePanes.insert_or_assign(reinterpret_cast<uintptr_t>(geometry),
			NativePane{ a_ref.GetFormID(), sourceID, reinterpret_cast<uintptr_t>(property), reinterpret_cast<uintptr_t>(material) });
		found = true;
		return next;
	});
	return found;
}

float4 LightLimitFix::NativePaneDelta(const RE::BSRenderPass& a_pass)
{
	const auto it = nativePanes.find(reinterpret_cast<uintptr_t>(a_pass.geometry));
	if (it == nativePanes.end() || !a_pass.shaderProperty)
		return {};
	nativePaneDraws += nativeSummaryDeadline > 0.0f;
	const auto& pane = it->second;
	if (reinterpret_cast<uintptr_t>(a_pass.shaderProperty) != pane.propertyKey ||
		reinterpret_cast<uintptr_t>(a_pass.shaderProperty->material) != pane.materialKey)
		return {};
	if (const auto* ref = a_pass.geometry->GetUserData()) {
		if (ref->GetFormID() != pane.refID)
			return {};
		const auto* external = ref->extraList.GetByType<RE::ExtraEmittanceSource>();
		if (external ? (!external->source || external->source->GetFormID() != pane.sourceID) : pane.sourceID != 0)
			return {};
	}
	// Stock FX sunlight already changes over the day. Multiply those windows by weather only.
	nativePaneApplications += nativeSummaryDeadline > 0.0f;
	return pane.sourceID ? nativeWeatherDelta : nativePaneDelta;
}

uint32_t LightLimitFix::GetActiveRoomProbes(RoomProbes& a_out) const
{
	std::scoped_lock lock(probeMutex);
	std::copy_n(activeRoomProbes.begin(), activeProbeCount, a_out.begin());
	return activeProbeCount;
}

void LightLimitFix::RefreshRoomProbes()
{
	const auto& cubes = globals::features::dynamicCubemaps;
	const auto* tes = RE::TES::GetSingleton();
	const auto* cell = tes ? tes->interiorCell : nullptr;
	if (!cell || !cubes.loaded || !cubes.settings.EnableParallaxCorrectedCubemaps ||
		cubes.settings.ParallaxCorrectionStrength <= 0.f || globals::state->isLoadingMenuOpen) {
		if (probeCell) {
			probeCell = 0;
			probeRooms.clear();
			std::scoped_lock lock(probeMutex);
			activeProbeCount = 0;
		}
		return;
	}

	// Native emitters normally populate this cache. Keep room projection
	// independent of the LTC toggle and of whether the room has any emitters.
	const auto frame = globals::state->frameCount;
	if (cell->GetFormID() != probeCell || frame - probeScanFrame >= AREA_LIGHT_SCAN_INTERVAL) {
		NativeScanStats stats{};
		GetRooms(stats, probeRooms);
		probeCell = cell->GetFormID();
		probeScanFrame = frame;
	}

	const auto eye = Util::GetEyePosition();
	RoomProbes nearest{};
	const auto end = std::partial_sort_copy(probeRooms.begin(), probeRooms.end(), nearest.begin(), nearest.end(),
		[&eye](const NativeRoom& a, const NativeRoom& b) {
			return a.center.GetSquaredDistance(eye) < b.center.GetSquaredDistance(eye);
		});
	std::scoped_lock lock(probeMutex);
	activeProbeCount = static_cast<uint32_t>(end - nearest.begin());
	activeRoomProbes = nearest;
}

void LightLimitFix::ScanNativeEmitters(RE::TES& a_tes, RE::PlayerCharacter& a_player, bool a_interior, float a_scanDistance)
{
	auto* cell = a_interior ? a_tes.interiorCell : a_player.GetParentCell();
	const bool changedCell = cell != areaLightLastCell;
	if (changedCell || areaLightCatalogDirty)
		PrepareNativeCatalog(cell ? cell->GetFormID() : 0, a_interior);

	ankerl::unordered_dense::map<RE::FormID, float> previousFade;
	if (!changedCell && !preservePlacedLighting) {
		for (const auto& e : nativeEmitters) {
			if (e.active)
				previousFade.emplace(e.refID, e.fade);
		}
	}
	nativeEmitters.clear();
	nativePanes.clear();
	nativeScanStats = {};
	if (changedCell) {
		nativeSummaryCell = 0;
		nativeSummaryDeadline = 0.0f;
	}
	if (preservePlacedLighting && !a_interior) {
		nativeRoomCount = nativeMergedCount = nativeBulbCount = 0;
		areaLightLastScanPos = a_player.GetPosition();
		areaLightLastCell = cell;
		areaLightScanFrame = globals::state->frameCount;
		areaLightCatalogDirty = false;
		return;
	}
	const auto& rules = areaLightCatalog.nativeRules;
	const auto rooms = a_interior ? GetRooms(nativeScanStats, probeRooms) : std::vector<RoomBox>{};
	if (a_interior && cell) {
		probeCell = cell->GetFormID();
		probeScanFrame = globals::state->frameCount;
	}
	const bool unmarked = a_interior && !nativeScanStats.roomNodes && !preservePlacedLighting;
	const auto* manager = SceneSettingsManager::GetSingleton();
	const auto roomID = !preservePlacedLighting && a_interior && cell && manager && !manager->GetRoomProfileName(cell->GetFormID()).empty() &&
	                            IsStockLightingCell(*cell) ?
	                        cell->GetFormID() :
	                        0u;
	std::vector<StaticPanel> panels;
	std::vector<GameBulb> bulbs;
	const auto matchModel = [&](RE::TESBoundObject& base) -> int32_t {
		const auto id = base.GetFormID();
		if (auto it = areaLightBaseCache.find(id); it != areaLightBaseCache.end())
			return it->second;
		const auto edid = NormalizeLower(Util::GetFormEditorID(&base));
		auto* model = base.As<RE::TESModel>();
		const auto path = model && model->GetModel() ? NormalizeLower(model->GetModel(), true) : std::string{};
		int32_t match = -1;
		for (const auto i : nativeModelRules) {
			const auto& rule = rules[i];
			if (!ContainsAnySubstring(edid, rule.excludeEditorIds) && !ContainsAnySubstring(path, rule.excludeModels) &&
				(ContainsAnySubstring(edid, rule.matchEditorIds) || ContainsAnySubstring(path, rule.matchModels))) {
				match = static_cast<int32_t>(i);
				break;
			}
		}
		if (areaLightBaseCache.size() > 32768)
			areaLightBaseCache.clear();
		areaLightBaseCache.emplace(id, match);
		return match;
	};

	a_tes.ForEachReferenceInRange(&a_player, a_scanDistance, [&](RE::TESObjectREFR* ref) {
		constexpr auto next = RE::BSContainer::ForEachResult::kContinue;
		if (!ref || ref->IsDisabled() || ref->IsDeleted() || (a_interior && ref->GetParentCell() != cell))
			return next;
		auto* base = ref->GetBaseObject();
		if (!base)
			return next;
		const auto type = base->GetFormType();
		if (type == RE::FormType::Light) {
			if (const auto* light = base->As<RE::TESObjectLIGH>())
				GatherBulb(*this, bulbs, rooms, *ref, *light, roomID != 0);
			return next;
		}
		if (type != RE::FormType::Static && type != RE::FormType::MovableStatic && type != RE::FormType::Activator &&
			type != RE::FormType::Furniture && type != RE::FormType::Misc)
			return next;
		if (unmarked && type == RE::FormType::Static && panels.size() <= MaxStaticPanels)
			GatherPanel(panels, *ref, *base);
		const auto refID = ref->GetFormID();
		const auto anchor = nativeAnchors.find(refID);
		const auto index = anchor != nativeAnchors.end() ? static_cast<int32_t>(anchor->second) : matchModel(*base);
		if (index < 0)
			return next;
		auto* root = ref->Get3D();
		if (!root || root->GetFlags().any(RE::NiAVObject::Flag::kHidden) || !std::isfinite(root->world.scale))
			return next;
		const auto& rule = rules[index];
		NativeEmitter e{};
		e.refID = refID;
		e.ruleIndex = static_cast<uint32_t>(index);
		e.ruleId = rule.id;
		// Overhauls can move the original pair as a unit. Validate its live
		// identity and alignment independently of ownership of the cell.
		if (roomID || (preservePlacedLighting && a_interior && cell)) {
			const auto slot = RoomLighting::StairSlot(cell->GetFormID(), refID, base->GetFormID());
			if (slot != RoomLighting::NoFixture && (preservePlacedLighting || IsOfficial(*ref)) && IsOfficial(*base) && IsLoadedBowl(slot, *ref, preservePlacedLighting))
				e.fixtureSlot = slot;
		}
		e.window = rule.timeMode == AreaLightTimeMode::InteriorWindow || rule.group == "window";
		if (auto it = nativeResolvedOverrides.find(refID); it != nativeResolvedOverrides.end()) {
			e.strength = it->second.strength;
			e.offset = it->second.offset;
		}
		if (auto it = previousFade.find(refID); it != previousFade.end())
			e.fade = it->second;
		e.fixture = LLFArea::BuildFixture(rule, *root, refID);
		if (e.fixture.type == AREA_LIGHT_TYPE_QUAD)
			e.fixture.boundingRadius = NativePolicy::QuadBounds(e.fixture.worldHalfU.Length(), e.fixture.worldHalfV.Length(), e.fixture.maxDistance);
		else if (e.fixture.type == AREA_LIGHT_TYPE_TUBE)
			e.fixture.boundingRadius = e.fixture.worldHalfU.Length() + e.fixture.tubeRadius + e.fixture.maxDistance;
		e.fixture.worldCenter += e.offset;
		e.center = e.fixture.worldCenter;
		if (!std::isfinite(e.center.SqrLength()))
			return next;
		if (a_interior) {
			if (!preservePlacedLighting && rule.timeMode == AreaLightTimeMode::InteriorWindow && e.strength > 0.0f)
				e.pane = TagNativePanes(*ref, *root);
			e.room = FindRoom(rooms, GetParentRoomNode(root), e.center);
			// Cells without room markers cannot provide a reliable wall boundary.
			if (!e.room.id) {
				const float cap = e.window ? 384.0f : 256.0f;
				const float reach = std::min(e.fixture.maxDistance, cap);
				e.fixture.boundingRadius -= e.fixture.maxDistance - reach;
				e.fixture.maxDistance = reach;
			}
		}
		nativeEmitters.push_back(std::move(e));
		return next;
	});
	FilterFixtures(*this, bulbs);
	MatchPlacedLights(*this, bulbs);
	// Reject overfull scans as a whole so the engine's reference visitation order cannot
	// decide which walls block light. No extra scene traversal or collision queries.
	nativeScanStats.panels = static_cast<uint32_t>(panels.size());
	if (!panels.empty() && panels.size() <= MaxStaticPanels) {
		for (auto& emitter : nativeEmitters)
			nativeScanStats.panelEmitters += ProjectPanel(emitter, panels);
	}

	areaLightLastScanPos = a_player.GetPosition();
	areaLightLastCell = cell;
	areaLightScanFrame = globals::state->frameCount;
	areaLightCatalogDirty = false;
}

void LightLimitFix::UpdateNativeAreaLights(bool a_interior, float a_scanDistance, float a_globalIntensity)
{
	// RayTracedGI consumes this same list. Publish only contributors, including matching weather and fades.
	trackedAreaLights.clear();
	AreaLightCB cb{};
	cb.LTCAreaLightIntensity = a_globalIntensity;
	if (preservePlacedLighting) {
		// Never stack an area fill on an authored room, even for a cold
		// shadow cache. Only a live fire and bowl pair contributes color.
		uint32_t fires = 0;
		for (auto& e : nativeEmitters) {
			e.shadowed = e.fixtureSlot != RoomLighting::NoFixture && fixtureLights[e.fixtureSlot].inUse;
			e.active = e.shadowed;
			fires += e.shadowed;
		}
		nativePaneDelta = nativeWeatherDelta = {};
		UploadAreaLights(cb, {});
		if (a_interior && areaLightLastCell) {
			if (nativeSummaryCell != areaLightLastCell->GetFormID()) {
				nativeSummaryCell = areaLightLastCell->GetFormID();
				nativeSummaryDeadline = globals::state->timer + 2.0f;
			} else if (nativeSummaryDeadline > 0.0f && globals::state->timer >= nativeSummaryDeadline) {
				nativeSummaryDeadline = 0.0f;
				const auto used = std::ranges::count_if(placedShadows, [](const auto& s) { return s.inUse; });
				logger::info("[LLF] Placed lighting 0x{:08X}: {} shadowed braziers, {} shadowed of {} matched lights, {} skipped window lights, {} cached shadows",
					nativeSummaryCell, fires, used, placedLightRoles.size(), ignoredWindowLights, localShadowStatCached);
			}
		}
		return;
	}
	if (nativeEmitters.empty()) {
		UploadAreaLights(cb, {});
		return;
	}

	const auto* camera = RE::Main::WorldRootCamera();
	RE::NiFrustumPlanes frustum{};
	if (camera)
		Util::ComputeFrustumPlanes(frustum, camera->GetRuntimeData2().viewFrustum, camera->world);
	const float hour = RE::Calendar::GetSingleton() ? RE::Calendar::GetSingleton()->GetHour() : 12.0f;
	const float timer = globals::state->timer;
	const auto& daylight = WeatherContext::GetDaylight();
	const bool useDaylight = a_interior && daylight.valid;
	const float windowScale = SanitizeFloat(settings.NativeWindowIntensity, 0.0f, 3.0f, 1.0f);
	const bool modulatePanes = !nativePanes.empty() && useDaylight && windowScale > 0.0f;
	nativePaneDelta = modulatePanes ? WindowDelta(daylight.r, daylight.g, daylight.b) : float4{};
	nativeWeatherDelta = modulatePanes ? WindowDelta(daylight.transmissionR, daylight.transmissionG, daylight.transmissionB) : float4{};
	const float fireScale = SanitizeFloat(settings.NativeFireIntensity, 0.0f, 3.0f, 1.0f);
	const float candleScale = a_interior ? SanitizeFloat(settings.NativeCandleIntensity, 0.0f, 1.0f, 1.0f) : 1.0f;
	const int budget = std::clamp(settings.NativeEmitterBudget, 1, NativePolicy::MaxLights);
	const auto& rules = areaLightCatalog.nativeRules;
	static std::vector<NativePolicy::Candidate> candidates;
	candidates.clear();
	candidates.reserve(nativeEmitters.size());
	for (uint32_t i = 0; i < nativeEmitters.size(); ++i) {
		auto& e = nativeEmitters[i];
		const float fade = e.fade;
		e.shadowed = e.fixtureSlot != RoomLighting::NoFixture && fixtureLights[e.fixtureSlot].inUse;
		e.active = e.shadowed;
		e.fade = 0.0f;
		if (e.shadowed || e.merged || e.strength <= 0.0f || e.bulbTransmission <= 0.0f)
			continue;
		const auto& light = e.fixture;
		const float distanceSq = e.center.GetSquaredDistance(eyePositionCached);
		if (distanceSq >= a_scanDistance * a_scanDistance || (camera && !Util::IsSphereInFrustum(frustum, e.center, light.boundingRadius)))
			continue;

		const auto& rule = rules[e.ruleIndex];
		const bool daylightWindow = useDaylight && light.timeMode == AreaLightTimeMode::InteriorWindow;
		const float time = daylightWindow ? 1.0f : LLFArea::ComputeAreaLightTimeFactor(light.timeMode, hour, a_interior);
		float scale = e.window ? windowScale : 1.0f;
		if (rule.group == "fire" || rule.group == "candle")
			scale = rule.group == "candle" ? fireScale * candleScale : fireScale;
		const float total = light.intensity * scale * time * e.strength * e.bulbTransmission * NativePolicy::ScanFade(distanceSq, a_scanDistance);
		const float energy = daylightWindow ? total * std::max({ daylight.r, daylight.g, daylight.b }) : total;
		if (!(energy > 1e-4f) || !std::isfinite(energy))
			continue;
		const float halfV = light.type == AREA_LIGHT_TYPE_TUBE ? light.tubeRadius : light.worldHalfV.Length();
		const float area = std::max(1.0f, light.worldHalfU.Length() * halfV);
		const float score = NativePolicy::Score(distanceSq, area, energy, rule.priority, fade > 0.0f);
		candidates.push_back({ i, e.refID, e.room.id, score, total, fade });
	}

	NativePolicy::Admit(candidates, budget);
	const float dt = globals::game::deltaTime ? *globals::game::deltaTime : 0.0f;
	NativePolicy::Advance(candidates, budget, dt > 0.0f && std::isfinite(dt) ? dt : 1.0f / 60.0f);

	std::array<AreaLightData, NativePolicy::MaxLights> upload{};
	uint32_t count = 0;
	uint32_t panelLights = 0;
	for (const auto& c : candidates) {
		if (c.fade <= 0.0f)
			continue;
		auto& e = nativeEmitters[c.index];
		e.active = true;
		e.fade = c.fade;
		auto light = e.fixture;
		float rgb[3]{ light.color.x, light.color.y, light.color.z };
		Util::ColorSpace::SRGBToLinear(rgb);
		if (useDaylight && light.timeMode == AreaLightTimeMode::InteriorWindow) {
			// Daylight is already time-weighted in linear sRGB. Do not apply the fallback time curve twice.
			rgb[0] *= daylight.r;
			rgb[1] *= daylight.g;
			rgb[2] *= daylight.b;
		}
		if (globals::features::linearLighting.IsACEScgActive())
			Util::ColorSpace::SRGBGamutToAP1(rgb);
		light.color = { rgb[0], rgb[1], rgb[2] };
		Util::ApplyPointLightOverride(light.color);
		float flicker = RoomLighting::Flicker(timer, light.flickerPhase, light.flicker);
		const auto& volumes = globals::features::sparseVolumetrics;
		if (light.flicker > 0.f && rules[e.ruleIndex].group == "fire" && volumes.IsFluidCardsActive())
			flicker = volumes.GetCoupledFlickerMultiplier(e.refID, e.center, flicker);
		const float intensity = c.intensity * flicker * c.fade;
		light.intensity = intensity * a_globalIntensity;
		trackedAreaLights.push_back(light);
		if (e.room.id) {
			cb.NativeRoomMask |= 1u << count;
			const auto offset = eyePositionCached - e.room.center;
			for (uint32_t axis = 0; axis < 3; ++axis) {
				const auto& v = e.room.axes[axis];
				cb.NativeRoomProjection[count * 3 + axis] = { v.x, v.y, v.z, v.Dot(offset) };
			}
		} else if (e.panel[0].w > 0.0f) {
			std::copy(e.panel.begin(), e.panel.end(), cb.NativeRoomProjection + count * 3);
			++panelLights;
		}
		const auto center = e.center - eyePositionCached;
		cb.NativeLightBounds[count] = { center.x, center.y, center.z, light.boundingRadius * light.boundingRadius };
		auto& gpu = upload[count++];
		gpu.centerWS = { center.x, center.y, center.z };
		gpu.maxDistance = light.maxDistance;
		gpu.color = light.color * intensity;
		gpu.tubeRadius = light.tubeRadius;
		gpu.halfExtentU = { light.worldHalfU.x, light.worldHalfU.y, light.worldHalfU.z };
		gpu.type = light.type;
		gpu.halfExtentV = { light.worldHalfV.x, light.worldHalfV.y, light.worldHalfV.z };
		gpu.flags = light.flags;
	}
	UploadAreaLights(cb, { upload.data(), count });
	if (!a_interior || !areaLightLastCell)
		return;
	if (count && nativeSummaryCell != areaLightLastCell->GetFormID()) {
		nativeSummaryCell = areaLightLastCell->GetFormID();
		nativeSummaryDeadline = timer + 2.0f;
		nativePaneDraws = nativePaneApplications = 0;
		logger::info("[LLF] Native interior 0x{:08X}: {} active of {} fixtures, {} with room bounds, {} merges, {} near game lights, {} pane shapes, {} cached shadows",
			nativeSummaryCell, count, nativeEmitters.size(), nativeRoomCount, nativeMergedCount, nativeBulbCount, nativePanes.size(), localShadowStatCached);
	} else if (nativeSummaryDeadline > 0.0f && timer >= nativeSummaryDeadline) {
		nativeSummaryDeadline = 0.0f;
		const auto& s = nativeScanStats;
		logger::info("[LLF] Native settled 0x{:08X}: {} active of {} fixtures, {} with room bounds ({}/{} boxes valid), {} merges, {} near game lights, {} pane shapes, {} cached shadows",
			nativeSummaryCell, count, nativeEmitters.size(), nativeRoomCount, s.validBounds, s.roomNodes, nativeMergedCount, nativeBulbCount, nativePanes.size(), localShadowStatCached);
		if (s.panels)
			logger::info("[LLF] Native panels: {} static panels, {} linked fixtures, {} active panel shadows{}", s.panels, s.panelEmitters, panelLights,
				s.panels > MaxStaticPanels ? " (limit exceeded, skipped)" : "");
		if (s.windowRefs) {
			logger::info("[LLF] Native glass: {} windows, {} official, {} eligible sources, {} linked panes, {}/{} draws matched",
				s.windowRefs, s.officialRefs, s.sourceMatches, nativePanes.size(), nativePaneApplications, nativePaneDraws);
		}
	}
}
