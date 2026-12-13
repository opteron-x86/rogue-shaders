#include "PostProcessingMode.h"

#include "Features/Effects11.h"
#include "Features/Effects11/Editor/Effects11Editor.h"
#include "Features/Effects11/EffectManager.h"
#include "Features/Effects11/PresetManager.h"
#include "Features/PostProcessing.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Menu.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/UI.h"

#include <array>
#include <optional>

namespace PostProcessingMode
{
	namespace
	{
		constexpr int kModeCount = 3;
		std::optional<Selection> pending;
		std::optional<std::string> requestedPreset;
		/** @brief A loaded choice whose pipeline could not run, saved in place of the fallback so it returns with its pipeline. */
		std::optional<Mode> heldMode;
		/** @brief Startup applied a mode, so the pipeline flags reflect a choice and later loads apply right away. */
		bool resolved = false;

		/** @brief Effects 11 is initialized, so its UseEffect setting can be written. */
		bool IsEffects11Ready()
		{
			return globals::features::effects11.loaded && EffectManager::GetSingleton().IsInitialized();
		}

		/** @brief Effects 11 has a compiled preset to run, so it can claim the pipeline slot. */
		bool CanUseEffects11()
		{
			return IsEffects11Ready() && EffectManager::GetSingleton().IsPresetLoaded();
		}

		/** @brief Whether the mode's pipeline can run now; Vanilla always can. */
		bool IsAvailable(Mode mode)
		{
			switch (mode) {
			case Mode::PostProcessing:
				return globals::features::postProcessing.loaded;
			case Mode::Effects11:
				return CanUseEffects11();
			default:
				return true;
			}
		}

		/** @brief Switches the pipeline flags without the user-facing side effects of Set(). */
		void Apply(Mode mode)
		{
			if (IsEffects11Ready())
				globals::features::effects11.SetUseEffect(mode == Mode::Effects11);
			globals::features::postProcessing.bypass = mode != Mode::PostProcessing;
		}
	}

	Mode Get()
	{
		if (globals::features::effects11.IsPresetEnabled())
			return Mode::Effects11;
		const auto& postProcessing = globals::features::postProcessing;
		return postProcessing.loaded && !postProcessing.bypass ? Mode::PostProcessing : Mode::Vanilla;
	}

	bool Set(Mode mode)
	{
		if (!IsAvailable(mode))
			return false;
		if (mode == Mode::Effects11)
			requestedPreset = PresetManager::GetSingleton().GetActivePresetId();
		pending.reset();
		heldMode.reset();
		resolved = true;
		Apply(mode);
		return true;
	}

	void Load(const json& a_general)
	{
		const auto& catalog = UnifiedPresetCatalog::GetSingleton();
		pending = Selection::Read(a_general, catalog.GetActivePipeline(), catalog.GetPipelineRevision(), catalog.GetActiveEffects11PresetId());
		requestedPreset = pending->preset;
		// Effects 11 is not initialized this early, so only the bypass can apply now.
		globals::features::postProcessing.bypass = pending->mode != Mode::PostProcessing;
	}

	void Save(json& a_general)
	{
		// Keep choices out of the code defaults. Preserve a requested mode
		// across saves even if a missing mod requires a temporary fallback.
		if (pending ? !pending->mode : !resolved)
			return;
		const Selection choice = pending ? *pending : Selection{ heldMode.value_or(Get()), requestedPreset };
		choice.Write(a_general, UnifiedPresetCatalog::GetSingleton().GetPipelineRevision());
	}

	bool IsVanillaPending()
	{
		return pending && pending->mode == Mode::Vanilla;
	}

	const std::optional<std::string>& RequestedPreset()
	{
		return requestedPreset;
	}

	void RecoverFailedEffect()
	{
		heldMode = Mode::Effects11;
		Apply(globals::features::postProcessing.loaded ? Mode::PostProcessing : Mode::Vanilla);
	}

	void ApplyPending()
	{
		if (!pending)
			return;
		const auto& active = PresetManager::GetSingleton().GetActivePresetId();
		const Mode mode = pending->Resolve(globals::features::postProcessing.loaded, CanUseEffects11(), active);
		heldMode = mode != pending->mode ? pending->mode : std::nullopt;
		if (mode == Mode::Effects11)
			requestedPreset = active;
		Apply(mode);
		pending.reset();
		resolved = true;
	}

	void ApplyReloaded()
	{
		if (!resolved || !pending)
			return;
		auto& library = PresetManager::GetSingleton();
		if (IsEffects11Ready() && requestedPreset && library.GetActivePresetId() != *requestedPreset &&
			!Effects11Editor::GetSingleton().HasUnsavedChanges())
			library.SwitchPreset(*requestedPreset, false);
		ApplyPending();
	}

	bool IsHybridPostPassActive()
	{
		return Get() == Mode::PostProcessing &&
		       globals::features::postProcessing.enableEffects11PostPass &&
		       IsEffects11Ready() &&
		       EffectManager::GetSingleton().enbEffectPostPass.IsCompiled();
	}

	bool HasPostProcessingHandoff()
	{
		if (Get() != Mode::Effects11 || !globals::features::postProcessing.loaded)
			return false;
		const auto& effects11 = globals::features::effects11;
		return effects11.IsHandedOff(E11Handoff::Feature::PostDoF) ||
		       effects11.IsHandedOff(E11Handoff::Feature::PostBloom) ||
		       effects11.IsHandedOff(E11Handoff::Feature::PostAdaptation);
	}

	void DrawEffects11Picker()
	{
		const auto& fx = globals::features::effects11;
		if (heldMode == Mode::Effects11) {
			if (!fx.installed)
				Util::SettingHint(T("ui.post_processing_mode.fx_support", "Your saved preset needs a build with Effects 11 support. Install the matching feature files and restart Skyrim."), false);
			else if (IsEffects11Ready())
				Util::SettingHint(T("ui.post_processing_mode.fx_missing", "Your saved Effects 11 preset is unavailable. Restore it and restart, or choose another preset."), false);
			if (requestedPreset)
				ImGui::TextUnformatted(requestedPreset->empty() ? T("ui.post_processing_mode.legacy", "Legacy (game root / Data)") : requestedPreset->c_str());
			if (Util::Button(T("ui.post_processing_mode.keep", "Keep current mode and forget missing preset"))) {
				requestedPreset.reset();
				Set(Get());
				globals::state->CheckCoreSettingsChanged();
			}
		}
		if (!fx.installed)
			return;
		if (!IsEffects11Ready()) {
			if (globals::state->IsFeatureDisabled("Effects11")) {
				if (Util::Button(T("ui.post_processing_mode.enable_fx", "Enable Effects 11 on next launch"))) {
					globals::state->SetFeatureDisabled("Effects11", false);
					globals::state->CheckCoreSettingsChanged();
				}
			} else {
				Util::SettingHint(T("ui.post_processing_mode.restart_fx", "Save your settings and restart Skyrim to load Effects 11. If it still fails, check CommunityShaders.log."), false);
			}
			return;
		}

		auto& library = PresetManager::GetSingleton();
		const auto& presets = library.GetPresets();
		const auto& current = library.GetActivePresetId();
		const bool compiled = CanUseEffects11();
		const bool found = std::ranges::any_of(presets, [](const auto& preset) { return preset.valid || !preset.isLegacy; });
		if (!found) {
			if (ImGui::TreeNodeEx(T("ui.post_processing_mode.install", "Add an Effects 11 preset"))) {
				Util::SettingHint(T("ui.post_processing_mode.layout",
									  "Install enbseries.ini and the enbseries folder containing enbeffect.fx together in one preset folder. Leave out injector DLLs. Restart Skyrim after changing mods."),
					false);
				ImGui::TextWrapped("%s", T("ui.post_processing_mode.preset_path", "Data/SKSE/Plugins/CommunityShaders/Effects11/Presets/<Name>/"));
				if (Util::Button(T("ui.post_processing_mode.rescan", "Scan for presets")))
					library.DiscoverPresets();
				ImGui::TreePop();
			}
			return;
		}

		const auto* preview = T("ui.post_processing_mode.choose", "Choose a preset");
		for (const auto& preset : presets)
			if (compiled && preset.id == current)
				preview = preset.displayName.c_str();
		const bool dirty = Effects11Editor::GetSingleton().HasUnsavedChanges();
		ImGui::BeginDisabled(dirty);
		std::optional<std::string> selected;
		if (ImGui::BeginCombo(T("ui.post_processing_mode.preset", "Effects 11 preset"), preview)) {
			for (const auto& preset : presets) {
				if (preset.isLegacy && !preset.valid)
					continue;
				ImGui::PushID(preset.id.c_str());
				const bool active = compiled && preset.id == current;
				if (ImGui::Selectable(preset.displayName.c_str(), active, preset.valid ? ImGuiSelectableFlags_None : ImGuiSelectableFlags_Disabled))
					selected = preset.id;
				if (active)
					ImGui::SetItemDefaultFocus();
				if (!preset.valid && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
					ImGui::SetTooltip("%s", preset.invalidReason.c_str());
				ImGui::PopID();
			}
			ImGui::EndCombo();
		}
		ImGui::EndDisabled();
		Util::AddTooltip(T("ui.post_processing_mode.preset_hint",
			"Choose a preset to start Effects 11 with your current weather and lighting. Select Post Processing above to switch back. Save to remember the choice."));
		if (dirty)
			Util::SettingHint(T("ui.post_processing_mode.edits", "Save or revert your Effects 11 editor changes before switching presets."), false);
		if (selected) {
			const Mode before = Get();
			if (library.SwitchPreset(*selected, false) && Set(Mode::Effects11)) {
				if (before != Mode::Effects11)
					globals::shaderCache->SetRecachePending(true);
				globals::state->CheckCoreSettingsChanged();
			} else if (IsAvailable(before)) {
				// Reading enbseries.ini also reads UseEffect. Keep the pipeline
				// flags in sync even when the compiler rejected the new preset.
				Apply(before);
			} else {
				RecoverFailedEffect();
			}
		}
		const auto& error = library.GetSwitchError();
		if (!error.empty()) {
			Util::SettingHint(T("ui.post_processing_mode.fx_failed", "Effects 11 could not load that preset. Check CommunityShaders.log for details."), false);
			ImGui::TextWrapped("%s", error.c_str());
		}
	}

	void DrawSelector(std::span<const SelectorAction> actions)
	{
		std::array<Mode, kModeCount> modes{};
		std::array<const char*, kModeCount> labels{};
		int count = 0;
		int selected = 0;
		const Mode current = Get();
		const auto addSegment = [&](Mode mode, const char* label) {
			if (mode == current)
				selected = count;
			modes[count] = mode;
			labels[count++] = label;
		};

		addSegment(Mode::Vanilla, T("ui.post_processing_mode.vanilla", "Vanilla"));
		if (globals::features::postProcessing.loaded)
			addSegment(Mode::PostProcessing, T("ui.post_processing_mode.post_processing", "Post Processing"));
		if (CanUseEffects11())
			addSegment(Mode::Effects11, T("ui.post_processing_mode.effects11", "Effects 11"));

		const float rowTop = ImGui::GetCursorPosY();
		if (Util::SegmentedControl("PostProcessingMode", labels.data(), count, selected) && modes[selected] != current) {
			Set(modes[selected]);
			// Every pipeline change reloads the shader cache.
			globals::shaderCache->SetRecachePending(true);
			// The segmented control does not flag an ImGui edit, so the overlay's check never sees this change.
			globals::state->CheckCoreSettingsChanged();
		}

		Util::AddTooltip(T("ui.post_processing_mode.tooltip",
			"Selects the primary post-processing pipeline. Vanilla uses the game's original post processing. "
			"Individual stages and enbeffectpostpass.fx can also be combined in hybrid mode."));

		// Wider than a plain button's padding, so the buttons read as balanced beside the taller selector
		const auto measure = [](const SelectorAction& action) {
			const float padding = ImGui::GetStyle().FramePadding.x * 2.0f;
			return padding + (action.icon ? Util::MeasureLabeledButton(Icons::TI(action.icon), action.label) :
											ImGui::CalcTextSize(action.label).x + padding);
		};
		const float spacing = ImGui::GetStyle().ItemSpacing.x;
		float totalWidth = 0.0f;
		for (const auto& action : actions) {
			if (action.label)
				totalWidth += measure(action) + (totalWidth > 0.0f ? spacing : 0.0f);
		}
		if (totalWidth <= 0.0f)
			return;

		// The page's actions sit on the selector's row, flush right and as tall as the selector
		const float rowBottom = ImGui::GetCursorPosY();
		const float stripHeight = rowBottom - rowTop - ImGui::GetStyle().ItemSpacing.y;
		float x = ImGui::GetContentRegionMax().x - totalWidth;
		for (size_t i = 0; i < actions.size(); ++i) {
			const auto& action = actions[i];
			if (!action.label)
				continue;
			const float width = measure(action);
			ImGui::SetCursorPos(ImVec2(x, rowTop));
			ImGui::PushID(static_cast<int>(i));
			const bool clicked = action.icon ?
			                         Util::LabeledButton("##SelectorAction", Icons::TI(action.icon), action.label, ImVec2(width, stripHeight)) :
			                         Util::Button(action.label, ImVec2(width, stripHeight));
			ImGui::PopID();
			if (clicked && action.onClick)
				action.onClick();
			if (action.tooltip)
				Util::AddTooltip(action.tooltip);
			x += width + spacing;
		}
		ImGui::SetCursorPosY(rowBottom);
	}
}
