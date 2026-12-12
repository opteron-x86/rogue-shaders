#include "NativeEmitterEditor.h"

#include "Features/LightLimitFix.h"
#include "I18n/I18n.h"
#include "LightPicker.h"
#include "Menu/ThemeManager.h"
#include "SceneManager/SceneSettingsManager.h"
#include "SceneManager/SceneWidgetInterceptor.h"
#include "Utils/Form.h"
#include "Utils/Format.h"
#include "Utils/UI.h"
#include "Utils/WeatherContext.h"

#include <imgui.h>

#define I18N_KEY_PREFIX "feature.light_limit_fix.editor."

namespace NativeEmitterEditor
{
	namespace
	{
		using Emitter = LightLimitFix::NativeEmitter;
		struct Row
		{
			const Emitter* source;
			float distance;
		};

		enum class Result
		{
			None,
			Updated,
			Saved,
			InvalidReference,
			SaveFailed
		};

		const char* StateLabel(const Emitter& light)
		{
			if (light.strength == 0.f)
				return T(TKEY("muted"), "Muted");
			if (light.merged)
				return T(TKEY("merged"), "Duplicate");
			if (light.bulbTransmission <= 0.f)
				return T(TKEY("covered"), "Game light");
			if (light.shadowed)
				return T(TKEY("shadowed"), "Shadowed");
			if (light.active)
				return T(TKEY("active"), "Active");
			return T(TKEY("standby"), "Standby");
		}

		// Markers are deliberately visible through geometry. A wall can hide its own light's center.
		void DrawMarkers(std::span<const Row> rows, RE::FormID& selected)
		{
			auto* camera = LightPicker::GetPlayerNiCamera();
			auto* draw = ImGui::GetBackgroundDrawList();
			if (!camera || !draw || rows.empty())
				return;
			const auto screen = ImGui::GetIO().DisplaySize;
			const auto mouse = ImGui::GetMousePos();
			const float radius = ImGui::GetFontSize() * ThemeManager::Constants::NATIVE_EMITTER_MARKER_FONT_RATIO;
			const bool canPick = !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
			                     !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopup);
			const Emitter* hover = nullptr;
			float best = radius * radius * 4.f;
			for (const auto& [light, distance] : rows) {
				float x, y, z;
				if (!camera->WorldPtToScreenPt3(light->center, x, y, z, 1e-5f) ||
					!(z > 0.f && x >= 0.f && x <= 1.f && y >= 0.f && y <= 1.f))
					continue;
				const ImVec2 p{ x * screen.x, (1.f - y) * screen.y };
				const float dx = mouse.x - p.x, dy = mouse.y - p.y;
				const float d = dx * dx + dy * dy;
				if (canPick && d < best) {
					hover = light;
					best = d;
				}
				const auto fill = ImGui::GetColorU32(light->active ? ImGuiCol_CheckMark : ImGuiCol_TextDisabled);
				draw->AddCircleFilled(p, radius * 1.3f, ImGui::GetColorU32(ImGuiCol_PopupBg));
				draw->AddCircleFilled(p, radius, fill);
				if (light->refID == selected)
					draw->AddCircle(p, radius * 1.75f, ImGui::GetColorU32(ImGuiCol_Text), 0, radius * 0.35f);
			}
			if (hover) {
				ImGui::SetTooltip("%s\n%s", Util::PrettifyIdentifier(hover->ruleId).c_str(), Util::FormIdToSpid(hover->refID).c_str());
				if (ImGui::IsMouseClicked(ImGuiMouseButton_Left))
					selected = hover->refID;
			}
		}

		void DrawSourceTable(std::span<const Row> rows, RE::FormID& selected)
		{
			const float height = (ImGui::GetTextLineHeight() + ImGui::GetStyle().CellPadding.y * 2.f) *
			                     ThemeManager::Constants::NATIVE_EMITTER_LIST_ROWS;
			if (!ImGui::BeginTable("##NativeSources", 3, ImGuiTableFlags_ScrollY | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp, { 0.f, height }))
				return;
			ImGui::TableSetupScrollFreeze(0, 1);
			ImGui::TableSetupColumn(T(TKEY("source"), "Light source"), ImGuiTableColumnFlags_WidthStretch, 2.5f);
			ImGui::TableSetupColumn(T(TKEY("state"), "Status"), ImGuiTableColumnFlags_WidthStretch, 1.25f);
			ImGui::TableSetupColumn(T(TKEY("distance"), "Distance"), ImGuiTableColumnFlags_WidthStretch, 1.f);
			ImGui::TableHeadersRow();
			ImGuiListClipper clipper;
			clipper.Begin(static_cast<int>(rows.size()));
			while (clipper.Step()) {
				for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
					const auto& [light, distance] = rows[i];
					ImGui::PushID(static_cast<int>(light->refID));
					ImGui::TableNextColumn();
					if (ImGui::Selectable(Util::PrettifyIdentifier(light->ruleId).c_str(), selected == light->refID,
							ImGuiSelectableFlags_SpanAllColumns))
						selected = light->refID;
					if (ImGui::IsItemHovered())
						ImGui::SetTooltip("%s\n%s", light->ruleId.c_str(), Util::FormIdToSpid(light->refID).c_str());
					ImGui::TableNextColumn();
					ImGui::TextUnformatted(StateLabel(*light));
					ImGui::TableNextColumn();
					ImGui::Text("%.0f", distance);
					ImGui::PopID();
				}
			}
			ImGui::EndTable();
		}

		void DrawConditions(const WeatherContext::Snapshot& scene)
		{
			if (const auto* manager = SceneSettingsManager::GetSingleton()) {
				const auto name = manager->GetRoomProfileName(scene.cell);
				if (!name.empty())
					ImGui::Text("%s   %.*s", T(TKEY("profile"), "Room profile"), static_cast<int>(name.size()), name.data());
			}
			const auto& light = WeatherContext::GetDaylight();
			if (scene.interior && light.valid) {
				const auto* label = light.retained ? T(TKEY("retained"), "Window light from the last outdoor sky") :
				                                     T(TKEY("climate"), "Window light from the time of day");
				ImGui::TextDisabled("%s   %.0f%%   RGB %.2f / %.2f / %.2f", label, 100.f * light.day, light.r, light.g, light.b);
			}
		}
	}

	void Draw(LightLimitFix& lights)
	{
		if (SceneWidgetInterceptor::IsArmed() || !ImGui::CollapsingHeader(T(TKEY("title"), "Inspect native lights")))
			return;
		ImGui::PushID("NativeLightEditor");
		static RE::FormID cell = 0, selected = 0;
		static bool windows = false, active = false, markers = false;
		static Result result = Result::None;
		const auto& scene = WeatherContext::Get();
		if (cell != scene.cell) {
			cell = scene.cell;
			selected = 0;
			result = Result::None;
		}
		DrawConditions(scene);
		ImGui::Checkbox(T(TKEY("windows"), "Windows only"), &windows);
		ImGui::SameLine();
		ImGui::Checkbox(T(TKEY("active_only"), "Active only"), &active);
		ImGui::SameLine();
		ImGui::Checkbox(T(TKEY("markers"), "Show markers"), &markers);
		Util::AddTooltip(T(TKEY("markers_hint"), "Select a dot in the world. Markers include lights behind walls. The ring identifies the selected source."));

		std::vector<Row> rows;
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (player && scene.cell) {
			const auto origin = player->GetPosition();
			for (const auto& light : lights.GetNativeEmitters()) {
				if ((!windows || light.window) && (!active || light.active))
					rows.push_back({ &light, origin.GetDistance(light.center) });
			}
		}
		std::ranges::sort(rows, [](const Row& a, const Row& b) {
			return a.distance == b.distance ? a.source->refID < b.source->refID : a.distance < b.distance;
		});
		if (!rows.empty()) {
			if (std::ranges::none_of(rows, [&](const Row& r) { return r.source->refID == selected; }))
				selected = rows.front().source->refID;
			if (markers)
				DrawMarkers(rows, selected);
			DrawSourceTable(rows, selected);
			const auto current = std::ranges::find_if(rows, [&](const Row& row) { return row.source->refID == selected; });
			if (current != rows.end()) {
				const auto& source = *current->source;
				ImGui::Text("%s   %s", Util::PrettifyIdentifier(source.ruleId).c_str(), Util::FormIdToSpid(selected).c_str());
				if (source.room.id)
					ImGui::TextDisabled("%s  %08X", T(TKEY("room"), "Room bounds"), source.room.id);
				if (source.pane)
					ImGui::TextDisabled("%s", T(TKEY("glass"), "Window glass responds to daylight"));
				if (source.bulbTransmission < 1.f)
					ImGui::TextDisabled("%s   %.0f%%", T(TKEY("bulb"), "Light retained near a game light"), source.bulbTransmission * 100.f);
				const bool temporary = selected >= 0xFF000000u;
				ImGui::BeginDisabled(temporary || !lights.nativeOverridesWritable);
				float strength = source.strength;
				float offset[]{ source.offset.x, source.offset.y, source.offset.z };
				ImGui::PushID(static_cast<int>(selected));
				bool edited = ImGui::SliderFloat(T(TKEY("strength"), "Source strength"), &strength, 0.f, 4.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
				Util::AddTooltip(T(TKEY("strength_hint"), "Zero mutes the extra light. The game light and original object stay in place."));
				edited |= ImGui::DragFloat3(T(TKEY("offset"), "World offset"), offset, 0.5f, -1024.f, 1024.f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
				if (edited)
					result = lights.SetNativeEmitterOverride(selected, strength, { offset[0], offset[1], offset[2] }) ?
					             Result::Updated :
					             Result::InvalidReference;
				if (Util::Button(T(TKEY("reset"), "Use catalog values")))
					result = lights.ResetNativeEmitterOverride(selected) ? Result::Updated : Result::InvalidReference;
				ImGui::PopID();
				ImGui::EndDisabled();
				if (temporary)
					Util::Text::WrappedDisabled("%s", T(TKEY("temporary"), "Temporary references cannot be saved."));
			}
		} else {
			Util::Text::WrappedDisabled("%s", T(TKEY("empty"), "No matching light sources in this scan."));
		}
		if (lights.nativeOverridesLoaded && !lights.nativeOverridesWritable) {
			Util::Text::WrappedDisabled("%s", T(TKEY("invalid"), "The profile's NativeEmitters.json could not be read. Repair the file and reload the catalog to edit lights."));
		} else if (lights.nativeOverridesDirty) {
			if (Util::Button(T(TKEY("save"), "Save light edits")))
				result = lights.SaveNativeEmitterOverrides() ? Result::Saved : Result::SaveFailed;
			Util::AddTooltip(T(TKEY("save_hint"), "Save all pending light edits to this profile's NativeEmitters.json. The main settings file and shipped catalog stay unchanged."));
		}
		if (result == Result::Saved)
			ImGui::TextDisabled("%s", T(TKEY("saved"), "Light edits saved to this profile."));
		else if (result == Result::SaveFailed)
			Util::Text::WrappedDisabled("%s", T(TKEY("save_error"), "Could not save NativeEmitters.json. Your edits are still in memory."));
		else if (result == Result::InvalidReference)
			Util::Text::WrappedDisabled("%s", T(TKEY("edit_error"), "Could not resolve this light's owning plugin."));
		else if (lights.nativeOverridesDirty)
			ImGui::TextDisabled("%s", T(TKEY("pending"), "Light edits have not been saved."));
		ImGui::PopID();
	}
}
