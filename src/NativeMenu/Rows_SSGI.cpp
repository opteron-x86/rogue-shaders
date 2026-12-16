#include "NativeMenu/NativeMenu.h"

#include "Features/DynamicCubemaps.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceReflections.h"
#include "GIBackendSelection.h"
#include "Globals.h"
#include "I18n/I18n.h"

#include <algorithm>
#include <array>
#include <optional>

#define I18N_KEY_PREFIX "feature.screen_space_gi."

namespace
{
	using Settings = ScreenSpaceGI::Settings;

	struct SSGIRoot
	{
		static Settings& Live() { return globals::features::screenSpaceGI.settings; }
		static Settings Defaults() { return Settings{}; }
	};

	struct SSGIPreset
	{
		uint32_t numSlices;
		uint32_t numSteps;
		std::optional<int> resolutionMode;
		bool enableBlur;
		bool enableGI;
	};

	constexpr std::array<SSGIPreset, 5> kSSGIPresets{ {
		{ 1, 6, std::nullopt, true, false },
		{ 10, 12, 2, true, true },
		{ 4, 8, 1, true, true },
		{ 4, 8, 0, true, true },
		{ 8, 10, 0, true, true },
	} };
	constexpr size_t kSSGICustomIndex = kSSGIPresets.size();

	size_t FindSSGIPresetIndex(const Settings& s)
	{
		for (size_t i = 0; i < kSSGIPresets.size(); ++i) {
			const auto& p = kSSGIPresets[i];
			if (s.NumSlices == p.numSlices && s.NumSteps == p.numSteps && s.EnableBlur == p.enableBlur &&
				s.EnableGI == p.enableGI && (!p.resolutionMode || *p.resolutionMode == s.ResolutionMode))
				return i;
		}
		return kSSGICustomIndex;
	}

	std::vector<std::string> SSGIQualityOptions()
	{
		return {
			T("menu.features.disabled", "Disabled"),
			T(TKEY("ao_only"), "AO only"),
			T(TKEY("low"), "Low"),
			T(TKEY("standard"), "Standard"),
			T(TKEY("extreme"), "Extreme"),
			T(TKEY("reference"), "Reference"),
			T(TKEY("custom"), "Custom"),
		};
	}

	// Option 0 is Disabled, so the presets and Custom sit one past their index.
	float SSGIOption(const Settings& s)
	{
		return s.Enabled ? static_cast<float>(FindSSGIPresetIndex(s) + 1) : 0.0f;
	}

	bool ScreenSpaceSelected()
	{
		return GI::GetSelection().Resolve(REL::Module::IsVR(), globals::features::screenSpaceGI.loaded) == GI::Backend::ScreenSpace;
	}

	float __stdcall GetSSGIQuality()
	{
		return ScreenSpaceSelected() ? static_cast<float>(FindSSGIPresetIndex(SSGIRoot::Live()) + 1) : 0.0f;
	}

	void __stdcall SetSSGIQuality(float v)
	{
		const auto option = static_cast<size_t>(std::clamp<float>(v, 0.0f, static_cast<float>(kSSGICustomIndex + 1)));
		auto& s = SSGIRoot::Live();
		// A nonzero quality explicitly selects SSGI. Disabling an already
		// inactive row must not turn off a different backend.
		if (option != 0 || ScreenSpaceSelected())
			GI::SelectBackend(option != 0 ? GI::Backend::ScreenSpace : GI::Backend::Off);

		// Custom keeps the current values, so it re-enables without losing tuning.
		if (option == 0 || option - 1 >= kSSGIPresets.size())
			return;

		const auto& preset = kSSGIPresets[option - 1];
		s.NumSlices = preset.numSlices;
		s.NumSteps = preset.numSteps;
		if (preset.resolutionMode)
			s.ResolutionMode = *preset.resolutionMode;
		s.EnableBlur = preset.enableBlur;
		s.EnableGI = preset.enableGI;
		globals::features::screenSpaceGI.recompileFlag = true;
	}

	bool __stdcall IsSSGIEditable()
	{
		return NativeMenu::IsFeatureEditable(globals::features::screenSpaceGI.GetShortName());
	}

	float __stdcall GetSSREnabled()
	{
		return globals::features::screenSpaceReflections.settings.Enabled ? 1.0f : 0.0f;
	}

	void __stdcall SetSSREnabled(float v)
	{
		auto& ssr = globals::features::screenSpaceReflections;
		const bool enabled = v != 0.0f;
		if (ssr.settings.Enabled == enabled)
			return;
		ssr.settings.Enabled = enabled;
		ssr.userSettings.Enabled = enabled;
		ssr.queuedEnabledChange = true;
	}

	bool __stdcall IsSSREditable()
	{
		auto& ssr = globals::features::screenSpaceReflections;
		return !ssr.appliedOverlay.active && NativeMenu::IsFeatureEditable(ssr.GetShortName());
	}
}

namespace NativeMenu
{
	std::vector<Row> SSGIRows()
	{
		std::vector<Row> rows;
		if (globals::features::screenSpaceGI.loaded) {
			rows.push_back(Dropdown(T(TKEY("name"), "Screen Space GI"), SSGIQualityOptions(), &GetSSGIQuality, &SetSSGIQuality,
				SSGIOption(Settings{}),
				T(TKEY("description"),
					"Screen Space Global Illumination adds realistic indirect lighting and ambient occlusion to the game. This technique simulates how light bounces off surfaces to illuminate other objects naturally."),
				&IsSSGIEditable));
		}

		if (globals::features::screenSpaceReflections.loaded && globals::features::dynamicCubemaps.loaded) {
			rows.push_back(Checkbox(T("feature.screen_space_reflections.name", "Screen Space Reflections"), &GetSSREnabled, &SetSSREnabled,
				ScreenSpaceReflections::Settings{}.Enabled ? 1.0f : 0.0f,
				T("feature.screen_space_reflections.native_menu_description",
					"Reflects nearby objects on screen in glossy surfaces, falling back to the dynamic cubemaps where rays leave the screen."),
				&IsSSREditable));
		}
		return rows;
	}
}

#undef I18N_KEY_PREFIX
