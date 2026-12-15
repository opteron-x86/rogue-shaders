#include "SnowCover.h"

#include "FrameTrace.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "StreamLOD.h"
#include "TruePBR/BSLightingShaderMaterialPBR.h"
#include "Util.h"
#include "Utils/ContentHash.h"
#include "Utils/DebugSection.h"
#include "Utils/FileSystem.h"
#include "Utils/SeasonsOfSkyrim.h"
#include "Utils/UI.h"
#include <DDSTextureLoader.h>
#include <DirectXTex.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string.h>

#define I18N_KEY_PREFIX "feature.snow_cover."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SnowCover::UserSettings,
	EnableExpensiveFoliage,
	AffectHavok,
	AffectFloraTint,
	SnowHeightOffset,
	RooftopSnow,
	RooftopHeight,
	RooftopExposure)

void copyString(const std::string& input, char* dst, size_t dst_size)
{
	if (dst_size != 0)
		dst[input.copy(dst, dst_size - 1)] = '\0';
}

struct SnowCover::SnowMapData
{
	Util::ContentHash::Hash128 hash;
	bool boundsRedChannel = false;
	std::vector<SnowMapLevel> levels;
};

struct SnowCover::SnowMapCache
{
	// Keep a single immutable pyramid across interiors. The warmup task
	// only owns this slot and never touches the feature or game resources.
	std::atomic<std::shared_ptr<const SnowMapData>> last;

	static std::shared_ptr<const SnowMapData> Decode(DirectX::ScratchImage& source, Util::ContentHash::Hash128 hash)
	{
		const auto* image = source.GetImage(0, 0, 0);
		if (!image || !image->width || !image->height)
			return {};
		DirectX::ScratchImage converted;
		if (image->format != DXGI_FORMAT_R8_UNORM) {
			const auto hr = DirectX::IsCompressed(image->format) ?
				DirectX::Decompress(*image, DXGI_FORMAT_R8_UNORM, converted) :
				DirectX::Convert(*image, DXGI_FORMAT_R8_UNORM, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, converted);
			if (FAILED(hr) || !(image = converted.GetImage(0, 0, 0)))
				return {};
		}
		auto result = std::make_shared<SnowMapData>();
		result->hash = hash;
		// A custom RGB map converted to R8 can store luminance instead of
		// the red channel sampled by SnowCoverAt. Only cull on known formats.
		const auto format = source.GetMetadata().format;
		result->boundsRedChannel = format == DXGI_FORMAT_R8_UNORM || format == DXGI_FORMAT_BC4_UNORM;
		auto& levels = result->levels;
		SnowMapLevel base;
		base.width = static_cast<uint32_t>(image->width);
		base.height = static_cast<uint32_t>(image->height);
		base.texels.resize(static_cast<size_t>(base.width) * base.height);
		for (uint32_t y = 0; y < base.height; ++y)
			std::memcpy(base.texels.data() + static_cast<size_t>(y) * base.width, image->pixels + y * image->rowPitch, base.width);
		levels.push_back(std::move(base));

		while (levels.back().width > 1 || levels.back().height > 1) {
			const auto& src = levels.back();
			SnowMapLevel next;
			next.width = std::max(1u, (src.width + 1) / 2);
			next.height = std::max(1u, (src.height + 1) / 2);
			next.texels.resize(static_cast<size_t>(next.width) * next.height);
			for (uint32_t y = 0; y < next.height; ++y) {
				const uint32_t y0 = std::min(src.height - 1, y * 2);
				const uint32_t y1 = std::min(src.height - 1, y * 2 + 1);
				for (uint32_t x = 0; x < next.width; ++x) {
					const uint32_t x0 = std::min(src.width - 1, x * 2);
					const uint32_t x1 = std::min(src.width - 1, x * 2 + 1);
					next.texels[static_cast<size_t>(y) * next.width + x] = std::max(
						std::max(src.texels[static_cast<size_t>(y0) * src.width + x0], src.texels[static_cast<size_t>(y0) * src.width + x1]),
						std::max(src.texels[static_cast<size_t>(y1) * src.width + x0], src.texels[static_cast<size_t>(y1) * src.width + x1]));
				}
			}
			levels.push_back(std::move(next));
		}
		return result;
	}

	static std::shared_ptr<const SnowMapData> FromBytes(std::span<const uint8_t> bytes, Util::ContentHash::Hash128 hash)
	{
		DirectX::ScratchImage source;
		if (FAILED(DirectX::LoadFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
			return {};
		return Decode(source, hash);
	}

	// Oversized custom maps work while selected without staying resident
	// after leaving the worldspace. The bundled base level is ~11 MiB.
	static bool Retain(const std::shared_ptr<const SnowMapData>& map)
	{
		return map && map->levels.front().texels.size() <= 16 * 1024 * 1024;
	}

	void Prime(const std::filesystem::path& path)
	{
		std::ifstream file(path, std::ios::binary | std::ios::ate);
		const auto length = static_cast<std::streamoff>(file.tellg());
		if (length <= 0 || length > 16 * 1024 * 1024)
			return;
		std::vector<uint8_t> bytes(static_cast<size_t>(length));
		if (!file.seekg(0).read(reinterpret_cast<char*>(bytes.data()), length))
			return;

		// Check dimensions before speculative decoding of a replacement DDS.
		DirectX::TexMetadata metadata{};
		if (FAILED(DirectX::GetMetadataFromDDSMemory(bytes.data(), bytes.size(), DirectX::DDS_FLAGS_NONE, metadata)) ||
			metadata.width > 4096 || metadata.height > 4096 || metadata.depth != 1 || metadata.arraySize != 1)
			return;
		auto ready = FromBytes(bytes, Util::ContentHash::HashBytes(bytes.data(), bytes.size()));
		std::shared_ptr<const SnowMapData> empty;
		if (Retain(ready))
			last.compare_exchange_strong(empty, ready);
	}

	std::shared_ptr<const SnowMapData> Load(const std::filesystem::path& path, std::span<const uint8_t> bytes)
	{
		if (bytes.empty()) {
			// The engine stream failed and D3D had to use its file fallback.
			DirectX::ScratchImage source;
			if (FAILED(DirectX::LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, source)))
				return {};
			return Decode(source, {});
		}
		const auto hash = Util::ContentHash::HashBytes(bytes.data(), bytes.size());
		if (auto cached = last.load(); cached && cached->hash == hash)
			return cached;
		auto decoded = FromBytes(bytes, hash);
		if (Retain(decoded))
			last.store(decoded);
		return decoded;
	}
};

namespace
{
	struct ExternalSnowCover
	{
		bool active = false;
		float2 mapScale;
		float2 mapOffset;
		float mapZscale = 0.0f;
		float heightOffset = 0.0f;
		float seasonalAltitude = 0.0f;
		float blendSmoothness = 1.0f;
		float weather = 0.0f;
		float minAngle = 0.0f;
		float maxAngle = 1.0f;
		std::shared_ptr<const SnowCover::SnowMapLevel> map;
	};

	std::mutex externalLock;
	std::shared_ptr<const ExternalSnowCover> externalSnapshot;
	std::array<uint64_t, 13> externalKey{};
	uint32_t externalRevision = 1;

	void PublishExternalSnowCover(bool a_loaded, const SnowCover::PerFrame& a_frame, const std::shared_ptr<const SnowCover::SnowMapData>& a_map)
	{
		auto snapshot = std::make_shared<ExternalSnowCover>();
		const auto& world = a_frame.wsettings;
		snapshot->active = a_loaded && world.EnableSnowCover != 0;
		snapshot->mapScale = world.mapScale;
		snapshot->mapOffset = world.mapOffset;
		snapshot->mapZscale = world.mapZscale;
		snapshot->heightOffset = a_frame.settings.SnowHeightOffset;
		snapshot->seasonalAltitude = a_frame.SeasonalAltitude;
		snapshot->blendSmoothness = world.BlendSmoothness;
		const float timeSnowing = a_frame.TimeSnowing;
		snapshot->weather = timeSnowing * timeSnowing * timeSnowing * std::max(500.0f, a_frame.SnowingDensity) / 500.0f;
		snapshot->minAngle = world.MinAngle;
		snapshot->maxAngle = world.MaxAngle;
		if (a_map)
			snapshot->map = { a_map, &a_map->levels.front() };

		const auto quantize = [](float a_value, float a_step) { return static_cast<uint64_t>(std::llround(a_value / a_step)); };
		const std::array<uint64_t, 13> key = {
			snapshot->active ? 1u : 0u,
			reinterpret_cast<std::uintptr_t>(snapshot->map.get()),
			std::bit_cast<uint32_t>(snapshot->mapScale.x),
			std::bit_cast<uint32_t>(snapshot->mapScale.y),
			std::bit_cast<uint32_t>(snapshot->mapOffset.x),
			std::bit_cast<uint32_t>(snapshot->mapOffset.y),
			quantize(std::clamp(snapshot->weather, -1.0f, 1.0f), 1.0f / 16.0f),
			quantize(snapshot->seasonalAltitude, 64.0f),
			quantize(snapshot->heightOffset, 16.0f),
			quantize(snapshot->mapZscale, 1.0f),
			quantize(snapshot->blendSmoothness, 1.0f),
			quantize(snapshot->minAngle, 0.01f),
			quantize(snapshot->maxAngle, 0.01f)
		};

		std::scoped_lock lock(externalLock);
		if (key != externalKey) {
			externalKey = key;
			if (++externalRevision == 0)
				externalRevision = 1;
		}
		externalSnapshot = std::move(snapshot);
	}

	float SampleExternalSnowCover(const ExternalSnowCover& a_snapshot, float a_x, float a_y, float a_landZ, float a_normalZ, float a_waterZ)
	{
		float map = 0.5f;
		if (const auto* level = a_snapshot.map.get(); level && level->width > 0 && level->height > 0) {
			const float u = std::clamp(a_x * a_snapshot.mapScale.x + a_snapshot.mapOffset.x, 0.0f, 1.0f) * static_cast<float>(level->width) - 0.5f;
			const float v = std::clamp(a_y * a_snapshot.mapScale.y + a_snapshot.mapOffset.y, 0.0f, 1.0f) * static_cast<float>(level->height) - 0.5f;
			const float u0f = std::floor(u);
			const float v0f = std::floor(v);
			const float fx = u - u0f;
			const float fy = v - v0f;
			const auto clampIndex = [](float a_value, uint32_t a_size) {
				return static_cast<size_t>(std::clamp(static_cast<int64_t>(a_value), int64_t{ 0 }, static_cast<int64_t>(a_size) - 1));
			};
			const size_t x0 = clampIndex(u0f, level->width);
			const size_t x1 = clampIndex(u0f + 1.0f, level->width);
			const size_t y0 = clampIndex(v0f, level->height);
			const size_t y1 = clampIndex(v0f + 1.0f, level->height);
			const auto texel = [level](size_t a_tx, size_t a_ty) {
				return static_cast<float>(level->texels[a_ty * level->width + a_tx]) / 255.0f;
			};
			const float top = std::lerp(texel(x0, y0), texel(x1, y0), fx);
			const float bottom = std::lerp(texel(x0, y1), texel(x1, y1), fx);
			map = std::lerp(top, bottom, fy);
		}

		const float environment = (a_landZ - a_snapshot.heightOffset + (map - 0.5f) * a_snapshot.mapZscale + a_snapshot.seasonalAltitude) / std::max(a_snapshot.blendSmoothness, 1.0f);
		const float weather = std::clamp(a_snapshot.weather * std::max(a_snapshot.minAngle, a_normalZ), -1.0f, 1.0f);
		const float slope = std::clamp((a_normalZ - a_snapshot.minAngle) / std::max(a_snapshot.maxAngle - a_snapshot.minAngle, 1e-4f), 0.0f, 1.0f);
		const float water = std::clamp((a_waterZ - a_landZ + 64.0f) / 72.0f, 0.0f, 1.0f);
		const float waterFade = water * water * (3.0f - 2.0f * water);
		return std::max(std::clamp(std::max(environment, weather), 0.0f, 1.0f) - waterFade, 0.0f) * slope * slope * (3.0f - 2.0f * slope);
	}
}

extern "C" __declspec(dllexport) uint32_t BottledShaders_SnowCoverAPIVersion()
{
	return 1;
}

extern "C" __declspec(dllexport) uint32_t BottledShaders_GetSnowCoverRevision()
{
	std::scoped_lock lock(externalLock);
	return externalSnapshot && externalSnapshot->active ? externalRevision : 0;
}

extern "C" __declspec(dllexport) bool BottledShaders_GetSnowCover(float a_x, float a_y, float a_landZ, float a_normalZ, float a_waterZ, float* a_amount)
{
	if (!a_amount)
		return false;
	*a_amount = 0.0f;
	std::shared_ptr<const ExternalSnowCover> snapshot;
	{
		std::scoped_lock lock(externalLock);
		snapshot = externalSnapshot;
	}
	if (!snapshot || !snapshot->active)
		return false;
	*a_amount = SampleExternalSnowCover(*snapshot, a_x, a_y, a_landZ, a_normalZ, a_waterZ);
	return true;
}

static bool IsObjectLODTree(const char* a_name, const RE::BSShaderProperty* a_property)
{
	if (!a_name)
		return false;
	if (_strnicmp(a_name, "treepassthru", 12) == 0)
		return true;
	if (!a_property || !a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided))
		return false;

	std::string_view name(a_name);
	constexpr std::string_view largeRef = "-LargeRef";
	if (name.size() > largeRef.size() && _strnicmp(name.data() + name.size() - largeRef.size(), largeRef.data(), largeRef.size()) == 0)
		name.remove_suffix(largeRef.size());
	for (const std::string_view category : { "obj"sv, "objHD"sv, "objpassthru"sv }) {
		if (name.size() == category.size() && _strnicmp(name.data(), category.data(), name.size()) == 0)
			return true;
	}
	return false;
}

void SnowCover::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("nicer_foliage"), "Enable Nicer Foliage"), (bool*)&settings.EnableExpensiveFoliage);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("nicer_foliage_tooltip"), "Uses one more texture sample to put snow on edges of tree lods and grass."));
	}
	ImGui::Checkbox(T(TKEY("snow_on_mobile_objects"), "Snow on Mobile Objects"), (bool*)&settings.AffectHavok);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("snow_on_mobile_objects_tooltip"),
							  "Movable clutter (Havok rigidbodies) such as barrels, crates and dropped items will receive snow.\n"
							  "Snow stays on them while they move instead of vanishing. It is projected from world space,\n"
							  "so it drifts across the surface while an object is tumbling. Actors are never affected."));
	}
	ImGui::Checkbox(T(TKEY("tint_harvestable_plants"), "Tint Harvestable Plants"), (bool*)&settings.AffectFloraTint);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("tint_harvestable_plants_tooltip"),
							  "Lets the seasonal tree tint recolour harvestable flora such as mountain flowers,\n"
							  "lavender and deathbell. Their petals are not green, so the shift towards autumn\n"
							  "hues sends them to the wrong colour. Off by default; snow still settles on them."));
	}
	ImGui::SliderFloat(T(TKEY("snow_offset"), "Snow Offset"), &settings.SnowHeightOffset, -20000.0f, 20000.0f);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("snow_offset_tooltip"), "Moves the altitude that snow appears at. For testing purposes."));
	}
	ImGui::SliderFloat(T("feature.snow_cover.rooftop_snow", "Rooftop Snow"), &settings.RooftopSnow, 0.0f, MAX_ROOFTOP_SNOW, "%.0f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextWrapped("%s", T("feature.snow_cover.rooftop_snow_tooltip", "High, sky-exposed parts of buildings collect snow as if they were this many units higher (uses Skylighting). 0 disables it."));
	}
	{
		Util::DisableGuard disable(settings.RooftopSnow <= 0.0f);
		ImGui::SliderFloat(T("feature.snow_cover.rooftop_height", "Rooftop Height"), &settings.RooftopHeight, 32.0f, 1024.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T("feature.snow_cover.rooftop_height_tooltip", "Height above the base of a building where the extra snow is fully applied. Keeps it off streets, steps and porches."));
		}
		ImGui::SliderFloat(T("feature.snow_cover.rooftop_exposure", "Rooftop Sky Exposure"), &settings.RooftopExposure, 0.0f, 0.95f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextWrapped("%s", T("feature.snow_cover.rooftop_exposure_tooltip", "How open to the sky a surface must be before it gets extra snow. Higher keeps it off eaves, balconies and covered walkways."));
		}
	}
	ImGui::Checkbox(T(TKEY("melt_near_fire"), "Melt Snow Near Fire"), &fireMeltSettings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(T(TKEY("melt_near_fire_tooltip"),
						"Clears snow around placed fires (campfires, braziers, hearths).\n"
						"Spells, projectiles and impacts are ignored. The %u nearest fires are used."),
			MAX_FIRE_MELT_SOURCES);
	}
	if (fireMeltSettings.Enabled) {
		ImGui::SliderFloat(T(TKEY("fire_melt_radius"), "Fire Melt Radius"), &fireMeltSettings.RadiusScale, 1.0f, 16.0f, "%.1fx");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("fire_melt_radius_tooltip"), "Melt radius as a multiple of the fire's size."));
		}
		ImGui::SliderFloat(T(TKEY("fire_melt_strength"), "Fire Melt Strength"), &fireMeltSettings.Strength, 0.0f, 1.0f, "%.2f");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("fire_melt_strength_tooltip"), "How much snow is removed at the fire. 1 = bare ground."));
		}
		ImGui::Text(T(TKEY("tracked_fires"), "Tracked fires: %u"), static_cast<uint32_t>(trackedFires.size()));
	}
	ImGui::Checkbox(T(TKEY("survival_mode_cold"), "Survival Mode Cold"), &survivalEnabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("survival_mode_cold_tooltip"),
							  "Snow-covered ground under the player counts as a Freezing area for Survival Mode\n"
							  "(Creation Club and Survival Mode Improved), so seasonal snow in mild regions makes you cold."));
	}
	if (survivalEnabled)
		ImGui::Text(T(TKEY("snow_at_player"), "Snow at player: %.2f (%s)"), survivalSnowAmount,
			survivalGlobal ?
				(survivalSnowy ? T(TKEY("survival_freezing"), "freezing") : T(TKEY("survival_clear"), "clear")) :
				T(TKEY("survival_missing"), "Survival Mode not found"));
	ImGui::Separator();
	ImGui::Text("%s", T(TKEY("config_scope"), "Each config applies to one worldspace or interior cell."));
	ImGui::Text("%s", T(TKEY("config_applied"), "Saved config will be applied when you enter the worldspace."));

	if (ImGui::TreeNodeEx(T(TKEY("worldspace_config"), "Worldspace Config"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Text(T(TKEY("current_worldspace"), "Current worldspace/cell: %s"), last_worldspace.c_str());
		ImGui::Text(T(TKEY("config_status"), "Config status: %s"), status.c_str());

		ImGui::SameLine();
		if (Util::Button(T(TKEY("reload"), "Reload"))) {
			last_worldspace = "";
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("reload_tooltip"),
								  "Reloads the config for current worldspace from file."
								  "Reload is required to load new texture paths."));
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("save"), "Save"))) {
			SaveConfig();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("save_tooltip"), "Saves the current config to a file."));
		}
		ImGui::SameLine();
		if (Util::Button(T(TKEY("defaults"), "Defaults"))) {
			const uint enabled = wsettings.EnableSnowCover;
			ResetWorldConfig();
			wsettings.EnableSnowCover = enabled;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("defaults_tooltip"), "Resets the current config to default values."));
		}
		ImGui::Separator();
		ImGui::Checkbox(T(TKEY("enable_snow_cover"), "Enable Snow Cover"), (bool*)&wsettings.EnableSnowCover);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enable_snow_cover_tooltip"), "Enables the feature. This is set automatically when a config is found."));
		}
		if (wsettings.EnableSnowCover) {
			ImGui::Checkbox(T(TKEY("affect_grass_tint"), "Affect Grass Tint"), (bool*)&wsettings.AffectGrassTint);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("affect_grass_tint_tooltip"), "Should grass turn yellow?"));
			}
			ImGui::Checkbox(T(TKEY("affect_tree_tint"), "Affect Tree Tint"), (bool*)&wsettings.AffectTreeTint);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("affect_tree_tint_tooltip"), "Should trees turn yellow?"));
			}
			ImGui::SliderFloat(T(TKEY("foliage_color_height_offset"), "Foliage Color Height Offset"), &wsettings.FoliageHeightOffset, -2000.0f, 2000.0f);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("foliage_color_height_offset_tooltip"), "How far below/above the snow line should the foliage color start changing?"));
			}
			ImGui::SliderFloat(T(TKEY("blend_smoothness"), "Blend smoothness"), &wsettings.BlendSmoothness, 1.f, 10000.0f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("blend_smoothness_tooltip"), "How gradual the snow transition is."));
			}
			if (ImGui::TreeNodeEx(T(TKEY("distance"), "Distance"))) {
				ImGui::SliderFloat(T(TKEY("weather_fade_start"), "Weather Fade Start"), &wsettings.WeatherFadeStart, 0.0f, 200000.0f, "%.0f");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("weather_fade_start_tooltip"),
										  "Camera distance at which weather-driven snow starts fading out.\n"
										  "Keep it above ~10000 or the fade lands on the terrain LOD and the snow front crawls with the camera.\n"
										  "Seasonal and altitude snow is never distance-faded."));
				}
				ImGui::SliderFloat(T(TKEY("weather_fade_end"), "Weather Fade End"), &wsettings.WeatherFadeEnd, 0.0f, 300000.0f, "%.0f");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("weather_fade_end_tooltip"), "Camera distance at which weather-driven snow is gone entirely."));
				}
				ImGui::SliderFloat(T(TKEY("object_fade_start"), "Object Fade Start"), &wsettings.ObjectFadeStart, 0.0f, 40000.0f, "%.0f");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("object_fade_start_tooltip"), "Camera distance at which snow on statics and trees starts weakening."));
				}
				ImGui::SliderFloat(T(TKEY("object_fade_end"), "Object Fade End"), &wsettings.ObjectFadeEnd, 0.0f, 40000.0f, "%.0f");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("object_fade_end_tooltip"), "Camera distance at which that falloff is complete."));
				}
				ImGui::SliderFloat(T(TKEY("object_fade_amount"), "Object Fade Amount"), &wsettings.ObjectFadeAmount, 0.0f, 1.0f, "%.2f");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("object_fade_amount_tooltip"),
										  "Fraction of snow removed from distant statics and trees.\n"
										  "Set to 0 to disable the falloff entirely. Keeps DynDOLOD ultra-tree billboards from reading as white slabs."));
				}
				ImGui::TreePop();
			}
			if (ImGui::TreeNodeEx(T(TKEY("weather_and_seasons"), "Weather and Seasons"))) {
				ImGui::SliderInt(T(TKEY("max_summer_month"), "Maximum Summer Month"), (int*)&MaxSummerMonth, 0, 11);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("max_summer_month_tooltip"), "In which month is the snow line highest?"));
				}
				ImGui::SliderInt(T(TKEY("max_winter_month"), "Maximum Winter Month"), (int*)&MaxWinterMonth, 0, 11);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("max_winter_month_tooltip"), "In which month is the snow line lowest?"));
				}
				ImGui::SliderFloat(T(TKEY("summer_height_offset"), "Summer Height Offset"), &SummerHeightOffset, -20000.0f, 20000.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("summer_height_offset_tooltip"), "What is the snow line altitude in summer?"));
				}
				ImGui::SliderFloat(T(TKEY("winter_height_offset"), "Winter Height Offset"), &WinterHeightOffset, -20000.0f, 20000.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("winter_height_offset_tooltip"), "What is the snow line altitude in winter?"));
				}
				ImGui::SliderFloat(T(TKEY("snowing_speed"), "Snowing speed"), &snowing_speed, 0.01f, 10.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("snowing_speed_tooltip"), "How fast snowy weather accumulates snow. Also depends on the weather settings."));
				}
				ImGui::SliderFloat(T(TKEY("melting_speed"), "Melting speed"), &melting_speed, 0.01f, 10.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("melting_speed_tooltip"), "How fast snow (under snow line) disappears when it is not snowing."));
				}
				ImGui::TreePop();
			}

			if (ImGui::TreeNodeEx(T(TKEY("snow_map"), "Snow Map"))) {
				ImGui::InputText(T(TKEY("map_texture"), "Map texture"), mapbuf, 128);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("map_texture_tooltip"), "Path to the map texture relative to Data folder. Interpreted as grayscale."));
				}
				bool boundsChanged = ImGui::InputFloat(T(TKEY("map_min_x"), "Min X"), &mapMin.x, 0.0f, 10.0f);
				boundsChanged |= ImGui::InputFloat(T(TKEY("map_min_y"), "Min Y"), &mapMin.y, 0.0f, 10.0f);
				boundsChanged |= ImGui::InputFloat(T(TKEY("map_max_x"), "Max X"), &mapMax.x, 0.0f, 10.0f);
				boundsChanged |= ImGui::InputFloat(T(TKEY("map_max_y"), "Max Y"), &mapMax.y, 0.0f, 10.0f);
				if (boundsChanged)
					UpdateMapTransform();

				map_tex = std::filesystem::path(mapbuf);
				ImGui::SliderFloat(T(TKEY("map_z_scale"), "Snow Map Z Scale"), &wsettings.mapZscale, 0.1f, 10000.0f);
				ImGui::TreePop();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("snow_map_tooltip"), "A grayscale map of the worldspace that offsets the altitude snow appears at. Relative to game Data folder, without '.dds' "));
			}

			if (ImGui::TreeNodeEx(T(TKEY("material"), "Material"))) {
				ImGui::SliderFloat(T(TKEY("min_angle"), "Min Angle"), &wsettings.MinAngle, 0.0f, 1.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("min_angle_tooltip"), "The angle snow starts appearing at. 0 = horizontal, 1 = vertical."));
				}
				ImGui::SliderFloat(T(TKEY("max_angle"), "Max Angle"), &wsettings.MaxAngle, 0.0f, 1.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("max_angle_tooltip"), "The angle snow is fully visible at. 0 = horizontal, 1 = vertical."));
				}
				ImGui::InputText(T(TKEY("main_texture"), "Main texture"), tbuf, 128);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("main_texture_tooltip"), "Path to the main texture relative to Data folder, without '.dds'. Needs to be a PBR texture with a diffuse, _n, and _rmaos."));
				}
				main_tex = std::string(tbuf);
				ImGui::InputText(T(TKEY("alt_texture"), "Alt texture"), altbuf, 128);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("alt_texture_tooltip"), "Optional path to the alternative texture relative to Data folder, without '.dds'. Needs to be a PBR texture with a diffuse, _n, and _rmaos."));
				}
				alt_tex = std::string(altbuf);
				ImGui::ColorEdit4(T(TKEY("main_tint"), "Main Tint"), &wsettings.MainTint.x);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("main_tint_tooltip"), "Tint for the main texture. Alpha only affects the color but not roughness etc."));
				}
				ImGui::InputFloat(T(TKEY("main_specular"), "Main Specular"), &wsettings.MainSpec, 0.0f, 1.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("main_specular_tooltip"), "The main specular multiplier. Most materials = 0.04, snow = 0.02"));
				}
				ImGui::ColorEdit4(T(TKEY("alt_tint"), "Alt Tint"), &wsettings.AltTint.x);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("alt_tint_tooltip"), "Tint for the alternative texture. Alpha only affects the color but not roughness etc."));
				}
				ImGui::InputFloat(T(TKEY("alt_specular"), "Alt Specular"), &wsettings.AltSpec, 0.0f, 1.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("alt_specular_tooltip"), "The alternative specular multiplier. Most materials = 0.04, snow = 0.02"));
				}
				ImGui::SliderFloat(T(TKEY("peak_main_angle"), "Peak Main Angle"), &wsettings.PeakMainAngle, 0.0f, 1.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("peak_main_angle_tooltip"), "The angle at which the main texture is the strongest. The stronger wins. 0 = horizontal, 1 = vertical."));
				}
				ImGui::SliderFloat(T(TKEY("peak_alt_angle"), "Peak Alt Angle"), &wsettings.PeakAltAngle, 0.0f, 1.0f);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("peak_alt_angle_tooltip"), "The angle at which the alternative texture is the strongest. The stronger wins. 0 = horizontal, 1 = vertical."));
				}
				ImGui::SliderFloat(T(TKEY("uv_scale"), "UV Scale"), &wsettings.UVScale, 0.1f, 10.f, "%.1f");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("%s", T(TKEY("uv_scale_tooltip"), "The UV scale of both textures."));
				}
				ImGui::Text("%s", T(TKEY("glint"), "Glint"));
				ImGui::SliderFloat(T(TKEY("screenspace_scale"), "Screenspace Scale"), &wsettings.ScreenSpaceScale, 0.f, 3.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("log_microfacet_density"), "Log Microfacet Density"), &wsettings.LogMicrofacetDensity, 0.f, 40.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("microfacet_roughness"), "Microfacet Roughness"), &wsettings.MicrofacetRoughness, 0.f, 1.f, "%.3f");
				ImGui::SliderFloat(T(TKEY("density_randomization"), "Density Randomization"), &wsettings.DensityRandomization, 0.f, 5.f, "%.3f");
				ImGui::TreePop();
			}
		}
		ImGui::TreePop();
	}
}

void SnowCover::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	ImGui::Text("%s  %.3f", T("feature.snow_cover.debug_month", "Month"), perFrame.Month);
	ImGui::Text("%s  %.3f", T("feature.snow_cover.debug_accumulation", "Snow accumulation"), perFrame.TimeSnowing);
	ImGui::Text("%s  %.3f", T("feature.snow_cover.debug_density", "Snowfall density"), perFrame.SnowingDensity);
	if (debug_text != nullptr)
		ImGui::TextUnformatted(debug_text);
}

float SnowCover::GetSeasonalAltitude()
{
	auto forcedSeason = globals::features::streamLOD.GetForcedPo3SeasonForSnowCover();
	if (forcedSeason == 0u)
		forcedSeason = Util::SeasonsOfSkyrim::QuerySeasonsOfSkyrimLive().seasonOverride;

	const float maxMonth = static_cast<float>(std::max(MaxSummerMonth, MaxWinterMonth));
	const float minMonth = static_cast<float>(std::min(MaxSummerMonth, MaxWinterMonth));
	// Coincident peaks have no calendar slope, but an explicit winter or summer still selects its height.
	if (maxMonth == minMonth) {
		if (forcedSeason == 1u)
			return -WinterHeightOffset;
		if (forcedSeason == 3u)
			return -SummerHeightOffset;
		return -0.5f * (SummerHeightOffset + WinterHeightOffset);
	}

	float summerToWinter;
	float month = (maxMonth + minMonth) / 2.0f;
	if (const auto forcedMonth = Util::SeasonsOfSkyrim::ResolveForcedSeasonMonth(MaxSummerMonth, MaxWinterMonth, forcedSeason)) {
		month = *forcedMonth;
	} else if (auto calendar = RE::Calendar::GetSingleton()) {
		auto time = calendar->GetTime();
		month = static_cast<float>(time.tm_mon + (time.tm_mday + (time.tm_hour + (time.tm_min + time.tm_sec / 60.0) / 60.0) / 24.0) / 32.0);
	}
	if (month > maxMonth) {
		summerToWinter = (month - maxMonth) / (minMonth + 12.0f - maxMonth);
		if (MaxWinterMonth > MaxSummerMonth)
			summerToWinter = 1.0f - summerToWinter;
	} else if (month < minMonth) {
		summerToWinter = (12.0f - maxMonth + month) / (minMonth + 12.0f - maxMonth);
		if (MaxSummerMonth > MaxWinterMonth)
			summerToWinter = 1.0f - summerToWinter;
	} else {
		summerToWinter = (month - minMonth) / (maxMonth - minMonth);
		if (MaxSummerMonth > MaxWinterMonth)
			summerToWinter = 1.0f - summerToWinter;
	}

	return -std::lerp(SummerHeightOffset, WinterHeightOffset, summerToWinter);
}

SnowCover::PerFrame SnowCover::GetCommonBufferData()
{
	Reload();

	bool snowing = false;
	bool raining = false;
	if (wsettings.EnableSnowCover) {
		snowingDensity = 0;
		if (auto sky = RE::Sky::GetSingleton()) {
			if (auto currentWeather = sky->currentWeather) {
				if (currentWeather->precipitationData) {
					float particleDensity = currentWeather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
					float particleGravity = currentWeather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kGravityVelocity).f;
					snowingDensity = particleDensity * particleGravity;
				}
				if (currentWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow)) {
					snowing = true;
				} else if (currentWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
					raining = true;
				}
			}
		}
	} else {
		snowingDensity = 0;
	}
	if (auto calendar = RE::Calendar::GetSingleton()) {
		// Elapsed game hours from the absolute clock. The hour of day alone reads a load to an earlier time as
		// nearly a whole day (instantly burying or clearing everything) and a 24 h wait as no time at all.
		const float hoursPassed = calendar->GetHoursPassed();
		const float diff = (lastHoursPassed >= 0.0f && hoursPassed > lastHoursPassed) ? hoursPassed - lastHoursPassed : 0.0f;
		lastHoursPassed = hoursPassed;
		if (snowing)
			timeSnowing += diff * snowing_speed;
		else if (raining) {
			timeSnowing -= 2 * diff * melting_speed;
		} else {
			if (timeSnowing > 0) {
				timeSnowing = std::max(timeSnowing - diff * melting_speed, 0.0f);
			} else if (timeSnowing < 0) {
				timeSnowing = std::min(timeSnowing + diff * melting_speed, 0.0f);
			}
		}

		timeSnowing = std::clamp(timeSnowing, -2.0f, 2.0f);

		auto time = calendar->GetTime();
		perFrame.Month = static_cast<float>(time.tm_mon + (time.tm_mday + (time.tm_hour + (time.tm_min + time.tm_sec / 60.0) / 60.0) / 24.0) / 32.0);
	}
	perFrame.SnowingDensity = snowingDensity;
	perFrame.TimeSnowing = timeSnowing;
	perFrame.SeasonalAltitude = GetSeasonalAltitude();
	perFrame.settings = settings;
	perFrame.wsettings = wsettings;

	if (fireMeltFrame.IsNewFrame()) {
		UpdateFireMelt();
		UpdateSurvival();
	}

	PublishExternalSnowCover(loaded, perFrame, snowMap);
	return perFrame;
}

void SnowCover::SetupResources()
{
	snowMapCache = std::make_shared<SnowMapCache>();
	if (globals::shaderCache->IsAsync() && !globals::shaderCache->backgroundCompilation) {
		// All stock worldspace configs share this altitude map. Only the
		// byte hash from the actual game stream determines a cache hit.
		auto path = Util::PathHelpers::GetShadersPath() / "SnowCover" / "Skyrim.dds";
		globals::shaderCache->EnqueueShaderWork([cache = snowMapCache, path] {
			cache->Prime(path);
		});
	}
	Reload();
}

void SnowCover::GameReset()
{
	// Accumulated snowfall belongs to the session being left; the next frame restarts the clock.
	lastHoursPassed = -1.0f;
	timeSnowing = 0.0f;
}

const char* GetWorldspace()
{
	auto curr_worldspace = "none";
	auto tes = RE::TES::GetSingleton();
	if (tes) {
		auto worldspace = tes->GetRuntimeData2().worldSpace;
		if (tes->interiorCell) {
			curr_worldspace = tes->interiorCell->GetFormEditorID();
		} else if (worldspace) {
			curr_worldspace = worldspace->GetFormEditorID();
		}
	}
	return (curr_worldspace && *curr_worldspace) ? curr_worldspace : "none";
}

void SnowCover::ResetWorldConfig()
{
	wsettings = WorldSettings{};
	MaxSummerMonth = DEFAULT_PEAK_SUMMER_MONTH;
	MaxWinterMonth = DEFAULT_PEAK_WINTER_MONTH;
	SummerHeightOffset = DEFAULT_SUMMER_HEIGHT_OFFSET;
	WinterHeightOffset = DEFAULT_WINTER_HEIGHT_OFFSET;
	snowing_speed = 1.0f;
	melting_speed = 1.0f;
	mapMin = DEFAULT_MAP_MIN;
	mapMax = DEFAULT_MAP_MAX;
	UpdateMapTransform();
	map_tex.clear();
	main_tex.clear();
	alt_tex.clear();
	mapbuf[0] = '\0';
	tbuf[0] = '\0';
	altbuf[0] = '\0';
	snowMap.reset();
}

void SnowCover::UpdateMapTransform()
{
	float2 extent = mapMax - mapMin;
	if (extent.x == 0.0f)
		extent.x = DEFAULT_MAP_MAX.x - DEFAULT_MAP_MIN.x;
	if (extent.y == 0.0f)
		extent.y = DEFAULT_MAP_MAX.y - DEFAULT_MAP_MIN.y;
	wsettings.mapScale = float2(1.0) / extent;
	wsettings.mapOffset = -mapMin * wsettings.mapScale;
}

void SnowCover::SaveConfig()
{
	if (last_worldspace.empty() || last_worldspace == "none") {
		status = T(TKEY("status_no_worldspace"), "Not in a named worldspace or cell, nothing to save to.");
		return;
	}
	map_tex = std::filesystem::path(mapbuf);
	main_tex = std::filesystem::path(tbuf);
	alt_tex = std::filesystem::path(altbuf);
	json config = {
		{ "AffectGrassTint", wsettings.AffectGrassTint },
		{ "AffectTreeTint", wsettings.AffectTreeTint },
		{ "FoliageHeightOffset", wsettings.FoliageHeightOffset },
		{ "UVScale", wsettings.UVScale },
		{ "MaxSummerMonth", MaxSummerMonth },
		{ "MaxWinterMonth", MaxWinterMonth },
		{ "SummerHeightOffset", SummerHeightOffset },
		{ "WinterHeightOffset", WinterHeightOffset },
		{ "MapTexture", map_tex.generic_string() },
		{ "MapZscale", wsettings.mapZscale },
		{ "BlendSmoothness", wsettings.BlendSmoothness },
		{ "WeatherFadeStart", wsettings.WeatherFadeStart },
		{ "WeatherFadeEnd", wsettings.WeatherFadeEnd },
		{ "ObjectFadeStart", wsettings.ObjectFadeStart },
		{ "ObjectFadeEnd", wsettings.ObjectFadeEnd },
		{ "ObjectFadeAmount", wsettings.ObjectFadeAmount },
		{ "ScreenSpaceScale", wsettings.ScreenSpaceScale },
		{ "LogMicrofacetDensity", wsettings.LogMicrofacetDensity },
		{ "MicrofacetRoughness", wsettings.MicrofacetRoughness },
		{ "DensityRandomization", wsettings.DensityRandomization },
		{ "MapMin", json::array({ mapMin.x, mapMin.y }) },
		{ "MapMax", json::array({ mapMax.x, mapMax.y }) },
		{ "MainTexture", main_tex.generic_string() },
		{ "AltTexture", alt_tex.generic_string() },
		{ "MainTint", json::array({ wsettings.MainTint.x,
						  wsettings.MainTint.y,
						  wsettings.MainTint.z,
						  wsettings.MainTint.w }) },
		{ "AltTint", json::array({ wsettings.AltTint.x,
						 wsettings.AltTint.y,
						 wsettings.AltTint.z,
						 wsettings.AltTint.w }) },
		{ "SnowingSpeed", snowing_speed },
		{ "MeltingSpeed", melting_speed },
		{ "PeakMainAngle", wsettings.PeakMainAngle },
		{ "PeakAltAngle", wsettings.PeakAltAngle },
		{ "MinAngle", wsettings.MinAngle },
		{ "MaxAngle", wsettings.MaxAngle },
		{ "MainSpec", wsettings.MainSpec },
		{ "AltSpec", wsettings.AltSpec },
	};

	auto path = (Util::PathHelpers::GetShadersPath() / "SnowCover" / last_worldspace).replace_extension(std::filesystem::path(".json"));
	try {
		std::ofstream file(path);
		file << config.dump(4);
		file.close();
		if (!file) {
			status = I18n::GetSingleton()->Format(TKEY("status_save_failed"), { { "path", path.generic_string() } }, "Failed to save {path}");
			logger::error("[Snow Cover] Failed to write {}", path.generic_string());
			return;
		}
	} catch (const std::exception& e) {
		status = I18n::GetSingleton()->Format(TKEY("status_save_failed"), { { "path", path.generic_string() } }, "Failed to save {path}");
		logger::error("[Snow Cover] Error saving {}: {}", path.generic_string(), e.what());
		return;
	}
	status = I18n::GetSingleton()->Format(TKEY("status_saved"), { { "path", path.generic_string() } }, "Saved {path}");
}

void SnowCover::ReleaseTextures()
{
	for (auto& view : views)
		view = nullptr;
	ID3D11ShaderResourceView* srvs[std::tuple_size_v<decltype(views)>]{};
	globals::d3d::context->PSSetShaderResources(FIRST_SRV_SLOT, (uint)views.size(), srvs);
}

void SnowCover::Reload()
{
	const char* currentWorldspace = GetWorldspace();
	if (last_worldspace == currentWorldspace)
		return;
	FrameTrace::CpuStages timings;
	std::ifstream fileStream;
	std::filesystem::path path;
	try {
		std::string curr_worldspace = currentWorldspace;
		last_worldspace = curr_worldspace;
		ResetWorldConfig();
		ReleaseTextures();
		path = (Util::PathHelpers::GetShadersPath() / "SnowCover" / curr_worldspace).replace_extension(std::filesystem::path(".json"));
		if (!std::filesystem::exists(path)) {
			status = I18n::GetSingleton()->Format(TKEY("status_config_missing"), { { "path", path.generic_string() } }, "Config doesn't exist {path}");
			wsettings.EnableSnowCover = false;
			return;
		}
		fileStream = std::ifstream(path);
		if (!fileStream.is_open()) {
			status = T(TKEY("status_open_failed"), "Cannot open config.");
			wsettings.EnableSnowCover = false;
			logger::error("[Snow Cover] Cannot open config at {}", path.generic_string());
			return;
		}
	} catch (const std::system_error& e) {
		logger::error("[Snow Cover] Error opening file: {}", e.what());
	}

	auto whitelist_path = Util::PathHelpers::GetShadersPath() / "SnowCover" / "whitelist.txt";
	auto blacklist_path = Util::PathHelpers::GetShadersPath() / "SnowCover" / "blacklist.txt";

	whitelist = FormIdParser::parseTriNameFile(whitelist_path);
	blacklist = FormIdParser::parseTriNameFile(blacklist_path);

	json config;
	try {
		fileStream >> config;
		wsettings.AffectGrassTint = config["AffectGrassTint"];
		wsettings.AffectTreeTint = config["AffectTreeTint"];
		wsettings.FoliageHeightOffset = config["FoliageHeightOffset"];
		wsettings.UVScale = config["UVScale"];
		MaxSummerMonth = config["MaxSummerMonth"];
		MaxWinterMonth = config["MaxWinterMonth"];
		SummerHeightOffset = config["SummerHeightOffset"];
		WinterHeightOffset = config["WinterHeightOffset"];
		mapMin = float2(config["MapMin"][0], config["MapMin"][1]);
		mapMax = float2(config["MapMax"][0], config["MapMax"][1]);
		UpdateMapTransform();
		wsettings.mapZscale = config["MapZscale"];
		// Divisor of the snow-line blend everywhere; the other consumers already floor it at 1.
		wsettings.BlendSmoothness = std::max(1.0f, config["BlendSmoothness"].get<float>());
		// Shipped worldspace configs predate the distance knobs; operator[] would throw on them.
		wsettings.WeatherFadeStart = config.value("WeatherFadeStart", DEFAULT_WEATHER_FADE_START);
		wsettings.WeatherFadeEnd = config.value("WeatherFadeEnd", DEFAULT_WEATHER_FADE_END);
		wsettings.ObjectFadeStart = config.value("ObjectFadeStart", DEFAULT_OBJECT_FADE_START);
		wsettings.ObjectFadeEnd = config.value("ObjectFadeEnd", DEFAULT_OBJECT_FADE_END);
		wsettings.ObjectFadeAmount = config.value("ObjectFadeAmount", DEFAULT_OBJECT_FADE_AMOUNT);
		wsettings.ScreenSpaceScale = config["ScreenSpaceScale"];
		wsettings.LogMicrofacetDensity = config["LogMicrofacetDensity"];
		wsettings.MicrofacetRoughness = config["MicrofacetRoughness"];
		wsettings.DensityRandomization = config["DensityRandomization"];
		wsettings.MainTint = float4(config["MainTint"][0], config["MainTint"][1], config["MainTint"][2], config["MainTint"][3]);
		wsettings.AltTint = float4(config["AltTint"][0], config["AltTint"][1], config["AltTint"][2], config["AltTint"][3]);
		snowing_speed = config["SnowingSpeed"];
		melting_speed = config["MeltingSpeed"];
		wsettings.PeakMainAngle = config["PeakMainAngle"];
		wsettings.PeakAltAngle = config["PeakAltAngle"];
		wsettings.MinAngle = config["MinAngle"];
		wsettings.MaxAngle = config["MaxAngle"];
		wsettings.MainSpec = config["MainSpec"];
		wsettings.AltSpec = config["AltSpec"];
		main_tex = std::filesystem::path(config["MainTexture"].get<std::string>());
		copyString(main_tex.generic_string().c_str(), tbuf, 256);
		auto device = globals::d3d::device;
		auto context = globals::d3d::context;
		for (auto& view : views)
			view = nullptr;
		auto data_path = Util::PathHelpers::GetDataPath();
		auto loadDDS = [&](const std::filesystem::path& file, std::vector<uint8_t>* keep = nullptr) -> winrt::com_ptr<ID3D11ShaderResourceView> {
			winrt::com_ptr<ID3D11ShaderResourceView> view;
			RE::BSResourceNiBinaryStream stream(file.lexically_relative(data_path).make_preferred().string());
			if (stream.good() && stream.stream->totalSize > 0) {
				std::vector<uint8_t> buffer(stream.stream->totalSize);
				if (stream.read(buffer.data(), stream.stream->totalSize) &&
					SUCCEEDED(DirectX::CreateDDSTextureFromMemory(device, context, buffer.data(), buffer.size(), nullptr, view.put()))) {
					if (keep)
						*keep = std::move(buffer);
					return view;
				}
				view = nullptr;
			}
			if (FAILED(DirectX::CreateDDSTextureFromFile(device, context, file.native().c_str(), nullptr, view.put())))
				return nullptr;
			return view;
		};

		// A stock install has neither optional landscape material. Keep each absent
		// channel usable, including on packs supplying only custom diffuse maps.
		const auto bundled = Util::PathHelpers::GetShadersPath() / "SnowCover" / "default" / "main";
		constexpr std::array suffixes{ ".dds", "_n.dds", "_rmaos.dds" };
		auto loadMaterial = [&](const std::filesystem::path& base, size_t first) {
			for (size_t i = 0; i < suffixes.size(); ++i)
				views[first + i] = loadDDS(i ? std::filesystem::path(data_path / base).concat(suffixes[i]) : std::filesystem::path(data_path / base).replace_extension(suffixes[i]));
		};
		loadMaterial(main_tex, 0);
		const bool alternate = config.contains("AltTexture") && config["AltTexture"] != "";
		if (alternate) {
			alt_tex = std::filesystem::path(config["AltTexture"].get<std::string>());
			copyString(alt_tex.generic_string().c_str(), altbuf, 256);
			loadMaterial(alt_tex, 3);
		}
		const bool bundledOnly = main_tex.generic_string() == "textures/pbr/landscape/snow01" &&
		                         (!alternate || alt_tex.generic_string() == "textures/pbr/landscape/snow02") &&
		                         std::none_of(views.begin(), views.begin() + 6, [](const auto& view) { return !!view; });
		if (bundledOnly)
			logger::info("[Snow Cover] Using the bundled snow material for {}", currentWorldspace);
		for (size_t i = 0; i < suffixes.size(); ++i) {
			if (!views[i]) {
				if (!bundledOnly)
					logger::warn("[Snow Cover] Cannot load {}{}, using bundled map", main_tex.generic_string(), suffixes[i]);
				views[i] = loadDDS(std::filesystem::path(bundled).concat(suffixes[i]));
			}
			if (!views[i + 3]) {
				if (alternate && !bundledOnly)
					logger::warn("[Snow Cover] Cannot load {}{}, reusing main map", alt_tex.generic_string(), suffixes[i]);
				views[i + 3] = views[i];
			}
		}

		map_tex = std::filesystem::path(config["MapTexture"].get<std::string>());
		copyString(map_tex.generic_string().c_str(), mapbuf, 256);
		timings.Mark("Snow.Materials");
		const auto mapPath = std::filesystem::path(data_path / map_tex).concat(".dds");
		std::vector<uint8_t> mapBytes;
		views[6] = loadDDS(mapPath, &mapBytes);
		timings.Mark("Snow.AltitudeTexture");
		if (!views[6]) {
			logger::warn("Snow Cover: Error loading {}.dds texture", map_tex.generic_string());
			views[6] = loadDDS(data_path / "textures" / "gray.dds");
		} else {
			if (!snowMapCache)
				snowMapCache = std::make_shared<SnowMapCache>();
			snowMap = snowMapCache->Load(mapPath, mapBytes);
			timings.Mark("Snow.AltitudeCPU");
			if (!snowMap)
				logger::warn("[Snow Cover] Could not read {} on the CPU, Survival Mode ground snow ignores the altitude map here", mapPath.generic_string());
		}
		if (std::any_of(views.begin(), views.end(), [](const auto& view) { return !view; })) {
			status = T(TKEY("status_fallback_missing"), "Snow Cover disabled. A required fallback texture could not be loaded.");
			logger::error("[Snow Cover] Snow Cover disabled. A required fallback texture could not be loaded. Check {}", path.generic_string());
			ResetWorldConfig();
			ReleaseTextures();
			return;
		}
		wsettings.EnableSnowCover = true;
	} catch (const nlohmann::json::parse_error& e) {
		logger::error("[Snow Cover] failed to parse {} : {}", path.generic_string(), e.what());
		status = e.what();
		ResetWorldConfig();
		return;
	} catch (const nlohmann::json::exception& e) {
		logger::error("[Snow Cover] failed to parse {} : {}", path.generic_string(), e.what());
		status = e.what();
		ResetWorldConfig();
		return;
	} catch (...) {
		logger::error("[Snow Cover] unknown error when loading a config: {}", path.generic_string());
		status = T(TKEY("status_unknown_error"), "Unknown error.");
		return;
	}
	status = T(TKEY("status_loaded"), "Loaded.");
}

void SnowCover::Prepass()
{
	if (wsettings.EnableSnowCover) {
		ID3D11ShaderResourceView* srvs[std::tuple_size_v<decltype(views)>]{};
		for (size_t i = 0; i < views.size(); ++i)
			srvs[i] = views[i].get();
		globals::d3d::context->PSSetShaderResources(FIRST_SRV_SLOT, (uint)views.size(), srvs);
	}
}

void SnowCover::ReflectionsPrepass()
{
	Prepass();
}

void SnowCover::LoadSettings(json& o_json)
{
	settings = o_json;
	auto sanitize = [](float& a_value, float a_default, float a_min, float a_max) {
		a_value = std::clamp(std::isfinite(a_value) ? a_value : a_default, a_min, a_max);
	};
	sanitize(settings.RooftopSnow, DEFAULT_ROOFTOP_SNOW, 0.0f, MAX_ROOFTOP_SNOW);
	sanitize(settings.RooftopHeight, DEFAULT_ROOFTOP_HEIGHT, 32.0f, 1024.0f);
	sanitize(settings.RooftopExposure, DEFAULT_ROOFTOP_EXPOSURE, 0.0f, 0.95f);
	const FireMeltSettings defaults{};
	fireMeltSettings.Enabled = o_json.value("FireMeltEnabled", defaults.Enabled);
	fireMeltSettings.RadiusScale = std::clamp(o_json.value("FireMeltRadiusScale", defaults.RadiusScale), 1.0f, 16.0f);
	fireMeltSettings.Strength = std::clamp(o_json.value("FireMeltStrength", defaults.Strength), 0.0f, 1.0f);
	survivalEnabled = o_json.value("SurvivalEnabled", true);
}

void SnowCover::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["FireMeltEnabled"] = fireMeltSettings.Enabled;
	o_json["FireMeltRadiusScale"] = fireMeltSettings.RadiusScale;
	o_json["FireMeltStrength"] = fireMeltSettings.Strength;
	o_json["SurvivalEnabled"] = survivalEnabled;
}

void SnowCover::RestoreDefaultSettings()
{
	settings = {};
	fireMeltSettings = {};
	survivalEnabled = true;
}

bool SnowCover::IsWorldFireSource(RE::TESBoundObject* a_base)
{
	if (!a_base)
		return false;
	switch (a_base->GetFormType()) {
	case RE::FormType::Static:
	case RE::FormType::MovableStatic:
	case RE::FormType::Light:
	case RE::FormType::Activator:
	case RE::FormType::TalkingActivator:
	case RE::FormType::Furniture:
		return true;
	default:
		return false;
	}
}

bool SnowCover::IsFireGeometry(RE::BSGeometry* a_geometry)
{
	auto& data = a_geometry->GetGeometryRuntimeData();
	auto* property = data.shaderProperty.get();
	auto* alpha = data.alphaProperty.get();
	if (!property || !alpha || property->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
		return false;
	if ((alpha->alphaFlags & 0x1E0) != 0)
		return false;
	auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->material);
	if (!material)
		return false;

	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	if (property->flags.any(Flag::kSoftEffect))
		return !material->greyscaleTexturePath.empty() && property->flags.all(Flag::kGrayscaleToPaletteColor, Flag::kGrayscaleToPaletteAlpha);

	static REL::Relocation<const RE::NiRTTI*> stripParticlesRTTI{ RE::NiRTTI_BSStripParticleSystem };
	auto* particles = a_geometry->AsParticlesGeom();
	if (!particles || a_geometry->GetRTTI() == stripParticlesRTTI.get() || material->sourceTexturePath.empty())
		return false;
	auto* particleData = particles->GetParticlesRuntimeData().particleData.get();
	return particleData && particleData->GetParticlesRuntimeData().subTextureOffsetsCount != 0;
}

void SnowCover::CollectFireGeometry(RE::NiAVObject* a_object, bool a_hidden, bool& a_hasFire, std::vector<RE::NiBound>& a_samples)
{
	if (!a_object)
		return;
	const bool hidden = a_hidden || a_object->GetAppCulled();
	if (auto* geometry = a_object->AsGeometry()) {
		if (!IsFireGeometry(geometry))
			return;
		a_hasFire = true;
		if (!hidden && geometry->worldBound.radius > 0.0f)
			a_samples.push_back(geometry->worldBound);
		return;
	}
	if (auto* node = a_object->AsNode()) {
		for (auto& child : node->GetChildren())
			CollectFireGeometry(child.get(), hidden, a_hasFire, a_samples);
	}
}

bool SnowCover::ScanFireSources()
{
	for (auto& fire : trackedFires)
		++fire.missedScans;

	auto* tes = RE::TES::GetSingleton();
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!tes || !player)
		return false;

	auto merge = [](const RE::NiBound& a_lhs, const RE::NiBound& a_rhs) {
		const RE::NiPoint3 delta = a_rhs.center - a_lhs.center;
		const float distance = delta.Length();
		if (distance + a_rhs.radius <= a_lhs.radius)
			return a_lhs;
		if (distance + a_lhs.radius <= a_rhs.radius)
			return a_rhs;
		RE::NiBound combined;
		combined.radius = 0.5f * (distance + a_lhs.radius + a_rhs.radius);
		combined.center = a_lhs.center + delta * ((combined.radius - a_lhs.radius) / distance);
		return combined;
	};

	const auto eye = player->GetPosition();
	uint32_t classified = 0;
	fireClusters.clear();

	tes->ForEachReferenceInRange(player, FIRE_MELT_MAX_DISTANCE, [&](RE::TESObjectREFR* a_ref) {
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
			return RE::BSContainer::ForEachResult::kContinue;
		auto* base = a_ref->GetBaseObject();
		if (!IsWorldFireSource(base))
			return RE::BSContainer::ForEachResult::kContinue;
		const auto cached = fireBaseCache.find(base->GetFormID());
		const bool known = cached != fireBaseCache.end();
		if ((known && !cached->second) || (!known && classified >= MAX_FIRE_BASE_CLASSIFICATIONS_PER_SCAN))
			return RE::BSContainer::ForEachResult::kContinue;
		auto* root = a_ref->Get3D();
		if (!root)
			return RE::BSContainer::ForEachResult::kContinue;

		bool hasFire = false;
		fireSamples.clear();
		CollectFireGeometry(root, false, hasFire, fireSamples);
		if (!known) {
			fireBaseCache.emplace(base->GetFormID(), hasFire);
			++classified;
		}

		const auto refPosition = a_ref->GetPosition();
		const size_t first = fireClusters.size();
		for (const auto& sample : fireSamples) {
			if (sample.center.GetSquaredDistance(refPosition) > FIRE_MELT_MAX_REF_OFFSET * FIRE_MELT_MAX_REF_OFFSET)
				continue;
			auto cluster = std::find_if(fireClusters.begin() + first, fireClusters.end(), [&](const FireCluster& a_cluster) {
				return a_cluster.bound.center.GetSquaredDistance(sample.center) <= FIRE_MELT_CLUSTER_DISTANCE * FIRE_MELT_CLUSTER_DISTANCE;
			});
			if (cluster != fireClusters.end())
				cluster->bound = merge(cluster->bound, sample);
			else
				fireClusters.push_back({ a_ref->GetFormID(), static_cast<uint32_t>(fireClusters.size() - first), sample, 0.0f });
		}
		return RE::BSContainer::ForEachResult::kContinue;
	});

	for (auto& cluster : fireClusters)
		cluster.distanceSq = eye.GetSquaredDistance(cluster.bound.center);
	const size_t keep = std::min<size_t>(fireClusters.size(), MAX_TRACKED_FIRES);
	std::partial_sort(fireClusters.begin(), fireClusters.begin() + keep, fireClusters.end(), [](const FireCluster& a, const FireCluster& b) { return a.distanceSq < b.distanceSq; });

	for (size_t i = 0; i < keep; ++i) {
		const auto& cluster = fireClusters[i];
		const float radius = std::clamp(cluster.bound.radius, FIRE_MELT_MIN_RADIUS, FIRE_MELT_MAX_RADIUS);
		auto fire = std::find_if(trackedFires.begin(), trackedFires.end(), [&](const TrackedFire& a_fire) {
			return a_fire.refID == cluster.refID && a_fire.cluster == cluster.cluster;
		});
		if (fire == trackedFires.end()) {
			trackedFires.push_back({ cluster.refID, cluster.cluster, cluster.bound.center, radius, cluster.bound.center, radius, fireMeltSnap ? 1.0f : 0.0f, 0, 1 });
			continue;
		}
		fire->samples = std::min(fire->samples + 1, FIRE_MELT_FOOTPRINT_SAMPLES);
		const float sampleBlend = 1.0f / static_cast<float>(fire->samples);
		fire->sampleCenter += (cluster.bound.center - fire->sampleCenter) * sampleBlend;
		fire->sampleRadius += (radius - fire->sampleRadius) * sampleBlend;
		fire->missedScans = 0;
	}
	return classified < MAX_FIRE_BASE_CLASSIFICATIONS_PER_SCAN;
}

void SnowCover::UpdateFireMelt()
{
	if (!wsettings.EnableSnowCover || !fireMeltSettings.Enabled || fireMeltSettings.Strength <= 0.0f || globals::state->isLoadingMenuOpen) {
		trackedFires.clear();
		fireScanTimer = FIRE_MELT_SCAN_INTERVAL;
		fireMeltSnap = true;
		UploadFireMelt();
		return;
	}

	const float dt = std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, 0.1f);
	fireScanTimer += dt;
	if (fireScanTimer >= FIRE_MELT_SCAN_INTERVAL) {
		fireScanTimer = 0.0f;
		if (ScanFireSources())
			fireMeltSnap = false;
	}

	const float footprintBlend = 1.0f - std::exp(-dt / FIRE_MELT_FOOTPRINT_SMOOTHING);
	const float fadeStep = dt / FIRE_MELT_FADE_TIME;
	for (auto& fire : trackedFires) {
		fire.center += (fire.sampleCenter - fire.center) * footprintBlend;
		fire.radius += (fire.sampleRadius - fire.radius) * footprintBlend;
		fire.strength = std::clamp(fire.strength + (fire.missedScans < FIRE_MELT_GRACE_SCANS ? fadeStep : -fadeStep), 0.0f, 1.0f);
	}
	std::erase_if(trackedFires, [](const TrackedFire& a_fire) { return a_fire.missedScans >= FIRE_MELT_GRACE_SCANS && a_fire.strength <= 0.0f; });

	UploadFireMelt();
}

void SnowCover::UploadFireMelt()
{
	auto& fireMelt = perFrame.fireMelt;
	fireMelt.Count = 0;
	fireMelt.Strength = fireMeltSettings.Strength;
	fireMelt.RadiusScale = fireMeltSettings.RadiusScale;
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (trackedFires.empty() || !player)
		return;

	const auto eye = player->GetPosition();
	fireOrder.clear();
	for (uint32_t i = 0; i < trackedFires.size(); ++i) {
		if (trackedFires[i].strength > 0.0f)
			fireOrder.emplace_back(eye.GetDistance(trackedFires[i].center), i);
	}
	const size_t ranked = std::min<size_t>(fireOrder.size(), MAX_FIRE_MELT_SOURCES + 1);
	std::partial_sort(fireOrder.begin(), fireOrder.begin() + ranked, fireOrder.end());

	const float slotCutoff = fireOrder.size() > MAX_FIRE_MELT_SOURCES ? fireOrder[MAX_FIRE_MELT_SOURCES].first : std::numeric_limits<float>::max();
	for (size_t i = 0; i < std::min<size_t>(ranked, MAX_FIRE_MELT_SOURCES); ++i) {
		const auto [distance, index] = fireOrder[i];
		const auto& fire = trackedFires[index];
		const float weight = fire.strength *
		                     std::clamp((FIRE_MELT_MAX_DISTANCE - distance) / FIRE_MELT_DISTANCE_FADE, 0.0f, 1.0f) *
		                     std::clamp((slotCutoff - distance) / FIRE_MELT_SLOT_FADE, 0.0f, 1.0f);
		const float radius = fire.radius * weight;
		if (radius >= 1.0f)
			fireMelt.Spheres[fireMelt.Count++] = { fire.center.x, fire.center.y, fire.center.z, radius };
	}
}

void SnowCover::Hooks::BSLightingShader_SetupGeometry::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	if (globals::features::snowCover.wsettings.EnableSnowCover) {
		globals::features::snowCover.BSLightingShader_Setup(Pass);
	}
	func(This, Pass, RenderFlags);
}

bool SnowCover::GetSnowMapMax(float a_u0, float a_v0, float a_u1, float a_v1, float& a_value) const
{
	if (!snowMap)
		return false;
	const auto& snowMapMax = snowMap->levels;
	const auto& base = snowMapMax.front();
	const float uMin = std::min(a_u0, a_u1);
	const float uMax = std::max(a_u0, a_u1);
	const float vMin = std::min(a_v0, a_v1);
	const float vMax = std::max(a_v0, a_v1);
	const float x0f = std::floor(uMin * base.width - 0.5f);
	const float x1f = std::floor(uMax * base.width - 0.5f) + 1.0f;
	const float y0f = std::floor(vMin * base.height - 0.5f);
	const float y1f = std::floor(vMax * base.height - 0.5f) + 1.0f;
	if (!(x0f >= 0.0f && y0f >= 0.0f && x1f < static_cast<float>(base.width) && y1f < static_cast<float>(base.height)))
		return false;

	const auto x0 = static_cast<uint32_t>(x0f);
	const auto x1 = static_cast<uint32_t>(x1f);
	const auto y0 = static_cast<uint32_t>(y0f);
	const auto y1 = static_cast<uint32_t>(y1f);
	size_t level = 0;
	while (level + 1 < snowMapMax.size() && ((x1 >> level) - (x0 >> level) > 1 || (y1 >> level) - (y0 >> level) > 1))
		++level;

	const auto& map = snowMapMax[level];
	const uint32_t lx0 = std::min(map.width - 1, x0 >> level);
	const uint32_t lx1 = std::min(map.width - 1, x1 >> level);
	const uint32_t ly0 = std::min(map.height - 1, y0 >> level);
	const uint32_t ly1 = std::min(map.height - 1, y1 >> level);
	uint8_t result = 0;
	for (uint32_t y = ly0; y <= ly1; ++y)
		for (uint32_t x = lx0; x <= lx1; ++x)
			result = std::max(result, map.texels[static_cast<size_t>(y) * map.width + x]);
	a_value = result / 255.0f;
	return true;
}

SnowCover::LandCoverage SnowCover::GetLandCoverage() const
{
	const auto& world = perFrame.wsettings;
	return { world.mapScale, world.mapOffset, world.mapZscale, perFrame.settings.SnowHeightOffset,
		perFrame.SeasonalAltitude, perFrame.TimeSnowing, world.BlendSmoothness };
}

bool SnowCover::IsSnowFree(const LandCoverage& a_cover, float a_x, float a_y, float a_halfSize, float a_top) const
{
	if (!snowMap || !snowMap->boundsRedChannel || !(a_cover.timeSnowing <= 0.0f && a_cover.mapZscale >= 0.0f && a_cover.blendSmoothness > 0.0f))
		return false;

	float peak = 0.0f;
	if (!GetSnowMapMax((a_x - a_halfSize) * a_cover.mapScale.x + a_cover.mapOffset.x, (a_y - a_halfSize) * a_cover.mapScale.y + a_cover.mapOffset.y,
			(a_x + a_halfSize) * a_cover.mapScale.x + a_cover.mapOffset.x, (a_y + a_halfSize) * a_cover.mapScale.y + a_cover.mapOffset.y, peak))
		return false;

	// Include the CPU map's R8 conversion error and a margin at the snow line.
	const float height = a_top - a_cover.heightOffset + (peak + 2.0f / 255.0f - 0.5f) * a_cover.mapZscale + a_cover.seasonalAltitude;
	return height < -0.01f * std::max(a_cover.blendSmoothness, 1.0f);
}

bool SnowCover::IsSnowFree(RE::BSRenderPass* a_pass, uint32_t a_descriptor, uint32_t a_vanillaDescriptor) const
{
	using Flags = SIE::ShaderCache::LightingShaderFlags;
	using Techniques = SIE::ShaderCache::LightingShaderTechniques;

	const auto technique = static_cast<Techniques>(0x3F & (a_descriptor >> 24));
	if ((a_descriptor & static_cast<uint32_t>(Flags::Skinned)) != 0 || technique == Techniques::Eye || technique == Techniques::Hair)
		return false;

	const bool truePbr = (a_descriptor & static_cast<uint32_t>(Flags::TruePbr)) != 0;
	if (truePbr && (a_vanillaDescriptor & static_cast<uint32_t>(Flags::AnisoLighting)) != 0)
		return false;

	if (!wsettings.EnableSnowCover)
		return true;

	if (technique == Techniques::MTLand || technique == Techniques::MTLandLODBlend) {
		// PBR terrain has independent displacement scales per layer, unlike object materials.
		if (truePbr || !a_pass || !a_pass->geometry)
			return false;
		const auto& land = a_pass->geometry->worldBound;
		const auto cover = GetLandCoverage();
		return land.radius > 0.0f && IsSnowFree(cover, land.center.x, land.center.y, land.radius,
										 land.center.z + land.radius + 512.0f + 2.5f * std::max(cover.blendSmoothness, 1.0f));
	}
	if (technique == Techniques::LODLand || technique == Techniques::LODLandNoise)
		return false;

	const auto extra = globals::state->permutationData.ExtraShaderDescriptor;
	if (technique != Techniques::TreeAnim && (extra & static_cast<uint32_t>(State::ExtraShaderDescriptors::NoSnow)) != 0)
		return true;

	if (perFrame.TimeSnowing > 0.0f || !(wsettings.BlendSmoothness > 0.0f) || wsettings.mapZscale < 0.0f)
		return false;

	if (!a_pass || !a_pass->geometry)
		return false;

	float displacement = 0.0f;
	if (truePbr) {
		if (technique != Techniques::TreeAnim) {
			auto* material = a_pass->shaderProperty ? static_cast<BSLightingShaderMaterialPBR*>(a_pass->shaderProperty->material) : nullptr;
			displacement = 0.5f * std::max(0.0f, material ? material->GetDisplacementScale() : 1.0f);
		}
	} else if (technique == Techniques::Parallax || technique == Techniques::ParallaxOcc || technique == Techniques::Envmap || technique == Techniques::MultilayerParallax) {
		displacement = 0.5f;
	}

	const auto& bound = a_pass->geometry->worldBound;
	const float radius = std::max(0.0f, bound.radius);
	float mapValue = 0.0f;
	if (!GetSnowMapMax((bound.center.x - radius) * wsettings.mapScale.x + wsettings.mapOffset.x, (bound.center.y - radius) * wsettings.mapScale.y + wsettings.mapOffset.y,
			(bound.center.x + radius) * wsettings.mapScale.x + wsettings.mapOffset.x, (bound.center.y + radius) * wsettings.mapScale.y + wsettings.mapOffset.y, mapValue))
		return false;

	const bool rooftop = (extra & static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowRooftop)) != 0;
	const float top = bound.center.z + radius + 512.0f + (rooftop ? settings.RooftopSnow : 0.0f);
	const float env = (top - settings.SnowHeightOffset + (mapValue + 2.0f / 255.0f - 0.5f) * wsettings.mapZscale + perFrame.SeasonalAltitude) / wsettings.BlendSmoothness;
	if (env + 5.0f * displacement >= -0.01f)
		return false;

	const bool tintedTree = technique == Techniques::TreeAnim ? (extra & static_cast<uint32_t>(State::ExtraShaderDescriptors::NoFoliageTint)) == 0 :
	                                                            (extra & static_cast<uint32_t>(State::ExtraShaderDescriptors::SnowLODTree)) != 0;
	if (tintedTree && wsettings.AffectTreeTint && env >= wsettings.FoliageHeightOffset / 5000.0f - 0.01f)
		return false;

	return true;
}

void SnowCover::BSLightingShader_Setup(RE::BSRenderPass* a_pass)
{
	auto state = globals::state;
	auto userData = a_pass->geometry->GetUserData();
	auto name = a_pass->geometry->name.c_str();
	// Hash once per pass; fnv_hash dereferences unguarded and BSFixedString::c_str() can be null.
	const uint64_t nameHash = name ? FormIdParser::fnv_hash(name) : 0;
	static const RE::BSFixedString bsxKey{ "BSX" };
	const auto* bsxFlags = a_pass->geometry->GetExtraData<RE::BSXFlags>(bsxKey);
	const bool hasAnimation = bsxFlags && (bsxFlags->value & 2) != 0;
	auto* baseObject = userData ? userData->GetObjectReference() : nullptr;
	// Wind animation on TREE forms does not make them movable. Explicit blacklists still apply.
	const bool isTree = baseObject && baseObject->GetFormType() == RE::FormType::Tree;
	int canBeMoved = -1;
	const auto movable = [&]() {
		if (canBeMoved < 0)
			canBeMoved = userData->CanBeMoved() ? 1 : 0;
		return canBeMoved == 1;
	};
	if (!isTree && (hasAnimation || (userData && ((baseObject && baseObject->IsBoundAnimObject()) || movable()))) && !(name && whitelist.contains(nameHash))) {
		if (settings.AffectHavok && userData && userData->formType != RE::FormType::ActorCharacter && movable())
			state->permutationData.ExtraShaderDescriptor &= ~(uint)State::ExtraShaderDescriptors::NoSnow;
		else
			state->permutationData.ExtraShaderDescriptor |= (uint)State::ExtraShaderDescriptors::NoSnow;
	} else if (name && blacklist.contains(nameHash)) {
		state->permutationData.ExtraShaderDescriptor |= (uint)State::ExtraShaderDescriptors::NoSnow;
	} else {
		state->permutationData.ExtraShaderDescriptor &= ~(uint)State::ExtraShaderDescriptors::NoSnow;
	}

	if (!settings.AffectFloraTint && IsHarvestableFlora(userData))
		state->permutationData.ExtraShaderDescriptor |= (uint)State::ExtraShaderDescriptors::NoFoliageTint;
	else
		state->permutationData.ExtraShaderDescriptor &= ~(uint)State::ExtraShaderDescriptors::NoFoliageTint;

	if (settings.RooftopSnow > 0.0f && IsBuilding(userData))
		state->permutationData.ExtraShaderDescriptor |= (uint)State::ExtraShaderDescriptors::SnowRooftop;
	else
		state->permutationData.ExtraShaderDescriptor &= ~(uint)State::ExtraShaderDescriptors::SnowRooftop;

	if (!userData && IsObjectLODTree(name, a_pass->shaderProperty))
		state->permutationData.ExtraShaderDescriptor |= (uint)State::ExtraShaderDescriptors::SnowLODTree;
	else
		state->permutationData.ExtraShaderDescriptor &= ~(uint)State::ExtraShaderDescriptors::SnowLODTree;
}

bool SnowCover::IsBuilding(RE::TESObjectREFR* a_ref)
{
	if (!a_ref)
		return false;
	auto base = a_ref->GetObjectReference();
	if (!base)
		return false;
	const auto id = base->GetFormID();
	if (const auto cached = buildingBaseCache.find(id); cached != buildingBaseCache.end())
		return cached->second;

	bool building = false;
	if (base->GetFormType() == RE::FormType::Static || base->GetFormType() == RE::FormType::MovableStatic) {
		if (auto model = base->As<RE::TESModel>(); model && model->GetModel()) {
			std::string path = model->GetModel();
			std::transform(path.begin(), path.end(), path.begin(), [](unsigned char c) { return static_cast<char>(c == '/' ? '\\' : std::tolower(c)); });
			building = path.find("architecture\\") != std::string::npos || path.find("dungeons\\") != std::string::npos;
		}
	}
	if (buildingBaseCache.size() > 16384)
		buildingBaseCache.clear();
	buildingBaseCache.emplace(id, building);
	return building;
}

bool SnowCover::IsHarvestableFlora(RE::TESObjectREFR* a_ref)
{
	if (!a_ref)
		return false;
	auto base = a_ref->GetObjectReference();
	if (!base)
		return false;
	switch (base->GetFormType()) {
	case RE::FormType::Flora:
		return true;
	case RE::FormType::Tree:
		return static_cast<RE::TESObjectTREE*>(base)->produceItem != nullptr;
	default:
		return false;
	}
}

void SnowCover::DataLoaded()
{
	auto* dataHandler = RE::TESDataHandler::GetSingleton();
	auto* spell = dataHandler ? dataHandler->LookupForm<RE::SpellItem>(0x87F, "ccqdrsse001-survivalmode.esl") : nullptr;
	if (!spell || spell->effects.size() < 3) {
		logger::info("[Snow Cover] Survival Mode region spell not found, cold integration inactive");
		return;
	}
	survivalGlobal = RE::IFormFactory::Create<RE::TESGlobal>();
	if (!survivalGlobal)
		return;
	survivalGlobal->type = RE::TESGlobal::Type::kFloat;

	const auto prepend = [this](RE::Effect* effect, RE::CONDITION_ITEM_DATA::OpCode op, bool isOR) {
		auto* item = new RE::TESConditionItem();
		item->data.comparisonValue.f = 1.0f;
		item->data.functionData.function = RE::FUNCTION_DATA::FunctionID::kGetGlobalValue;
		item->data.functionData.params[0] = survivalGlobal;
		item->data.flags.isOR = isOR;
		item->data.flags.opCode = op;
		item->next = effect->conditions.head;
		effect->conditions.head = item;
	};
	prepend(spell->effects[0], RE::CONDITION_ITEM_DATA::OpCode::kLessThan, false);
	prepend(spell->effects[1], RE::CONDITION_ITEM_DATA::OpCode::kLessThan, false);
	prepend(spell->effects[2], RE::CONDITION_ITEM_DATA::OpCode::kGreaterThanOrEqualTo, true);
	logger::info("[Snow Cover] Survival Mode region conditions now read ground snow");
}

float SnowCover::GetEnvironmentSnowAmount(const RE::NiPoint3& a_position)
{
	float map = 0.5f;
	if (snowMap) {
		const auto& image = snowMap->levels.front();
		const float2 uv = float2(a_position.x, a_position.y) * wsettings.mapScale + wsettings.mapOffset;
		const auto x = static_cast<size_t>(std::clamp(uv.x, 0.0f, 1.0f) * static_cast<float>(image.width - 1) + 0.5f);
		const auto y = static_cast<size_t>(std::clamp(uv.y, 0.0f, 1.0f) * static_cast<float>(image.height - 1) + 0.5f);
		map = image.texels[y * image.width + x] / 255.0f;
	}
	return (a_position.z - settings.SnowHeightOffset + (map - 0.5f) * wsettings.mapZscale + perFrame.SeasonalAltitude) / std::max(wsettings.BlendSmoothness, 1.0f);
}

void SnowCover::UpdateSurvival()
{
	float amount = 0.0f;
	if (survivalEnabled && survivalGlobal && wsettings.EnableSnowCover) {
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* tes = RE::TES::GetSingleton();
		if (player && tes && !tes->interiorCell && !globals::state->isLoadingMenuOpen) {
			const float env = GetEnvironmentSnowAmount(player->GetPosition());
			const float snowTime = perFrame.TimeSnowing;
			const float weather = snowTime * snowTime * snowTime * std::max(500.0f, perFrame.SnowingDensity) / 500.0f;
			amount = std::clamp(std::max(env, weather), 0.0f, 1.0f);
		}
	}
	survivalSnowAmount = amount;
	if (amount <= SURVIVAL_SNOW_OFF)
		survivalSnowy = false;
	else if (amount >= SURVIVAL_SNOW_ON)
		survivalSnowy = true;
	if (survivalGlobal)
		survivalGlobal->value = survivalSnowy ? 1.0f : 0.0f;
}

#undef I18N_KEY_PREFIX
