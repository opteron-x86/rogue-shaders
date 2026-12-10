#include "ColorGrading.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

#include "ColorSpace.h"
#include "Features/HDRDisplay.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "OpenDRTIo.h"

#include <DDSTextureLoader.h>
#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include <numbers>

#include "IconsFontAwesome5.h"
#include "IconsTabler.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/MenuIcons.h"

#define I18N_KEY_PREFIX "feature.post_processing.color_grading."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ColorGrading::Settings,
	skipLDR,
	skipLUT,
	slope,
	power,
	cdlOffset,
	lift,
	gamma,
	gain,
	inOutGamma,
	oklchSaturation,
	oklchColorMixer,
	contrast,
	pivot,
	exposureTemperatureTint,
	shadowsGain,
	midtonesGain,
	highlightsGain,
	shadowsHighlightsRange,
	shadowsOffset,
	midtonesOffset,
	highlightsOffset,
	skinProtection,
	skinHueCenter,
	skinHueWidth,
	skinChromaLimit,
	useOpenDrt,
	currentTonemapper,
	tonemapParams,
	gameCinematicBlend,
	gameFadeBlend,
	gameTintBlend,
	useLog,
	logType,
	invertLog,
	enableTonemap,
	enableAutoHDR,
	processColorSpace)

template <int num = 1>
bool exposureSlider(float* val)
{
	float tempVal[num];
	for (int i = 0; i < num; i++)
		tempVal[i] = log2(val[i]);

	bool retval;
	if constexpr (num == 1)
		retval = ImGui::SliderFloat(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");
	else if constexpr (num == 2)
		retval = Util::ShiftSlider<2>(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");
	else if constexpr (num == 3)
		retval = Util::ShiftSlider<3>(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");
	else if constexpr (num == 4)
		retval = Util::ShiftSlider<4>(T(TKEY("exposure"), "Exposure"), tempVal, -4.f, 4.f, "%+.2f EV");

	for (int i = 0; i < num; i++)
		val[i] = exp2(tempVal[i]);

	return retval;
}

// Wraps Util::ShiftSlider<3> in InterceptFloat3 when a Scene Manager or baseline scope is armed,
// so Shift-dragging edits all three RGB components in the bound holding buffer rather than writing
// only component 0 through the SliderFloat detour and mutating the feature's base settings.
bool colorGradingShiftSlider(const char* label, float* val, float vMin, float vMax, const char* format = "%.3f")
{
	if (!SceneWidgetInterceptor::GetArmedContext())
		return Util::ShiftSlider<3>(label, val, vMin, vMax, format);
	return SceneWidgetInterceptor::InterceptFloat3(label, val, [&](float* bound) {
		return Util::ShiftSlider<3>(label, bound, vMin, vMax, format);
	});
}

void drawHDRStatus()
{
	auto& hdr = globals::features::hdrDisplay;
	if (hdr.loaded && hdr.settings.enableHDR) {
		Icons::Text(Icons::TI(ICON_TI_CHECK));
		ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
		ImGui::TextColored(Util::Colors::GetSuccess(), "%s",
			T("feature.post_processing.color_grading.hdr_output_active", "HDR Output Active"));
		ImGui::Text(T("feature.post_processing.color_grading.paper_white_nits_from_hdr_settings", "Paper White: %.0f nits (from HDR settings)"), static_cast<float>(hdr.settings.hdrPaperWhite));
		ImGui::Text(T("feature.post_processing.color_grading.peak_brightness_nits_from_hdr_settings", "Peak Brightness: %.0f nits (from HDR settings)"), static_cast<float>(hdr.settings.hdrPeakNits));
	} else {
		ImGui::TextColored(Util::Colors::GetDisabled(), "%s", T("feature.post_processing.color_grading.sdr_output_hdr_display_not_enabled", "SDR Output (HDR Display not enabled)"));
	}
}

namespace
{
	constexpr float kDegToRad = std::numbers::pi_v<float> / 180.f;

	/** @brief A finite value clamped into [lo, hi], or the fallback when the input is NaN/Inf. */
	float SanitizeFloat(float value, float fallback, float lo, float hi)
	{
		return std::isfinite(value) ? std::clamp(value, lo, hi) : fallback;
	}

	/**
	 * @brief Packs the skin-tone qualifier for ColorCB: strength, hue centre and half-width in radians,
	 *        and the relative chroma (C / L) limit. Ranges mirror the UI sliders, so hand-edited JSON
	 *        cannot feed the shader a zero-width or negative window.
	 */
	float4 MakeSkinProtectionParams(const ColorGrading::Settings& s)
	{
		const float strength = SanitizeFloat(s.skinProtection, 0.f, 0.f, 1.f);
		const float hueCenter = SanitizeFloat(s.skinHueCenter, 42.f, 0.f, 360.f);
		const float hueWidth = SanitizeFloat(s.skinHueWidth, 25.f, 5.f, 90.f);
		const float chromaLimit = SanitizeFloat(s.skinChromaLimit, 0.25f, 0.05f, 1.f);
		return float4{ strength, hueCenter * kDegToRad, hueWidth * kDegToRad, chromaLimit };
	}
}

// Profjack Design
struct TonemapperInfo
{
	std::string_view name;
	std::string_view func_name;
	std::string_view desc;
	int nativeInputSpace;      // color space the tonemapper expects as input
	int nativeOutputSpace;     // color space the tonemapper produces as output
	bool supportsHDR;          // whether this tonemapper supports HDR output
	int nativeInputSpaceHDR;   // input color space index when HDR is active
	int nativeOutputSpaceHDR;  // output color space index when HDR is active

	using CTP = std::array<float4, 2>;
	std::function<void(CTP&)> draw_settings_func;
	CTP default_settings;

	CTP cached_settings;

	static auto& GetTonemappers()
	{
		using f4 = float4;
		static std::vector<TonemapperInfo> tonemappers = {
			{ "Reinhard"sv, "Reinhard"sv,
				T(TKEY("tonemapper.reinhard.description"), "Mapping proposed in \"Photographic Tone Reproduction for Digital Images\" by Reinhard et al. 2002."), 0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Reinhard Extended"sv, "ReinhardExt"sv,
				T(TKEY("tonemapper.reinhard_extended.description"),
					"Extended mapping proposed in \"Photographic Tone Reproduction for Digital Images\" by Reinhard et al. 2002. "
					"An additional user parameter specifies the smallest luminance that is mapped to 1, which allows high luminances to burn out."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("white_point"), "White Point"), &params[0].y, 0.f, 10.f, "%.2f"); },
				{ f4{ 1.f, 2.f, 0.f, 0.f } } },

			{ "Hejl Burgess-Dawson Filmic"sv, "HejlBurgessDawsonFilmic"sv,
				T(TKEY("tonemapper.hejl_burgess_dawson_filmic.description"),
					"Variation of the Hejl and Burgess-Dawson filmic curve done by Graham Aldridge. "
					"See his blog post about \"Approximating Film with Tonemapping\"."),
				0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Aldridge Filmic"sv, "AldridgeFilmic"sv,
				T(TKEY("tonemapper.aldridge_filmic.description"),
					"Variation of the Hejl and Burgess-Dawson filmic curve done by Graham Aldridge. "
					"See his blog post about \"Approximating Film with Tonemapping\"."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("cutoff"), "Cutoff"), &params[0].y, 0.f, .5f, "%.2f"); },
				{ f4{ 1.f, .19f, 0.f, 0.f } } },

			{ "Lottes Filmic/AMD Curve"sv, "LottesFilmic"sv,
				T(TKEY("tonemapper.lottes_filmic.description"),
					"Filmic curve by Timothy Lottes, described in his GDC talk \"Advanced Techniques and Optimization of HDR Color Pipelines\". "
					"Also known as the \"AMD curve\"."),
				0, 0, true, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("contrast"), "Contrast"), &params[0].y, 1.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("shoulder"), "Shoulder"), &params[0].z, 0.01f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("maximum_hdr_value"), "Maximum HDR Value"), &params[0].w, 1.f, 10.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("input_mid_level"), "Input Mid-Level"), &params[1].x, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("output_mid_level"), "Output Mid-Level"), &params[1].y, 0.f, 1.f, "%.2f");
					drawHDRStatus(); },
				{ f4{ 1.f, 1.6f, 0.977f, 8.f }, f4{ 0.18f, 0.267f, 0.f, 0.f } } },

			{ "Day Filmic/Insomniac Curve"sv, "DayFilmic"sv,
				T(TKEY("tonemapper.day_filmic.description"),
					"Filmic curve by Mike Day, described in his document \"An efficient and user-friendly tone mapping operator\". "
					"Also known as the \"Insomniac curve\"."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("black_point"), "Black Point"), &params[0].y, 0.f, 5.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("white_point"), "White Point"), &params[0].z, 0.f, 5.f, "%.2f");

					ImGui::SliderFloat(T(TKEY("cross_over_point"), "Cross-over Point"), &params[0].w, 0.f, 5.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("cross_over_point_tooltip"), "Point where the toe and shoulder are pieced together into a single curve."));
					ImGui::SliderFloat(T(TKEY("shoulder_strength"), "Shoulder Strength"), &params[1].x, 0.f, 1.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("shoulder_strength_tooltip"), "Amount of blending between a straight-line curve and a purely asymptotic curve for the shoulder."));
					ImGui::SliderFloat(T(TKEY("toe_strength"), "Toe Strength"), &params[1].y, 0.f, 1.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("toe_strength_tooltip"), "Amount of blending between a straight-line curve and a purely asymptotic curve for the toe.")); },
				{ f4{ 1.f, 0.f, 2.f, 0.3f }, f4{ 0.8f, 0.7f, 0.f, 0.f } } },

			{ "Uchimura/Grand Turismo Curve"sv, "UchimuraFilmic"sv,
				T(TKEY("tonemapper.uchimura_filmic.description"),
					"Filmic curve by Hajime Uchimura, described in his CEDEC talk \"HDR Theory and Practice\". Characterised by its middle linear section. "
					"Also known as the \"Gran Turismo curve\"."),
				0, 0, true, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("max_brightness"), "Max Brightness"), &params[0].y, 0.01f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("contrast"), "Contrast"), &params[0].z, 0.f, 5.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("linear_section_start"), "Linear Section Start"), &params[0].w, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("linear_section_length"), "Linear Section Length"), &params[1].x, .01f, .99f, "%.2f");
					ImGui::SliderFloat(T(TKEY("black_tightness_shape"), "Black Tightness Shape"), &params[1].y, 1.f, 3.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("black_tightness_offset"), "Black Tightness Offset"), &params[1].z, 0.f, 1.f, "%.2f");
					drawHDRStatus(); },
				{ f4{ 1.f, 1.f, 1.f, .22f }, f4{ 0.4f, 1.33f, 0.f, 0.f } } },

			{ "AgX Minimal"sv, "AgxMinimal"sv,
				T(TKEY("tonemapper.agx_minimal.description"),
					"Minimal version of Troy Sobotka's AgX using a 6th order polynomial approximation. "
					"Originally created by bwrensch, and improved by Troy Sobotka. Internally uses AgX input transform."),
				0, 0, false, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("slope"), "Slope"), &params[0].y, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("power"), "Power"), &params[0].z, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("offset"), "Offset"), &params[0].w, -1.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("saturation"), "Saturation"), &params[1].x, 0.f, 2.f, "%.2f"); },
				{ f4{ 1.f, 1.f, 1.f, 0.f }, f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Melon"sv, "MelonTonemap"sv,
				T(TKEY("tonemapper.melon.description"), "Tonemapper designed by TripleMelon to fix the ACES issue of intense colour being shifted."), 0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "Kajiya"sv, "KajiyaTonemap"sv,
				T(TKEY("tonemapper.kajiya.description"), "Tonemapper designed by Tomasz Stachowiak/Embark for their real time ray tracing engine Kajiya."), 0, 0, false, 0, 0,
				[](CTP& params) { exposureSlider(&params[0].x); },
				{ f4{ 1.f, 0.f, 0.f, 0.f } } },

			{ "GT7"sv, "GT7ToneMapping"sv,
				T(TKEY("tonemapper.gt7.description"), "Tonemapper designed for Gran Turismo 7."), 2, 2, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					drawHDRStatus();
				},
				{ f4{ 1.f, 0.f, 1000.f, 0.f } } },

			{ "PsychoV"sv, "PsychoVTonemap"sv,
				T(TKEY("tonemapper.psychov.description"), "PsychoV 30 tonemapper by Carlos Lopez, from RenoDX."),
				0, 0, true, 0, 0,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("highlights"), "Highlights"), &params[0].y, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("shadows"), "Shadows"), &params[0].z, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("contrast"), "Contrast"), &params[0].w, 0.01f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("saturation"), "Saturation"), &params[1].x, 0.f, 2.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("cone_response"), "Cone Response"), &params[1].y, 0.f, 2.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("cone_response_tooltip"), "Scales the per-cone response contrast."));
					ImGui::SliderFloat(T(TKEY("gamut_compression"), "Gamut Compression"), &params[1].z, 0.f, 1.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("gamut_compression_tooltip"), "0 bypasses gamut mapping; 1 applies the full display-gamut projection."));
					ImGui::SliderFloat(T(TKEY("compression"), "Compression"), &params[1].w, 0.f, 2.f, "%.2f");
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(T(TKEY("compression_tooltip"), "Finite-response compression power. 0 selects automatic compression; positive values select a manual power."));
					drawHDRStatus();
				},
				{ f4{ 1.f, 1.f, 1.f, 1.f }, f4{ 1.f, 1.f, 1.f, 1.f } } },

			{ "Neutwo"sv, "NeutwoTonemap"sv,
				T(TKEY("tonemapper.neutwo.description"), "Neutwo tonemapper by Carlos Lopez, from RenoDX."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("clip_point"), "Clip Point"), &params[0].y, 1.f, 100.f, "%.2f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 100.f, 0.f, 0.f } } },

			{ "ACES"sv, "ACESTonemap"sv,
				T(TKEY("tonemapper.aces.description"), "ACES RRT+ODT tonemapper implementation from RenoDX."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("min_luminance"), "Min Luminance"), &params[0].y, 0.0001f, 1.f, "%.4f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 0.0001f, 0.f, 0.f } } },

			{ "Frostbite"sv, "FrostbiteTonemap"sv,
				T(TKEY("tonemapper.frostbite.description"), "Frostbite HDR display mapping implementation from RenoDX, based on EA's Frostbite color grading and display presentation work."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("rolloff_start"), "Rolloff Start"), &params[0].y, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("saturation_boost"), "Saturation Boost"), &params[0].z, 0.f, 1.f, "%.2f");
					ImGui::SliderFloat(T(TKEY("hue_correction"), "Hue Correction"), &params[0].w, 0.f, 1.f, "%.2f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 0.25f, 0.3f, 0.6f } } },

			{ "Hermite Spline"sv, "HermiteSplineTonemap"sv,
				T(TKEY("tonemapper.hermite_spline.description"), "Hermite spline tonemapper by Musa, from RenoDX."),
				0, 0, true, 2, 2,
				[](CTP& params) {
					exposureSlider(&params[0].x);
					ImGui::SliderFloat(T(TKEY("white_clip"), "White Clip"), &params[0].y, 1.f, 500.f, "%.2f");
					drawHDRStatus();
				},
				{ f4{ 1.f, 100.f, 0.f, 0.f } } }
		};

		static std::once_flag flag;
		std::call_once(flag,
			[&]() {
				for (auto& t : tonemappers)
					t.cached_settings = t.default_settings;
			});

		return tonemappers;
	}

	static void GetDefaultParams(int& tonemapperType, CTP& params)
	{
		auto& tonemappers = GetTonemappers();
		if (auto it = std::ranges::find_if(tonemappers, [&](TonemapperInfo& x) { return "GT7"sv == x.name; });
			it != tonemappers.end()) {
			tonemapperType = (int)(it - tonemappers.begin());
			params = it->default_settings;
		} else
			logger::error("Somehow, the default settings are invalid. Please contact the author.");
	}
};

void ColorGrading::DrawSettings()
{
	ImGui::SeparatorText(T(TKEY("color_grading"), "Color Grading"));
	{
		ImGui::SliderFloat(T(TKEY("input_gamma"), "Input Gamma"), &settings.inOutGamma.z, 0.f, 3.f, "%.3f");
		ImGui::SliderFloat(T(TKEY("output_gamma"), "Output Gamma"), &settings.inOutGamma.w, 0.f, 3.f, "%.3f");

		ImGui::Spacing();
		ImGui::TextDisabled("%s", T(TKEY("pre_tonemapping_settings"), "Pre-Tonemapping Settings"));
		if (ImGui::TreeNode(T(TKEY("exposure_temperature_tint"), "Exposure/Temperature/Tint"))) {
			exposureSlider(&settings.exposureTemperatureTint.x);
			ImGui::SliderFloat(T(TKEY("temperature"), "Temperature"), &settings.exposureTemperatureTint.y, 10.f, 150.f, "%1.f00K");
			ImGui::SliderFloat(T(TKEY("tint"), "Tint"), &settings.exposureTemperatureTint.z, -1.f, 1.f, "%.3f");
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("asc_cdl"), "ASC CDL"))) {
			colorGradingShiftSlider(T(TKEY("slope"), "Slope"), &settings.slope.x, 0.f, 2.f, "%.2f");
			colorGradingShiftSlider(T(TKEY("power"), "Power"), &settings.power.x, 0.f, 2.f, "%.2f");
			colorGradingShiftSlider(T(TKEY("offset"), "Offset"), &settings.cdlOffset.x, -1.f, 1.f, "%.2f");
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("oklch_saturation"), "OKLCH Saturation"))) {
			ImGui::SliderFloat(T(TKEY("saturation"), "Saturation"), &settings.oklchSaturation.x, 0.f, 2.f, "%.3f");
			ImGui::SliderFloat(T(TKEY("vibrance"), "Vibrance"), &settings.oklchSaturation.y, 0.f, 3.f, "%.3f");
			ImGui::SliderFloat(T(TKEY("hue_shift"), "Hue Shift"), &settings.oklchSaturation.z, -1.f, 1.f, "%.3f");
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("oklch_color_mixer"), "OKLCH Color Mixer"))) {
			Util::SettingHint(T(TKEY("oklch_color_mixer_tooltip"), "Adjust brightness, vibrance and hue shift of specific hues in the perceptually uniform OKLCH space."), false);
			constexpr std::array<ImColor, 7> hues = { {
				{ 255, 0, 0 },
				{ 182, 124, 1 },
				{ 87, 159, 0 },
				{ 0, 161, 145 },
				{ 0, 149, 217 },
				{ 133, 100, 255 },
				{ 255, 35, 189 },
			} };
			static int hueId = 0;
			if (ImGui::BeginTable("##HueTable", 7)) {
				for (int i = 0; i < 7; i++) {
					ImGui::TableNextColumn();

					ImGui::PushID(i);
					ImGui::PushStyleColor(ImGuiCol_Text, hues[i].Value);
					{
						Icons::FontGuard font(Icons::Family::FontAwesome);
						ImGui::RadioButton(ICON_FA_SQUARE, &hueId, i);
					}
					ImGui::PopStyleColor();
					ImGui::PopID();
				}
				ImGui::EndTable();
			}
			ImGui::SliderFloat(T(TKEY("hue_shift"), "Hue Shift"), &settings.oklchColorMixer[hueId].x, -1.f, 1.f, "%.3f");
			ImGui::SliderFloat(T(TKEY("vibrance"), "Vibrance"), &settings.oklchColorMixer[hueId].y, 0.f, 3.f, "%.3f");
			ImGui::SliderFloat(T(TKEY("brightness"), "Brightness"), &settings.oklchColorMixer[hueId].z, -1.f, 1.f, "%.3f");
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("shadows_midtones_highlights"), "Shadows/Midtones/Highlights"))) {
			colorGradingShiftSlider(T(TKEY("shadows_gain"), "Shadows Gain"), &settings.shadowsGain.x, 0.f, 2.f, "%.3f");
			colorGradingShiftSlider(T(TKEY("shadows_offset"), "Shadows Offset"), &settings.shadowsOffset.x, -0.5f, 0.5f, "%.3f");
			colorGradingShiftSlider(T(TKEY("midtones_gain"), "Midtones Gain"), &settings.midtonesGain.x, 0.f, 2.f, "%.3f");
			colorGradingShiftSlider(T(TKEY("midtones_offset"), "Midtones Offset"), &settings.midtonesOffset.x, -0.5f, 0.5f, "%.3f");
			colorGradingShiftSlider(T(TKEY("highlights_gain"), "Highlights Gain"), &settings.highlightsGain.x, 0.f, 2.f, "%.3f");
			colorGradingShiftSlider(T(TKEY("highlights_offset"), "Highlights Offset"), &settings.highlightsOffset.x, -0.5f, 0.5f, "%.3f");
			ImGui::InputFloat2(T(TKEY("shadows_start_end"), "Shadows Start/End"), &settings.shadowsHighlightsRange.x, "%.3f");
			ImGui::InputFloat2(T(TKEY("highlights_start_end"), "Highlights Start/End"), &settings.shadowsHighlightsRange.z, "%.3f");
			ImGui::TreePop();
		}

		if (ImGui::TreeNode(T(TKEY("contrast"), "Contrast"))) {
			colorGradingShiftSlider(T(TKEY("contrast"), "Contrast"), &settings.contrast.x, 0.f, 2.f, "%.3f");
			colorGradingShiftSlider(T(TKEY("pivot"), "Pivot"), &settings.pivot.x, 0.f, 1.f, "%.3f");
			ImGui::TreePop();
		}

		ImGui::Spacing();
		ImGui::TextDisabled("%s", T(TKEY("post_tonemapping_settings"), "Post-Tonemapping Settings"));
		if (ImGui::TreeNode(T(TKEY("lift_gamma_gain"), "Lift Gamma Gain"))) {
			ImGui::DragFloat4(T(TKEY("lift"), "Lift"), &settings.lift.x, 1e-3f, -1.f, 1.f, "%.3f");
			ImGui::DragFloat4(T(TKEY("gamma"), "Gamma"), &settings.gamma.x, 1e-3f, -1.5f, 1.5f, "%.3f");
			ImGui::DragFloat4(T(TKEY("gain"), "Gain"), &settings.gain.x, 1e-3f, 0.f, 2.f, "%.3f");
			ImGui::TreePop();
		}

		ImGui::Spacing();
		ImGui::TextDisabled("%s", T(TKEY("qualifiers"), "Qualifiers"));
		if (ImGui::TreeNode(T(TKEY("skin_tone_protection"), "Skin Tone Protection"))) {
			Util::SettingHint(T(TKEY("skin_tone_protection_hint"),
								  "Keeps natural skin hue and saturation through aggressive OKLCH, CDL, Shadows/Midtones/Highlights, LUT and tonemapper looks. "
								  "Baked into the 64^3 grading LUT, so it adds no per-pixel cost unless Skip LUT is enabled."),
				false);
			ImGui::SliderFloat(T(TKEY("skin_protection"), "Protection"), &settings.skinProtection, 0.f, 1.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("skin_protection_tooltip"), "0 = off. 1 = skin tones keep their pre-grade OKLCH hue and relative chroma; lightness still follows the grade."));
			ImGui::SliderFloat(T(TKEY("skin_hue_center"), "Skin Hue"), &settings.skinHueCenter, 0.f, 360.f, "%.0f deg");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("skin_hue_center_tooltip"), "OKLCH hue of the protected skin line. Human skin of every complexion sits near 40-60 degrees."));
			ImGui::SliderFloat(T(TKEY("skin_hue_width"), "Hue Width"), &settings.skinHueWidth, 5.f, 90.f, "%.0f deg");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("skin_hue_width_tooltip"), "Half-width of the smooth hue falloff around the skin line."));
			ImGui::SliderFloat(T(TKEY("skin_chroma_limit"), "Chroma Limit"), &settings.skinChromaLimit, 0.05f, 1.f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted(T(TKEY("skin_chroma_limit_tooltip"), "Highest relative chroma (OKLCH C / L) still treated as skin. Lower values leave saturated oranges and reds free to be graded."));
			ImGui::TreePop();
		}
	}

	ImGui::SeparatorText(T(TKEY("tonemapping"), "Tonemapping"));
	ImGui::Checkbox(T(TKEY("enable_tonemapping"), "Enable Tonemapping"), &settings.enableTonemap);
	if (settings.enableTonemap) {
		auto& hdrRef = globals::features::hdrDisplay;
		const bool hdrActive = hdrRef.loaded && hdrRef.settings.enableHDR;

		if (ImGui::Checkbox(T(TKEY("use_open_drt"), "Use OpenDRT"), &settings.useOpenDrt))
			recompileFlag = true;

		if (settings.useOpenDrt) {
			ImGui::PushID("OpenDRT");
			OpenDRTDrawSettings(
				settings.odrtConfig,
				hdrActive,
				static_cast<float>(hdrRef.settings.hdrPaperWhite),
				static_cast<float>(hdrRef.settings.hdrPeakNits));
			ImGui::PopID();
		} else {
			auto& tonemappers = TonemapperInfo::GetTonemappers();

			ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
			if (ImGui::BeginCombo(T(TKEY("tonemapper"), "Tonemapper"), tonemappers[tonemapperType].name.data(), ImGuiComboFlags_HeightLargest)) {
				for (int i = 0; i < (int)tonemappers.size(); ++i) {
					ImGui::PushID(i);
					const bool selected = i == tonemapperType;
					const bool supportsHDR = tonemappers[i].supportsHDR;
					const char* tonemapperName = tonemappers[i].name.data();

					const float gap = ImGui::GetStyle().ItemInnerSpacing.x;
					const ImVec2 nameSize = ImGui::CalcTextSize(tonemapperName);
					const float badgeW = Util::MeasureHdrSdrCapabilityPillWidth(supportsHDR);
					const float rowW = nameSize.x + gap + badgeW;

					if (Util::Selectable("##tm", selected, 0, ImVec2(rowW, 0))) {
						tonemappers[tonemapperType].cached_settings = settings.tonemapParams;
						settings.tonemapParams = tonemappers[i].cached_settings;
						tonemapperType = i;
						recompileFlag = true;
					}

					{
						const ImVec2 min = ImGui::GetItemRectMin();
						const float rowH = ImGui::GetItemRectSize().y;
						const float textY = min.y + (rowH - nameSize.y) * 0.5f;
						ImGui::GetWindowDrawList()->AddText(ImVec2(min.x, textY), ImGui::GetColorU32(ImGuiCol_Text), tonemapperName);
						Util::DrawHdrSdrCapabilityPillAt(ImVec2(min.x + nameSize.x + gap, min.y), rowH, supportsHDR);
					}

					if (selected)
						ImGui::SetItemDefaultFocus();

					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::Text(tonemappers[i].desc.data());
					ImGui::PopID();
				}
				ImGui::EndCombo();
			}
			ImGui::EndDisabled();
			ImGui::SameLine(0.0f, ImGui::GetStyle().ItemInnerSpacing.x);
			Util::DrawHdrSdrCapabilityPill(tonemappers[tonemapperType].supportsHDR);
			Util::SettingHint(tonemappers[tonemapperType].desc.data(), false);
			ImGui::Spacing();

			// SDR-only tonemappers need AutoHDR to recover peak highlights on an HDR display.
			if (hdrActive && !tonemappers[tonemapperType].supportsHDR) {
				ImGui::Checkbox(T(TKEY("enable_auto_hdr"), "Enable AutoHDR"), &settings.enableAutoHDR);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted(T(TKEY("enable_auto_hdr_tooltip"),
						"This tonemapper outputs SDR (0-1). AutoHDR expands highlights toward your HDR peak brightness. "
						"Disable if you prefer a strictly SDR look on an HDR display."));
				ImGui::Spacing();
			}

			ImGui::BeginDisabled(SceneWidgetInterceptor::IsArmed());
			if (Util::LabeledButton("##ResetTonemapper", Icons::TI(MenuIcons::kRestore), T(TKEY("reset"), "Reset")))
				settings.tonemapParams = tonemappers[tonemapperType].default_settings;
			ImGui::EndDisabled();
			Util::AddTooltip(T(TKEY("reset_tooltip"), "Reset this tonemapper's settings to their defaults."));
			ImGui::Spacing();

			ImGui::PushID(tonemapperType);
			tonemappers[tonemapperType].draw_settings_func(settings.tonemapParams);
			ImGui::PopID();
		}

		// Tonemapping curve visualization (GPU-evaluated, RGB overlay)
		if (ImGui::TreeNode(T(TKEY("curve_preview"), "Curve Preview"))) {
			curveReadbackRequested = true;
			curveReadbackRequestFrame = static_cast<int64_t>(globals::state->frameCount);

			if (settings.skipLUT) {
				ImGui::TextDisabled(T(TKEY("curve_preview_requires_lut"), "Enable LUT generation to see curve preview (uncheck 'Skip LUT')"));
			} else {
				// Determine Y-axis max from data
				float yMax = 1.f;
				if (hdrActive) {
					for (int i = 0; i < CurveSamples; i++) {
						yMax = std::max({ yMax, curveR[i], curveG[i], curveB[i] });
					}
					yMax = std::ceil(yMax * 2.f) / 2.f;  // round up to nearest 0.5
					yMax = std::max(yMax, 1.f);
				}

				// Plot area
				float plotW = ImGui::GetContentRegionAvail().x;
				float plotH = 180.f;
				ImVec2 canvasPos = ImGui::GetCursorScreenPos();
				ImVec2 canvasSize = { plotW, plotH };
				ImGui::InvisibleButton("##curve_canvas", canvasSize);
				bool hovered = ImGui::IsItemHovered();

				auto* dl = ImGui::GetWindowDrawList();

				// Background
				dl->AddRectFilled(canvasPos, { canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y }, ImGui::GetColorU32(IM_COL32(20, 20, 20, 255)));
				dl->AddRect(canvasPos, { canvasPos.x + canvasSize.x, canvasPos.y + canvasSize.y }, ImGui::GetColorU32(IM_COL32(80, 80, 80, 255)));

				// Grid lines
				auto gridColor = ImGui::GetColorU32(IM_COL32(50, 50, 50, 255));
				for (int g = 1; g <= 3; g++) {
					float gy = canvasPos.y + canvasSize.y * (1.f - (float)g / 4.f);
					dl->AddLine({ canvasPos.x, gy }, { canvasPos.x + canvasSize.x, gy }, gridColor);
				}
				// Vertical grid at input = 1.0
				{
					float gx = canvasPos.x + canvasSize.x * (1.f / CurveMaxInput);
					dl->AddLine({ gx, canvasPos.y }, { gx, canvasPos.y + canvasSize.y }, gridColor);
				}

				// Identity line (input = output, clamped to plot range)
				{
					float identityEndX = std::min(1.f, yMax) / CurveMaxInput;  // where identity line hits yMax
					float x0 = canvasPos.x;
					float y0 = canvasPos.y + canvasSize.y;
					float x1 = canvasPos.x + canvasSize.x * identityEndX;
					float y1 = canvasPos.y + canvasSize.y * (1.f - std::min(1.f, yMax) / yMax);
					dl->AddLine({ x0, y0 }, { x1, y1 }, ImGui::GetColorU32(IM_COL32(80, 80, 80, 128)));
				}

				// Draw RGB curves
				auto drawCurve = [&](const std::array<float, CurveSamples>& data, ImU32 color) {
					for (int i = 0; i < CurveSamples - 1; i++) {
						float x0 = canvasPos.x + canvasSize.x * ((float)i / (CurveSamples - 1));
						float x1 = canvasPos.x + canvasSize.x * ((float)(i + 1) / (CurveSamples - 1));
						float y0 = canvasPos.y + canvasSize.y * (1.f - std::clamp(data[i] / yMax, 0.f, 1.f));
						float y1 = canvasPos.y + canvasSize.y * (1.f - std::clamp(data[i + 1] / yMax, 0.f, 1.f));
						dl->AddLine({ x0, y0 }, { x1, y1 }, ImGui::GetColorU32(color), 1.5f);
					}
				};

				drawCurve(curveR, IM_COL32(220, 60, 60, 255));
				drawCurve(curveG, IM_COL32(60, 200, 60, 255));
				drawCurve(curveB, IM_COL32(80, 80, 240, 255));

				// Hover tooltip with Pre/Post values
				if (hovered) {
					ImVec2 mousePos = ImGui::GetMousePos();
					float t = std::clamp((mousePos.x - canvasPos.x) / canvasSize.x, 0.f, 1.f);
					int idx = std::clamp((int)(t * (CurveSamples - 1)), 0, CurveSamples - 1);
					float preValue = t * CurveMaxInput;

					// Vertical cursor line
					dl->AddLine({ mousePos.x, canvasPos.y }, { mousePos.x, canvasPos.y + canvasSize.y }, ImGui::GetColorU32(IM_COL32(200, 200, 200, 100)));

					ImGui::BeginTooltip();
					ImGui::Text(T(TKEY("curve_preview_pre"), "Pre:  %.3f"), preValue);
					ImGui::TextColored(ImVec4(0.9f, 0.25f, 0.25f, 1), T(TKEY("curve_preview_post_r"), "Post R: %.3f"), curveR[idx]);
					ImGui::TextColored(ImVec4(0.25f, 0.8f, 0.25f, 1), T(TKEY("curve_preview_post_g"), "Post G: %.3f"), curveG[idx]);
					ImGui::TextColored(ImVec4(0.35f, 0.35f, 0.95f, 1), T(TKEY("curve_preview_post_b"), "Post B: %.3f"), curveB[idx]);
					ImGui::EndTooltip();
				}

				// Axis labels
				ImGui::TextDisabled(T(TKEY("curve_preview_axis"), "Pre: 0 - %.1f (HDR linear)  |  Post: 0 - %.1f%s"), CurveMaxInput, yMax, hdrActive ? T(TKEY("curve_preview_hdr_suffix"), " (HDR)") : "");
			}
			ImGui::TreePop();
		} else {
			curveReadbackRequested = false;
		}
	}

	ImGui::SeparatorText(T(TKEY("game_color_grading"), "Game Color Grading"));
	ImGui::SliderFloat3(T(TKEY("cinematic_blend"), "Cinematic Blend"), &settings.gameCinematicBlend.x, 0.f, 1.f, "%.3f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("cinematic_blend_tooltip"), "Saturation, Brightness and Contrast."));
	ImGui::SliderFloat(T(TKEY("fade_blend"), "Fade Blend"), &settings.gameFadeBlend, 0.f, 1.f, "%.3f");
	ImGui::SliderFloat(T(TKEY("tint_blend"), "Tint Blend"), &settings.gameTintBlend, 0.f, 1.f, "%.3f");
	ImGui::SeparatorText(T(TKEY("processing"), "Processing"));
	ImGui::Checkbox(T(TKEY("skip_ldr_color_grading"), "Skip LDR Color Grading"), &settings.skipLDR);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("skip_ldr_color_grading_tooltip"), "Skip color grading after tonemapping. This includes Lift Gamma Gain. Will be automatically skipped with HDR on."));

	ImGui::Checkbox(T(TKEY("skip_lut_direct_color_grading"), "Skip LUT (Direct Color Grading)"), &settings.skipLUT);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("skip_lut_direct_color_grading_tooltip"), "Skip baking color grading into a LUT and apply it directly per-pixel. More accurate but slower."));

	ImGui::Checkbox(T(TKEY("convert_linear_to_log_before_hdr_color_grading"), "Convert Linear to Log Before HDR Color Grading"), &settings.useLog);
	if (settings.useLog) {
		{
			bool invertLog = settings.invertLog;
			if (settings.enableTonemap)
				invertLog = true;
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.invertLog, 1.0f);
			ImGui::BeginDisabled(settings.enableTonemap);
			if (ImGui::Checkbox(T(TKEY("convert_log_to_linear_after_hdr_color_grading"), "Convert Log to Linear After HDR Color Grading"), &invertLog) && !SceneWidgetInterceptor::IsArmed())
				settings.invertLog = invertLog;
			ImGui::EndDisabled();
		}
		const char* logTypes[] = {
			T(TKEY("log_type_acescct"), "ACEScct"),
			T(TKEY("log_type_arrilogc4"), "ARRILogC4"),
			T(TKEY("log_type_sonyslog3"), "SonySLog3"),
		};
		ImGui::Combo(T(TKEY("log_type"), "Log Type"), (int*)&settings.logType, logTypes, IM_ARRAYSIZE(logTypes));
	}

	ImGui::SeparatorText(T(TKEY("color_space_transform"), "Color Space Transform"));
	{
		auto& spaces = getAvailableColorSpaces();
		auto& hdr = globals::features::hdrDisplay;
		const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;

		constexpr int kHDRColorSpace = 2;  // BT2020
		constexpr int kSDRColorSpace = 0;  // sRGB / BT709 gamut
		const int outputColorSpace = hdrEnabled ? kHDRColorSpace : kSDRColorSpace;

		const bool wideGamutActive = globals::features::linearLighting.IsACEScgActive();
		const char* inputSpaceName = wideGamutActive ? spaces[5] : spaces[0];
		ImGui::TextDisabled(T(TKEY("input_color_space"), "Input Color Space: %s (%s)"), inputSpaceName, wideGamutActive ? T(TKEY("input_color_space_auto_detected"), "auto-detected from Linear Lighting ACEScg") : T(TKEY("input_color_space_fixed"), "fixed"));
		ImGui::Combo(T(TKEY("working_color_space"), "Working Color Space"), &settings.processColorSpace, spaces.data(), (int)spaces.size());
		ImGui::TextDisabled(T(TKEY("output_color_space"), "Output Color Space: %s (auto from HDR Display)"), spaces[outputColorSpace]);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted(T(TKEY("output_color_space_tooltip"), "Output switches automatically: SDR -> sRGB, HDR -> BT2020."));

		UpdateColorSpaceTransforms(hdrEnabled);
	}

	ImGui::Spacing();
	if (Util::LabeledButton("##SaveLutImages", Icons::TI(MenuIcons::kSave), T(TKEY("save_lut_and_output_image"), "Save LUT and Output Image"))) {
		saveImagesFlag = true;
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(T(TKEY("output_saved_to"), "Output will be saved to: %s"), outputPath.c_str());
}

void ColorGrading::RestoreDefaultSettings()
{
	settings = {};
	TonemapperInfo::GetDefaultParams(tonemapperType, settings.tonemapParams);
	recompileFlag = true;
}

void ColorGrading::ApplyContextualDefaults(json& a_settings) const
{
	auto& tonemappers = TonemapperInfo::GetTonemappers();
	assert(tonemapperType >= 0 && tonemapperType < (int)tonemappers.size());
	a_settings["tonemapParams"] = tonemappers[tonemapperType].default_settings;
}

bool ColorGrading::WantsAutoHDR() const
{
	auto& hdr = globals::features::hdrDisplay;
	if (!hdr.loaded || !hdr.settings.enableHDR)
		return false;
	if (!settings.enableTonemap || settings.useOpenDrt || !settings.enableAutoHDR)
		return false;

	auto& tonemappers = TonemapperInfo::GetTonemappers();
	if (tonemapperType < 0 || tonemapperType >= (int)tonemappers.size())
		return false;

	return !tonemappers[tonemapperType].supportsHDR;
}

void ColorGrading::LoadSettings(json& o_json)
{
	const bool oldUseOpenDrt = settings.useOpenDrt;
	const int oldTonemapperType = tonemapperType;

	try {
		settings = o_json;
		auto& spaces = getAvailableColorSpaces();
		settings.processColorSpace = std::clamp(settings.processColorSpace, 0, static_cast<int>(spaces.size()) - 1);

		auto& tonemappers = TonemapperInfo::GetTonemappers();
		if (auto it = std::ranges::find_if(tonemappers, [&](TonemapperInfo& x) { return settings.currentTonemapper == x.name; });
			it != tonemappers.end()) {
			tonemapperType = (int)(it - tonemappers.begin());
			if (it->name == "PsychoV"sv) {
				auto& params = settings.tonemapParams;
				// PsychoV 17 saves only carried exposure; PsychoV 30 divides by contrast.
				if (params[0].w <= 0.f) {
					const float exposure = params[0].x;
					params = it->default_settings;
					params[0].x = exposure;
				}
				// The shader trusts its inputs: hand-edited values past the slider ranges (e.g. Shadows > 2
				// flips a pow() exponent negative) blow up near black, so clamp to the slider ranges.
				params[0].y = std::clamp(params[0].y, 0.f, 2.f);
				params[0].z = std::clamp(params[0].z, 0.f, 2.f);
				params[0].w = std::clamp(params[0].w, 0.01f, 2.f);
				params[1].x = std::clamp(params[1].x, 0.f, 2.f);
				params[1].y = std::clamp(params[1].y, 0.f, 2.f);
				params[1].z = std::clamp(params[1].z, 0.f, 1.f);
				params[1].w = std::clamp(params[1].w, 0.f, 2.f);
			}
		} else {
			TonemapperInfo::GetDefaultParams(tonemapperType, settings.tonemapParams);
		}
	} catch (const json::exception& e) {
		logger::error("Failed to load Color Grading settings: {}", e.what());
		RestoreDefaultSettings();
		return;
	}

	try {
		auto part1 = o_json["ODRT1"].get<OpenDRTSettingsPart1>();
		auto part2 = o_json["ODRT2"].get<OpenDRTSettingsPart2>();
		std::memcpy(&settings.odrtConfig, &part1, sizeof(OpenDRTSettingsPart1));
		std::memcpy(
			reinterpret_cast<char*>(&settings.odrtConfig) + sizeof(OpenDRTSettingsPart1),
			&part2,
			sizeof(OpenDRTSettingsPart2));
	} catch (const json::exception&) {
		settings.odrtConfig = {};
	}

	// Recompiling drops the shaders until the async compile lands, so scene blends must not trigger it.
	recompileFlag = recompileFlag || settings.useOpenDrt != oldUseOpenDrt || tonemapperType != oldTonemapperType;
}

void ColorGrading::SaveSettings(json& o_json)
{
	auto& tonemappers = TonemapperInfo::GetTonemappers();
	settings.currentTonemapper = tonemappers[tonemapperType].name.data();
	o_json = settings;

	OpenDRTSettingsPart1 part1;
	OpenDRTSettingsPart2 part2;
	std::memcpy(&part1, &settings.odrtConfig, sizeof(part1));
	std::memcpy(
		&part2,
		reinterpret_cast<const char*>(&settings.odrtConfig) + sizeof(part1),
		sizeof(part2));
	o_json["ODRT1"] = part1;
	o_json["ODRT2"] = part2;
}

void ColorGrading::UpdateColorSpaceTransforms(bool hdrEnabled)
{
	auto& spaces = getAvailableColorSpaces();
	settings.processColorSpace = std::clamp(settings.processColorSpace, 0, static_cast<int>(spaces.size()) - 1);

	auto& tonemappers = TonemapperInfo::GetTonemappers();

	// Auto-detect input color space: ACEScg when wide gamut mode is active, otherwise sRGB
	const bool wideGamutActive = globals::features::linearLighting.IsACEScgActive();
	const int kInputColorSpace = wideGamutActive ? 5 : 0;  // 5 = ACEScg, 0 = sRGB
	constexpr int kHDRColorSpace = 2;                      // BT2020
	constexpr int kSDRColorSpace = 0;                      // sRGB / BT709 gamut
	const int outputColorSpace = hdrEnabled ? kHDRColorSpace : kSDRColorSpace;
	// OpenDRT consumes XYZ D65 and outputs linear Rec.709 (SDR) or Rec.2020 (HDR).
	// Bypassing tonemapping keeps both intermediate spaces in the working gamut.
	const int tonemapInputSpace =
		!settings.enableTonemap ? settings.processColorSpace :
		settings.useOpenDrt     ? 4 :
								  ((hdrEnabled && tonemappers[tonemapperType].supportsHDR) ?
										  tonemappers[tonemapperType].nativeInputSpaceHDR :
										  tonemappers[tonemapperType].nativeInputSpace);
	const int tonemapOutputSpace =
		!settings.enableTonemap ? settings.processColorSpace :
		settings.useOpenDrt     ? outputColorSpace :
								  ((hdrEnabled && tonemappers[tonemapperType].supportsHDR) ?
										  tonemappers[tonemapperType].nativeOutputSpaceHDR :
										  tonemappers[tonemapperType].nativeOutputSpace);

	auto storeMatrix = [](const DirectX::SimpleMath::Matrix& mat, std::array<float3, 3>& out) {
		out = {
			float3{ mat(0, 0), mat(0, 1), mat(0, 2) },
			float3{ mat(1, 0), mat(1, 1), mat(1, 2) },
			float3{ mat(2, 0), mat(2, 1), mat(2, 2) }
		};
	};

	storeMatrix(getWhiteAdaptedRGBMatrix(spaces[kInputColorSpace], spaces[settings.processColorSpace]), inputToWorkingMatrix);
	storeMatrix(getWhiteAdaptedRGBMatrix(spaces[settings.processColorSpace], spaces[tonemapInputSpace]), workingToTonemapMatrix);
	storeMatrix(getWhiteAdaptedRGBMatrix(spaces[tonemapOutputSpace], spaces[outputColorSpace]), tonemapToOutputMatrix);
}

void ColorGrading::SetupResources()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	logger::debug("Creating buffers...");
	{
		colorCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ColorCB>(), "ColorGrading::ColorCB");
		externalLutCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<LUT::ExternalLUTCB>(), "ColorGrading::ExternalLUTCB");
	}

	logger::debug("Creating 3D LUT texture...");
	{
		D3D11_TEXTURE3D_DESC lutTexDesc = {
			.Width = LUTDim,
			.Height = LUTDim,
			.Depth = LUTDim,
			.MipLevels = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};

		D3D11_SHADER_RESOURCE_VIEW_DESC lutSrvDesc = {
			.Format = lutTexDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
			.Texture3D = { .MostDetailedMip = 0, .MipLevels = lutTexDesc.MipLevels }
		};

		D3D11_UNORDERED_ACCESS_VIEW_DESC lutUavDesc = {
			.Format = lutTexDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D,
			.Texture3D = { .MipSlice = 0, .FirstWSlice = 0, .WSize = lutTexDesc.Depth }
		};

		texLUT = std::make_unique<Texture3D>(lutTexDesc, "ColorGrading::BakedLUT");
		lutValid = false;
		bakedExternalLut = false;
		bakedExternalLutFrame = UINT64_MAX;
		texLUT->CreateSRV(lutSrvDesc);
		texLUT->CreateUAV(lutUavDesc);
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
			.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearSampler.put()));
		Util::SetResourceName(linearSampler.get(), "ColorGrading::LinearSampler");
	}

	// Curve preview textures: 256x1 ramp for GPU-based curve evaluation
	{
		D3D11_TEXTURE2D_DESC curveTexDesc = {
			.Width = CurveSamples,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
		};

		D3D11_SHADER_RESOURCE_VIEW_DESC curveSrvDesc = {
			.Format = curveTexDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};

		D3D11_RENDER_TARGET_VIEW_DESC curveRtvDesc = {
			.Format = curveTexDesc.Format,
			.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		texCurveInput = eastl::make_unique<Texture2D>(curveTexDesc, "ColorGrading::CurveInput");
		texCurveInput->CreateSRV(curveSrvDesc);

		texCurveOutput = eastl::make_unique<Texture2D>(curveTexDesc, "ColorGrading::CurveOutput");
		texCurveOutput->CreateSRV(curveSrvDesc);
		texCurveOutput->CreateRTV(curveRtvDesc);

		// Fill input with linear ramp [0, CurveMaxInput] in R=G=B
		std::array<DirectX::PackedVector::XMHALF4, CurveSamples> rampData;
		for (int i = 0; i < CurveSamples; i++) {
			float v = (float)i / (float)(CurveSamples - 1) * CurveMaxInput;
			rampData[i] = {
				DirectX::PackedVector::XMConvertFloatToHalf(v),
				DirectX::PackedVector::XMConvertFloatToHalf(v),
				DirectX::PackedVector::XMConvertFloatToHalf(v),
				DirectX::PackedVector::XMConvertFloatToHalf(1.f)
			};
		}
		context->UpdateSubresource(texCurveInput->resource.get(), 0, nullptr, rampData.data(), CurveSamples * sizeof(DirectX::PackedVector::XMHALF4), 0);

		// Staging texture for readback
		D3D11_TEXTURE2D_DESC stagingDesc = curveTexDesc;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.BindFlags = 0;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (SUCCEEDED(device->CreateTexture2D(&stagingDesc, nullptr, curveStaging.put())))
			Util::SetResourceName(curveStaging.get(), "ColorGrading::CurveStaging");
	}

	CompileShaders();
}

/** @brief Binds the grading constants to VS slot 1 (the grading VS reads them) and restores the previous buffer on scope exit. */
static auto BindVertexConstants(ID3D11DeviceContext* context, ID3D11Buffer* constants)
{
	// RasterPass does not save VS constant buffers.
	winrt::com_ptr<ID3D11Buffer> previous;
	context->VSGetConstantBuffers(1, 1, previous.put());
	context->VSSetConstantBuffers(1, 1, &constants);
	return SKSE::stl::scope_exit([context, previous] {
		auto* previousBuffer = previous.get();
		context->VSSetConstantBuffers(1, 1, &previousBuffer);
	});
}

void ColorGrading::ReleaseActiveShaders()
{
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{ &colorgradingPS };
	const auto computeShaderPtrs = std::array{ &lutgenCS };

	std::lock_guard lock(shaderMutex);
	if (colorgradingVS) {
		colorgradingVS->Release();
		colorgradingVS.detach();
	}
	for (auto shader : shaderPtrs)
		if ((*shader)) {
			(*shader)->Release();
			shader->detach();
		}
	for (auto shader : computeShaderPtrs)
		if ((*shader)) {
			(*shader)->Release();
			shader->detach();
		}
}

void ColorGrading::ClearShaderCache()
{
	ReleaseActiveShaders();
	{
		// The scope shaders compile lazily from the Debug section; drop them so they rebuild from disk on next use.
		std::lock_guard lock(shaderMutex);
		scopeAccumulateCS = nullptr;
		scopeResolveCS = nullptr;
		scopeFalseColorCS = nullptr;
	}
	scopeCompileGeneration = UINT64_MAX;
	CompileShaders();
}

void ColorGrading::ReloadActiveShaders()
{
	ReleaseActiveShaders();
	// Tonemapper / OpenDRT switches only: keep other TONEMAP_FUNC disk variants so
	// returning to a previously used tonemapper is a cache hit instead of a full rebuild.
	CompileShaders();
}

void ColorGrading::CompileShaders()
{
	const auto& tonemappers = TonemapperInfo::GetTonemappers();

	auto tonemapFuncName = settings.useOpenDrt ? "OpenDRTTransform" : tonemappers[tonemapperType].func_name.data();

	const std::vector<ComputeShaderCompileInfo> shaderInfos = {
		{ &lutgenCS, "colorgrading.hlsl", { { "TONEMAP_FUNC", tonemapFuncName } }, "CSLUTGen" },
	};

	CompileComputeShadersAsync(L"Data\\Shaders\\PostProcessing\\ColorGrading", shaderInfos);

	// The vertex stage computes the white balance matrix once per draw instead of per pixel.
	const std::vector<VertexShaderCompileInfo> vertexInfos = {
		{ &colorgradingVS, "colorgrading.hlsl", { { "TONEMAP_FUNC", tonemapFuncName } }, "VSColorGrading" },
	};
	const std::vector<PixelShaderCompileInfo> rasterInfos = {
		{ &colorgradingPS, "colorgrading.hlsl", { { "TONEMAP_FUNC", tonemapFuncName } }, "PSColorGrading" },
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\ColorGrading", vertexInfos, rasterInfos);

	recompileFlag = false;
	curveNeedsUpdate = true;  // shader changed, curve must update
}

bool ColorGrading::PrepareDraw()
{
	if (recompileFlag)
		ReloadActiveShaders();

	return owner && AllShadersReady({ &colorgradingVS }) && AllShadersReady({ &colorgradingPS }) && AllShadersReady({ &lutgenCS });
}

bool ColorGrading::HasBakedExternalLutThisFrame() const
{
	return IsActive() && !settings.skipLUT && lutValid && bakedExternalLut &&
	       globals::state && bakedExternalLutFrame == static_cast<uint64_t>(globals::state->frameCount);
}

void ColorGrading::UpdateConstantsAndLUT()
{
	auto context = globals::d3d::context;
	auto& pp = globals::features::postProcessing;

	RE::ImageSpaceData imageSpaceData = pp.imageSpaceManager->gameISData;
	auto& hdr = globals::features::hdrDisplay;
	const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;
	UpdateColorSpaceTransforms(hdrEnabled);

	// Always compute XYZ matrices for white balance
	{
		auto& spaces = getAvailableColorSpaces();
		int wsIdx = std::clamp(settings.processColorSpace, 0, static_cast<int>(spaces.size()) - 1);
		auto storeMatrix = [](const DirectX::SimpleMath::Matrix& mat, std::array<float3, 3>& out) {
			out = {
				float3{ mat(0, 0), mat(0, 1), mat(0, 2) },
				float3{ mat(1, 0), mat(1, 1), mat(1, 2) },
				float3{ mat(2, 0), mat(2, 1), mat(2, 2) }
			};
		};
		storeMatrix(getWhiteAdaptedRGBMatrix(spaces[wsIdx], "XYZ"), workingToXYZMatrix);
		storeMatrix(getWhiteAdaptedRGBMatrix("XYZ", spaces[wsIdx]), xyzToWorkingMatrix);
	}

	ColorCB colorCBData = {
		.asccdl = { settings.slope, settings.power, settings.cdlOffset },
		.liftgammagain = { settings.lift, settings.gamma, settings.gain },
		.inOutGamma = settings.inOutGamma,
		.oklchSaturation = settings.oklchSaturation,
		.oklchColorMixer = { settings.oklchColorMixer[0], settings.oklchColorMixer[1], settings.oklchColorMixer[2], settings.oklchColorMixer[3], settings.oklchColorMixer[4], settings.oklchColorMixer[5], settings.oklchColorMixer[6] },
		.contrast = settings.contrast,
		.pivot = settings.pivot,
		.exposureTemperatureTint = settings.exposureTemperatureTint,
		.shadows = settings.shadowsGain,
		.midtones = settings.midtonesGain,
		.highlights = settings.highlightsGain,
		.shadowsHighlightsRange = settings.shadowsHighlightsRange,
		.tonemapParams = { settings.tonemapParams[0], settings.tonemapParams[1] },
		.inputToWorking = { float4{ inputToWorkingMatrix[0].x, inputToWorkingMatrix[0].y, inputToWorkingMatrix[0].z, 0.f }, float4{ inputToWorkingMatrix[1].x, inputToWorkingMatrix[1].y, inputToWorkingMatrix[1].z, 0.f }, float4{ inputToWorkingMatrix[2].x, inputToWorkingMatrix[2].y, inputToWorkingMatrix[2].z, 0.f } },
		.workingToTonemap = { float4{ workingToTonemapMatrix[0].x, workingToTonemapMatrix[0].y, workingToTonemapMatrix[0].z, 0.f }, float4{ workingToTonemapMatrix[1].x, workingToTonemapMatrix[1].y, workingToTonemapMatrix[1].z, 0.f }, float4{ workingToTonemapMatrix[2].x, workingToTonemapMatrix[2].y, workingToTonemapMatrix[2].z, 0.f } },
		.tonemapToOutput = { float4{ tonemapToOutputMatrix[0].x, tonemapToOutputMatrix[0].y, tonemapToOutputMatrix[0].z, 0.f }, float4{ tonemapToOutputMatrix[1].x, tonemapToOutputMatrix[1].y, tonemapToOutputMatrix[1].z, 0.f }, float4{ tonemapToOutputMatrix[2].x, tonemapToOutputMatrix[2].y, tonemapToOutputMatrix[2].z, 0.f } },
		.workingToXYZ = { float4{ workingToXYZMatrix[0].x, workingToXYZMatrix[0].y, workingToXYZMatrix[0].z, 0.f }, float4{ workingToXYZMatrix[1].x, workingToXYZMatrix[1].y, workingToXYZMatrix[1].z, 0.f }, float4{ workingToXYZMatrix[2].x, workingToXYZMatrix[2].y, workingToXYZMatrix[2].z, 0.f } },
		.xyzToWorking = { float4{ xyzToWorkingMatrix[0].x, xyzToWorkingMatrix[0].y, xyzToWorkingMatrix[0].z, 0.f }, float4{ xyzToWorkingMatrix[1].x, xyzToWorkingMatrix[1].y, xyzToWorkingMatrix[1].z, 0.f }, float4{ xyzToWorkingMatrix[2].x, xyzToWorkingMatrix[2].y, xyzToWorkingMatrix[2].z, 0.f } },
		.workingWhitePoint = float4{ 0.3127f, 0.3290f, 0.f, 0.f },  // XYZ matrices are adapted to D65.
		.shadowsOffset = settings.shadowsOffset,
		.midtonesOffset = settings.midtonesOffset,
		.highlightsOffset = settings.highlightsOffset,
		.cinematic = float4{ std::lerp(1.f, imageSpaceData.baseData.cinematic.saturation, settings.gameCinematicBlend.x), std::lerp(1.f, imageSpaceData.baseData.cinematic.brightness, settings.gameCinematicBlend.y), std::lerp(1.f, imageSpaceData.baseData.cinematic.contrast, settings.gameCinematicBlend.z), imageSpaceData.baseAmount },
		.fade = float4{ imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeR], imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeG], imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeB], imageSpaceData.modData.data[RE::ImageSpaceModData::kFadeAmount] * settings.gameFadeBlend },
		.tint = float4{ imageSpaceData.baseData.tint.color.red, imageSpaceData.baseData.tint.color.green, imageSpaceData.baseData.tint.color.blue, imageSpaceData.baseData.tint.amount * settings.gameTintBlend },
		.skinProtectionParams = MakeSkinProtectionParams(settings),
		// Tonemappers and their gamut matrices require scene-linear input.
		.logType = settings.useLog ? ((1u << settings.logType) | ((settings.invertLog || settings.enableTonemap) ? (1u << 3u) : 0u)) : 0u,
		.skipLDR = settings.skipLDR,
		.skipLUT = settings.skipLUT,
		.enableTonemap = settings.enableTonemap,
		.enableColorSpaceTransform = true,
		// Auto-populate HDR settings from HDR feature
		.enableHDR = [&]() -> uint {
			return hdrEnabled ? 1u : 0u;
		}(),
		.hdrPeakNits = [&]() -> float {
			return hdrEnabled ? static_cast<float>(hdr.settings.hdrPeakNits) : 1000.f;
		}(),
		.hdrPaperWhiteNits = [&]() -> float {
			return hdrEnabled ? static_cast<float>(hdr.settings.hdrPaperWhite) : 203.f;
		}(),
		.odrtConfig = settings.odrtConfig,
	};
	colorCB->Update(colorCBData);

	LUT::BakeState extLutBake{};
	if (owner) {
		if (auto* lut = owner->GetPipelineFeature<LUT>(PostProcessing::FeaturePipelineIndex::LUT))
			extLutBake = lut->GetBakeState(hdrEnabled);
	}

	// Check if curve needs update (CB or baked external LUT changed)
	const bool cbChanged = memcmp(&colorCBData, prevCurveCB.data(), sizeof(ColorCB)) != 0;
	const bool extLutChanged = !(extLutBake.key == extLutKey);
	if (cbChanged || extLutChanged) {
		curveNeedsUpdate = true;
		memcpy(prevCurveCB.data(), &colorCBData, sizeof(ColorCB));
	}

	// The 64^3 LUT depends on ColorCB, the generator shader, and the active external LUT bake state.
	const uint64_t generation = shaderGeneration.load(std::memory_order_relaxed);
	if (!settings.skipLUT && externalLutCB &&
		(!lutValid || lutShader != lutgenCS.get() || lutGeneration != generation ||
			memcmp(&colorCBData, lutKey.data(), sizeof(ColorCB)) != 0 || extLutChanged)) {
		externalLutCB->Update(extLutBake.cb);

		std::array<ID3D11Buffer*, 2> cbs = { colorCB->CB(), externalLutCB->CB() };
		context->CSSetConstantBuffers(1, static_cast<UINT>(cbs.size()), cbs.data());
		std::array<ID3D11ShaderResourceView*, 4> extSrvs = {
			extLutBake.srv2DA,
			extLutBake.srv3DA,
			extLutBake.srv2DB,
			extLutBake.srv3DB
		};
		context->CSSetShaderResources(2, static_cast<UINT>(extSrvs.size()), extSrvs.data());
		ID3D11SamplerState* csSampler = linearSampler.get();
		context->CSSetSamplers(0, 1, &csSampler);
		ID3D11UnorderedAccessView* uav = texLUT->uav.get();
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(lutgenCS.get(), nullptr, 0);
		context->Dispatch(LUTDim >> 3, LUTDim >> 3, LUTDim >> 3);

		uav = nullptr;
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		extSrvs.fill(nullptr);
		context->CSSetShaderResources(2, static_cast<UINT>(extSrvs.size()), extSrvs.data());
		csSampler = nullptr;
		context->CSSetSamplers(0, 1, &csSampler);
		cbs.fill(nullptr);
		context->CSSetConstantBuffers(1, static_cast<UINT>(cbs.size()), cbs.data());
		context->CSSetShader(nullptr, nullptr, 0);

		lutValid = lutgenCS.get() != nullptr;
		lutShader = lutgenCS.get();
		lutGeneration = generation;
		memcpy(lutKey.data(), &colorCBData, sizeof(ColorCB));
		extLutKey = extLutBake.key;
	}

	if (!settings.skipLUT && lutValid) {
		bakedExternalLut = extLutKey.active;
		bakedExternalLutFrame = globals::state ? static_cast<uint64_t>(globals::state->frameCount) : UINT64_MAX;
	} else {
		bakedExternalLut = false;
	}
}

void ColorGrading::Draw(TextureInfo& inout_tex)
{
	if (!PrepareDraw())
		return;

	auto* texColor = owner->GetColorTarget(inout_tex.tex, DXGI_FORMAT_R16G16B16A16_FLOAT);
	if (!texColor)
		return;

	auto context = globals::d3d::context;
	auto state = globals::state;
	globals::profiler->BeginPass("PostProcessing::ColorGrading");
	state->BeginPerfEvent("Color Grading and Tonemapping");

	UpdateConstantsAndLUT();

	// Apply Color Grading (via LUT or direct)
	{
		PostProcessingRaster::RasterPass pass(context);

		std::array<ID3D11ShaderResourceView*, 2> srvs = { inout_tex.srv, texLUT->srv.get() };

		ID3D11Buffer* psCB = colorCB->CB();
		std::array<ID3D11SamplerState*, 1> psSamplers = { linearSampler.get() };
		const auto restoreVertexCB = BindVertexConstants(context, psCB);
		context->PSSetConstantBuffers(1, 1, &psCB);
		context->PSSetSamplers(0, 1, psSamplers.data());
		context->PSSetShaderResources(0, (UINT)(settings.skipLUT ? 1 : 2), srvs.data());
		pass.SetTargets({ texColor->rtv.get() }, (float)texColor->desc.Width, (float)texColor->desc.Height);
		pass.SetShaders(colorgradingVS.get(), colorgradingPS.get());
		pass.Draw();

		// clean up
		srvs.fill(nullptr);
		psCB = nullptr;
		psSamplers.fill(nullptr);
		context->PSSetShaderResources(0, 2, srvs.data());
		context->PSSetConstantBuffers(1, 1, &psCB);
		context->PSSetSamplers(0, 1, psSamplers.data());
	}

	inout_tex = { texColor->resource.get(), texColor->srv.get() };
	globals::profiler->EndPass();

	FinishDraw(*texColor);
	state->EndPerfEvent();
}

void ColorGrading::FinishDraw(const Texture2D& colorOutput)
{
	auto context = globals::d3d::context;
	if (saveImagesFlag) {
		saveImagesFlag = false;
		OutputTextures(colorOutput);
	}

	const bool curveReadbackActive =
		curveReadbackRequested &&
		ImGui::GetCurrentContext() &&
		curveReadbackRequestFrame >= static_cast<int64_t>(globals::state->frameCount) - 1;
	if (!curveReadbackActive)
		curveReadbackRequested = false;

	// Debug: evaluate color grading pipeline on a neutral ramp for curve preview
	if (curveReadbackActive && curveNeedsUpdate && texCurveInput && texCurveOutput && colorgradingVS && colorgradingPS) {
		curveNeedsUpdate = false;
		// Render the curve with the same PS on the 256x1 ramp input (same CB, same LUT)
		PostProcessingRaster::RasterPass pass(context);

		ID3D11Buffer* curveCB = colorCB->CB();
		std::array<ID3D11SamplerState*, 1> curveSamplers = { linearSampler.get() };
		std::array<ID3D11ShaderResourceView*, 2> curveSRVs = { texCurveInput->srv.get(), texLUT ? texLUT->srv.get() : nullptr };

		const auto restoreVertexCB = BindVertexConstants(context, curveCB);
		context->PSSetConstantBuffers(1, 1, &curveCB);
		context->PSSetSamplers(0, 1, curveSamplers.data());
		context->PSSetShaderResources(0, (UINT)(settings.skipLUT ? 1 : 2), curveSRVs.data());
		pass.SetTargets({ texCurveOutput->rtv.get() }, (float)CurveSamples, 1.f);
		pass.SetShaders(colorgradingVS.get(), colorgradingPS.get());
		pass.Draw();

		// Clean up
		curveSRVs.fill(nullptr);
		curveCB = nullptr;
		curveSamplers.fill(nullptr);
		context->PSSetShaderResources(0, 2, curveSRVs.data());
		context->PSSetConstantBuffers(1, 1, &curveCB);
		context->PSSetSamplers(0, 1, curveSamplers.data());

		// Readback
		if (curveStaging) {
			context->CopyResource(curveStaging.get(), texCurveOutput->resource.get());
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(context->Map(curveStaging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
				auto* pixels = reinterpret_cast<const uint16_t*>(mapped.pData);
				for (int i = 0; i < CurveSamples; i++) {
					curveR[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 0]);
					curveG[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 1]);
					curveB[i] = DirectX::PackedVector::XMConvertHalfToFloat(pixels[i * 4 + 2]);
				}
				context->Unmap(curveStaging.get(), 0);
			}
		}
	}

	// Debug: grading scopes, only while the Debug section showed them this frame or the last.
	// FinishDraw runs for both the standalone pass and the Composite-fused pass, so both are covered.
	const bool scopesActive =
		scopesRequestFrame >= 0 && ImGui::GetCurrentContext() &&
		scopesRequestFrame >= static_cast<int64_t>(globals::state->frameCount) - 1;
	if (scopesActive)
		DispatchScopes(colorOutput);
}

void ColorGrading::OutputTextures(const Texture2D& colorOutput)
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	DirectX::ScratchImage lutImage;
	DirectX::ScratchImage colorImage;

	if (texLUT->resource) {
		DirectX::CaptureTexture(device, context, texLUT->resource.get(), lutImage);
	}

	DirectX::CaptureTexture(device, context, colorOutput.resource.get(), colorImage);

	if (std::filesystem::create_directories(outputPath)) {
		logger::info("Missing pp directory created: {}", outputPath);
	}

	std::filesystem::path savePath = outputPath;

	std::filesystem::path lutPath = savePath / "PP_ColorGrading_BakedLUT.dds";
	std::filesystem::path colorPath = savePath / "PP_ColorGrading_ColorOutput.dds";

	DX::ThrowIfFailed(SaveToDDSFile(lutImage.GetImages(), lutImage.GetImageCount(), lutImage.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, lutPath.c_str()));
	DX::ThrowIfFailed(SaveToDDSFile(colorImage.GetImages(), colorImage.GetImageCount(), colorImage.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, colorPath.c_str()));
}

bool ColorGrading::EnsureScopeShaders()
{
	std::vector<ComputeShaderCompileInfo> missing;
	{
		std::lock_guard lock(shaderMutex);
		if (!scopeAccumulateCS)
			missing.push_back({ &scopeAccumulateCS, "scopes.cs.hlsl", {}, "CSScopeAccumulate" });
		if (!scopeResolveCS)
			missing.push_back({ &scopeResolveCS, "scopes.cs.hlsl", {}, "CSScopeResolve" });
		if (!scopeFalseColorCS)
			missing.push_back({ &scopeFalseColorCS, "scopes.cs.hlsl", {}, "CSFalseColor" });
	}
	if (missing.empty())
		return true;

	// A tonemapper recompile bumps shaderGeneration and discards in-flight results, so re-queue once per
	// generation. A failed compile leaves the shader null without re-queueing until the next generation.
	const uint64_t generation = shaderGeneration.load(std::memory_order_relaxed);
	if (scopeCompileGeneration != generation) {
		scopeCompileGeneration = generation;
		CompileComputeShadersAsync(L"Data\\Shaders\\PostProcessing\\ColorGrading", missing);
	}
	return false;
}

void ColorGrading::EnsureScopeResources(uint sourceWidth, uint sourceHeight)
{
	if (!scopeCB)
		scopeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ScopeCB>(), "ColorGrading::ScopeCB");

	const auto makeTexture = [](uint width, uint height, DXGI_FORMAT format, const char* name) {
		D3D11_TEXTURE2D_DESC desc = {
			.Width = width,
			.Height = height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = format,
			.SampleDesc = { .Count = 1 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
		};
		auto texture = eastl::make_unique<Texture2D>(desc, name);
		texture->CreateSRV({ .Format = format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
		texture->CreateUAV({ .Format = format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } });
		return texture;
	};

	if (!texScopeWaveformAccum) {
		texScopeWaveformAccum = makeTexture(ScopeWidth, ScopeHeight * 4, DXGI_FORMAT_R32_UINT, "ColorGrading::ScopeWaveformAccum");
		texScopeVectorAccum = makeTexture(VectorscopeSize, VectorscopeSize, DXGI_FORMAT_R32_UINT, "ColorGrading::ScopeVectorAccum");
		texScopeWaveform = makeTexture(ScopeWidth, ScopeHeight, DXGI_FORMAT_R8G8B8A8_UNORM, "ColorGrading::ScopeWaveform");
		texScopeParade = makeTexture(ScopeWidth * 3, ScopeHeight, DXGI_FORMAT_R8G8B8A8_UNORM, "ColorGrading::ScopeParade");
		texScopeVectorscope = makeTexture(VectorscopeSize, VectorscopeSize, DXGI_FORMAT_R8G8B8A8_UNORM, "ColorGrading::ScopeVectorscope");
	}

	const uint falseColorHeight = std::clamp<uint>(static_cast<uint>(std::lround(static_cast<double>(FalseColorWidth) * sourceHeight / std::max(sourceWidth, 1u))), 1u, FalseColorWidth * 2);
	if (!texScopeFalseColor || texScopeFalseColor->desc.Height != falseColorHeight) {
		texScopeFalseColor = makeTexture(FalseColorWidth, falseColorHeight, DXGI_FORMAT_R8G8B8A8_UNORM, "ColorGrading::ScopeFalseColor");
		falseColorRendered = false;
	}
}

void ColorGrading::DispatchScopes(const Texture2D& colorOutput)
{
	const uint width = colorOutput.desc.Width;
	const uint height = colorOutput.desc.Height;
	if (!colorOutput.srv || width == 0 || height == 0 || !EnsureScopeShaders())
		return;
	EnsureScopeResources(width, height);

	auto* context = globals::d3d::context;
	auto& hdr = globals::features::hdrDisplay;
	const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;
	const float4 skin = MakeSkinProtectionParams(settings);
	const uint sampleWidth = std::min(width, ScopeMaxSampleWidth);
	const uint sampleHeight = std::max(1u, static_cast<uint>(std::lround(static_cast<double>(sampleWidth) * height / width)));

	const ScopeCB cbData = {
		.SourceSize = { width, height },
		.SampleGrid = { sampleWidth, sampleHeight },
		.FalseColorSize = { texScopeFalseColor->desc.Width, texScopeFalseColor->desc.Height },
		.EnableHDR = hdrEnabled ? 1u : 0u,
		.Pad0 = 0u,
		.PaperWhiteNits = hdrEnabled ? std::max(static_cast<float>(hdr.settings.hdrPaperWhite), 1.f) : 100.f,
		.PeakNits = hdrEnabled ? std::max(static_cast<float>(hdr.settings.hdrPeakNits), 1.f) : 100.f,
		.Brightness = std::clamp(scopeBrightness, 0.25f, 4.f),
		// The vectorscope plots Oklab a/b, whose hue matches the qualifier's OKLCH hue.
		.SkinHueCenter = skin.y,
		.SkinHueWidth = skin.z,
		.Pad1 = { 0.f, 0.f, 0.f },
	};
	scopeCB->Update(cbData);

	globals::state->BeginPerfEvent("Color Grading Scopes");

	ID3D11ShaderResourceView* srv = colorOutput.srv.get();
	ID3D11Buffer* cb = scopeCB->CB();
	std::array<ID3D11UnorderedAccessView*, 6> uavs = {
		texScopeWaveformAccum->uav.get(),
		texScopeVectorAccum->uav.get(),
		texScopeWaveform->uav.get(),
		texScopeParade->uav.get(),
		texScopeVectorscope->uav.get(),
		texScopeFalseColor->uav.get(),
	};
	context->CSSetShaderResources(0, 1, &srv);
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);

	if (scopeView == ScopeView::FalseColor) {
		context->CSSetShader(scopeFalseColorCS.get(), nullptr, 0);
		context->Dispatch((texScopeFalseColor->desc.Width + 7) / 8, (texScopeFalseColor->desc.Height + 7) / 8, 1);
		falseColorRendered = true;
	} else {
		constexpr std::array<UINT, 4> zero = { 0u, 0u, 0u, 0u };
		context->ClearUnorderedAccessViewUint(texScopeWaveformAccum->uav.get(), zero.data());
		context->ClearUnorderedAccessViewUint(texScopeVectorAccum->uav.get(), zero.data());
		context->CSSetShader(scopeAccumulateCS.get(), nullptr, 0);
		context->Dispatch((sampleWidth + 7) / 8, (sampleHeight + 7) / 8, 1);
		context->CSSetShader(scopeResolveCS.get(), nullptr, 0);
		context->Dispatch(std::max(ScopeWidth, VectorscopeSize) / 8, std::max(ScopeHeight, VectorscopeSize) / 8, 1);
		waveformScopesRendered = true;
	}

	uavs.fill(nullptr);
	srv = nullptr;
	cb = nullptr;
	context->CSSetUnorderedAccessViews(0, static_cast<UINT>(uavs.size()), uavs.data(), nullptr);
	context->CSSetShaderResources(0, 1, &srv);
	context->CSSetConstantBuffers(1, 1, &cb);
	context->CSSetShader(nullptr, nullptr, 0);

	globals::state->EndPerfEvent();
}

void ColorGrading::DrawDebugSection()
{
	// Drawn inside PostProcessing's Debug section, so scopes run only while it is open on this page.
	scopesRequestFrame = static_cast<int64_t>(globals::state->frameCount);

	Util::SectionCard card("##ColorGradingScopes", ICON_TI_CHART_BAR, T(TKEY("debug_card_scopes"), "Grading Scopes"));
	Util::SettingHint(T(TKEY("scopes_hint"), "Live GPU scopes of the graded output. They run only while this section is visible."), false);
	if (scopeView != ScopeView::FalseColor)
		ImGui::SliderFloat(T(TKEY("scope_brightness"), "Scope Brightness"), &scopeBrightness, 0.25f, 4.f, "%.2f");

	DrawScopes();
}

void ColorGrading::DrawScopes()
{
	const auto drawImage = [](const eastl::unique_ptr<Texture2D>& texture) {
		if (!texture || !texture->srv)
			return;
		const float availableWidth = ImGui::GetContentRegionAvail().x;
		const float scale = std::max(availableWidth / static_cast<float>(texture->desc.Width), 0.25f);
		ImGui::Image(texture->srv.get(), ImVec2(texture->desc.Width * scale, texture->desc.Height * scale));
	};

	const auto legendEntry = [](const ImVec4& color, const char* label) {
		const float swatchSize = ImGui::GetTextLineHeight() * 0.75f;
		const float yOffset = (ImGui::GetTextLineHeight() - swatchSize) * 0.5f;
		const ImVec2 pos = ImGui::GetCursorScreenPos();
		ImGui::GetWindowDrawList()->AddRectFilled(
			ImVec2(pos.x, pos.y + yOffset),
			ImVec2(pos.x + swatchSize, pos.y + yOffset + swatchSize),
			ImGui::GetColorU32(color),
			2.f);
		ImGui::Dummy(ImVec2(swatchSize, ImGui::GetTextLineHeight()));
		ImGui::SameLine(0.f, ImGui::GetStyle().ItemInnerSpacing.x);
		ImGui::TextUnformatted(label);
	};

	auto& hdr = globals::features::hdrDisplay;
	const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;

	bool activeViewReady = false;
	if (Util::BeginPillTabBar("##ColorGradingScopeTabs")) {
		if (Util::BeginPillTabItem(T(TKEY("scope_waveform"), "Luma Waveform"))) {
			scopeView = ScopeView::Waveform;
			activeViewReady = waveformScopesRendered;
			if (waveformScopesRendered)
				drawImage(texScopeWaveform);
			if (hdrEnabled)
				ImGui::TextDisabled(T(TKEY("scope_axis_hdr"), "Vertical: PQ signal, top = %.0f nits peak. Amber line = %.0f nits paper white."),
					static_cast<float>(hdr.settings.hdrPeakNits), static_cast<float>(hdr.settings.hdrPaperWhite));
			else
				ImGui::TextDisabled("%s", T(TKEY("scope_axis_sdr"), "Vertical: sRGB signal 0-100% in 25% steps. Green line = 18% middle grey."));
			Util::EndPillTabItem();
		}
		if (Util::BeginPillTabItem(T(TKEY("scope_parade"), "RGB Parade"))) {
			scopeView = ScopeView::Parade;
			activeViewReady = waveformScopesRendered;
			if (waveformScopesRendered)
				drawImage(texScopeParade);
			ImGui::TextDisabled("%s", T(TKEY("scope_parade_hint"), "Red, green and blue waveforms side by side; matched traces on neutrals mean a neutral balance."));
			Util::EndPillTabItem();
		}
		if (Util::BeginPillTabItem(T(TKEY("scope_vectorscope"), "OKLCH Vectorscope"))) {
			scopeView = ScopeView::Vectorscope;
			activeViewReady = waveformScopesRendered;
			if (waveformScopesRendered) {
				const float availableWidth = ImGui::GetContentRegionAvail().x;
				const float edge = std::min(availableWidth, static_cast<float>(VectorscopeSize) * 2.f);
				if (texScopeVectorscope && texScopeVectorscope->srv)
					ImGui::Image(texScopeVectorscope->srv.get(), ImVec2(edge, edge));
			}
			ImGui::TextDisabled(T(TKEY("scope_vectorscope_hint"), "OKLCH hue around, chroma outward (rings every 0.1). Peach line = skin hue %.0f deg."),
				std::isfinite(settings.skinHueCenter) ? settings.skinHueCenter : 42.f);
			Util::EndPillTabItem();
		}
		if (Util::BeginPillTabItem(T(TKEY("scope_false_color"), "False Color"))) {
			scopeView = ScopeView::FalseColor;
			activeViewReady = falseColorRendered;
			if (falseColorRendered)
				drawImage(texScopeFalseColor);
			legendEntry(ImVec4(0.45f, 0.1f, 0.6f, 1.f), T(TKEY("false_color_crushed"), "Crushed blacks (< 0.2%)"));
			legendEntry(ImVec4(0.1f, 0.25f, 0.85f, 1.f), T(TKEY("false_color_shadows"), "Deep shadows (< 1.2%)"));
			legendEntry(ImVec4(0.15f, 0.75f, 0.2f, 1.f), T(TKEY("false_color_middle_grey"), "Middle grey (18% +-1/3 stop)"));
			if (hdrEnabled) {
				legendEntry(ImVec4(0.95f, 0.6f, 0.8f, 1.f), T(TKEY("false_color_paper_white"), "Paper white (+-1/6 stop)"));
				legendEntry(ImVec4(1.f, 0.7f, 0.15f, 1.f), T(TKEY("false_color_hdr_highlights"), "HDR highlights (paper white to peak)"));
				legendEntry(ImVec4(0.95f, 0.1f, 0.1f, 1.f), T(TKEY("false_color_peak_clip"), "At display peak (clipping)"));
			} else {
				legendEntry(ImVec4(1.f, 0.85f, 0.15f, 1.f), T(TKEY("false_color_near_white"), "Near SDR white (> 90%)"));
				legendEntry(ImVec4(0.95f, 0.1f, 0.1f, 1.f), T(TKEY("false_color_sdr_clip"), "SDR white clip"));
			}
			Util::EndPillTabItem();
		}
		Util::EndPillTabBar();
	}

	if (!activeViewReady)
		ImGui::TextDisabled("%s", T(TKEY("scopes_waiting"), "Scopes start on the next graded frame (shaders compile on first use)."));
}

#undef I18N_KEY_PREFIX
