#include "SceneSettingsManager.h"

#include <array>
#include <cmath>
#include <imgui.h>

#include "SceneSettingsInternal.h"
#include "Utils/Form.h"
#include "Utils/UI.h"

using namespace SceneSettingsInternal;

namespace
{
	std::array<float, 3> Mix(const std::array<float, 3>& a, const std::array<float, 3>& b, float fraction)
	{
		return { std::lerp(a[0], b[0], fraction), std::lerp(a[1], b[1], fraction), std::lerp(a[2], b[2], fraction) };
	}
}

void SceneSettingsManager::DrawWeatherLighting()
{
	// Only keep form IDs. Changing packs or loading a save can replace the entire family map.
	static RE::FormID incoming = 0, outgoing = 0;
	static auto period = TimeOfDayPeriod::Day;
	static float percent = 50.f;
	static bool edit = false;
	if (weatherFamilies.empty() || !ImGui::CollapsingHeader(T("feature.scene_manager.weather_lighting", "Weather lighting"))) {
		edit = false;
		return;
	}
	const auto live = GetSceneWeather();
	const auto current = GetEditingWeatherId();
	const bool mapped = weatherFamilies.contains(current);
	ImGui::PushID("WeatherLighting");
	Util::Text::WrappedDisabled("%s", T("feature.scene_manager.weather_preview_hint",
										  "Compare shared settings before location overrides. The preview uses preset units and leaves the game clock and sky alone."));
	const auto label = [&](RE::FormID id) {
		const auto& family = weatherFamilies.at(id);
		return std::format("{}{}  /  {}", family.name,
			family.exteriorPeer ? T("feature.scene_manager.weather_window_suffix", " (window)") : "", Util::FormIdToSpid(id));
	};
	bool selectLive = false;
	if (mapped) {
		selectLive = Util::Button(T("feature.scene_manager.weather_select_live", "Select current weather"));
		ImGui::SameLine();
		ImGui::TextWrapped("%s", label(current).c_str());
	} else if (const auto profile = GetRoomProfileName(WeatherContext::Get().cell); !profile.empty()) {
		ImGui::Text("%s   %.*s", T("feature.scene_manager.room_profile", "Room profile"), static_cast<int>(profile.size()), profile.data());
		Util::Text::WrappedDisabled("%s", T("feature.scene_manager.room_profile_hint",
											  "The cell profile controls the room. Tagged windows respond to time and the last outdoor sky. Inspect individual lights in Light Limit Fix."));
	} else {
		ImGui::TextDisabled("%s", WeatherContext::Get().interior ?
									  T("feature.scene_manager.weather_room", "Interior settings apply here. No window weather is active.") :
									  T("feature.scene_manager.weather_unmapped", "The current weather has no matching family."));
	}
	if (!weatherFamilies.contains(incoming) || selectLive) {
		incoming = mapped ? current : weatherFamilies.begin()->first;
		outgoing = mapped ? live.previousWeatherId : 0;
		period = mapped ? GetCurrentPeriod() : TimeOfDayPeriod::Day;
		if (period == TimeOfDayPeriod::Count)
			period = TimeOfDayPeriod::Day;
		percent = outgoing && outgoing != incoming && weatherFamilies.contains(outgoing) ? 100.f * live.lerp : 50.f;
		edit = false;
	}

	const auto picker = [&](const char* caption, RE::FormID& selected, bool restrictToIncomingType) {
		if (!ImGui::BeginCombo(caption, label(selected).c_str()))
			return;
		std::vector<std::pair<std::string, RE::FormID>> options;
		for (const auto& [id, family] : weatherFamilies)
			if (!restrictToIncomingType || IsWindowWeather(id) == IsWindowWeather(incoming))
				options.emplace_back(label(id), id);
		std::sort(options.begin(), options.end());
		for (const auto& [name, id] : options) {
			if (ImGui::Selectable(name.c_str(), id == selected)) {
				selected = id;
				edit = false;
			}
			if (id == selected)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	};
	picker(T("feature.scene_manager.weather_to", "Incoming weather"), incoming, false);
	if (!weatherFamilies.contains(outgoing) || IsWindowWeather(outgoing) != IsWindowWeather(incoming)) {
		outgoing = incoming;
		for (const auto& [id, family] : weatherFamilies) {
			if (IsWindowWeather(id) == IsWindowWeather(incoming) && family.name != weatherFamilies.at(incoming).name) {
				outgoing = id;
				break;
			}
		}
	}
	picker(T("feature.scene_manager.weather_from", "Outgoing weather"), outgoing, true);
	if (ImGui::BeginCombo(T("feature.scene_manager.weather_period", "Time of day"), GetPeriodDisplayName(period))) {
		for (auto candidate : kPeriods)
			if (ImGui::Selectable(GetPeriodDisplayName(candidate), candidate == period)) {
				period = candidate;
				edit = false;
			}
		ImGui::EndCombo();
	}
	ImGui::SliderFloat(T("feature.scene_manager.weather_blend", "Incoming weight"), &percent, 0.f, 100.f, "%.0f%%", ImGuiSliderFlags_AlwaysClamp);

	const auto fromWindow = GetWindowTransmission(outgoing);
	const auto toWindow = GetWindowTransmission(incoming);
	if (fromWindow && toWindow) {
		const auto color = Mix(*fromWindow, *toWindow, percent * 0.01f);
		ImGui::TextDisabled("%s   RGB %.2f / %.2f / %.2f", T("feature.scene_manager.window_transmission", "Window transmission"),
			color[0], color[1], color[2]);
		Util::AddTooltip(T("feature.scene_manager.window_transmission_hint",
			"RGB transmission values stored in the weather families, blended at the preview weight."));
	}

	SceneContextId context{ .type = SceneContextType::Weather, .weatherId = incoming };
	if (IsSceneTimeOfDayEnabled(context))
		context.period = period;
	ImGui::Checkbox(T("feature.scene_manager.weather_edit", "Edit incoming values"), &edit);
	if (edit)
		Util::Text::WrappedDisabled("%s", context.period == TimeOfDayPeriod::Count ?
											  T("feature.scene_manager.weather_edit_flat", "Drag a value in the To column to save it for this weather at all hours. Reset removes your override.") :
											  T("feature.scene_manager.weather_edit_period", "Drag a value in the To column to save it for this weather and period. Reset removes your override."));

	// Defer the one edited cell until we finish reading both maps. A change can invalidate either cache.
	const auto& from = BuildWeatherValueGroups(outgoing);
	const auto& to = BuildWeatherValueGroups(incoming);
	const auto slot = static_cast<size_t>(period);
	std::optional<std::pair<SettingIdentity, float>> change;
	std::optional<size_t> reset;
	if (ImGui::BeginTable("##CompareWeather", edit ? 5 : 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_SizingStretchProp)) {
		ImGui::TableSetupColumn(T("feature.scene_manager.weather_control", "Setting"), ImGuiTableColumnFlags_WidthStretch, 3.5f);
		ImGui::TableSetupColumn(T("feature.scene_manager.weather_outgoing", "From"), ImGuiTableColumnFlags_WidthStretch, 1.f);
		ImGui::TableSetupColumn(T("feature.scene_manager.weather_incoming", "To"), ImGuiTableColumnFlags_WidthStretch, 1.3f);
		ImGui::TableSetupColumn(T("feature.scene_manager.weather_preview", "Preview"), ImGuiTableColumnFlags_WidthStretch, 1.2f);
		if (edit)
			ImGui::TableSetupColumn("##Reset", ImGuiTableColumnFlags_WidthStretch, 1.f);
		ImGui::TableHeadersRow();
		int row = 0;
		for (const auto& [address, values] : to) {
			auto other = from.find(address);
			if (other == from.end() || !other->second[slot] || !values[slot] ||
				!other->second[slot]->is_number_float() || !values[slot]->is_number_float())
				continue;
			const auto& [feature, path, key] = address;
			const auto* setting = FindAllowedCatalogSetting(feature, path, key, true);
			if (!setting)
				continue;
			const auto& start = *other->second[slot];
			float end = values[slot]->get<float>();
			++row;
			ImGui::PushID(setting);
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextWrapped("%s", GetSceneSettingDisplayName(feature, path, key).c_str());
			Util::AddTooltip(GetFeatureDisplayName(feature).c_str());
			ImGui::TableNextColumn();
			ImGui::Text("%.4g", start.get<float>());
			ImGui::TableNextColumn();
			const auto user = edit ? FindContextUserEntry(context, feature, path, key) : std::nullopt;
			const bool inactive = user && (GetContextEntries(context)[*user].paused || GetContextEntries(context)[*user].deleted);
			if (edit && !inactive && setting->hasNumericBounds && setting->minimumValue < setting->maximumValue) {
				const auto low = static_cast<float>(setting->minimumValue);
				const auto high = static_cast<float>(setting->maximumValue);
				ImGui::SetNextItemWidth(-1.f);
				if (ImGui::DragFloat("##Value", &end, (high - low) / 2000.f, low, high, "%.4f", ImGuiSliderFlags_AlwaysClamp) &&
					std::isfinite(end))
					change = { address, end };
				if (ImGui::IsItemActive())
					HoldDeferredSceneChanges();
			} else {
				ImGui::Text("%.4g", end);
			}
			ImGui::TableNextColumn();
			ImGui::Text("%.4g", SceneBlend::Interpolate(start, end, percent / 100.f).get<float>());
			if (edit) {
				ImGui::TableNextColumn();
				if (user && !inactive && ImGui::SmallButton(T("feature.scene_manager.weather_reset", "Reset")))
					reset = user;
			}
			ImGui::PopID();
		}
		ImGui::EndTable();
		if (!row)
			ImGui::TextDisabled("%s", T("feature.scene_manager.weather_no_shared", "No shared numeric values for this pair and period."));
	}
	ImGui::PopID();

	if (reset) {
		RemoveContextSetting(context, *reset);
	} else if (change) {
		const auto& [feature, path, key] = change->first;
		auto index = FindContextUserEntry(context, feature, path, key);
		if (!index)
			index = AddContextSetting(context, feature, path, key, true);
		if (index) {
			const EntryValueUpdate update{ *index, change->second };
			UpdateContextEntryValues(context, { &update, 1 }, true);
		}
	}
}
