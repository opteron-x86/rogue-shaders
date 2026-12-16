#include "HairSpecular.h"

#include "../I18n/I18n.h"
#include "Utils/D3D.h"
#include "Utils/Serialize.h"
#include <DirectXTex.h>

#define I18N_KEY_PREFIX "feature.hair_specular."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	HairSpecular::Settings,
	Enabled,
	HairGlossiness,
	SpecularMult,
	DiffuseMult,
	EnableTangentShift,
	PrimaryTangentShift,
	SecondaryTangentShift,
	HairSaturation,
	SpecularIndirectMult,
	DiffuseIndirectMult,
	BaseColorMult,
	Transmission,
	EnableSelfShadow,
	SelfShadowStrength,
	SelfShadowExponent,
	SelfShadowScale,
	HairMode,
	EnableBacklighting,
	Strength,
	ScatterWidth,
	EdgeFalloff,
	InteriorGlow,
	Absorption,
	DarkBoost,
	DarkThreshold,
	HeadOcclusion)

namespace
{
	constexpr float kMaxStrength = 10.0f;
	constexpr float kMinScatterWidth = 0.1f;
	constexpr float kMaxScatterWidth = 1.0f;
	constexpr float kMinEdgeFalloff = 0.5f;
	constexpr float kMaxEdgeFalloff = 8.0f;
	constexpr float kMinAbsorption = 0.25f;
	constexpr float kMaxAbsorption = 3.0f;
	constexpr float kMinDarkBoost = 1.0f;
	constexpr float kMaxDarkBoost = 16.0f;
}

void HairSpecular::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enable Hair Specular"), (bool*)&settings.Enabled);
	ImGui::Combo(T(TKEY("hair_mode"), "Hair Mode"), (int*)&settings.HairMode, "Kajiya-Kay\0Marschner\0");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("hair_mode_tooltip"),
							  "Select the hair shading model to use.\n"
							  "Kajiya-Kay is an empirical model that simulates hair specular highlights.\n"
							  "Marschner is a more physically-based model that simulates hair light interaction.\n"
							  "Both models are anisotropic and support tangent-based shading.\n"
							  "Without self-shadowing, Marschner may look overly bright because of transmission.\n"));
	}
	ImGui::Spacing();
	ImGui::SliderFloat(T(TKEY("glossiness"), "Glossiness"), &settings.HairGlossiness, 0.0f, settings.HairMode == 0 ? 256.0f : 100.0f, "%.0f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("glossiness_tooltip"),
							  "Controls the glossiness of the hair.\n"
							  "Glossiness in Kajiya-Kay mode maps to the specular exponent.\n"
							  "In Marschner mode, it controls the roughness of the hair surface.\n"));
	}
	ImGui::SliderFloat(T(TKEY("specular_multiplier"), "Specular Multiplier"), &settings.SpecularMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("diffuse_multiplier"), "Diffuse Multiplier"), &settings.DiffuseMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("indirect_specular_multiplier"), "Indirect Specular Multiplier"), &settings.SpecularIndirectMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("indirect_diffuse_multiplier"), "Indirect Diffuse Multiplier"), &settings.DiffuseIndirectMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("hair_base_color_multiplier"), "Hair Base Color Multiplier"), &settings.BaseColorMult, 0.0f, 10.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("hair_saturation"), "Hair Saturation"), &settings.HairSaturation, 0.0f, 5.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("transmission"), "Transmission"), &settings.Transmission, 0.0f, 1.0f, "%.2f");
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_tangent_shift"), "Enable Tangent Shift"), (bool*)&settings.EnableTangentShift);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_tangent_shift_tooltip"),
							  "Enables the use of a tangent shift texture to vary specular highlights across hair strands.\n"
							  "Result may vary based on the hair model used.\n"));
	}
	if (settings.HairMode == 0) {
		ImGui::SliderFloat(T(TKEY("primary_tangent_shift"), "Primary Specular Tangent Shift"), &settings.PrimaryTangentShift, -1.0f, 1.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("secondary_tangent_shift"), "Secondary Specular Tangent Shift"), &settings.SecondaryTangentShift, -1.0f, 1.0f, "%.2f");
	}
	ImGui::Spacing();
	ImGui::Checkbox(T(TKEY("enable_self_shadow"), "Enable Screen-Space Self Shadow"), (bool*)&settings.EnableSelfShadow);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_self_shadow_tooltip"),
							  "Enables screen-space self-shadowing for hair.\n"
							  "Marschner hair model might have overly bright transmission without self-shadowing.\n"));
	}
	ImGui::SliderFloat(T(TKEY("self_shadow_strength"), "Self Shadow Strength"), &settings.SelfShadowStrength, 0.0f, 1.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("self_shadow_exponent"), "Self Shadow Exponent"), &settings.SelfShadowExponent, 0.01f, 10.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat(T(TKEY("self_shadow_scale"), "Self Shadow Scale"), &settings.SelfShadowScale, 0.0f, 10.0f, "%.2f");

	ImGui::SeparatorText(T(TKEY("backlighting"), "Backlighting"));
	bool enable = settings.EnableBacklighting != 0;
	if (ImGui::Checkbox(T(TKEY("enable_backlighting"), "Enable Backlighting"), &enable)) {
		settings.EnableBacklighting = enable ? 1u : 0u;
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("enable_backlighting_tooltip"), "Allows bright light to shine through strands of hair."));
	}

	ImGui::SliderFloat(T(TKEY("strength"), "Strength"), &settings.Strength, 0.0f, kMaxStrength, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("strength_tooltip"), "Sets the glow brightness when the light is directly behind the hair."));
	}

	ImGui::SliderFloat(T(TKEY("scatter_width"), "Scatter Width"), &settings.ScatterWidth, kMinScatterWidth, kMaxScatterWidth, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("scatter_width_tooltip"), "Controls how far the view can move from the light before the glow fades.\nLower values limit the glow to views almost directly toward the light."));
	}

	ImGui::SliderFloat(T(TKEY("edge_falloff"), "Edge Falloff"), &settings.EdgeFalloff, kMinEdgeFalloff, kMaxEdgeFalloff, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("edge_falloff_tooltip"), "How tightly the glow hugs the outline of the hair.\nHigher values keep it to the thin edges."));
	}

	ImGui::SliderFloat(T(TKEY("interior_glow"), "Interior Glow"), &settings.InteriorGlow, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("interior_glow_tooltip"), "Controls how much glow appears through the body of the hair compared with its edges."));
	}

	ImGui::SliderFloat(T(TKEY("absorption"), "Color Depth"), &settings.Absorption, kMinAbsorption, kMaxAbsorption, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("absorption_tooltip"), "How strongly the hair color tints the glow. Higher values create a deeper,\nmore saturated glow."));
	}

	ImGui::SliderFloat(T(TKEY("head_occlusion"), "Head Occlusion"), &settings.HeadOcclusion, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("head_occlusion_tooltip"), "Reduces glow where the head blocks the light, such as on the scalp when a light\nis in front of and below the character. Set to 0 to turn this off."));
	}

	ImGui::SeparatorText(T(TKEY("dark_surroundings"), "Dark Surroundings"));

	ImGui::SliderFloat(T(TKEY("dark_boost"), "Dark Boost"), &settings.DarkBoost, kMinDarkBoost, kMaxDarkBoost, "%.2fx", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("dark_boost_tooltip"), "Sets how much brighter the glow can become in dark areas. Set to 1 to turn off\nthe boost."));
	}

	ImGui::SliderFloat(T(TKEY("dark_threshold"), "Dark Threshold"), &settings.DarkThreshold, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("dark_threshold_tooltip"), "Sets the ambient brightness below which the glow boost begins. Keep it below\ndaylight levels so sunlight is unaffected."));
	}
}

void HairSpecular::LoadSettings(json& o_json)
{
	settings = o_json;
	const Settings defaults{};
	settings.HairMode = std::min(settings.HairMode, 1u);
	settings.HairGlossiness = Util::ClampFinite(settings.HairGlossiness, defaults.HairGlossiness, 0.0f, 256.0f);
	settings.SelfShadowExponent = Util::ClampFinite(settings.SelfShadowExponent, defaults.SelfShadowExponent, 0.01f, 10.0f);
	settings.SelfShadowScale = Util::ClampFinite(settings.SelfShadowScale, defaults.SelfShadowScale, 0.0f, 10.0f);
	settings.EnableBacklighting = settings.EnableBacklighting != 0 ? 1u : 0u;
	settings.Strength = Util::ClampFinite(settings.Strength, defaults.Strength, 0.0f, kMaxStrength);
	settings.ScatterWidth = Util::ClampFinite(settings.ScatterWidth, defaults.ScatterWidth, kMinScatterWidth, kMaxScatterWidth);
	settings.EdgeFalloff = Util::ClampFinite(settings.EdgeFalloff, defaults.EdgeFalloff, kMinEdgeFalloff, kMaxEdgeFalloff);
	settings.InteriorGlow = Util::ClampFinite(settings.InteriorGlow, defaults.InteriorGlow, 0.0f, 1.0f);
	settings.Absorption = Util::ClampFinite(settings.Absorption, defaults.Absorption, kMinAbsorption, kMaxAbsorption);
	settings.DarkBoost = Util::ClampFinite(settings.DarkBoost, defaults.DarkBoost, kMinDarkBoost, kMaxDarkBoost);
	settings.DarkThreshold = Util::ClampFinite(settings.DarkThreshold, defaults.DarkThreshold, 0.0f, 1.0f);
	settings.HeadOcclusion = Util::ClampFinite(settings.HeadOcclusion, defaults.HeadOcclusion, 0.0f, 1.0f);
}

void HairSpecular::SaveSettings(json& o_json)
{
	o_json = settings;
}

void HairSpecular::RestoreDefaultSettings()
{
	settings = {};
}

void HairSpecular::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("Loading Hair Tangent Shift Texture...");
	{
		DirectX::ScratchImage image;
		try {
			std::filesystem::path path = "Data\\Shaders\\Hair\\TangentShift.dds";

			DX::ThrowIfFailed(LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		ID3D11Resource* pResource = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device,
				image.GetImages(), image.GetImageCount(),
				image.GetMetadata(), &pResource));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			return;
		}

		texTangentShift = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pResource), "HairSpecular::TangentShift");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texTangentShift->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = 10 }
		};
		texTangentShift->CreateSRV(srvDesc);
	}
}

void HairSpecular::Prepass()
{
	auto context = globals::d3d::context;

	if (texTangentShift) {
		ID3D11ShaderResourceView* srv = texTangentShift->srv.get();
		context->PSSetShaderResources(73, 1, &srv);
	}
}

#undef I18N_KEY_PREFIX
