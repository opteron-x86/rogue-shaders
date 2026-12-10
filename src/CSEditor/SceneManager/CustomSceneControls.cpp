#include "CustomSceneControls.h"

#include <imgui.h>

#include "../../I18n/I18n.h"
#include "Features/PostProcessing/LUT.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "SceneSettingsContextRules.h"
#include "SceneSettingsManager.h"
#include "SceneWidgetInterceptor.h"
#include "Utils/SceneBlend.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.post_processing.lut."

namespace
{
	const SceneSettingsManager::SettingIdentity kLutPathSetting{ "PostProcessing", { "LUT", "settings" }, "LutPath" };
	const SceneSettingsManager::SettingIdentity kSceneLutSetting{ "PostProcessing", { "LUT", "settings" }, "SceneLut" };

	/** @brief Load/No LUT/Inherit controls acting on one scene context's blendable SceneLut entry. */
	void DrawLutContextControls(LUT& lut, const SceneSettingsManager::SceneContextId& context)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		const auto rules = SceneSettingsContextRules::GetSceneContextRules(context);
		const bool allowed = SceneSettingsManager::IsSettingAllowedForType(rules.sceneType, kSceneLutSetting.featureShortName,
			kSceneLutSetting.settingPath, kSceneLutSetting.settingKey, rules.requireNumeric);

		const auto findEntry = [&](const SceneSettingsManager::SettingIdentity& id) {
			return manager->FindContextUserEntry(context, id.featureShortName, id.settingPath, id.settingKey);
		};
		const auto isLive = [&](std::optional<size_t> index) {
			const auto entries = manager->GetContextEntries(context);
			return index && *index < entries.size() && !entries[*index].deleted;
		};

		const auto writeSceneBlend = [&](const SceneBlend& value) {
			auto entryIndex = findEntry(kSceneLutSetting);
			// A tombstoned entry holds no value; clear it so the write lands on a live entry.
			if (entryIndex && !isLive(entryIndex)) {
				manager->ClearContextTombstone(context, kSceneLutSetting.featureShortName, kSceneLutSetting.settingPath, kSceneLutSetting.settingKey);
				entryIndex = std::nullopt;
			}
			const auto index = entryIndex ? entryIndex : manager->AddContextSetting(context, kSceneLutSetting.featureShortName, kSceneLutSetting.settingPath, kSceneLutSetting.settingKey, true);
			if (index) {
				const SceneSettingsManager::EntryValueUpdate update{ *index, nlohmann::json(value) };
				manager->UpdateContextEntryValues(context, { &update, 1 });
			}
			// Drop any superseded legacy LutPath entry in this context so the blendable SceneLut owns it.
			if (const auto legacyIndex = findEntry(kLutPathSetting); isLive(legacyIndex))
				manager->RemoveContextSetting(context, *legacyIndex);
		};

		const auto sceneEntryIndex = findEntry(kSceneLutSetting);
		const auto legacyEntryIndex = findEntry(kLutPathSetting);
		const bool hasLiveOverride = isLive(sceneEntryIndex) || isLive(legacyEntryIndex);

		ImGui::BeginGroup();
		ImGui::BeginDisabled(!allowed);
		if (Util::Button(T(TKEY("load"), "Load"))) {
			lut.errMsg = LUT::ValidateLutFile(UnifiedPresetCatalog::GetSingleton().ResolveActivePackPath(lut.tempPath));
			if (lut.errMsg.empty())
				writeSceneBlend(LUT::MakeSingleSceneLut(lut.tempPath));
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("scene_none"), "No LUT"))) {
			lut.errMsg.clear();
			writeSceneBlend(SceneBlend{});
		}
		Util::AddTooltip(T(TKEY("scene_none_tooltip"), "Override this scene to use no LUT, smoothly fading out lower layers or baseline LUTs."));
		ImGui::SameLine();
		ImGui::BeginDisabled(!hasLiveOverride);
		if (Util::Button(T(TKEY("scene_inherit"), "Inherit"))) {
			lut.errMsg.clear();
			if (const auto idx = findEntry(kSceneLutSetting); isLive(idx))
				manager->RemoveContextSetting(context, *idx);
			if (const auto idx = findEntry(kLutPathSetting); isLive(idx))
				manager->RemoveContextSetting(context, *idx);
		}
		ImGui::EndDisabled();
		ImGui::EndDisabled();
		ImGui::EndGroup();
		if (!allowed)
			Util::AddTooltip(T(TKEY("scene_scope_tooltip"),
								 "LUT scene overrides are not permitted for this scene type."),
				Util::kTooltipWhenDisabled);
		if (!lut.errMsg.empty()) {
			ImGui::SameLine();
			Util::Text::Error("%s", lut.errMsg.c_str());
		}

		// Remove/Add above can shift indices, so re-resolve rather than reusing earlier indices.
		const auto entries = manager->GetContextEntries(context);
		if (const auto idx = findEntry(kSceneLutSetting); idx && *idx < entries.size() && !entries[*idx].deleted && SceneBlend::IsValid(entries[*idx].value)) {
			const auto path = LUT::ExtractPrimaryScenePath(entries[*idx].value.get<SceneBlend>());
			if (!path.empty())
				ImGui::Text(T(TKEY("scene_texture"), "Scene Texture: %s"), path.c_str());
			else
				ImGui::TextDisabled("%s", T(TKEY("scene_texture_none_override"), "Scene Texture: None (scene override)"));
		} else if (const auto idx = findEntry(kLutPathSetting); idx && *idx < entries.size() && !entries[*idx].deleted && entries[*idx].value.is_string()) {
			ImGui::Text(T(TKEY("scene_texture"), "Scene Texture: %s"), entries[*idx].value.get_ref<const std::string&>().c_str());
		} else {
			ImGui::TextDisabled("%s", T(TKEY("scene_texture_inherited"), "Scene Texture: inherited"));
		}
	}
}

namespace CustomSceneControls
{
	bool DrawLutSceneControls(LUT& lut)
	{
		const auto* scene = SceneWidgetInterceptor::GetArmedContext();
		if (!scene || scene->baseline)
			return false;
		DrawLutContextControls(lut, scene->contextId);
		return true;
	}

	void RecordLutBaselineEdit(const LUT& lut)
	{
		auto* manager = SceneSettingsManager::GetSingleton();
		manager->RecordBaselineEdit(kLutPathSetting, lut.settings.LutPath);
		manager->RecordBaselineEdit(kSceneLutSetting, nlohmann::json(lut.settings.SceneLut));
	}
}

#undef I18N_KEY_PREFIX
