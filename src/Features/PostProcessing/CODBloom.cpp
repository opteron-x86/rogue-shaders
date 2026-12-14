#include "CODBloom.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Features/PostProcessing.h"
#include "I18n/I18n.h"
#include "Menu/MenuIcons.h"
#include "Presets/UnifiedPresetCatalog.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"
#include "Utils/DebugView.h"

#include <DirectXTex.h>
#include <imgui_stdlib.h>

#define I18N_KEY_PREFIX "feature.post_processing.codbloom."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CODBloom::Settings,
	Threshold,
	ThresholdKnee,
	HighlightRolloff,
	UpsampleRadius,
	BlendFactor,
	MipBlendFactor,
	BloomSaturation,
	BloomTint,
	AnamorphicSqueeze,
	DirtTexturePath,
	DirtIntensity,
	HalationStrength,
	HalationSpread,
	HalationTint,
	HalationThresholdBias)

namespace
{
	std::string GetLowercaseExtension(const std::filesystem::path& a_path)
	{
		auto extension = Util::PathHelpers::ToUtf8(a_path.extension());
		std::ranges::transform(extension, extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return extension;
	}

	bool IsSupportedDirtExtension(const std::string& a_extension)
	{
		return a_extension == ".png" || a_extension == ".bmp" || a_extension == ".dds" || a_extension == ".jpg" || a_extension == ".jpeg";
	}

	float SanitizeFloat(float a_value, float a_fallback, float a_min, float a_max)
	{
		return std::clamp(std::isfinite(a_value) ? a_value : a_fallback, a_min, a_max);
	}

	void SanitizeColor(float3& a_color, const float3& a_fallback)
	{
		a_color.x = SanitizeFloat(a_color.x, a_fallback.x, 0.f, 64.f);
		a_color.y = SanitizeFloat(a_color.y, a_fallback.y, 0.f, 64.f);
		a_color.z = SanitizeFloat(a_color.z, a_fallback.z, 0.f, 64.f);
	}
}

float CODBloom::GetEffectiveAnamorphicSqueeze() const
{
	if (const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr)
		return SanitizeFloat(cam->AnamorphicSqueeze, 1.f, kMinAnamorphicSqueeze, 1.f);
	return SanitizeFloat(settings.AnamorphicSqueeze, 1.f, kMinAnamorphicSqueeze, 1.f);
}

void CODBloom::DrawSettings()
{
	ImGui::SliderFloat(T("feature.post_processing.codbloom.threshold", "Threshold"), &settings.Threshold, -7.f, 23.f, "%+.2f EV100");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.threshold_hint", "Scene luminance threshold before exposure, using the Physical Sky / Linear Lighting unit scale. EV100 = log2(luminance in cd/m2) + 3 (K = 12.5); 0 EV100 = 0.125 cd/m2."));
	ImGui::SliderFloat(T(TKEY("threshold_knee"), "Threshold Knee"), &settings.ThresholdKnee, 0.f, 2.f, "%.2f EV");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("threshold_knee_tooltip"), "Soft-knee width below the threshold. Light starts blooming this many stops below the threshold and eases quadratically into the full response, so highlights roll into bloom instead of switching on. 0 keeps the hard threshold."));
	ImGui::SliderFloat(T(TKEY("highlight_rolloff"), "Highlight Rolloff"), &settings.HighlightRolloff, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("highlight_rolloff_tooltip"), "Reduces the glow from very bright windows and reflections while keeping their original colors and detail. Zero keeps the full glow."));
	ImGui::SliderFloat(T("feature.post_processing.codbloom.upsampling_radius", "Upsampling Radius"), &settings.UpsampleRadius, 1.f, 5.f, "%.1f px");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.a_greater_radius_makes_the_bloom_slightly_blurrier", "A greater radius makes the bloom slightly blurrier."));

	ImGui::SliderFloat(T("feature.post_processing.codbloom.mix", "Mix"), &settings.BlendFactor, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.mix_tooltip", "How much bloom is blended over the image."));

	ImGui::SeparatorText(T(TKEY("section_color_shape"), "Color & Shape"));
	ImGui::SliderFloat(T(TKEY("bloom_saturation"), "Saturation"), &settings.BloomSaturation, 0.f, 2.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("bloom_saturation_tooltip"), "Saturation of the bloom glow, applied in linear HDR. 0 is a neutral white glow, 1 keeps the source colors, higher values deepen them."));
	ImGui::ColorEdit3(T(TKEY("bloom_tint"), "Tint"), reinterpret_cast<float*>(&settings.BloomTint));
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("bloom_tint_tooltip"), "Color multiplier for the bloom glow. Applied before exposure, so bright highlights stay unclamped."));
	const auto* cam = owner ? owner->GetActivePhysicalCameraState() : nullptr;
	if (cam)
		DrawCameraControlledNote();
	{
		float anamorphicSqueeze = settings.AnamorphicSqueeze;
		if (cam)
			anamorphicSqueeze = SanitizeFloat(cam->AnamorphicSqueeze, 1.f, kMinAnamorphicSqueeze, 1.f);
		ImGui::BeginDisabled(cam != nullptr);
		{
			const SceneWidgetInterceptor::ProxyScope proxy(&settings.AnamorphicSqueeze, 1.0f);
			ImGui::SliderFloat(T(TKEY("anamorphic_squeeze"), "Anamorphic Squeeze"), &anamorphicSqueeze, kMinAnamorphicSqueeze, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		}
		ImGui::EndDisabled();
		if (!cam && !SceneWidgetInterceptor::IsArmed())
			settings.AnamorphicSqueeze = anamorphicSqueeze;
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("anamorphic_squeeze_tooltip"), "1 keeps the bloom round. Lower values stretch it horizontally by 1 / squeeze, like an anamorphic lens. Follows Cinematic Camera while it is active."));

	ImGui::SeparatorText(T("feature.post_processing.codbloom.section_levels", "Bloom Levels"));
	Util::SettingHint(T("feature.post_processing.codbloom.levels_hint", "Pick a level, then set its intensity. Higher levels control wider, softer bloom."), false);

	static int mipLevel = 1;
	ImGui::SliderInt(T("feature.post_processing.codbloom.mip_level", "Mip Level"), &mipLevel, 1, (int)settings.MipBlendFactor.size(), "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T("feature.post_processing.codbloom.the_greater_the_level_the_blurrier_the_part", "The greater the level, the blurrier the part it controls"));
	{
		ImGui::SliderFloat(T("feature.post_processing.codbloom.intensity", "Intensity"), &settings.MipBlendFactor[mipLevel - 1], 0.f, 1.f, "%.2f");
	}

	DrawDirtSettings();

	ImGui::SeparatorText(T(TKEY("section_halation"), "Film Halation"));
	ImGui::SliderFloat(T(TKEY("halation_strength"), "Halation Strength"), &settings.HalationStrength, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("halation_strength_tooltip"), "Red-orange glow from light that passes through the film emulsion, reflects off the film base and re-exposes the red layer. Built from the existing bloom levels, so it costs one half-resolution pass. 0 turns it off."));
	ImGui::SliderFloat(T(TKEY("halation_spread"), "Halation Spread"), &settings.HalationSpread, .25f, 3.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("halation_spread_tooltip"), "Width of the halation halo. Low values hug bright edges; high values give a wider, softer halo."));
	ImGui::SliderFloat(T(TKEY("halation_threshold_bias"), "Halation Threshold Bias"), &settings.HalationThresholdBias, 0.f, 6.f, "%+.1f EV");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("halation_threshold_bias_tooltip"), "Stops above the bloom threshold before light causes halation, so only torches, fire, spells and other strong highlights scatter."));
	ImGui::ColorEdit3(T(TKEY("halation_tint"), "Halation Tint"), reinterpret_cast<float*>(&settings.HalationTint));
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("halation_tint_tooltip"), "Color of the scattered light. The default is the classic red-orange of color negative film without a remjet layer."));
}

void CODBloom::DrawDirtSettings()
{
	ImGui::SeparatorText(T(TKEY("section_lens_dirt"), "Lens Dirt"));

	const auto& catalog = UnifiedPresetCatalog::GetSingleton();
	if (!dirtFileListScanned || dirtFileListPackId != catalog.GetActivePackId())
		ScanDirtFiles();

	const char* noneLabel = T(TKEY("dirt_none"), "None");
	const char* preview = settings.DirtTexturePath.empty() ? noneLabel : settings.DirtTexturePath.c_str();
	if (ImGui::BeginCombo(T(TKEY("dirt_texture"), "Dirt Texture"), preview)) {
		if (ImGui::Selectable(noneLabel, settings.DirtTexturePath.empty())) {
			settings.DirtTexturePath.clear();
			dirtPathInput.clear();
			dirtLastSyncedPath.clear();
			dirtTexture.reset();
			dirtErrMsg.clear();
			dirtLoadedKey.clear();
		}
		for (const auto& file : dirtFileList) {
			ImGui::PushID(file.c_str());
			const bool selected = file == settings.DirtTexturePath;
			if (ImGui::Selectable(file.c_str(), selected)) {
				settings.DirtTexturePath = file;
				dirtPathInput = file;
				dirtLastSyncedPath = file;
				dirtReloadRequested = true;
			}
			if (selected)
				ImGui::SetItemDefaultFocus();
			ImGui::PopID();
		}
		ImGui::EndCombo();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("dirt_texture_tooltip"), "Lens dirt masks found in Data/SKSE/Plugins/CommunityShaders/LensDirt and in the active preset pack's LensDirt folder. ENB enblensmask.png files work as-is."));

	ImGui::InputText(T(TKEY("dirt_texture_path"), "Custom Dirt Path"), &dirtPathInput);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("dirt_texture_path_tooltip"), "Path relative to the game folder, or to the active preset pack. Supports png/bmp/jpg/dds."));
	if (Util::Button(T(TKEY("dirt_apply"), "Apply Path"))) {
		settings.DirtTexturePath = dirtPathInput;
		dirtLastSyncedPath = dirtPathInput;
		dirtReloadRequested = true;
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("dirt_reload"), "Reload"))) {
		dirtReloadRequested = true;
		ScanDirtFiles();
	}
	ImGui::SameLine();
	if (Util::Button(T(TKEY("dirt_clear"), "Clear"))) {
		settings.DirtTexturePath.clear();
		dirtPathInput.clear();
		dirtLastSyncedPath.clear();
		dirtTexture.reset();
		dirtErrMsg.clear();
		dirtLoadedKey.clear();
	}

	ImGui::SliderFloat(T(TKEY("dirt_intensity"), "Dirt Intensity"), &settings.DirtIntensity, 0.f, 2.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("dirt_intensity_tooltip"), "How strongly the dirt mask brightens the bloom: bloom * (1 + dirt * intensity). Only bloom is affected, so dirt shows up around bright lights. 0 skips the texture entirely."));

	if (!settings.DirtTexturePath.empty()) {
		if (!dirtErrMsg.empty())
			Util::Text::Error("%s", dirtErrMsg.c_str());
		else if (dirtTexture)
			ImGui::TextDisabled(T(TKEY("dirt_loaded_info"), "Loaded: %u x %u"), dirtTexture->desc.Width, dirtTexture->desc.Height);
	}
}

void CODBloom::DrawDebugSection()
{
	Util::SectionCard card("##CODBloomMips", ICON_TI_SPARKLES, T("feature.post_processing.codbloom.debug_card_mips", "Bloom Mips"));
	static int mip = 0;
	ImGui::SliderInt(T("feature.post_processing.codbloom.debug_mip_level", "Debug Mip Level"), &mip, 0, (int)mipCount - 1, "%d", ImGuiSliderFlags_NoInput | ImGuiSliderFlags_AlwaysClamp);
	Util::SettingHint(T("feature.post_processing.codbloom.debug_mip_hint", "Shows one mip of the bloom texture, from full size down to the smallest."), false);
	if (texBloomMipSRVs[mip] && texBloom)
		ImGui::Image(texBloomMipSRVs[mip].get(), { texBloom->desc.Width * .2f, texBloom->desc.Height * .2f });

	if (texHalation && halationReady) {
		ImGui::TextUnformatted(T(TKEY("debug_halation"), "Halation"));
		ImGui::Image(texHalation->srv.get(), { texHalation->desc.Width * .4f, texHalation->desc.Height * .4f });
	}
	if (dirtTexture && dirtTexture->srv) {
		ImGui::TextUnformatted(T(TKEY("debug_lens_dirt"), "Lens Dirt Mask"));
		const float aspect = dirtTexture->desc.Height > 0 ? static_cast<float>(dirtTexture->desc.Width) / static_cast<float>(dirtTexture->desc.Height) : 16.f / 9.f;
		const float previewHeight = texBloom ? texBloom->desc.Height * .2f : 180.f;
		ImGui::Image(dirtTexture->srv.get(), { previewHeight * aspect, previewHeight });
	}
}

void CODBloom::SanitizeSettings()
{
	const Settings defaults{};
	settings.HighlightRolloff = SanitizeFloat(settings.HighlightRolloff, defaults.HighlightRolloff, 0.f, 1.f);
	settings.ThresholdKnee = SanitizeFloat(settings.ThresholdKnee, defaults.ThresholdKnee, 0.f, 2.f);
	settings.BloomSaturation = SanitizeFloat(settings.BloomSaturation, defaults.BloomSaturation, 0.f, 2.f);
	SanitizeColor(settings.BloomTint, defaults.BloomTint);
	settings.AnamorphicSqueeze = SanitizeFloat(settings.AnamorphicSqueeze, defaults.AnamorphicSqueeze, kMinAnamorphicSqueeze, 1.f);
	settings.DirtIntensity = SanitizeFloat(settings.DirtIntensity, defaults.DirtIntensity, 0.f, 2.f);
	settings.HalationStrength = SanitizeFloat(settings.HalationStrength, defaults.HalationStrength, 0.f, 1.f);
	settings.HalationSpread = SanitizeFloat(settings.HalationSpread, defaults.HalationSpread, .25f, 3.f);
	SanitizeColor(settings.HalationTint, defaults.HalationTint);
	settings.HalationThresholdBias = SanitizeFloat(settings.HalationThresholdBias, defaults.HalationThresholdBias, 0.f, 6.f);
}

void CODBloom::RestoreDefaultSettings()
{
	settings = {};
	dirtPathInput.clear();
	dirtLastSyncedPath.clear();
	dirtTexture.reset();
	dirtErrMsg.clear();
	dirtLoadedKey.clear();
	dirtReloadRequested = false;
}

void CODBloom::LoadSettings(json& o_json)
{
	settings = o_json;
	SanitizeSettings();
	// Only mirror a changed path into the edit box, so a scene blend reloading every frame does not
	// overwrite what the user is typing. The texture itself is reconciled in Draw.
	if (settings.DirtTexturePath != dirtLastSyncedPath) {
		dirtPathInput = settings.DirtTexturePath;
		dirtLastSyncedPath = settings.DirtTexturePath;
	}
}

void CODBloom::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CODBloom::ScanDirtFiles()
{
	dirtFileList.clear();
	const std::filesystem::path folder(kLensDirtFolder);

	std::vector<std::string> globalFiles;
	for (const auto& file : Util::PathHelpers::ListCommunityShaderEntries(folder, false)) {
		if (IsSupportedDirtExtension(GetLowercaseExtension(file)))
			globalFiles.push_back(Util::PathHelpers::ToGenericUtf8(std::filesystem::path("Data") / "SKSE" / "Plugins" / "CommunityShaders" / folder / file.filename()));
	}
	std::ranges::sort(globalFiles);

	// Pack entries stay pack-relative; ResolveActivePackPath finds them under the active pack root.
	std::vector<std::string> packFiles;
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	if (const auto packRoot = catalog.GetActivePackRoot(); !packRoot.empty()) {
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(packRoot / folder, ec)) {
			std::error_code typeEc;
			const auto fileName = entry.path().filename();
			if (entry.is_regular_file(typeEc) && !Util::PathHelpers::IsHiddenLibraryEntry(fileName) && IsSupportedDirtExtension(GetLowercaseExtension(fileName)))
				packFiles.push_back(Util::PathHelpers::ToGenericUtf8(folder / fileName));
		}
	}
	std::ranges::sort(packFiles);

	dirtFileList = std::move(globalFiles);
	dirtFileList.insert(dirtFileList.end(), std::make_move_iterator(packFiles.begin()), std::make_move_iterator(packFiles.end()));
	dirtFileListPackId = catalog.GetActivePackId();
	dirtFileListScanned = true;
}

std::shared_ptr<Texture2D> CODBloom::LoadDirtTexture(const std::string& a_requestedPath, std::string& a_errMsg) const
{
	auto device = globals::d3d::device;
	if (!device || a_requestedPath.empty())
		return nullptr;

	const auto path = UnifiedPresetCatalog::GetSingleton().ResolveActivePackPath(a_requestedPath);
	const auto extension = GetLowercaseExtension(path);
	if (!IsSupportedDirtExtension(extension)) {
		a_errMsg = I18n::GetSingleton()->Format(
			"feature.post_processing.codbloom.dirt_invalid_extension",
			{ { "extension", extension } },
			"Invalid extension: {extension}! Only png/bmp/jpg/dds are supported.");
		logger::warn("COD Bloom lens dirt '{}': unsupported extension", a_requestedPath);
		return nullptr;
	}
	std::error_code ec;
	if (!std::filesystem::exists(path, ec)) {
		a_errMsg = T(TKEY("dirt_file_does_not_exist"), "The file does not exist.");
		logger::warn("COD Bloom lens dirt '{}': file does not exist", a_requestedPath);
		return nullptr;
	}

	const auto fail = [&](HRESULT hr) {
		a_errMsg = I18n::GetSingleton()->Format(
			"feature.post_processing.codbloom.dirt_load_failed",
			{ { "error", std::format("0x{:08X}", static_cast<uint32_t>(hr)) } },
			"Failed to load the dirt texture! Error: {error}");
		logger::warn("COD Bloom lens dirt '{}': load failed (0x{:08X})", a_requestedPath, static_cast<uint32_t>(hr));
		return nullptr;
	};

	// ENB lens masks are authored as plain images and used as stored, so the sRGB tag is ignored.
	DirectX::ScratchImage image;
	HRESULT hr = extension == ".dds" ?
	                 DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image) :
	                 DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_IGNORE_SRGB, nullptr, image);
	if (FAILED(hr))
		return fail(hr);

	const auto& metadata = image.GetMetadata();
	if (metadata.dimension != DirectX::TEX_DIMENSION_TEXTURE2D || metadata.IsCubemap() || metadata.arraySize != 1) {
		a_errMsg = T(TKEY("dirt_invalid_dimension"), "Only plain 2D textures are supported.");
		logger::warn("COD Bloom lens dirt '{}': not a plain 2D texture", a_requestedPath);
		return nullptr;
	}

	// Screen-stretched masks are often larger than the render target; a mip chain keeps them from aliasing.
	if (metadata.mipLevels == 1 && !DirectX::IsCompressed(metadata.format) && (metadata.width > 1 || metadata.height > 1)) {
		DirectX::ScratchImage mipChain;
		if (SUCCEEDED(DirectX::GenerateMipMaps(image.GetImages(), image.GetImageCount(), metadata, DirectX::TEX_FILTER_DEFAULT, 0, mipChain)))
			image = std::move(mipChain);
	}

	winrt::com_ptr<ID3D11Resource> resource;
	hr = DirectX::CreateTexture(device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), resource.put());
	if (FAILED(hr))
		return fail(hr);
	auto texture2D = resource.try_as<ID3D11Texture2D>();
	if (!texture2D)
		return fail(E_NOINTERFACE);

	try {
		auto texture = std::make_shared<Texture2D>(texture2D.detach(), "CODBloom::LensDirt");
		const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texture->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = texture->desc.MipLevels }
		};
		texture->CreateSRV(srvDesc);
		return texture;
	} catch (const std::exception& e) {
		a_errMsg = I18n::GetSingleton()->Format(
			"feature.post_processing.codbloom.dirt_load_failed",
			{ { "error", e.what() } },
			"Failed to load the dirt texture! Error: {error}");
		logger::warn("COD Bloom lens dirt '{}': {}", a_requestedPath, e.what());
		return nullptr;
	}
}

void CODBloom::UpdateDirtTexture()
{
	if (settings.DirtTexturePath.empty()) {
		dirtTexture.reset();
		dirtErrMsg.clear();
		dirtLoadedKey.clear();
		dirtReloadRequested = false;
		return;
	}
	// Nothing reads the mask at zero intensity, so do not touch the disk for it.
	if (settings.DirtIntensity <= 0.f && !dirtReloadRequested)
		return;

	// The pack id is part of the key: a pack-relative path resolves to a different file per pack.
	std::string key = UnifiedPresetCatalog::GetSingleton().GetActivePackId();
	key.push_back('\n');
	key.append(settings.DirtTexturePath);

	if (dirtReloadRequested) {
		dirtCache.erase(key);
		dirtLoadedKey.clear();
		dirtReloadRequested = false;
	}
	if (key == dirtLoadedKey)
		return;

	auto it = dirtCache.find(key);
	if (it == dirtCache.end()) {
		if (dirtCache.size() >= kMaxDirtCacheEntries)
			dirtCache.clear();
		DirtCacheEntry entry;
		entry.texture = LoadDirtTexture(settings.DirtTexturePath, entry.errMsg);
		it = dirtCache.emplace(key, std::move(entry)).first;
	}
	dirtTexture = it->second.texture;
	dirtErrMsg = it->second.errMsg;
	dirtLoadedKey = std::move(key);
}

void CODBloom::EnsureHalationTexture()
{
	const uint width = std::max(1u, texBloom->desc.Width >> 1);
	const uint height = std::max(1u, texBloom->desc.Height >> 1);
	if (texHalation && texHalation->desc.Width == width && texHalation->desc.Height == height)
		return;

	D3D11_TEXTURE2D_DESC texDesc = texBloom->desc;
	texDesc.Width = width;
	texDesc.Height = height;
	texDesc.MipLevels = 1;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	texDesc.MiscFlags = 0;

	texHalation = std::make_unique<Texture2D>(texDesc, "CODBloom::Halation");
	texHalation->CreateSRV({ .Format = texDesc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } });
	texHalation->CreateRTV({ .Format = texDesc.Format,
		.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
		.Texture2D = { .MipSlice = 0 } });
}

void CODBloom::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	logger::debug("Creating buffers...");
	{
		bloomCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BloomCB>(), "CODBloom::BloomCB");
	}

	logger::debug("Creating 2D textures...");
	{
		// texBloom for bloom mip chain
		auto gameTexMainCopy = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN_COPY];

		D3D11_TEXTURE2D_DESC texDesc;
		gameTexMainCopy.texture->GetDesc(&texDesc);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
		};

		mipCount = Util::MipChainLength(texDesc.Width, texDesc.Height, s_BloomMips);
		texBloomMipSRVs = {};
		texBloomMipRTVs = {};
		texDesc.MipLevels = srvDesc.Texture2D.MipLevels = mipCount;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		texDesc.MiscFlags = 0;

		texBloom = std::make_unique<Texture2D>(texDesc, "CODBloom::BloomMips");
		texBloom->CreateSRV(srvDesc);
		texHalation.reset();
		halationReady = false;

		// SRV for each mip
		for (uint i = 0; i < mipCount; i++) {
			D3D11_SHADER_RESOURCE_VIEW_DESC mipSrvDesc = {
				.Format = texDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = i, .MipLevels = 1 }
			};
			DX::ThrowIfFailed(device->CreateShaderResourceView(texBloom->resource.get(), &mipSrvDesc, texBloomMipSRVs[i].put()));
			Util::SetResourceName(texBloomMipSRVs[i].get(), "CODBloom::BloomMip%u SRV", i);
		}

		// RTV for each mip
		for (uint i = 0; i < mipCount; i++) {
			D3D11_RENDER_TARGET_VIEW_DESC mipRtvDesc = {
				.Format = texDesc.Format,
				.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = i }
			};
			DX::ThrowIfFailed(device->CreateRenderTargetView(texBloom->resource.get(), &mipRtvDesc, texBloomMipRTVs[i].put()));
			Util::SetResourceName(texBloomMipRTVs[i].get(), "CODBloom::BloomMip%u RTV", i);
		}
	}

	logger::debug("Creating samplers...");
	{
		D3D11_SAMPLER_DESC samplerDesc = {
			.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
			.AddressU = D3D11_TEXTURE_ADDRESS_BORDER,
			.AddressV = D3D11_TEXTURE_ADDRESS_BORDER,
			.AddressW = D3D11_TEXTURE_ADDRESS_BORDER,
			.MaxAnisotropy = 1,
			.MinLOD = 0,
			.MaxLOD = D3D11_FLOAT32_MAX
		};

		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, colorSampler.put()));
		Util::SetResourceName(colorSampler.get(), "CODBloom::ColorSampler");
	}

	logger::debug("Creating blend states...");
	{
		// Upsample accumulate: out = PS_Out * 1 + dst * CurrentMipMult, with the
		// PS already scaling its output by UpsampleMult. Blend factor carries
		// CurrentMipMult (alpha factor 0 keeps the written alpha at 1).
		D3D11_BLEND_DESC blendDesc = {};
		blendDesc.RenderTarget[0].BlendEnable = TRUE;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_BLEND_FACTOR;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_BLEND_FACTOR;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

		DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, upsampleBlendState.put()));
		Util::SetResourceName(upsampleBlendState.get(), "CODBloom::UpsampleBlendState");
	}

	CompileRasterShaders();
}

void CODBloom::ClearShaderCache()
{
	outputReady = false;
	halationReady = false;
	BumpShaderGeneration();
	auto const shaderPtrs = std::array{
		&thresholdPS, &downsamplePS, &downsampleFirstMipPS, &upsamplePS, &compositePS, &halationPS
	};

	{
		std::lock_guard lock(shaderMutex);
		for (auto shader : shaderPtrs)
			if ((*shader)) {
				(*shader)->Release();
				shader->detach();
			}
	}

	CompileRasterShaders();
}

void CODBloom::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &thresholdPS, "bloom.ps.hlsl", {}, "PS_Threshold" },
		{ &downsamplePS, "bloom.ps.hlsl", {}, "PS_Downsample" },
		{ &downsampleFirstMipPS, "bloom.ps.hlsl", { { "FIRST_MIP", "" } }, "PS_Downsample" },
		{ &upsamplePS, "bloom.ps.hlsl", {}, "PS_Upsample" },
		{ &compositePS, "bloom.ps.hlsl", {}, "PS_Composite" },
		{ &halationPS, "bloom.ps.hlsl", {}, "PS_Halation" }
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\CODBloom", {}, shaderInfos);
}

void CODBloom::Draw(TextureInfo& inout_tex)
{
	auto state = globals::state;
	auto context = globals::d3d::context;

	halationReady = false;
	if (!AllShadersReady({ &thresholdPS, &downsampleFirstMipPS, &downsamplePS, &upsamplePS }))
		return;
	if (!owner || !owner->GetFullscreenVS())
		return;

	UpdateDirtTexture();

	const auto* cam = owner->GetActivePhysicalCameraState();
	cameraAnamorphicSqueeze = cam ? SanitizeFloat(cam->AnamorphicSqueeze, 1.f, kMinAnamorphicSqueeze, 1.f) : 1.f;

	state->BeginPerfEvent("COD Bloom");

	// update cb
	// Map HalationSpread [0.25, 3.0] linearly in log2 space across mips 1-3 and tent radius [0.75, 1.5].
	const float spreadT = std::clamp((std::log2(settings.HalationSpread) + 2.f) / 3.5849625f, 0.f, 1.f);
	BloomCB cbData = {
		.Threshold = exp2(settings.Threshold - 3.0f),
		.UpsampleRadius = settings.UpsampleRadius,
		.UpsampleMult = 1.f,
		.CurrentMipMult = 1.f,
		.ThresholdKneeFraction = settings.ThresholdKnee > 0.f ? 1.f - exp2(-settings.ThresholdKnee) : 0.f,
		.UpsampleScaleX = 1.f / GetEffectiveAnamorphicSqueeze(),
		.HalationStrength = settings.HalationStrength * kHalationEnergyScale,
		.HalationCenterMip = 1.f + 2.f * spreadT,
		.HalationTint = { settings.HalationTint.x, settings.HalationTint.y, settings.HalationTint.z },
		.HalationRadius = 0.75f + 0.75f * spreadT,
		.HalationExcess = exp2(settings.HalationThresholdBias) - 1.f,
		.HighlightRolloff = settings.HighlightRolloff,
		.BloomCBPadding = {}
	};
	bloomCB->Update(cbData);

	//////////////////////////////////////////////////////////////////////////////

	// t0 = scene color (threshold), t1 = source mip, t2/t3 = mips 2 and 3 (halation only)
	std::array<ID3D11ShaderResourceView*, 4> srvs = { nullptr };
	auto cb = bloomCB->CB();
	ID3D11SamplerState* sampler = colorSampler.get();
	auto* vs = owner->GetFullscreenVS();

	// One raster scope for the whole mip chain: state save/restore once, then
	// per-pass target/viewport/shader/blend switches. Targets are set before
	// binding the input SRV so a mip never sits bound as SRV and RTV at once.
	PostProcessingRaster::RasterPass pass(context);
	context->PSSetConstantBuffers(1, 1, &cb);
	context->PSSetSamplers(0, 1, &sampler);

	// D3D mip dimensions floor at 1, so a thin axis never yields a zero-size viewport.
	auto setMipTarget = [&](int mip) {
		pass.SetTargets({ texBloomMipRTVs[mip].get() }, (float)std::max(1u, texBloom->desc.Width >> mip), (float)std::max(1u, texBloom->desc.Height >> mip));
	};

	// Threshold
	{
		globals::profiler->BeginPass("PostProcessing::CODBloom::Threshold");
		setMipTarget(0);
		srvs.at(0) = inout_tex.srv;
		context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		pass.SetShaders(vs, thresholdPS.get());
		pass.Draw();
		globals::profiler->EndPass();
	}

	const int usedMips = static_cast<int>(std::min<size_t>(mipCount, settings.MipBlendFactor[s_BloomMips - 2] == 0.f && settings.MipBlendFactor[s_BloomMips - 3] == 1.f ? s_BloomMips - 1 : s_BloomMips));

	// Downsample
	globals::profiler->BeginPass("PostProcessing::CODBloom::Downsample");
	pass.SetShaders(vs, downsampleFirstMipPS.get());
	for (int i = 0; i < usedMips - 1; i++) {
		if (i == 1)
			pass.SetShaders(vs, downsamplePS.get());

		setMipTarget(i + 1);

		srvs.fill(nullptr);
		srvs.at(1) = texBloomMipSRVs[i].get();
		context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		pass.Draw();
	}
	globals::profiler->EndPass();

	// Halation reads the pure downsampled mips 1-3 before the upsample chain accumulates into them,
	// so it needs no pyramid of its own.
	if (settings.HalationStrength > 0.f && usedMips >= 4 && AllShadersReady({ &halationPS })) {
		globals::profiler->BeginPass("PostProcessing::CODBloom::Halation");
		EnsureHalationTexture();
		pass.SetTargets({ texHalation->rtv.get() }, (float)texHalation->desc.Width, (float)texHalation->desc.Height);
		srvs = { nullptr, texBloomMipSRVs[1].get(), texBloomMipSRVs[2].get(), texBloomMipSRVs[3].get() };
		context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		pass.SetShaders(vs, halationPS.get());
		pass.Draw();
		srvs.fill(nullptr);
		context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		globals::profiler->EndPass();
		halationReady = true;
	}

	// upsample (ROP blend accumulates into the destination mip)
	globals::profiler->BeginPass("PostProcessing::CODBloom::Upsample");
	pass.SetShaders(vs, upsamplePS.get());
	for (int i = usedMips - 2; i >= 1; i--) {
		cbData.UpsampleMult = 1.f;
		if (i == usedMips - 2)
			cbData.UpsampleMult = settings.MipBlendFactor[i];
		cbData.CurrentMipMult = settings.MipBlendFactor[i - 1];
		bloomCB->Update(cbData);

		float blendFactor[4] = { cbData.CurrentMipMult, cbData.CurrentMipMult, cbData.CurrentMipMult, 0.f };
		pass.SetBlendState(upsampleBlendState.get(), blendFactor);

		setMipTarget(i);

		srvs.fill(nullptr);
		srvs.at(1) = texBloomMipSRVs[i + 1].get();
		context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		pass.Draw();
	}

	globals::profiler->EndPass();

	// cleanup (RasterPass destructor restores the pipeline state)
	srvs.fill(nullptr);
	context->PSSetShaderResources(0, (uint)srvs.size(), srvs.data());
	cb = nullptr;
	context->PSSetConstantBuffers(1, 1, &cb);
	sampler = nullptr;
	context->PSSetSamplers(0, 1, &sampler);

	// return
	inout_tex = { texBloom->resource.get(), texBloomMipSRVs[1].get() };

	state->EndPerfEvent();
	outputReady = true;
}

#undef I18N_KEY_PREFIX
