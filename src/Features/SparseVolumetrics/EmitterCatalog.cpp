#include "EmitterCatalog.h"

#include "Globals.h"
#include "HearthSource.h"
#include "State.h"
#include "Util.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <unordered_set>

namespace
{
	constexpr uint32_t kStaticScanIntervalFrames = 30u;
	constexpr float kStaticRescanMoveDist = 256.0f;
	constexpr size_t kMaxActorsScanned = 48u;
	constexpr size_t kMaxPendingBursts = 24u;
	constexpr size_t kMaxActiveBursts = 16u;
	constexpr float kActorTeleportDistSq = 600.0f * 600.0f;
	constexpr float kTestBonfireDurationSec = 90.0f;

	constexpr float kMinValidEmitterScale = 0.05f;
	constexpr float kMaxValidEmitterScale = 4.0f;
	constexpr float kMinValidWorldZ = -10000.0f;
	constexpr float kMinValidBoundRadius = 0.01f;
	constexpr int kMaxEnableParentDepth = 8;
	constexpr int kMaxSceneGraphDepth = 24;
	constexpr int kMaxParentChainDepth = 64;

	constexpr std::array<std::string_view, 5> kEditorMarkerNodeKeywords = {
		"editormarker", "editor_marker", "collisionmarker", "furnituremarker", "markerx"
	};

	constexpr std::array<std::string_view, 9> kLinkedFireFormKeywords = {
		"fire", "flame", "ember", "torch", "burn", "hearth", "brazier", "forgefire", "campfire"
	};

	constexpr std::array<std::string_view, 10> kFireTextureKeywords = {
		"fire", "flame", "ember", "spark", "glow", "coal", "burn", "lava", "torch", "candle"
	};

	constexpr std::array<std::string_view, 5> kSmokeMistTextureKeywords = {
		"smoke", "steam", "mist", "cloud", "fog"
	};

	std::string NormalizeLower(std::string_view a_text, bool a_normalizeSlashes = false)
	{
		std::string out;
		out.reserve(a_text.size());
		for (const unsigned char ch : a_text) {
			char c = static_cast<char>(std::tolower(ch));
			if (a_normalizeSlashes && c == '\\')
				c = '/';
			out.push_back(c);
		}
		return out;
	}

	bool ContainsCaseInsensitive(std::string_view a_haystack, std::string_view a_needle)
	{
		if (a_haystack.empty() || a_needle.empty() || a_needle.size() > a_haystack.size())
			return false;
		const size_t limit = a_haystack.size() - a_needle.size();
		for (size_t i = 0; i <= limit; ++i) {
			bool match = true;
			for (size_t j = 0; j < a_needle.size(); ++j) {
				const char hc = static_cast<char>(std::tolower(static_cast<unsigned char>(a_haystack[i + j])));
				const char nc = static_cast<char>(std::tolower(static_cast<unsigned char>(a_needle[j])));
				if (hc != nc) {
					match = false;
					break;
				}
			}
			if (match)
				return true;
		}
		return false;
	}

	template <size_t N>
	bool ContainsAnyCaseInsensitive(std::string_view a_haystack, const std::array<std::string_view, N>& a_needles)
	{
		if (a_haystack.empty())
			return false;
		for (const auto needle : a_needles) {
			if (ContainsCaseInsensitive(a_haystack, needle))
				return true;
		}
		return false;
	}

	bool ContainsAnyCaseInsensitive(std::string_view a_haystack, const std::vector<std::string>& a_needles)
	{
		if (a_haystack.empty() || a_needles.empty())
			return false;
		for (const auto& needle : a_needles) {
			if (ContainsCaseInsensitive(a_haystack, needle))
				return true;
		}
		return false;
	}

	bool StartsWithCaseInsensitive(std::string_view a_text, size_t a_offset, std::string_view a_prefix)
	{
		if (a_offset + a_prefix.size() > a_text.size())
			return false;
		for (size_t i = 0; i < a_prefix.size(); ++i) {
			const char tc = static_cast<char>(std::tolower(static_cast<unsigned char>(a_text[a_offset + i])));
			const char pc = static_cast<char>(std::tolower(static_cast<unsigned char>(a_prefix[i])));
			if (tc != pc)
				return false;
		}
		return true;
	}

	bool EndsWithCaseInsensitive(std::string_view a_text, size_t a_endOffset, std::string_view a_suffix)
	{
		if (a_endOffset < a_suffix.size())
			return false;
		return StartsWithCaseInsensitive(a_text, a_endOffset - a_suffix.size(), a_suffix);
	}

	bool IsFireFlameNodeName(std::string_view a_name)
	{
		if (a_name.empty())
			return false;

		constexpr std::array<std::string_view, 9> kUnambiguousFireKeywords = {
			"flame", "ember", "coal", "fxfire", "blaze", "spark", "torchfire", "glow", "burn"
		};
		if (ContainsAnyCaseInsensitive(a_name, kUnambiguousFireKeywords))
			return true;

		// Match standalone "fire" (e.g. "Fire", "Fire01", "SmelterFire", "ForgeFire") while ignoring
		// structural container meshes like "Firepit", "Fireplace", "Firewood", "Campfire", "Firebowl".
		constexpr std::string_view kFire = "fire";
		if (a_name.size() < kFire.size())
			return false;
		const size_t limit = a_name.size() - kFire.size();
		for (size_t i = 0; i <= limit; ++i) {
			if (!StartsWithCaseInsensitive(a_name, i, kFire))
				continue;
			const size_t after = i + kFire.size();
			const bool isContainerCompound =
				StartsWithCaseInsensitive(a_name, after, "pit") ||
				StartsWithCaseInsensitive(a_name, after, "place") ||
				StartsWithCaseInsensitive(a_name, after, "wood") ||
				StartsWithCaseInsensitive(a_name, after, "bowl") ||
				StartsWithCaseInsensitive(a_name, after, "basin") ||
				EndsWithCaseInsensitive(a_name, i, "camp") ||
				EndsWithCaseInsensitive(a_name, i, "hearth");
			if (!isContainerCompound)
				return true;
		}
		return false;
	}

	bool IsRefEffectivelyDisabled(RE::TESObjectREFR* a_ref, int a_depth = 0)
	{
		if (!a_ref)
			return true;

		const uint32_t formFlags = a_ref->GetFormFlags();
		if (a_ref->IsDisabled() ||
			a_ref->IsDeleted() ||
			a_ref->IsInitiallyDisabled() ||
			a_ref->IsMarkedForDeletion() ||
			a_ref->IsIgnored() ||
			(formFlags & RE::TESObjectREFR::RecordFlags::kInitiallyDisabled) != 0u ||
			(formFlags & RE::TESObjectREFR::RecordFlags::kDeleted) != 0u ||
			(formFlags & RE::TESForm::RecordFlags::kDisabled) != 0u ||
			a_ref->inGameFormFlags.any(
				RE::TESForm::InGameFormFlag::kWantsDelete,
				RE::TESForm::InGameFormFlag::kRefPermanentlyDeleted) ||
			a_ref->GetReferenceRuntimeData().preDestroyed) {
			return true;
		}

		// Respect ExtraEnableStateParent (XESP) chains including opposite-of-parent flags
		if (a_depth < kMaxEnableParentDepth) {
			if (const auto* xEnableParent = a_ref->extraList.GetByType<RE::ExtraEnableStateParent>()) {
				auto parentHandle = xEnableParent->parent;
				if (auto parentRef = parentHandle.get(); parentRef && parentRef.get() != a_ref) {
					const bool parentDisabled = IsRefEffectivelyDisabled(parentRef.get(), a_depth + 1);
					const bool oppositeOfParent = (xEnableParent->flags & 0x01) != 0;
					const bool disabledByParent = oppositeOfParent ? !parentDisabled : parentDisabled;
					if (disabledByParent)
						return true;
				}
			}
		}

		return false;
	}

	bool IsRefInActiveParentCell(
		const RE::TESObjectREFR* a_ref,
		const RE::TES* a_tes,
		const RE::PlayerCharacter* a_player)
	{
		if (!a_ref || !a_tes)
			return false;

		const auto* refCell = a_ref->GetParentCell();
		if (!refCell || refCell->cellDetached)
			return false;

		if (a_tes->interiorCell) {
			return refCell == a_tes->interiorCell && refCell->IsAttached();
		}

		if (refCell->IsInteriorCell())
			return false;

		const auto* activeWS = a_tes->GetRuntimeData2().worldSpace;
		if (!activeWS && a_player) {
			if (const auto* playerCell = a_player->GetParentCell(); playerCell && !playerCell->IsInteriorCell()) {
				activeWS = playerCell->GetRuntimeData().worldSpace;
			}
		}

		const auto* refWS = refCell->GetRuntimeData().worldSpace;
		if (activeWS && refWS != activeWS)
			return false;

		if (refCell->IsAttached()) {
			if (const auto* gridCells = a_tes->gridCells; gridCells && gridCells->cells && gridCells->length > 0u) {
				for (uint32_t x = 0u; x < gridCells->length; ++x) {
					for (uint32_t y = 0u; y < gridCells->length; ++y) {
						if (gridCells->GetCell(x, y) == refCell)
							return true;
					}
				}
			} else {
				return true;
			}
		}

		// Persistent exterior refs can report the worldspace persistent/sky cell as their parentCell;
		// live scene-graph attachment is verified immediately afterwards via root3D->parent.
		if (activeWS && (refCell == activeWS->persistentCell || refCell == activeWS->skyCell)) {
			return true;
		}

		return false;
	}

	bool IsNodeChainAttachedAndVisible(const RE::NiAVObject* a_root)
	{
		if (!a_root || !a_root->parent)
			return false;

		int depth = 0;
		for (const RE::NiAVObject* node = a_root; node != nullptr; node = node->parent) {
			if (node->GetAppCulled())
				return false;
			if (++depth > kMaxParentChainDepth)
				return false;
		}
		return true;
	}

	struct SceneGraphInspectResult
	{
		uint32_t visibleGeometryCount = 0u;
		bool hasAnyFireNode = false;
		bool hasUnculledFireNode = false;
		bool hasUnculledEmissiveGeo = false;
		bool hasAnyNiLight = false;
		bool hasUnculledNiLight = false;
		RE::NiPoint3 fireCenterSum{ 0.0f, 0.0f, 0.0f };
		uint32_t fireCenterCount = 0u;
	};

	void InspectSceneGraph(
		RE::NiAVObject* a_obj,
		bool a_parentCulled,
		bool a_underFireNode,
		const std::vector<std::string>& a_protectedPatterns,
		SceneGraphInspectResult& o_res,
		int a_depth = 0)
	{
		if (!a_obj || a_depth > kMaxSceneGraphDepth)
			return;

		const std::string_view nodeName = a_obj->name.empty() ?
		                                      std::string_view{} :
		                                      std::string_view(a_obj->name.c_str(), a_obj->name.size());
		if (ContainsAnyCaseInsensitive(nodeName, kEditorMarkerNodeKeywords))
			return;

		const bool culled = a_parentCulled || a_obj->GetAppCulled();
		const bool nameIsFire = IsFireFlameNodeName(nodeName);

		if (auto* niLight = netimmerse_cast<RE::NiLight*>(a_obj)) {
			o_res.hasAnyNiLight = true;
			const float fade = niLight->GetLightRuntimeData().fade;
			if (!culled && std::isfinite(fade) && fade > 0.01f)
				o_res.hasUnculledNiLight = true;
			return;
		}

		if (auto* geom = a_obj->AsGeometry()) {
			const float geomScale = geom->world.scale;
			const float boundRadius = geom->worldBound.radius;
			const RE::NiPoint3& boundCenter = geom->worldBound.center;
			const bool validGeom =
				std::isfinite(geomScale) && geomScale >= 0.01f &&
				std::isfinite(boundRadius) && boundRadius > kMinValidBoundRadius &&
				std::isfinite(boundCenter.x) && std::isfinite(boundCenter.y) && std::isfinite(boundCenter.z);

			bool shaderIsFire = false;
			bool shaderIsActiveEmissive = false;
			bool shaderVisible = true;

			if (auto* shaderProp = geom->GetGeometryRuntimeData().shaderProperty.get()) {
				using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
				const auto* rtti = shaderProp->GetRTTI();
				if (rtti == globals::rtti::BSEffectShaderPropertyRTTI.get()) {
					auto* effectProp = static_cast<RE::BSEffectShaderProperty*>(shaderProp);
					auto* mat = effectProp->GetMaterial();
					std::string_view srcTex;
					std::string_view grayTex;
					if (mat) {
						const bool alphaVisible = std::isfinite(mat->baseColor.alpha) && mat->baseColor.alpha > 0.01f;
						const bool scaleVisible = std::isfinite(mat->baseColorScale) && mat->baseColorScale > 0.01f;
						if (!alphaVisible || !scaleVisible)
							shaderVisible = false;
						if (!mat->sourceTexturePath.empty())
							srcTex = std::string_view(mat->sourceTexturePath.c_str(), mat->sourceTexturePath.size());
						if (!mat->greyscaleTexturePath.empty())
							grayTex = std::string_view(mat->greyscaleTexturePath.c_str(), mat->greyscaleTexturePath.size());
					}

					const bool isProtected = ContainsAnyCaseInsensitive(srcTex, a_protectedPatterns) ||
					                         ContainsAnyCaseInsensitive(grayTex, a_protectedPatterns);
					if (!isProtected) {
						shaderIsActiveEmissive = true;
						const bool texMatchesFire = ContainsAnyCaseInsensitive(srcTex, kFireTextureKeywords) ||
						                            ContainsAnyCaseInsensitive(grayTex, kFireTextureKeywords);
						const bool texMatchesSmokeMist = ContainsAnyCaseInsensitive(srcTex, kSmokeMistTextureKeywords) ||
						                                 ContainsAnyCaseInsensitive(grayTex, kSmokeMistTextureKeywords);
						const bool isPaletteFireEffect =
							shaderProp->flags.all(Flag::kSoftEffect, Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha) &&
							!grayTex.empty();
						if (texMatchesFire || isPaletteFireEffect || (geom->AsParticlesGeom() != nullptr && !texMatchesSmokeMist)) {
							shaderIsFire = true;
						}
					}
				} else if (rtti == globals::rtti::BSLightingShaderPropertyRTTI.get()) {
					if (shaderProp->flags.any(Flag::kOwnEmit, Flag::kGlowMap)) {
						const auto* lightingProp = static_cast<const RE::BSLightingShaderProperty*>(shaderProp);
						const float mult = lightingProp->emissiveMult;
						const bool nonZeroColor = !lightingProp->emissiveColor ||
						                          (lightingProp->emissiveColor->red > 0.01f ||
													  lightingProp->emissiveColor->green > 0.01f ||
													  lightingProp->emissiveColor->blue > 0.01f);
						if (std::isfinite(mult) && mult > 0.01f && nonZeroColor) {
							shaderIsActiveEmissive = true;
						}
					}
				}
			}

			const bool geomIsFire = a_underFireNode || nameIsFire || shaderIsFire;
			if (geomIsFire)
				o_res.hasAnyFireNode = true;

			if (!culled && validGeom && shaderVisible) {
				++o_res.visibleGeometryCount;
				if (geomIsFire) {
					o_res.hasUnculledFireNode = true;
					o_res.fireCenterSum = o_res.fireCenterSum + boundCenter;
					++o_res.fireCenterCount;
				}
				if (shaderIsActiveEmissive)
					o_res.hasUnculledEmissiveGeo = true;
			}
			return;
		}

		if (auto* node = a_obj->AsNode()) {
			// Master particles are drawn elsewhere. The local add-on is the
			// only flame evidence left on many otherwise unlit sconces.
			const auto* valueNode = netimmerse_cast<RE::BSValueNode*>(node);
			// CommonLib exposes an empty runtime struct. The uint32 value follows the flags at +4 on both layouts.
			if ((valueNode && REL::RelocateMember<const uint32_t>(&valueNode->GetValueNodeRuntimeData(), 4) == 46u) ||
				StartsWithCaseInsensitive(nodeName, 0, "addonnode46")) {
				o_res.hasAnyFireNode = true;
				const auto& center = node->world.translate;
				if (!culled && std::isfinite(node->world.scale) && node->world.scale >= kMinValidEmitterScale &&
					std::isfinite(center.x) && std::isfinite(center.y) && std::isfinite(center.z)) {
					o_res.hasUnculledFireNode = true;
					o_res.fireCenterSum = o_res.fireCenterSum + center;
					++o_res.fireCenterCount;
				}
			}
			const bool nextUnderFire = a_underFireNode || nameIsFire;
			for (const auto& child : node->GetChildren()) {
				if (child)
					InspectSceneGraph(child.get(), culled, nextUnderFire, a_protectedPatterns, o_res, a_depth + 1);
			}
		}
	}

	bool ContainsAnySubstring(std::string_view a_haystack, const std::vector<std::string>& a_needles)
	{
		if (a_haystack.empty() || a_needles.empty())
			return false;
		for (const auto& needle : a_needles) {
			if (!needle.empty() && a_haystack.find(needle) != std::string_view::npos)
				return true;
		}
		return false;
	}

	float SanitizeFloat(float a_val, float a_min, float a_max, float a_default)
	{
		return std::isfinite(a_val) ? std::clamp(a_val, a_min, a_max) : a_default;
	}

	RE::NiPoint3 ReadNiPoint3(const json& a_obj, const char* a_key, const RE::NiPoint3& a_default)
	{
		if (!a_obj.contains(a_key) || !a_obj[a_key].is_array() || a_obj[a_key].size() < 3)
			return a_default;
		const auto& arr = a_obj[a_key];
		if (!arr[0].is_number() || !arr[1].is_number() || !arr[2].is_number())
			return a_default;
		return {
			SanitizeFloat(arr[0].get<float>(), -2048.0f, 2048.0f, a_default.x),
			SanitizeFloat(arr[1].get<float>(), -2048.0f, 2048.0f, a_default.y),
			SanitizeFloat(arr[2].get<float>(), -2048.0f, 2048.0f, a_default.z)
		};
	}

	RE::NiPoint3 SafeNormalizePoint3(const RE::NiPoint3& a_v, const RE::NiPoint3& a_fallback)
	{
		const float lenSq = a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z;
		if (std::isfinite(lenSq) && lenSq > 1e-6f) {
			const float invLen = 1.0f / std::sqrt(lenSq);
			return { a_v.x * invLen, a_v.y * invLen, a_v.z * invLen };
		}
		return a_fallback;
	}

	float3 SafeNormalizeFloat3(const float3& a_v, const float3& a_fallback)
	{
		const float lenSq = a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z;
		if (std::isfinite(lenSq) && lenSq > 1e-6f) {
			const float invLen = 1.0f / std::sqrt(lenSq);
			return { a_v.x * invLen, a_v.y * invLen, a_v.z * invLen };
		}
		return a_fallback;
	}

	void ReadStringList(const json& a_obj, const char* a_key, std::vector<std::string>& a_out, bool a_normalizeSlashes)
	{
		if (!a_obj.contains(a_key) || !a_obj[a_key].is_array())
			return;
		for (const auto& entry : a_obj[a_key]) {
			if (!entry.is_string())
				continue;
			std::string norm = NormalizeLower(entry.get<std::string>(), a_normalizeSlashes);
			if (!norm.empty())
				a_out.push_back(std::move(norm));
		}
	}

	enum class SpellElement : uint8_t
	{
		None = 0u,
		Fire = 1u,
		Frost = 2u,
		Force = 3u
	};

	SpellElement ClassifySpellElement(RE::MagicItem* a_spell)
	{
		if (!a_spell)
			return SpellElement::None;

		bool hasForce = false;
		for (const auto* effect : a_spell->effects) {
			const auto* base = effect ? effect->baseEffect : nullptr;
			if (!base)
				continue;
			const auto& data = base->data;
			if (data.resistVariable == RE::ActorValue::kResistFire)
				return SpellElement::Fire;
			if (data.resistVariable == RE::ActorValue::kResistFrost)
				return SpellElement::Frost;
			if (data.archetype == RE::EffectArchetypes::ArchetypeID::kStagger ||
				data.archetype == RE::EffectArchetypes::ArchetypeID::kConcussion) {
				hasForce = true;
			}
		}

		// Secondary fallback by EditorID for non-hostile flame/frost/breath spells
		if (const char* edid = a_spell->GetFormEditorID(); edid && edid[0] != '\0') {
			const std::string lower = NormalizeLower(edid);
			if (lower.find("fire") != std::string::npos || lower.find("flame") != std::string::npos || lower.find("yol") != std::string::npos)
				return SpellElement::Fire;
			if (lower.find("frost") != std::string::npos || lower.find("ice") != std::string::npos || lower.find("blizzard") != std::string::npos)
				return SpellElement::Frost;
		}

		return hasForce ? SpellElement::Force : SpellElement::None;
	}

	float ExpAlpha(float a_dt, float a_tau)
	{
		if (a_dt <= 0.0f || a_tau <= 1e-5f)
			return 0.0f;
		return 1.0f - std::exp(-a_dt / a_tau);
	}
}

void VolumetricEmitterCatalog::PopulateDefaultSuppressionPatterns()
{
	smokeMistTexturePatterns = {
		"fxsmoke", "smokeloop", "smoketile", "smokewisps", "smoke01", "smoke02",
		"fxsteam", "steamjet", "steambillow", "waterfallmist", "fxmist", "mistbillow"
	};
	fireTexturePatterns = {
		"fxfire", "fireloop", "fireball", "flame01", "flame02", "flameloop", "campfireflame"
	};
	protectedTexturePatterns = {
		"ward", "quest", "marker", "hud", "menu", "ui_", "cloak", "absorb",
		"enchant", "rune", "portal", "elderscroll", "blood", "water", "ripple",
		"rain", "snow", "dust", "ash", "summon", "telekinesis", "detect",
		"barrier", "aura", "shock", "lightning", "spark"
	};
}

void VolumetricEmitterCatalog::LoadCatalog()
{
	rules.clear();
	PopulateDefaultSuppressionPatterns();

	const std::array<std::filesystem::path, 2> searchDirs = {
		std::filesystem::path("Data\\SKSE\\Plugins\\CommunityShaders\\VolumetricEmitters"),
		std::filesystem::path("Data\\VolumetricEmitters")
	};

	std::unordered_set<std::string> seenIds;
	bool loadedCustomSuppression = false;

	for (const auto& dir : searchDirs) {
		std::error_code ec;
		if (!std::filesystem::exists(dir, ec) || !std::filesystem::is_directory(dir, ec))
			continue;

		std::vector<std::filesystem::path> jsonFiles;
		for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
			if (entry.is_regular_file(ec) && NormalizeLower(entry.path().extension().string()) == ".json")
				jsonFiles.push_back(entry.path());
		}
		std::sort(jsonFiles.begin(), jsonFiles.end());

		for (const auto& path : jsonFiles) {
			try {
				std::ifstream file(path);
				if (!file.is_open()) {
					logger::warn("[SparseVolumetrics] Could not open emitter catalog: {}", path.string());
					continue;
				}
				json doc = json::parse(file);
				const json* emitters = nullptr;
				if (doc.is_object() && doc.contains("emitters") && doc["emitters"].is_array()) {
					emitters = &doc["emitters"];
				} else if (doc.is_array()) {
					emitters = &doc;
				}

				if (emitters) {
					for (const auto& item : *emitters) {
						if (!item.is_object())
							continue;

						EmitterRule rule{};
						if (item.contains("id") && item["id"].is_string())
							rule.id = NormalizeLower(item["id"].get<std::string>());
						if (!rule.id.empty() && seenIds.contains(rule.id))
							continue;

						ReadStringList(item, "match_editor_ids", rule.matchEditorIds, false);
						ReadStringList(item, "match_models", rule.matchModels, true);
						ReadStringList(item, "exclude_editor_ids", rule.excludeEditorIds, false);
						ReadStringList(item, "exclude_models", rule.excludeModels, true);
						if (rule.matchEditorIds.empty() && rule.matchModels.empty())
							continue;

						// These stock fixtures share the sconce master but lack "sconce" in their model paths.
						if (rule.id == "standing_torch_sconce") {
							rule.matchModels.emplace_back("torchpermanent");
							rule.matchModels.emplace_back("removabletorch");
						}

						if (item.contains("kind") && item["kind"].is_string()) {
							const std::string kind = NormalizeLower(item["kind"].get<std::string>());
							if (kind == "smoke_only")
								rule.kind = EmitterKind::SmokeOnly;
							else if (kind == "steam_jet" || kind == "steam")
								rule.kind = EmitterKind::SteamJet;
							else if (kind == "waterfall_mist" || kind == "mist")
								rule.kind = EmitterKind::WaterfallMist;
							else if (kind == "fire_spell")
								rule.kind = EmitterKind::FireSpell;
							else if (kind == "frost_spell")
								rule.kind = EmitterKind::FrostSpell;
							else
								rule.kind = EmitterKind::FireSmoke;
						}

						rule.localOffset = ReadNiPoint3(item, "local_offset", { 0.0f, 0.0f, 24.0f });
						rule.jetDirection = SafeNormalizePoint3(ReadNiPoint3(item, "jet_direction", { 0.0f, 0.0f, 1.0f }), { 0.0f, 0.0f, 1.0f });
						rule.radius = SanitizeFloat(item.value("radius", 36.0f), 6.0f, 240.0f, 36.0f);
						rule.height = SanitizeFloat(item.value("height", 40.0f), 6.0f, 240.0f, 40.0f);
						rule.velocity = SanitizeFloat(item.value("velocity", 125.0f), 0.0f, 600.0f, 125.0f);
						rule.fuelRate = SanitizeFloat(item.value("fuel_rate", 2.0f), 0.0f, 10.0f, 2.0f);
						rule.temperature = SanitizeFloat(item.value("temperature", 2.2f), 0.0f, 6.0f, 2.2f);
						rule.smokeRate = SanitizeFloat(item.value("smoke_rate", 1.0f), 0.0f, 6.0f, 1.0f);
						rule.mediumTint = SanitizeFloat(item.value("medium_tint", 0.0f), -1.0f, 1.0f, 0.0f);
						rule.turbulence = SanitizeFloat(item.value("turbulence", 0.8f), 0.0f, 3.0f, 0.8f);
						rule.maxDistance = SanitizeFloat(item.value("max_distance", 2400.0f), 256.0f, 6144.0f, 2400.0f);
						rule.plumeHeightBricks = std::clamp(item.value("plume_height_bricks", 2u), 1u, 4u);

						if (!rule.id.empty())
							seenIds.insert(rule.id);
						rules.push_back(std::move(rule));
					}
				}

				if (doc.is_object() && doc.contains("sprite_suppression") && doc["sprite_suppression"].is_object()) {
					const auto& sup = doc["sprite_suppression"];
					if (!loadedCustomSuppression) {
						smokeMistTexturePatterns.clear();
						fireTexturePatterns.clear();
						loadedCustomSuppression = true;
					}
					ReadStringList(sup, "smoke_mist_textures", smokeMistTexturePatterns, true);
					ReadStringList(sup, "fire_textures", fireTexturePatterns, true);
					ReadStringList(sup, "protected_textures", protectedTexturePatterns, true);
				}

				logger::info("[SparseVolumetrics] Loaded emitter catalog: {}", path.string());
			} catch (const std::exception& e) {
				logger::warn("[SparseVolumetrics] Failed to parse emitter catalog {}: {}", path.string(), e.what());
			}
		}
	}

	if (smokeMistTexturePatterns.empty() && fireTexturePatterns.empty())
		PopulateDefaultSuppressionPatterns();

	// Guarantee built-in safety fallback if no JSON files exist on disk yet
	if (rules.empty()) {
		EmitterRule campfire{};
		campfire.id = "builtin_campfire";
		campfire.kind = EmitterKind::FireSmoke;
		campfire.matchEditorIds = { "campfire", "firepit", "hearthfire", "brazier", "fxfirewith" };
		campfire.matchModels = { "campfire01", "firepit", "brazier", "fxfirewith" };
		campfire.excludeEditorIds = { "off", "unlit", "burnt", "ash", "empty" };
		campfire.excludeModels = { "off", "unlit", "burnt", "ash", "empty" };
		campfire.plumeHeightBricks = 3u;
		rules.push_back(std::move(campfire));
	}

	{
		std::unique_lock lock(suppressionMutex);
		textureClassCache.clear();
	}
	baseFormRuleCache.clear();
	InvalidateTrackedReferences();
	catalogDirty = true;

	logger::info("[SparseVolumetrics] Emitter catalog ready ({} rules)", rules.size());
}

void VolumetricEmitterCatalog::ReloadCatalog()
{
	LoadCatalog();
}

void VolumetricEmitterCatalog::RegisterEventSinks()
{
	if (sinkRegistered)
		return;

	if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
		spellCastSink.owner = this;
		holder->AddEventSink(&spellCastSink);
		sinkRegistered = true;
		logger::info("[SparseVolumetrics] Registered TESSpellCastEvent sink for live spell & shout volumetrics");
	}
}

void VolumetricEmitterCatalog::InvalidateTrackedReferences()
{
	trackedStaticEmitters.clear();
	activeEmitters.clear();
	lastScanCell = nullptr;
	lastScanWorldSpace = nullptr;
	lastScanFrame = UINT32_MAX;
	lastRejectedStaticCount = 0u;
	lastEvictedStaticCount = 0u;
	std::unique_lock lock(suppressionMutex);
	suppressionZones.clear();
}

void VolumetricEmitterCatalog::GameReset()
{
	baseFormRuleCache.clear();
	InvalidateTrackedReferences();
	actorPrevPositions.clear();
	actorSmoothedVel.clear();
	activeColliders.clear();
	activeBursts.clear();
	catalogDirty = true;
	lastDynamicCount = 0u;
	lastFrameSuppressedCount = 0u;
	suppressedThisFrame.store(0u, std::memory_order_relaxed);

	{
		std::scoped_lock lock(pendingBurstMutex);
		pendingBursts.clear();
	}
	{
		std::scoped_lock lock(bonfireMutex);
		testBonfireActive = false;
		testBonfireRemaining = 0.0f;
	}
	{
		std::unique_lock lock(suppressionMutex);
		textureClassCache.clear();
	}
}

void VolumetricEmitterCatalog::InjectTestBonfire()
{
	RE::NiPoint3 pos = Util::GetEyePosition();
	float3 forward{ 0.0f, 1.0f, 0.0f };

	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		const RE::NiPoint3 playerPos = player->GetPosition();
		const float yaw = player->GetAngleZ();
		forward = SafeNormalizeFloat3({ std::sin(yaw), std::cos(yaw), 0.0f }, { 0.0f, 1.0f, 0.0f });
		pos = { playerPos.x + forward.x * 210.0f, playerPos.y + forward.y * 210.0f, playerPos.z + 18.0f };
	} else {
		pos = { pos.x + forward.x * 210.0f, pos.y + forward.y * 210.0f, pos.z - 64.0f };
	}

	std::scoped_lock lock(bonfireMutex);
	testBonfirePos = { pos.x, pos.y, pos.z };
	testBonfireRemaining = kTestBonfireDurationSec;
	testBonfireActive = true;
	logger::info("[SparseVolumetrics] Injected test bonfire at ({:.1f}, {:.1f}, {:.1f})", pos.x, pos.y, pos.z);
}

void VolumetricEmitterCatalog::ClearTestBonfire()
{
	std::scoped_lock lock(bonfireMutex);
	testBonfireActive = false;
	testBonfireRemaining = 0.0f;
}

void VolumetricEmitterCatalog::SetSpellBurstsActive(bool a_active)
{
	if (a_active == acceptBursts.load(std::memory_order_relaxed))
		return;
	std::scoped_lock lock(pendingBurstMutex);
	acceptBursts.store(a_active, std::memory_order_relaxed);
	pendingBursts.clear();
	activeBursts.clear();
}

void VolumetricEmitterCatalog::QueueSpellBurst(const TransientBurst& a_burst)
{
	std::scoped_lock lock(pendingBurstMutex);
	if (!acceptBursts.load(std::memory_order_relaxed))
		return;
	if (pendingBursts.size() >= kMaxPendingBursts)
		pendingBursts.erase(pendingBursts.begin());
	pendingBursts.push_back(a_burst);
}

RE::BSEventNotifyControl VolumetricEmitterCatalog::SpellCastSink::ProcessEvent(
	const RE::TESSpellCastEvent* a_event,
	RE::BSTEventSource<RE::TESSpellCastEvent>*)
{
	if (!owner || !owner->acceptBursts.load(std::memory_order_relaxed) || !a_event || !a_event->object)
		return RE::BSEventNotifyControl::kContinue;

	auto* spell = RE::TESForm::LookupByID<RE::SpellItem>(a_event->spell);
	if (!spell)
		return RE::BSEventNotifyControl::kContinue;

	const SpellElement elem = ClassifySpellElement(spell);
	if (elem == SpellElement::None)
		return RE::BSEventNotifyControl::kContinue;

	auto* ref = a_event->object.get();
	if (!ref || !ref->Is3DLoaded())
		return RE::BSEventNotifyControl::kContinue;

	const RE::NiPoint3 pos = ref->GetPosition();
	const float yaw = ref->GetAngleZ();
	const float pitch = ref->GetAngleX();
	const float cosPitch = std::cos(pitch);
	const float3 dir = SafeNormalizeFloat3({ std::sin(yaw) * cosPitch, std::cos(yaw) * cosPitch, -std::sin(pitch) }, { 0.0f, 1.0f, 0.0f });
	const bool isVoice = spell->GetSpellType() == RE::MagicSystem::SpellType::kVoicePower;

	TransientBurst burst{};
	burst.worldPos = { pos.x + dir.x * 56.0f, pos.y + dir.y * 56.0f, pos.z + 96.0f + dir.z * 32.0f };
	if (elem == SpellElement::Fire) {
		burst.kind = EmitterKind::FireSpell;
		burst.velocity = { dir.x * (isVoice ? 360.0f : 220.0f), dir.y * (isVoice ? 360.0f : 220.0f), dir.z * (isVoice ? 360.0f : 220.0f) + 75.0f };
		burst.radius = isVoice ? 56.0f : 34.0f;
		burst.height = isVoice ? 70.0f : 38.0f;
		burst.fuelRate = isVoice ? 4.2f : 2.8f;
		burst.temperature = isVoice ? 3.5f : 2.9f;
		burst.smokeRate = isVoice ? 1.8f : 1.1f;
		burst.mediumTint = 0.0f;
		burst.lifetime = isVoice ? 1.6f : 0.75f;
	} else if (elem == SpellElement::Frost) {
		burst.kind = EmitterKind::FrostSpell;
		burst.velocity = { dir.x * (isVoice ? 320.0f : 200.0f), dir.y * (isVoice ? 320.0f : 200.0f), dir.z * (isVoice ? 320.0f : 200.0f) - 18.0f };
		burst.radius = isVoice ? 58.0f : 34.0f;
		burst.height = isVoice ? 64.0f : 36.0f;
		burst.fuelRate = 0.0f;
		burst.temperature = 0.08f;
		burst.smokeRate = isVoice ? 2.0f : 1.3f;
		burst.mediumTint = -1.0f;
		burst.lifetime = isVoice ? 1.8f : 0.85f;
	} else {
		// Unrelenting Force / shockwave shout: fast swirling mist/dust blast with zero fire
		burst.kind = EmitterKind::SteamJet;
		burst.velocity = { dir.x * 460.0f, dir.y * 460.0f, dir.z * 460.0f };
		burst.radius = 64.0f;
		burst.height = 64.0f;
		burst.fuelRate = 0.0f;
		burst.temperature = 0.1f;
		burst.smokeRate = 0.65f;
		burst.mediumTint = 0.85f;
		burst.lifetime = 0.65f;
	}

	owner->QueueSpellBurst(burst);
	return RE::BSEventNotifyControl::kContinue;
}

int32_t VolumetricEmitterCatalog::MatchBaseForm(RE::TESBoundObject* a_base)
{
	if (!a_base)
		return -1;

	const RE::FormID formId = a_base->GetFormID();
	if (const auto it = baseFormRuleCache.find(formId); it != baseFormRuleCache.end())
		return it->second;

	int32_t matchedIndex = -1;
	const auto formType = a_base->GetFormType();
	if (formType == RE::FormType::Static || formType == RE::FormType::MovableStatic ||
		formType == RE::FormType::Activator || formType == RE::FormType::Furniture ||
		formType == RE::FormType::Light || formType == RE::FormType::Misc) {
		const char* rawEdid = a_base->GetFormEditorID();
		const std::string edid = (rawEdid && rawEdid[0] != '\0') ? NormalizeLower(rawEdid, false) : std::string{};

		std::string modelPath;
		if (auto* model = a_base->As<RE::TESModel>(); model && model->GetModel() && model->GetModel()[0] != '\0')
			modelPath = NormalizeLower(model->GetModel(), true);

		if (!edid.empty() || !modelPath.empty()) {
			for (size_t i = 0; i < rules.size(); ++i) {
				const auto& rule = rules[i];
				if (ContainsAnySubstring(edid, rule.excludeEditorIds) || ContainsAnySubstring(modelPath, rule.excludeModels))
					continue;
				if (ContainsAnySubstring(edid, rule.matchEditorIds) || ContainsAnySubstring(modelPath, rule.matchModels)) {
					matchedIndex = static_cast<int32_t>(i);
					break;
				}
			}
		}
	}

	if (baseFormRuleCache.size() > 32768u)
		baseFormRuleCache.clear();
	baseFormRuleCache.emplace(formId, matchedIndex);
	return matchedIndex;
}

bool VolumetricEmitterCatalog::IsLinkedFireOrLightBase(RE::TESBoundObject* a_base)
{
	if (!a_base)
		return false;

	const auto formType = a_base->GetFormType();
	if (formType == RE::FormType::Light)
		return true;
	if (formType == RE::FormType::Furniture)
		return false;

	const int32_t matchedRule = MatchBaseForm(a_base);
	if (matchedRule >= 0 && static_cast<size_t>(matchedRule) < rules.size() &&
		rules[static_cast<size_t>(matchedRule)].kind == EmitterKind::FireSmoke) {
		return true;
	}

	if (const char* edid = a_base->GetFormEditorID(); edid && edid[0] != '\0') {
		if (ContainsAnyCaseInsensitive(edid, kLinkedFireFormKeywords))
			return true;
	}
	if (auto* model = a_base->As<RE::TESModel>(); model && model->GetModel() && model->GetModel()[0] != '\0') {
		if (ContainsAnyCaseInsensitive(model->GetModel(), kLinkedFireFormKeywords))
			return true;
	}
	return false;
}

bool VolumetricEmitterCatalog::EvaluateStaticEmitterRef(
	RE::TESObjectREFR* a_ref,
	const RE::TES* a_tes,
	const RE::PlayerCharacter* a_player,
	uint32_t a_ruleIndex,
	TrackedStaticEmitter& o_tracked)
{
	if (!a_ref || a_ruleIndex >= rules.size())
		return false;

	// 1. Disabled / deleted / ignored / preDestroyed / ExtraEnableStateParent chain check
	if (IsRefEffectivelyDisabled(a_ref))
		return false;

	auto* base = a_ref->GetBaseObject();
	if (!base)
		return false;

	const auto formType = base->GetFormType();
	const auto& rule = rules[a_ruleIndex];

	// 2. Active parent cell & worldspace check (prevents stale/detached/cross-worldspace refs)
	if (!IsRefInActiveParentCell(a_ref, a_tes, a_player))
		return false;

	// 3. Turned-off Light reference check
	if (formType == RE::FormType::Light) {
		if ((a_ref->GetFormFlags() & RE::TESObjectREFR::RecordFlags::kTurnOffFire) != 0u)
			return false;
		if (const auto* xLight = a_ref->extraList.GetByType<RE::ExtraLight>(); xLight && xLight->lightData) {
			if (auto* niLight = xLight->lightData->light.get()) {
				const float fade = niLight->GetLightRuntimeData().fade;
				if (niLight->GetAppCulled() || !std::isfinite(fade) || fade <= 0.01f)
					return false;
			}
		}
	}

	// 4. Live 3D scene graph check: must be loaded, attached to scene root, and unculled along entire parent chain
	auto* root3D = a_ref->Get3D();
	if (!root3D || !IsNodeChainAttachedAndVisible(root3D))
		return false;

	// 5. Reject town-overhaul shrunk (e.g. 0.001) or sunk-underground (Z < -10000) vanilla refs
	const float refScale = a_ref->GetScale();
	const float worldScale = root3D->world.scale;
	if (!std::isfinite(refScale) || !std::isfinite(worldScale) ||
		refScale < kMinValidEmitterScale || worldScale < kMinValidEmitterScale) {
		return false;
	}

	const RE::NiPoint3& worldTranslate = root3D->world.translate;
	const RE::NiPoint3& boundCenter = root3D->worldBound.center;
	const float boundRadius = root3D->worldBound.radius;
	if (!std::isfinite(worldTranslate.x) || !std::isfinite(worldTranslate.y) || !std::isfinite(worldTranslate.z) ||
		!std::isfinite(boundCenter.x) || !std::isfinite(boundCenter.y) || !std::isfinite(boundCenter.z) ||
		!std::isfinite(boundRadius) || boundRadius <= kMinValidBoundRadius) {
		return false;
	}

	if (worldTranslate.z < kMinValidWorldZ || boundCenter.z < kMinValidWorldZ || a_ref->GetPositionZ() < kMinValidWorldZ)
		return false;

	// 6. Inspect live 3D subtree: reject invisible markers, empty/swapped NIFs, culled fire children, and cold props
	SceneGraphInspectResult inspect{};
	InspectSceneGraph(root3D, false, false, protectedTexturePatterns, inspect);
	if (inspect.visibleGeometryCount == 0u)
		return false;

	if (rule.kind == EmitterKind::FireSmoke) {
		// If the NIF contains explicit fire/flame/embers nodes and every one of them is culled or faded off, skip
		if (inspect.hasAnyFireNode && !inspect.hasUnculledFireNode)
			return false;

		// If the NIF embeds lights and all of them are culled/off without an unculled fire node, skip
		if (inspect.hasAnyNiLight && !inspect.hasUnculledNiLight && !inspect.hasUnculledFireNode)
			return false;

		// Extinguished/replaced smelters, forges, hearths, braziers, campfires, or cold stone meshes without
		// any live unculled fire/ember node, emissive coal/effect geometry, or active light must not emit flames.
		if (!inspect.hasUnculledFireNode && !inspect.hasUnculledEmissiveGeo && !inspect.hasUnculledNiLight)
			return false;

		// Check ExtraLinkedRef fire/light children so disabled linked flames extinguish their parent fixture
		if (const auto* xLinked = a_ref->extraList.GetByType<RE::ExtraLinkedRef>()) {
			bool hasFireOrLightLink = false;
			bool hasEnabledFireOrLightLink = false;
			for (const auto& entry : xLinked->linkedRefs) {
				auto* linked = entry.refr;
				if (!linked || linked == a_ref)
					continue;
				auto* linkedBase = linked->GetBaseObject();
				if (!IsLinkedFireOrLightBase(linkedBase))
					continue;

				hasFireOrLightLink = true;
				if (IsRefEffectivelyDisabled(linked))
					continue;

				if (linkedBase->GetFormType() == RE::FormType::Light) {
					if ((linked->GetFormFlags() & RE::TESObjectREFR::RecordFlags::kTurnOffFire) != 0u)
						continue;
					if (const auto* xLight = linked->extraList.GetByType<RE::ExtraLight>(); xLight && xLight->lightData) {
						if (auto* niLight = xLight->lightData->light.get()) {
							const float fade = niLight->GetLightRuntimeData().fade;
							if (niLight->GetAppCulled() || !std::isfinite(fade) || fade <= 0.01f)
								continue;
						}
					}
				}

				if (auto* linkedRoot = linked->Get3D()) {
					if (!IsNodeChainAttachedAndVisible(linkedRoot))
						continue;
				} else if (linkedBase->GetFormType() != RE::FormType::Light) {
					continue;
				}

				hasEnabledFireOrLightLink = true;
				break;
			}
			if (hasFireOrLightLink && !hasEnabledFireOrLightLink)
				return false;
		}
	}

	// 7. Compute live world position and jet direction from root3D transform (never stale ref->GetPosition())
	const float clampedScale = std::clamp(worldScale, kMinValidEmitterScale, kMaxValidEmitterScale);
	RE::NiPoint3 pos = worldTranslate + (root3D->world.rotate * rule.localOffset) * clampedScale;

	// Handle meshes whose geometry worldBound.center is offset far from root3D->world.translate (e.g. world-baked NIFs)
	const float maxAnchorDrift = std::max(boundRadius * 2.5f, 256.0f);
	if (worldTranslate.GetSquaredDistance(boundCenter) > maxAnchorDrift * maxAnchorDrift) {
		if (inspect.fireCenterCount > 0u) {
			const float invCount = 1.0f / static_cast<float>(inspect.fireCenterCount);
			pos = {
				inspect.fireCenterSum.x * invCount,
				inspect.fireCenterSum.y * invCount,
				inspect.fireCenterSum.z * invCount
			};
		} else {
			pos = boundCenter;
		}
	}

	if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || pos.z < kMinValidWorldZ)
		return false;

	const RE::NiPoint3 jetDir = SafeNormalizePoint3(root3D->world.rotate * rule.jetDirection, { 0.0f, 0.0f, 1.0f });

	o_tracked.refID = a_ref->GetFormID();
	o_tracked.refHandle = a_ref->GetHandle();
	o_tracked.baseFormID = base->GetFormID();
	o_tracked.ruleIndex = a_ruleIndex;
	o_tracked.worldPos = { pos.x, pos.y, pos.z };
	o_tracked.worldJetDir = { jetDir.x, jetDir.y, jetDir.z };
	o_tracked.scale = clampedScale;
	o_tracked.flickerPhase = static_cast<float>(o_tracked.refID & 0xFFFFu) * 0.0173f;
	return true;
}

void VolumetricEmitterCatalog::RefreshTrackedStaticEmitters(RE::TES* a_tes, RE::PlayerCharacter* a_player)
{
	uint32_t evicted = 0u;
	if (!a_tes || !a_player || rules.empty()) {
		evicted = static_cast<uint32_t>(trackedStaticEmitters.size());
		trackedStaticEmitters.clear();
		lastEvictedStaticCount = evicted;
		return;
	}

	size_t writeIdx = 0u;
	for (size_t i = 0u; i < trackedStaticEmitters.size(); ++i) {
		auto& tracked = trackedStaticEmitters[i];
		auto refPtr = tracked.refHandle.get();
		RE::TESObjectREFR* ref = refPtr.get();
		if (!ref && !tracked.refHandle && tracked.refID != 0u)
			ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(tracked.refID);
		if (!ref) {
			++evicted;
			continue;
		}

		auto* base = ref->GetBaseObject();
		if (!base) {
			++evicted;
			continue;
		}

		uint32_t ruleIdx = tracked.ruleIndex;
		if (base->GetFormID() != tracked.baseFormID) {
			const int32_t rematched = MatchBaseForm(base);
			if (rematched < 0 || static_cast<size_t>(rematched) >= rules.size()) {
				++evicted;
				continue;
			}
			ruleIdx = static_cast<uint32_t>(rematched);
		}

		TrackedStaticEmitter updated{};
		if (!EvaluateStaticEmitterRef(ref, a_tes, a_player, ruleIdx, updated)) {
			++evicted;
			continue;
		}

		trackedStaticEmitters[writeIdx++] = updated;
	}

	trackedStaticEmitters.resize(writeIdx);
	lastEvictedStaticCount = evicted;
}

void VolumetricEmitterCatalog::ScanNearbyStaticReferences(
	RE::TES* a_tes,
	RE::PlayerCharacter* a_player,
	float a_maxRange,
	uint32_t a_frameCount)
{
	trackedStaticEmitters.clear();
	lastRejectedStaticCount = 0u;
	lastEvictedStaticCount = 0u;
	if (!a_tes || !a_player || rules.empty())
		return;

	std::unordered_set<RE::FormID> seenRefIDs;
	uint32_t rejected = 0u;

	a_tes->ForEachReferenceInRange(a_player, a_maxRange, [&](RE::TESObjectREFR* a_ref) {
		if (!a_ref)
			return RE::BSContainer::ForEachResult::kContinue;

		const RE::FormID refID = a_ref->GetFormID();
		if (refID != 0u && !seenRefIDs.insert(refID).second)
			return RE::BSContainer::ForEachResult::kContinue;

		auto* base = a_ref->GetBaseObject();
		if (!base)
			return RE::BSContainer::ForEachResult::kContinue;

		const int32_t ruleIdx = MatchBaseForm(base);
		if (ruleIdx < 0 || static_cast<size_t>(ruleIdx) >= rules.size())
			return RE::BSContainer::ForEachResult::kContinue;

		TrackedStaticEmitter tracked{};
		if (!EvaluateStaticEmitterRef(a_ref, a_tes, a_player, static_cast<uint32_t>(ruleIdx), tracked)) {
			++rejected;
			return RE::BSContainer::ForEachResult::kContinue;
		}

		trackedStaticEmitters.push_back(tracked);
		return RE::BSContainer::ForEachResult::kContinue;
	});

	lastRejectedStaticCount = rejected;
	lastScanPos = a_player->GetPosition();
	lastScanCell = a_tes->interiorCell ? a_tes->interiorCell : a_player->GetParentCell();
	lastScanWorldSpace = a_tes->interiorCell ? nullptr : a_tes->GetRuntimeData2().worldSpace;
	lastScanFrame = a_frameCount;
	catalogDirty = false;
}

void VolumetricEmitterCatalog::DrainPendingBursts(float a_dt)
{
	{
		std::scoped_lock lock(pendingBurstMutex);
		for (const auto& b : pendingBursts) {
			if (activeBursts.size() >= kMaxActiveBursts)
				activeBursts.erase(activeBursts.begin());
			activeBursts.push_back(b);
			activeBursts.back().serial = ++nextBurst;
		}
		pendingBursts.clear();
	}

	for (auto it = activeBursts.begin(); it != activeBursts.end();) {
		it->age += a_dt;
		if (it->age >= it->lifetime) {
			it = activeBursts.erase(it);
		} else {
			// Advance moving jet burst slightly forward while decaying
			it->worldPos.x += it->velocity.x * a_dt * 0.35f;
			it->worldPos.y += it->velocity.y * a_dt * 0.35f;
			it->worldPos.z += it->velocity.z * a_dt * 0.35f;
			++it;
		}
	}
}

const char* VolumetricEmitterCatalog::EquippedTorchHand(const RE::Actor& a_actor)
{
	for (bool left : { true, false }) {
		const auto* equipped = a_actor.GetEquippedObject(left);
		const auto* light = equipped ? equipped->As<RE::TESObjectLIGH>() : nullptr;
		if (!light || !light->CanBeCarried())
			continue;
		const auto* model = light->GetModel();
		if (model && HearthSource::IsTorchModelPath(model, true))
			return left ? "NPC L Hand [LHnd]" : "NPC R Hand [RHnd]";
	}
	return nullptr;
}

void VolumetricEmitterCatalog::GatherDynamicActorAndSpellEmitters(
	RE::TES* a_tes,
	RE::PlayerCharacter* a_player,
	const RE::NiPoint3& a_playerPos,
	float a_dt,
	float a_maxRange,
	bool a_scanDynamicSpells, bool a_cardsOnly)
{
	const float invDt = a_dt > 1e-4f ? (1.0f / a_dt) : 0.0f;
	const float velAlpha = ExpAlpha(a_dt, 0.12f);
	const float maxRangeSq = a_maxRange * a_maxRange;

	std::unordered_map<RE::FormID, float3> nextActorPos;
	std::unordered_map<RE::FormID, float3> nextActorVel;

	auto processActor = [&](RE::Actor* a_actor, bool a_isPlayer) {
		if (!a_actor || a_actor->IsDead() || IsRefEffectivelyDisabled(a_actor))
			return;

		auto* camera = a_isPlayer ? RE::PlayerCamera::GetSingleton() : nullptr;
		const bool firstPerson = camera && camera->IsInFirstPerson();
		auto* handRoot = firstPerson ? a_actor->Get3D(true) : nullptr;
		auto* actorRoot = a_actor->Get3D(false);
		if (!handRoot && (!actorRoot || (!firstPerson && actorRoot->GetAppCulled())))
			return;

		const RE::NiPoint3 p = a_actor->GetPosition();
		const float dx = p.x - a_playerPos.x;
		const float dy = p.y - a_playerPos.y;
		const float dz = p.z - a_playerPos.z;
		if (!a_isPlayer && (dx * dx + dy * dy + dz * dz) > maxRangeSq)
			return;

		const RE::FormID id = a_actor->GetFormID();
		const float3 currPos{ p.x, p.y, p.z };
		// Cards take exact torch transforms from the verified transparent pass.
		if (!a_cardsOnly) {
			float3 smoothedVel{ 0.0f, 0.0f, 0.0f };

			if (const auto itPrev = actorPrevPositions.find(id); itPrev != actorPrevPositions.end() && invDt > 0.0f) {
				const float3 delta{ currPos.x - itPrev->second.x, currPos.y - itPrev->second.y, currPos.z - itPrev->second.z };
				const float moveSq = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
				if (moveSq < kActorTeleportDistSq) {
					const float3 instVel{ delta.x * invDt, delta.y * invDt, delta.z * invDt };
					if (const auto itVel = actorSmoothedVel.find(id); itVel != actorSmoothedVel.end()) {
						smoothedVel = {
							std::lerp(itVel->second.x, instVel.x, velAlpha),
							std::lerp(itVel->second.y, instVel.y, velAlpha),
							std::lerp(itVel->second.z, instVel.z, velAlpha)
						};
					} else {
						smoothedVel = instVel;
					}
				}
			}

			nextActorPos[id] = currPos;
			nextActorVel[id] = smoothedVel;

			// Add body capsule collider so actors part and swirl smoke/flames as they walk through
			if (activeColliders.size() < kMaxActiveColliders) {
				const float actorScale = std::clamp(a_actor->GetScale(), 0.5f, 3.0f);
				ActiveCollider col{};
				col.baseWorldPos = currPos;
				col.radius = (a_isPlayer ? 34.0f : 30.0f) * actorScale;
				col.velocity = smoothedVel;
				col.height = 124.0f * actorScale;
				activeColliders.push_back(col);
			}

			// The first-person arms can remain visible while the body is culled.
			if (const auto* handName = EquippedTorchHand(*a_actor)) {
				float3 torchPos{ currPos.x, currPos.y, currPos.z + 104.0f };
				for (auto* root : { handRoot, actorRoot }) {
					if (!root)
						continue;
					if (auto* torchNode = root->GetObjectByName("TorchFire")) {
						const auto& pos = torchNode->world.translate;
						torchPos = { pos.x, pos.y, pos.z };
						break;
					}
					if (auto* handNode = root->GetObjectByName(handName)) {
						const auto& pos = handNode->world.translate;
						torchPos = { pos.x, pos.y, pos.z + 24.0f };
						break;
					}
				}
				ActiveEmitter torch{};
				torch.worldPos = torchPos;
				torch.velocity = { smoothedVel.x * 0.35f, smoothedVel.y * 0.35f, 92.0f + smoothedVel.z * 0.25f };
				torch.radius = 15.0f;
				torch.height = 24.0f;
				torch.fuelRate = 1.85f;
				torch.temperature = 2.15f;
				torch.smokeRate = 0.55f;
				torch.mediumTint = 0.0f;
				torch.turbulence = 0.7f;
				torch.kind = EmitterKind::FireSmoke;
				torch.flickerPhase = static_cast<float>(id & 0xFFFFu) * 0.031f;
				torch.plumeHeightBricks = 2u;
				torch.refID = id;
				torch.isDynamic = true;
				activeEmitters.push_back(torch);
				++lastDynamicCount;
			}
		}

		// Active concentration / charging fire & frost spells and dragon breath
		if (a_scanDynamicSpells) {
			constexpr std::array<RE::MagicSystem::CastingSource, 4> kSlots = {
				RE::MagicSystem::CastingSource::kLeftHand,
				RE::MagicSystem::CastingSource::kRightHand,
				RE::MagicSystem::CastingSource::kOther,
				RE::MagicSystem::CastingSource::kInstant
			};

			const float yaw = a_actor->GetAngleZ();
			const float pitch = a_actor->GetAngleX();
			const float cosPitch = std::cos(pitch);
			const float3 aimDir = SafeNormalizeFloat3({ std::sin(yaw) * cosPitch, std::cos(yaw) * cosPitch, -std::sin(pitch) }, { 0.0f, 1.0f, 0.0f });

			for (const auto slot : kSlots) {
				auto* caster = a_actor->GetMagicCaster(slot);
				if (!caster || !caster->currentSpell)
					continue;
				if (caster->state != RE::MagicCaster::State::kCasting && caster->state != RE::MagicCaster::State::kCharging)
					continue;

				const SpellElement elem = ClassifySpellElement(caster->currentSpell);
				if (elem != SpellElement::Fire && elem != SpellElement::Frost)
					continue;

				float3 castPos{ currPos.x + aimDir.x * 48.0f, currPos.y + aimDir.y * 48.0f, currPos.z + 96.0f + aimDir.z * 32.0f };
				if (auto* magicNode = caster->GetMagicNode()) {
					castPos = { magicNode->world.translate.x, magicNode->world.translate.y, magicNode->world.translate.z };
				}

				const bool isCasting = (caster->state == RE::MagicCaster::State::kCasting);
				const float powerScale = isCasting ? 1.0f : 0.45f;

				ActiveEmitter spellEm{};
				spellEm.worldPos = castPos;
				spellEm.radius = isCasting ? 26.0f : 16.0f;
				spellEm.height = isCasting ? 38.0f : 20.0f;
				spellEm.turbulence = 1.0f;
				spellEm.flickerPhase = static_cast<float>((id ^ static_cast<uint32_t>(slot)) & 0xFFFFu) * 0.023f;
				spellEm.plumeHeightBricks = 2u;
				spellEm.refID = id;
				spellEm.sourceIndex = 1u + static_cast<uint32_t>(slot);
				spellEm.isDynamic = true;

				if (elem == SpellElement::Fire) {
					spellEm.kind = EmitterKind::FireSpell;
					spellEm.velocity = { aimDir.x * (240.0f * powerScale), aimDir.y * (240.0f * powerScale), aimDir.z * (240.0f * powerScale) + 65.0f };
					spellEm.fuelRate = 2.6f * powerScale;
					spellEm.temperature = 2.8f * powerScale;
					spellEm.smokeRate = 0.95f * powerScale;
					spellEm.mediumTint = 0.0f;
				} else {
					spellEm.kind = EmitterKind::FrostSpell;
					spellEm.velocity = { aimDir.x * (210.0f * powerScale), aimDir.y * (210.0f * powerScale), aimDir.z * (210.0f * powerScale) - 12.0f };
					spellEm.fuelRate = 0.0f;
					spellEm.temperature = 0.08f;
					spellEm.smokeRate = 1.35f * powerScale;
					spellEm.mediumTint = -1.0f;
				}

				activeEmitters.push_back(spellEm);
				++lastDynamicCount;
			}
		}
	};

	if (a_player)
		processActor(a_player, true);

	if (auto* processLists = RE::ProcessLists::GetSingleton()) {
		size_t scanned = 0u;
		for (auto& handle : processLists->highActorHandles) {
			if (scanned >= kMaxActorsScanned)
				break;
			auto actor = handle.get();
			if (!actor || actor->IsPlayerRef())
				continue;
			processActor(actor.get(), false);
			++scanned;
		}
	}

	actorPrevPositions = std::move(nextActorPos);
	actorSmoothedVel = std::move(nextActorVel);

	// Track live flying fire/frost projectiles in range via SE/AE-safe GetProjectileRuntimeData()
	if (a_scanDynamicSpells && a_tes && a_player) {
		const float projRange = std::min(a_maxRange, 2048.0f);
		// Snapshot projectile handles under the engine lock. Avoid visiting every
		// static, actor and light in range each frame just to find a spell.
		std::vector<RE::ProjectileHandle> projectiles;
		if (auto* manager = RE::Projectile::Manager::GetSingleton()) {
			RE::BSSpinLockGuard lock(manager->projectileLock);
			projectiles.reserve(manager->limited.size() + manager->unlimited.size());
			for (const auto& h : manager->limited)
				projectiles.push_back(h);
			for (const auto& h : manager->unlimited)
				projectiles.push_back(h);
		}
		for (const auto& handle : projectiles) {
			const auto proj = handle.get();
			if (!proj || proj->GetPosition().GetSquaredDistance(a_playerPos) > projRange * projRange ||
				IsRefEffectivelyDisabled(proj.get()) || !IsRefInActiveParentCell(proj.get(), a_tes, a_player))
				continue;
			auto* projRoot = proj->Get3D();
			if (!projRoot || !IsNodeChainAttachedAndVisible(projRoot))
				continue;
			const auto& rt = proj->GetProjectileRuntimeData();
			const SpellElement elem = ClassifySpellElement(rt.spell);
			if (elem != SpellElement::Fire && elem != SpellElement::Frost)
				continue;

			const RE::NiPoint3 pos = projRoot->world.translate;
			if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z) || pos.z < kMinValidWorldZ)
				continue;
			ActiveEmitter projEm{};
			projEm.worldPos = { pos.x, pos.y, pos.z };
			projEm.velocity = {
				std::clamp(rt.velocity.x * 0.25f, -320.0f, 320.0f),
				std::clamp(rt.velocity.y * 0.25f, -320.0f, 320.0f),
				std::clamp(rt.velocity.z * 0.25f, -320.0f, 320.0f) + (elem == SpellElement::Fire ? 55.0f : -15.0f)
			};
			projEm.radius = 22.0f;
			projEm.height = 24.0f;
			projEm.turbulence = 1.1f;
			projEm.flickerPhase = static_cast<float>(proj->GetFormID() & 0xFFFFu) * 0.041f;
			projEm.plumeHeightBricks = 1u;
			projEm.refID = proj->GetFormID();
			projEm.isDynamic = true;

			if (elem == SpellElement::Fire) {
				projEm.kind = EmitterKind::FireSpell;
				projEm.fuelRate = 3.2f;
				projEm.temperature = 3.2f;
				projEm.smokeRate = 1.3f;
				projEm.mediumTint = 0.0f;
			} else {
				projEm.kind = EmitterKind::FrostSpell;
				projEm.fuelRate = 0.0f;
				projEm.temperature = 0.06f;
				projEm.smokeRate = 1.5f;
				projEm.mediumTint = -1.0f;
			}

			activeEmitters.push_back(projEm);
			++lastDynamicCount;
		}
	}

	// Emit decaying spell/shout bursts
	if (a_scanDynamicSpells) {
		DrainPendingBursts(a_dt);
		for (const auto& b : activeBursts) {
			const float fade = std::clamp(1.0f - (b.age / std::max(b.lifetime, 1e-3f)), 0.0f, 1.0f);
			if (fade <= 0.02f)
				continue;

			ActiveEmitter em{};
			em.worldPos = b.worldPos;
			em.velocity = { b.velocity.x * fade, b.velocity.y * fade, b.velocity.z * fade };
			em.radius = b.radius * (0.75f + 0.5f * (1.0f - fade));
			em.height = b.height;
			em.fuelRate = b.fuelRate * fade;
			em.temperature = b.temperature * fade;
			em.smokeRate = b.smokeRate * fade;
			em.mediumTint = b.mediumTint;
			em.turbulence = 1.2f;
			em.kind = b.kind;
			em.sourceIndex = b.serial;
			em.flickerPhase = b.age * 7.5f;
			em.plumeHeightBricks = 2u;
			em.isDynamic = true;
			activeEmitters.push_back(em);
			++lastDynamicCount;
		}
	}
}

void VolumetricEmitterCatalog::UpdateFrame(
	const RE::NiPoint3& a_playerPos,
	float a_dt,
	float a_maxRange,
	bool a_scanDynamicSpells,
	uint32_t a_frameCount, bool a_cardsOnly)
{
	lastFrameSuppressedCount = suppressedThisFrame.exchange(0u, std::memory_order_relaxed);
	activeEmitters.clear();
	activeColliders.clear();
	lastDynamicCount = 0u;

	if (globals::state && globals::state->isLoadingMenuOpen) {
		InvalidateTrackedReferences();
		return;
	}

	auto* tes = RE::TES::GetSingleton();
	auto* player = RE::PlayerCharacter::GetSingleton();
	const float scanRange = std::clamp(a_maxRange, 512.0f, 5120.0f);

	if (!a_cardsOnly && tes && player) {
		auto* currentCell = tes->interiorCell ? tes->interiorCell : player->GetParentCell();
		auto* currentWorldSpace = tes->interiorCell ? nullptr : tes->GetRuntimeData2().worldSpace;
		const float movedSq = a_playerPos.GetSquaredDistance(lastScanPos);
		const bool cellOrWorldChanged = (currentCell != lastScanCell) || (currentWorldSpace != lastScanWorldSpace);

		if (cellOrWorldChanged)
			trackedStaticEmitters.clear();

		if (catalogDirty || cellOrWorldChanged ||
			lastScanFrame == UINT32_MAX || (a_frameCount - lastScanFrame) >= kStaticScanIntervalFrames ||
			movedSq > (kStaticRescanMoveDist * kStaticRescanMoveDist)) {
			ScanNearbyStaticReferences(tes, player, scanRange, a_frameCount);
		} else {
			RefreshTrackedStaticEmitters(tes, player);
		}
	} else if (!a_cardsOnly) {
		InvalidateTrackedReferences();
	}

	// 1. Add interactive debug test bonfire first so it is never culled by emitter budget
	{
		std::scoped_lock lock(bonfireMutex);
		if (testBonfireActive) {
			testBonfireRemaining -= std::max(a_dt, 0.0f);
			if (testBonfireRemaining <= 0.0f) {
				testBonfireActive = false;
				testBonfireRemaining = 0.0f;
			} else {
				ActiveEmitter bonfire{};
				bonfire.worldPos = testBonfirePos;
				bonfire.velocity = { 0.0f, 0.0f, 165.0f };
				bonfire.radius = 46.0f;
				bonfire.height = 56.0f;
				bonfire.fuelRate = 3.2f;
				bonfire.temperature = 2.85f;
				bonfire.smokeRate = 1.45f;
				bonfire.mediumTint = 0.0f;
				bonfire.turbulence = 1.05f;
				bonfire.kind = EmitterKind::FireSmoke;
				bonfire.flickerPhase = 1.37f;
				bonfire.plumeHeightBricks = 3u;
				bonfire.isDynamic = true;
				activeEmitters.push_back(bonfire);
				++lastDynamicCount;
			}
		}
	}

	// 2. Gather player/NPC body colliders, handheld torches, active spells, projectiles, shouts
	if (!a_cardsOnly || a_scanDynamicSpells)
		GatherDynamicActorAndSpellEmitters(tes, player, a_playerPos, a_dt, scanRange, a_scanDynamicSpells, a_cardsOnly);
	if (a_cardsOnly)
		return;

	// 3. Collect nearby static world emitters sorted by distance to player
	struct StaticCandidate
	{
		ActiveEmitter emitter;
		float distSq = 0.0f;
	};
	std::vector<StaticCandidate> candidates;
	candidates.reserve(trackedStaticEmitters.size());

	for (const auto& tracked : trackedStaticEmitters) {
		if (tracked.ruleIndex >= rules.size())
			continue;
		const auto& rule = rules[tracked.ruleIndex];
		const float dx = tracked.worldPos.x - a_playerPos.x;
		const float dy = tracked.worldPos.y - a_playerPos.y;
		const float dz = tracked.worldPos.z - a_playerPos.z;
		const float distSq = dx * dx + dy * dy + dz * dz;
		const float effectiveMax = std::min(scanRange, rule.maxDistance);
		if (distSq > effectiveMax * effectiveMax)
			continue;

		ActiveEmitter em{};
		em.worldPos = tracked.worldPos;
		em.velocity = {
			tracked.worldJetDir.x * rule.velocity,
			tracked.worldJetDir.y * rule.velocity,
			tracked.worldJetDir.z * rule.velocity
		};
		em.radius = rule.radius * tracked.scale;
		em.height = rule.height * tracked.scale;
		em.fuelRate = rule.fuelRate;
		em.temperature = rule.temperature;
		em.smokeRate = rule.smokeRate;
		em.mediumTint = rule.mediumTint;
		em.turbulence = rule.turbulence;
		em.kind = rule.kind;
		em.flickerPhase = tracked.flickerPhase;
		em.plumeHeightBricks = rule.plumeHeightBricks;
		em.refID = tracked.refID;
		em.isDynamic = false;

		candidates.push_back({ em, distSq });
	}

	const size_t remainingSlots = activeEmitters.size() < kMaxActiveEmitters ? (kMaxActiveEmitters - activeEmitters.size()) : 0u;
	if (candidates.size() > remainingSlots && remainingSlots > 0u) {
		std::partial_sort(candidates.begin(), candidates.begin() + static_cast<ptrdiff_t>(remainingSlots), candidates.end(),
			[](const StaticCandidate& a_lhs, const StaticCandidate& a_rhs) {
				return a_lhs.distSq < a_rhs.distSq;
			});
		candidates.resize(remainingSlots);
	} else if (remainingSlots == 0u) {
		candidates.clear();
	}

	for (const auto& c : candidates)
		activeEmitters.push_back(c.emitter);

	if (activeEmitters.size() > kMaxActiveEmitters)
		activeEmitters.resize(kMaxActiveEmitters);

	// 4. Publish compact spatial suppression zones for opt-in vanilla billboard replacement
	std::vector<ActiveSuppressionZone> newZones;
	newZones.reserve(activeEmitters.size());
	for (const auto& em : activeEmitters) {
		// Never suppress sprites around dynamic spells/torches (user expects spell projectiles & torch VFX intact unless firepit/smoke/mist)
		if (em.isDynamic)
			continue;

		ActiveSuppressionZone zone{};
		zone.worldPos = em.worldPos;
		const float influenceRadius = std::max(em.radius * 3.2f, 140.0f);
		zone.radiusSq = influenceRadius * influenceRadius;
		zone.hasFire = (em.kind == EmitterKind::FireSmoke && em.fuelRate > 0.05f);
		zone.hasSmokeOrMist = (em.smokeRate > 0.05f);
		newZones.push_back(zone);
	}

	{
		std::unique_lock lock(suppressionMutex);
		suppressionZones = std::move(newZones);
	}
}

VolumetricEmitterCatalog::SpriteClass VolumetricEmitterCatalog::ClassifyTexturePath(const char* a_texturePath) const
{
	if (!a_texturePath || a_texturePath[0] == '\0')
		return SpriteClass::None;

	const std::string lower = NormalizeLower(a_texturePath, true);
	if (lower.empty())
		return SpriteClass::None;

	// Protected safety deny-list always wins so quest, UI, ward, water, and blood FX are never hidden
	if (ContainsAnySubstring(lower, protectedTexturePatterns))
		return SpriteClass::None;

	if (ContainsAnySubstring(lower, smokeMistTexturePatterns))
		return SpriteClass::SmokeOrMist;

	if (ContainsAnySubstring(lower, fireTexturePatterns))
		return SpriteClass::Fire;

	return SpriteClass::None;
}

bool VolumetricEmitterCatalog::ShouldSuppressEffectPass(RE::BSRenderPass* a_pass, SpriteReplacementMode a_mode) const
{
	if (a_mode == SpriteReplacementMode::AugmentVanilla || !a_pass || !a_pass->geometry || !a_pass->shaderProperty)
		return false;

	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	// Require world-space Z-tested effect passes; never interfere with HUD/UI/screen-space overlays
	if (!a_pass->shaderProperty->flags.any(Flag::kZBufferTest) ||
		a_pass->shaderProperty->flags.any(Flag::kZBufferWrite)) {
		return false;
	}

	if (a_pass->shaderProperty->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
		return false;

	auto* effectProp = static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty);
	if (!effectProp || effectProp->lightData)
		return false;

	auto* material = static_cast<RE::BSEffectShaderMaterial*>(effectProp->GetMaterial());
	if (!material || material->sourceTexturePath.empty())
		return false;

	const std::string texKey(material->sourceTexturePath.c_str());
	SpriteClass spriteClass = SpriteClass::None;

	{
		std::shared_lock lock(suppressionMutex);
		if (suppressionZones.empty())
			return false;

		if (const auto it = textureClassCache.find(texKey); it != textureClassCache.end()) {
			spriteClass = it->second;
		} else {
			lock.unlock();
			spriteClass = ClassifyTexturePath(texKey.c_str());
			std::unique_lock writeLock(suppressionMutex);
			if (textureClassCache.size() > 2048u)
				textureClassCache.clear();
			textureClassCache.emplace(texKey, spriteClass);
		}
	}

	if (spriteClass == SpriteClass::None)
		return false;
	if (spriteClass == SpriteClass::Fire && a_mode != SpriteReplacementMode::ReplaceFireSmokeAndMist)
		return false;

	// Spatial proximity guard: suppress ONLY if this billboard sits inside an active volumetric emitter
	const RE::NiPoint3 geoPos = a_pass->geometry->world.translate;
	std::shared_lock lock(suppressionMutex);
	for (const auto& zone : suppressionZones) {
		if (spriteClass == SpriteClass::Fire && !zone.hasFire)
			continue;
		if (spriteClass == SpriteClass::SmokeOrMist && !zone.hasSmokeOrMist)
			continue;

		const float dx = geoPos.x - zone.worldPos.x;
		const float dy = geoPos.y - zone.worldPos.y;
		const float dz = geoPos.z - zone.worldPos.z;
		// Allow slightly taller vertical column for rising smoke/flame ribbons above the emitter base
		const float distSq = dx * dx + dy * dy + (dz * 0.45f) * (dz * 0.45f);
		if (distSq <= zone.radiusSq) {
			suppressedThisFrame.fetch_add(1u, std::memory_order_relaxed);
			return true;
		}
	}

	return false;
}

VolumetricEmitterCatalog::Stats VolumetricEmitterCatalog::GetStats() const
{
	Stats s{};
	s.catalogRuleCount = static_cast<uint32_t>(rules.size());
	s.trackedStaticCount = static_cast<uint32_t>(trackedStaticEmitters.size());
	s.rejectedStaticCount = lastRejectedStaticCount;
	s.evictedStaticCount = lastEvictedStaticCount;
	s.activeEmitterCount = static_cast<uint32_t>(activeEmitters.size());
	s.activeDynamicCount = lastDynamicCount;
	s.activeColliderCount = static_cast<uint32_t>(activeColliders.size());
	s.suppressedPassCount = lastFrameSuppressedCount;
	s.testBonfireActive = testBonfireActive;
	return s;
}
