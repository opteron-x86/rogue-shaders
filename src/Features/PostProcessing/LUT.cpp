#include "LUT.h"

#include "ColorGrading.h"
#include "Features/HDRDisplay.h"
#include "Features/PostProcessing.h"
#include "RasterPass.h"
#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

#include "CSEditor/SceneManager/CustomSceneControls.h"
#include "Presets/UnifiedPresetCatalog.h"

#include <DDSTextureLoader.h>
#include <DirectXTex.h>

#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Utils/FileSystem.h"
#include "Utils/UI.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cmath>
#include <format>
#include <fstream>
#include <imgui_stdlib.h>
#include <string_view>
#include <unordered_set>

#define I18N_KEY_PREFIX "feature.post_processing.lut."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LUT::Settings,
	LutPath,
	InputMin,
	InputMax,
	Intensity,
	Placement,
	SceneLut)

namespace
{
	constexpr std::uintmax_t kMaxCubeFileBytes = 64u * 1024u * 1024u;
	constexpr uint32_t kMaxCube1DSize = 16384u;
	constexpr uint32_t kMaxCube3DSize = 256u;

	std::string GetLowercaseExtension(const std::filesystem::path& path)
	{
		return Util::ToLower(path.extension().string());
	}

	bool IsSupportedLutExtension(const std::filesystem::path& path)
	{
		const auto ext = GetLowercaseExtension(path);
		return ext == ".cube" || ext == ".dds" || ext == ".png" || ext == ".bmp";
	}

	std::string NormalizeLutPathKey(std::string_view path)
	{
		std::string normalized(path);
		for (char& ch : normalized) {
			if (ch == '\\')
				ch = '/';
			else
				ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
		}
		return normalized;
	}

	bool IsPackArtworkFile(const std::filesystem::path& filePath, const UnifiedPresetCatalog::PackInfo* packInfo)
	{
		const std::string stem = Util::ToLower(Util::PathHelpers::ToUtf8(filePath.stem()));
		if (stem == "logo" || stem == "cover")
			return true;
		if (packInfo) {
			std::error_code ec;
			if (!packInfo->logoPath.empty() && std::filesystem::equivalent(filePath, packInfo->logoPath, ec))
				return true;
			if (!packInfo->coverPath.empty() && std::filesystem::equivalent(filePath, packInfo->coverPath, ec))
				return true;
		}
		return false;
	}

	void ScanLutDirectory(
		const std::filesystem::path& rootDir,
		std::string_view relativePrefix,
		bool fromActivePack,
		bool recursive,
		bool skipArtwork,
		const UnifiedPresetCatalog::PackInfo* packInfo,
		std::unordered_set<std::string>& seenKeys,
		std::vector<LUT::DiscoveredLut>& outEntries)
	{
		std::error_code ec;
		if (rootDir.empty() || !std::filesystem::is_directory(rootDir, ec))
			return;

		const auto tryAddEntry = [&](const std::filesystem::directory_entry& entry) {
			std::error_code entryEc;
			if (!entry.is_regular_file(entryEc))
				return;
			const auto& filePath = entry.path();
			if (Util::PathHelpers::IsHiddenLibraryEntry(filePath.filename()))
				return;
			if (!IsSupportedLutExtension(filePath))
				return;
			if (skipArtwork && IsPackArtworkFile(filePath, packInfo))
				return;

			const auto relPath = std::filesystem::relative(filePath, rootDir, entryEc);
			if (entryEc || relPath.empty())
				return;

			const std::string displayName = Util::PathHelpers::ToGenericUtf8(relPath);
			std::string relativePath = relativePrefix.empty() ? displayName : std::format("{}/{}", relativePrefix, displayName);
			if (!seenKeys.insert(NormalizeLutPathKey(relativePath)).second)
				return;

			outEntries.push_back(LUT::DiscoveredLut{
				.relativePath = std::move(relativePath),
				.displayName = displayName,
				.fromActivePack = fromActivePack,
			});
		};

		if (recursive) {
			std::filesystem::recursive_directory_iterator it(rootDir, std::filesystem::directory_options::skip_permission_denied, ec);
			std::filesystem::recursive_directory_iterator end;
			for (; !ec && it != end; it.increment(ec)) {
				std::error_code dirEc;
				if (it->is_directory(dirEc) && Util::PathHelpers::IsHiddenLibraryEntry(it->path().filename())) {
					it.disable_recursion_pending();
					continue;
				}
				tryAddEntry(*it);
			}
		} else {
			std::filesystem::directory_iterator it(rootDir, std::filesystem::directory_options::skip_permission_denied, ec);
			std::filesystem::directory_iterator end;
			for (; !ec && it != end; it.increment(ec))
				tryAddEntry(*it);
		}
	}

	std::string_view TrimAsciiWhitespace(std::string_view s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())))
			s.remove_prefix(1);
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
			s.remove_suffix(1);
		return s;
	}

	std::string_view NextToken(std::string_view& rest)
	{
		rest = TrimAsciiWhitespace(rest);
		if (rest.empty())
			return {};
		size_t end = 0;
		while (end < rest.size() && !std::isspace(static_cast<unsigned char>(rest[end])))
			++end;
		std::string_view token = rest.substr(0, end);
		rest.remove_prefix(end);
		return token;
	}

	bool ParseFloatToken(std::string_view token, float& outValue)
	{
		if (token.empty())
			return false;
		// std::from_chars rejects a leading '+', so strip it if present.
		if (token.front() == '+')
			token.remove_prefix(1);
		if (token.empty())
			return false;
		float parsed = 0.f;
		const char* begin = token.data();
		const char* end = begin + token.size();
		const auto result = std::from_chars(begin, end, parsed);
		if (result.ec != std::errc{} || result.ptr != end || !std::isfinite(parsed))
			return false;
		outValue = parsed;
		return true;
	}

	bool ParseUintToken(std::string_view token, uint32_t& outValue)
	{
		if (token.empty())
			return false;
		uint32_t parsed = 0;
		const char* begin = token.data();
		const char* end = begin + token.size();
		const auto result = std::from_chars(begin, end, parsed);
		if (result.ec != std::errc{} || result.ptr != end)
			return false;
		outValue = parsed;
		return true;
	}

	struct ParsedCubeLut
	{
		bool is3D = false;
		uint32_t size = 0;
		float3 domainMin{ 0.f, 0.f, 0.f };
		float3 domainMax{ 1.f, 1.f, 1.f };
		std::vector<float4> values;
	};

	/** @brief Parses an Adobe/Iridas 1D or 3D .cube LUT file, honoring DOMAIN_MIN/DOMAIN_MAX. */
	bool ParseCubeFile(const std::filesystem::path& path, ParsedCubeLut& outLut, std::string& outError)
	{
		std::error_code ec;
		const auto fileSize = std::filesystem::file_size(path, ec);
		if (ec) {
			outError = T("feature.post_processing.lut.cube_read_failed", "Failed to read .cube LUT file.");
			return false;
		}
		if (fileSize == 0 || fileSize > kMaxCubeFileBytes) {
			outError = T("feature.post_processing.lut.cube_invalid_size", "Invalid .cube file size.");
			return false;
		}

		std::ifstream file(path, std::ios::binary);
		if (!file.is_open()) {
			outError = T("feature.post_processing.lut.cube_read_failed", "Failed to read .cube LUT file.");
			return false;
		}

		uint32_t lut1DSize = 0;
		uint32_t lut3DSize = 0;
		bool hasDomainMin = false;
		bool hasDomainMax = false;
		bool firstLine = true;

		outLut = {};
		std::string line;
		while (std::getline(file, line)) {
			if (firstLine) {
				firstLine = false;
				// Strip UTF-8 BOM if present.
				if (line.size() >= 3 &&
					static_cast<unsigned char>(line[0]) == 0xEF &&
					static_cast<unsigned char>(line[1]) == 0xBB &&
					static_cast<unsigned char>(line[2]) == 0xBF) {
					line.erase(0, 3);
				}
			}

			if (const auto commentPos = line.find('#'); commentPos != std::string::npos)
				line.resize(commentPos);

			std::string_view view = TrimAsciiWhitespace(line);
			if (view.empty())
				continue;

			std::string_view rest = view;
			const std::string_view firstTok = NextToken(rest);
			if (firstTok.empty())
				continue;

			const char firstChar = firstTok.front();
			const bool looksNumeric =
				(firstChar >= '0' && firstChar <= '9') || firstChar == '-' || firstChar == '+' || firstChar == '.';

			if (looksNumeric) {
				float r = 0.f, g = 0.f, b = 0.f;
				const std::string_view tokG = NextToken(rest);
				const std::string_view tokB = NextToken(rest);
				if (!ParseFloatToken(firstTok, r) || !ParseFloatToken(tokG, g) || !ParseFloatToken(tokB, b)) {
					outError = T("feature.post_processing.lut.cube_malformed_data", "Malformed RGB triplet in .cube LUT file.");
					return false;
				}
				outLut.values.push_back(float4{ r, g, b, 1.f });
				continue;
			}

			std::string keyword(firstTok);
			std::transform(keyword.begin(), keyword.end(), keyword.begin(),
				[](unsigned char c) { return static_cast<char>(std::toupper(c)); });

			if (keyword == "TITLE") {
				continue;
			} else if (keyword == "LUT_1D_SIZE") {
				uint32_t n = 0;
				if (!ParseUintToken(NextToken(rest), n) || n < 2 || n > kMaxCube1DSize) {
					outError = T("feature.post_processing.lut.cube_invalid_1d_size", "Invalid LUT_1D_SIZE in .cube file (supported range: 2-16384).");
					return false;
				}
				if (lut1DSize != 0 || lut3DSize != 0) {
					outError = T("feature.post_processing.lut.cube_conflicting_size", "Conflicting or duplicate LUT size declaration in .cube file.");
					return false;
				}
				lut1DSize = n;
				outLut.values.reserve(lut1DSize);
			} else if (keyword == "LUT_3D_SIZE") {
				uint32_t n = 0;
				if (!ParseUintToken(NextToken(rest), n) || n < 2 || n > kMaxCube3DSize) {
					outError = T("feature.post_processing.lut.cube_invalid_3d_size", "Invalid LUT_3D_SIZE in .cube file (supported range: 2-256).");
					return false;
				}
				if (lut1DSize != 0 || lut3DSize != 0) {
					outError = T("feature.post_processing.lut.cube_conflicting_size", "Conflicting or duplicate LUT size declaration in .cube file.");
					return false;
				}
				lut3DSize = n;
				const size_t total = static_cast<size_t>(lut3DSize) * lut3DSize * lut3DSize;
				outLut.values.reserve(total);
			} else if (keyword == "DOMAIN_MIN") {
				float r = 0.f, g = 0.f, b = 0.f;
				if (!ParseFloatToken(NextToken(rest), r) || !ParseFloatToken(NextToken(rest), g) || !ParseFloatToken(NextToken(rest), b)) {
					outError = T("feature.post_processing.lut.cube_invalid_domain", "Invalid DOMAIN_MIN/DOMAIN_MAX in .cube file.");
					return false;
				}
				outLut.domainMin = float3{ r, g, b };
				hasDomainMin = true;
			} else if (keyword == "DOMAIN_MAX") {
				float r = 0.f, g = 0.f, b = 0.f;
				if (!ParseFloatToken(NextToken(rest), r) || !ParseFloatToken(NextToken(rest), g) || !ParseFloatToken(NextToken(rest), b)) {
					outError = T("feature.post_processing.lut.cube_invalid_domain", "Invalid DOMAIN_MIN/DOMAIN_MAX in .cube file.");
					return false;
				}
				outLut.domainMax = float3{ r, g, b };
				hasDomainMax = true;
			} else if (keyword == "LUT_1D_INPUT_RANGE" || keyword == "LUT_3D_INPUT_RANGE") {
				float lo = 0.f, hi = 1.f;
				if (!ParseFloatToken(NextToken(rest), lo) || !ParseFloatToken(NextToken(rest), hi)) {
					outError = T("feature.post_processing.lut.cube_invalid_domain", "Invalid DOMAIN_MIN/DOMAIN_MAX in .cube file.");
					return false;
				}
				if (!hasDomainMin)
					outLut.domainMin = float3{ lo, lo, lo };
				if (!hasDomainMax)
					outLut.domainMax = float3{ hi, hi, hi };
			} else {
				// Ignore benign vendor metadata keywords (e.g. LUT_IN_VIDEO_RANGE) in header.
				logger::debug("LUT .cube: ignoring header keyword '{}'", keyword);
			}
		}

		if (lut1DSize == 0 && lut3DSize == 0) {
			outError = T("feature.post_processing.lut.cube_missing_size", "Missing LUT_1D_SIZE or LUT_3D_SIZE in .cube file.");
			return false;
		}
		if (outLut.domainMax.x <= outLut.domainMin.x ||
			outLut.domainMax.y <= outLut.domainMin.y ||
			outLut.domainMax.z <= outLut.domainMin.z) {
			outError = T("feature.post_processing.lut.cube_invalid_domain", "Invalid DOMAIN_MIN/DOMAIN_MAX in .cube file.");
			return false;
		}

		outLut.is3D = lut3DSize != 0;
		outLut.size = outLut.is3D ? lut3DSize : lut1DSize;
		const size_t expectedCount = outLut.is3D ?
		                                 static_cast<size_t>(lut3DSize) * lut3DSize * lut3DSize :
		                                 static_cast<size_t>(lut1DSize);
		if (outLut.values.size() != expectedCount) {
			outError = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.cube_entry_count_mismatch",
				{ { "actual", std::to_string(outLut.values.size()) }, { "expected", std::to_string(expectedCount) } },
				"Invalid .cube entry count: found {actual}, expected {expected}.");
			return false;
		}
		return true;
	}

	std::string ExtractStatePath(const nlohmann::json& stateValue)
	{
		if (stateValue.is_object()) {
			if (const auto it = stateValue.find("path"); it != stateValue.end() && it->is_string())
				return it->get<std::string>();
		}
		return {};
	}

	float3 ComposeEffectiveMin(const LUT::LutResource& res, const float3& userMin)
	{
		const float3 span = res.domainMax - res.domainMin;
		return float3{
			res.domainMin.x + userMin.x * span.x,
			res.domainMin.y + userMin.y * span.y,
			res.domainMin.z + userMin.z * span.z
		};
	}

	float3 ComposeEffectiveMax(const LUT::LutResource& res, const float3& userMax)
	{
		const float3 span = res.domainMax - res.domainMin;
		return float3{
			res.domainMin.x + userMax.x * span.x,
			res.domainMin.y + userMax.y * span.y,
			res.domainMin.z + userMax.z * span.z
		};
	}

	std::string FormatLutInfo(const LUT::LutResource& res, int effectiveType)
	{
		if (res.isCube) {
			if (effectiveType == 3)
				return std::format(".cube 3D ({}x{}x{})", res.dimX, res.dimY, res.dimZ);
			return std::format(".cube 1D ({})", res.dimX);
		}
		if (effectiveType == 3)
			return std::format("3D DDS ({}x{}x{})", res.dimX, res.dimY, res.dimZ);
		if (effectiveType == 2)
			return std::format("3D-in-2D ({}x{})", res.dimX, res.dimY);
		return std::format("1D ({}x1)", res.dimX);
	}

	/** @brief Load/Clear acting on the feature's own LUT, as the main menu shows it. */
	void DrawBaseLutControls(LUT& lut)
	{
		const bool loadClicked = Util::Button(T(TKEY("load"), "Load"));
		if (loadClicked)
			lut.ReadTexture(lut.tempPath);
		ImGui::SameLine();
		const bool clearClicked = Util::Button(T(TKEY("clear"), "Clear"));
		if (clearClicked) {
			lut.Clear();
			lut.tempPath = "";
		}
		if (loadClicked || clearClicked)
			CustomSceneControls::RecordLutBaselineEdit(lut);
		if (!lut.errMsg.empty()) {
			ImGui::SameLine();
			Util::Text::Error("%s", lut.errMsg.c_str());
		}

		if (!lut.activeSlotA || lut.activeSlotA->lutType == -1) {
			ImGui::TextDisabled("%s", T(TKEY("loaded_texture_none"), "Loaded Texture: None"));
		} else if (lut.activeSlotB && lut.activeSlotB->lutType != -1 && lut.activeBlendWeight > 1e-4f && lut.activeBlendWeight < 1.f - 1e-4f) {
			ImGui::TextDisabled(T(TKEY("scene_blend_active"), "Scene Blend: %s (%.0f%%) + %s (%.0f%%)"),
				lut.activePathA.c_str(), (1.f - lut.activeBlendWeight) * 100.f,
				lut.activePathB.c_str(), lut.activeBlendWeight * 100.f);
		} else {
			ImGui::TextDisabled(T(TKEY("loaded_texture"), "Loaded Texture: %s"), lut.activePathA.c_str());
		}
	}
}

SceneBlend LUT::MakeSingleSceneLut(const std::string& path)
{
	SceneBlend blend;
	if (!path.empty()) {
		blend.states.push_back({ { "value", nlohmann::json{ { "path", path } } },
			{ "weight", 1.0f } });
	}
	return blend;
}

std::string LUT::ExtractPrimaryScenePath(const SceneBlend& blend)
{
	std::string bestPath;
	float bestWeight = -1.f;
	for (const auto& state : blend.states) {
		if (!state.is_object() || !state.contains("value") || !state.contains("weight") || !state["weight"].is_number())
			continue;
		const float weight = state["weight"].get<float>();
		if (!std::isfinite(weight) || weight <= 0.f)
			continue;
		const auto path = ExtractStatePath(state["value"]);
		if (!path.empty() && weight > bestWeight) {
			bestWeight = weight;
			bestPath = path;
		}
	}
	return bestPath;
}

int LUT::ResolveEffectiveLutType(const LutResource& res) const
{
	if (res.lutType == 0 || res.lutType == 1) {
		if (lut1DMode == 0 || lut1DMode == 1)
			return lut1DMode;
		return res.isCube ? 1 : 0;
	}
	return res.lutType;
}

void LUT::RefreshDiscoveredLuts()
{
	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	lutCatalogPackId = catalog.GetActivePackId();
	lutCatalogScanned = true;
	discoveredLuts.clear();

	std::unordered_set<std::string> seenKeys;

	const auto packRoot = catalog.GetActivePackRoot();
	if (!packRoot.empty()) {
		const auto* packInfo = catalog.FindPack(lutCatalogPackId);
		ScanLutDirectory(packRoot / "LUTs", "LUTs", true, true, false, packInfo, seenKeys, discoveredLuts);
		ScanLutDirectory(packRoot, "", true, false, true, packInfo, seenKeys, discoveredLuts);
	}

	ScanLutDirectory(
		Util::PathHelpers::GetCommunityShaderPath() / "LUTs",
		"Data/SKSE/Plugins/CommunityShaders/LUTs",
		false,
		true,
		false,
		nullptr,
		seenKeys,
		discoveredLuts);

	std::ranges::sort(discoveredLuts, [](const DiscoveredLut& a, const DiscoveredLut& b) {
		if (a.fromActivePack != b.fromActivePack)
			return a.fromActivePack;
		const std::string aName = NormalizeLutPathKey(a.displayName);
		const std::string bName = NormalizeLutPathKey(b.displayName);
		if (aName != bName)
			return aName < bName;
		return NormalizeLutPathKey(a.relativePath) < NormalizeLutPathKey(b.relativePath);
	});
}

const std::vector<LUT::DiscoveredLut>& LUT::GetDiscoveredLuts()
{
	const auto& activePackId = UnifiedPresetCatalog::GetSingleton().GetActivePackId();
	if (!lutCatalogScanned || lutCatalogPackId != activePackId)
		RefreshDiscoveredLuts();
	return discoveredLuts;
}

bool LUT::DrawLutPicker(std::string_view currentPath, bool disabled, const char* disabledTooltip)
{
	const auto& luts = GetDiscoveredLuts();
	const std::string_view effectivePath = !currentPath.empty() ? currentPath : std::string_view(tempPath);
	const std::string normalizedEffective = NormalizeLutPathKey(effectivePath);

	std::string previewText;
	for (const auto& entry : luts) {
		if (NormalizeLutPathKey(entry.relativePath) == normalizedEffective) {
			previewText = entry.displayName;
			break;
		}
	}
	if (previewText.empty()) {
		if (!effectivePath.empty()) {
			const auto fileName = Util::PathHelpers::FromUtf8(effectivePath).filename();
			previewText = fileName.empty() ? std::string(effectivePath) : Util::PathHelpers::ToUtf8(fileName);
		} else if (luts.empty()) {
			previewText = T(TKEY("lut_picker_empty"), "No LUT files found");
		} else {
			previewText = T(TKEY("lut_picker_placeholder"), "Select a LUT...");
		}
	}

	const float spacing = ImGui::GetStyle().ItemInnerSpacing.x;
	const float refreshWidth = Util::IconButtonSize();
	const float comboWidth = std::max(ImGui::CalcItemWidth() - refreshWidth - spacing, ImGui::GetFrameHeight() * 4.f);

	bool picked = false;
	ImGui::BeginDisabled(disabled);
	ImGui::SetNextItemWidth(comboWidth);
	if (ImGui::BeginCombo("##LutFilePicker", previewText.c_str(), ImGuiComboFlags_HeightLarge)) {
		if (ImGui::IsWindowAppearing())
			lutPickerSearch.clear();

		if (luts.empty()) {
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetDisabled());
			ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
			ImGui::TextUnformatted(T(TKEY("lut_picker_no_files_hint"),
				"Place .cube, .dds, .png or .bmp files in Data/SKSE/Plugins/CommunityShaders/LUTs/ or the active preset pack's LUTs/ folder."));
			ImGui::PopTextWrapPos();
			ImGui::PopStyleColor();
		} else {
			if (luts.size() > 6) {
				ImGui::SetNextItemWidth(-FLT_MIN);
				ImGui::InputTextWithHint("##LutPickerSearch", T(TKEY("lut_picker_search"), "Filter LUTs..."), &lutPickerSearch);
				ImGui::Separator();
			}

			const std::string query = NormalizeLutPathKey(lutPickerSearch);
			const auto matchesFilter = [&](const DiscoveredLut& entry) {
				if (query.empty())
					return true;
				return NormalizeLutPathKey(entry.displayName).contains(query) ||
				       NormalizeLutPathKey(entry.relativePath).contains(query);
			};

			auto drawGroup = [&](bool fromPack, const char* header) {
				bool headerDrawn = false;
				for (const auto& entry : luts) {
					if (entry.fromActivePack != fromPack || !matchesFilter(entry))
						continue;
					if (!headerDrawn) {
						ImGui::SeparatorText(header);
						headerDrawn = true;
					}
					ImGui::PushID(entry.relativePath.c_str());
					const bool selected = !normalizedEffective.empty() && NormalizeLutPathKey(entry.relativePath) == normalizedEffective;
					if (Util::Selectable(entry.displayName.c_str(), selected)) {
						tempPath = entry.relativePath;
						picked = true;
					}
					if (selected)
						ImGui::SetItemDefaultFocus();
					if (auto _tt = Util::HoverTooltipWrapper())
						ImGui::TextUnformatted(entry.relativePath.c_str());
					ImGui::PopID();
				}
				return headerDrawn;
			};

			const bool drewPack = drawGroup(true, T(TKEY("lut_picker_group_active_pack"), "Active Preset Pack"));
			const bool drewGlobal = drawGroup(false, T(TKEY("lut_picker_group_global"), "Community Shaders LUTs"));
			if (!drewPack && !drewGlobal)
				ImGui::TextDisabled("%s", T(TKEY("lut_picker_no_matches"), "No matching LUTs."));
		}
		ImGui::EndCombo();
	}
	ImGui::EndDisabled();
	if (disabled && disabledTooltip)
		Util::AddTooltip(disabledTooltip, Util::kTooltipWhenDisabled);

	ImGui::SameLine(0.f, spacing);
	if (Util::IconButton("##LutPickerRefresh", Icons::TI(ICON_TI_REFRESH),
			T(TKEY("lut_picker_refresh_tooltip"), "Rescan LUT folders for .cube, .dds, .png and .bmp files."))) {
		RefreshDiscoveredLuts();
	}

	ImGui::SameLine(0.f, spacing);
	ImGui::AlignTextToFramePadding();
	ImGui::TextUnformatted(T(TKEY("lut_file_picker"), "LUT File"));

	return picked;
}

void LUT::DrawSettings()
{
	ImGui::SeparatorText(T(TKEY("section_texture"), "Texture"));
	if (!CustomSceneControls::DrawLutScenePicker(*this)) {
		if (DrawLutPicker(activePathA)) {
			ReadTexture(tempPath);
			CustomSceneControls::RecordLutBaselineEdit(*this);
		}
	}

	ImGui::InputText(T(TKEY("lut_texture_path"), "LUT Texture Path"), &tempPath);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("relative_path_starts_from_game_executable_directory_supports"),
			"Relative path starts from game executable directory. Supports cube/dds/bmp/png format."));

	if (!CustomSceneControls::DrawLutSceneControls(*this))
		DrawBaseLutControls(*this);

	if (activeSlotA && activeSlotA->lutType != -1) {
		const int typeA = ResolveEffectiveLutType(*activeSlotA);
		const auto infoA = FormatLutInfo(*activeSlotA, typeA);
		ImGui::TextDisabled(T(TKEY("lut_format_info"), "Format: %s"), infoA.c_str());

		const bool hasCustomDomain =
			activeSlotA->domainMin.x != 0.f || activeSlotA->domainMin.y != 0.f || activeSlotA->domainMin.z != 0.f ||
			activeSlotA->domainMax.x != 1.f || activeSlotA->domainMax.y != 1.f || activeSlotA->domainMax.z != 1.f;
		if (hasCustomDomain) {
			ImGui::TextDisabled(T(TKEY("cube_domain_info"), "Cube Domain: [%.3f, %.3f, %.3f] - [%.3f, %.3f, %.3f]"),
				activeSlotA->domainMin.x, activeSlotA->domainMin.y, activeSlotA->domainMin.z,
				activeSlotA->domainMax.x, activeSlotA->domainMax.y, activeSlotA->domainMax.z);
		}
	}

	if (owner) {
		auto* grading = owner->GetPipelineFeature<ColorGrading>(PostProcessing::FeaturePipelineIndex::ColorGrading);
		if (grading && grading->HasBakedExternalLutThisFrame()) {
			ImGui::TextDisabled("%s", T(TKEY("status_baked_in_color_grading"),
										  "Execution: Baked into Color Grading 64^3 LUT (zero extra pass)"));
		} else if (activeSlotA && activeSlotA->lutType != -1) {
			ImGui::TextDisabled("%s", T(TKEY("status_standalone_fallback"),
										  "Execution: Standalone fallback pass (Color Grading disabled or Skip LUT enabled)"));
		}
	}

	{
		// The format rules only matter while authoring a LUT, so they stay folded away.
		const auto formats = std::format("{}\n\n- {}\n- {}\n- {}\n- {}",
			T(TKEY("relative_path_starts_from_game_executable_directory_supports"),
				"Relative path starts from game executable directory. Supports cube/dds/bmp/png format."),
			T(TKEY("cube_lut_format"), ".cube LUT: 1D (2-16384) or 3D (2-256), honoring DOMAIN_MIN / DOMAIN_MAX."),
			T(TKEY("1d_lut_n_x_1_sized_images"), "1D LUT: N x 1 sized images."),
			T(TKEY("3d_lut_in_2d_format_n_r_x"), "3D LUT in 2D format: N (R) x N (G) sized images, stacked horizontally along blue axis."),
			T(TKEY("3d_lut_3d_dds_only"), "3D LUT: 3D dds or 3D .cube."));
		Util::Explainer(T(TKEY("supported_formats"), "Supported Formats"), formats.c_str());
	}

	ImGui::SeparatorText(T(TKEY("section_blending_placement"), "Blending & Placement"));
	ImGui::SliderFloat(T(TKEY("intensity"), "Intensity"), &settings.Intensity, 0.f, 1.f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("intensity_tooltip"), "Controls the strength of the LUT blend (0 = bypassed, 1 = full effect). Smoothly blends across Weather, Time of Day, and Location transitions."));

	const char* placementModes[] = {
		T(TKEY("placement_post_drt"), "Post-DRT (Display / Print)"),
		T(TKEY("placement_pre_drt"), "Pre-DRT (Log / ACEScct, HDR-Safe)"),
	};
	ImGui::Combo(T(TKEY("placement"), "Placement"), &settings.Placement, placementModes, IM_ARRAYSIZE(placementModes));
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted(T(TKEY("placement_tooltip"),
			"Post-DRT applies classic display/print LUTs after tonemapping with luminance-preserving HDR highlight extension when HDR Display is active.\n"
			"Pre-DRT applies creative look LUTs in ACEScct log space before tonemapping so HDR highlights pass unclamped through OpenDRT / GT7 / RenoDX."));

	ImGui::SeparatorText(T(TKEY("section_mapping"), "Mapping"));
	const bool is1D = (activeSlotA && (activeSlotA->lutType == 0 || activeSlotA->lutType == 1)) ||
	                  (activeSlotB && (activeSlotB->lutType == 0 || activeSlotB->lutType == 1));
	if (is1D) {
		int activeMode = activeSlotA ? ResolveEffectiveLutType(*activeSlotA) :
		                               (activeSlotB ? ResolveEffectiveLutType(*activeSlotB) : 0);
		if (ImGui::BeginTable("##1d", 2)) {
			ImGui::TableNextColumn();
			if (ImGui::RadioButton(T(TKEY("map_luma"), "Map Luma"), &activeMode, 0))
				lut1DMode = 0;
			ImGui::TableNextColumn();
			if (ImGui::RadioButton(T(TKEY("map_per_channel"), "Map Per Channel"), &activeMode, 1))
				lut1DMode = 1;
			ImGui::EndTable();
		}
	}
	ImGui::InputFloat3(T(TKEY("input_min"), "Input Min"), &settings.InputMin.x);
	ImGui::InputFloat3(T(TKEY("input_max"), "Input Max"), &settings.InputMax.x);
}

void LUT::Clear()
{
	settings.LutPath.clear();
	settings.SceneLut = {};
	errMsg.clear();
	lut1DMode = -1;
	useLegacyLutPath = false;
	lastLoadedLutPath.clear();
	lastLoadedSceneLutStates = nlohmann::json::array();
	lastSyncedPrimaryPath.clear();

	activeSlotA.reset();
	activeSlotB.reset();
	activePathA.clear();
	activePathB.clear();
	activeBlendWeight = 0.f;
	activeSceneCoverage = 0.f;

	++settingsVersion;
	resolvedSettingsVersion = settingsVersion;
}

void LUT::RestoreDefaultSettings()
{
	settings = {};
	tempPath = {};
	lutCache.clear();
	Clear();
}

void LUT::LoadSettings(json& o_json)
{
	const bool hasSceneLut = o_json.contains("SceneLut");
	settings = o_json;
	settings.Intensity = std::clamp(std::isfinite(settings.Intensity) ? settings.Intensity : 1.f, 0.f, 1.f);
	settings.Placement = std::clamp(settings.Placement, static_cast<int>(Placement::PostDRT), static_cast<int>(Placement::PreDRT));

	// Migrate legacy pre-v2 SettingsUser.json / presets that carry LutPath without SceneLut.
	if (!hasSceneLut && !settings.LutPath.empty())
		settings.SceneLut = MakeSingleSceneLut(settings.LutPath);

	const bool lutPathChanged = settings.LutPath != lastLoadedLutPath;
	const bool sceneLutChanged = settings.SceneLut.states != lastLoadedSceneLutStates;
	if (sceneLutChanged) {
		useLegacyLutPath = false;
	} else if (lutPathChanged) {
		// Support legacy SceneManager.json entries that only override LutPath.
		useLegacyLutPath = true;
	}
	lastLoadedLutPath = settings.LutPath;
	lastLoadedSceneLutStates = settings.SceneLut.states;

	const std::string primaryPath = useLegacyLutPath ? settings.LutPath : ExtractPrimaryScenePath(settings.SceneLut);
	if (primaryPath != lastSyncedPrimaryPath) {
		tempPath = primaryPath;
		lastSyncedPrimaryPath = primaryPath;
	}

	++settingsVersion;
}

void LUT::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LUT::SetupResources()
{
	auto device = globals::d3d::device;

	logger::debug("Creating LUT buffers and samplers...");
	{
		lutCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<ExternalLUTCB>(), "LUT::ExternalLUTCB");
	}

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
		Util::SetResourceName(linearSampler.get(), "LUT::LinearSampler");
	}

	UpdateTexture();
	CompileRasterShaders();
}

std::string LUT::ValidateLutFile(const std::filesystem::path& resolvedPath)
{
	const auto extension = GetLowercaseExtension(resolvedPath);
	if (extension != ".cube" && extension != ".dds" && extension != ".png" && extension != ".bmp")
		return I18n::GetSingleton()->Format(
			"feature.post_processing.lut.invalid_extension",
			{ { "extension", resolvedPath.extension().string() } },
			"Invalid extension: {extension}! Only cube/dds/png/bmp are supported.");
	std::error_code ec;
	if (!std::filesystem::exists(resolvedPath, ec))
		return T(TKEY("file_does_not_exist"), "The file does not exist.");
	return {};
}

std::shared_ptr<LUT::LutResource> LUT::LoadLutFromDisk(const std::string& requestedPath)
{
	auto result = std::make_shared<LutResource>();
	auto device = globals::d3d::device;
	if (!device || requestedPath.empty())
		return result;

	auto& catalog = UnifiedPresetCatalog::GetSingleton();
	const auto path = catalog.ResolveActivePackPath(requestedPath);
	result->errMsg = ValidateLutFile(path);
	if (!result->errMsg.empty()) {
		logger::warn("LUT '{}': {}", requestedPath, result->errMsg);
		return result;
	}

	const auto extension = GetLowercaseExtension(path);
	if (extension == ".cube") {
		ParsedCubeLut cube;
		if (!ParseCubeFile(path, cube, result->errMsg)) {
			logger::warn("LUT '{}': {}", requestedPath, result->errMsg);
			return result;
		}

		result->isCube = true;
		result->domainMin = cube.domainMin;
		result->domainMax = cube.domainMax;

		try {
			if (cube.is3D) {
				const D3D11_TEXTURE3D_DESC texDesc = {
					.Width = cube.size,
					.Height = cube.size,
					.Depth = cube.size,
					.MipLevels = 1,
					.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
					.Usage = D3D11_USAGE_IMMUTABLE,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE,
					.CPUAccessFlags = 0,
					.MiscFlags = 0
				};
				const D3D11_SUBRESOURCE_DATA initData = {
					.pSysMem = cube.values.data(),
					.SysMemPitch = cube.size * static_cast<UINT>(sizeof(float4)),
					.SysMemSlicePitch = cube.size * cube.size * static_cast<UINT>(sizeof(float4))
				};
				winrt::com_ptr<ID3D11Texture3D> rawTex;
				DX::ThrowIfFailed(device->CreateTexture3D(&texDesc, &initData, rawTex.put()));
				result->tex3D = eastl::make_unique<Texture3D>(rawTex.detach());
				Util::SetResourceName(result->tex3D->resource.get(), "LUT::Cube3D");

				const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
					.Format = texDesc.Format,
					.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D,
					.Texture3D = { .MostDetailedMip = 0, .MipLevels = 1 }
				};
				result->tex3D->CreateSRV(srvDesc);
				Util::SetResourceName(result->tex3D->srv.get(), "LUT::Cube3D SRV");

				result->lutType = 3;
				result->dimX = cube.size;
				result->dimY = cube.size;
				result->dimZ = cube.size;
			} else {
				const D3D11_TEXTURE2D_DESC texDesc = {
					.Width = cube.size,
					.Height = 1,
					.MipLevels = 1,
					.ArraySize = 1,
					.Format = DXGI_FORMAT_R32G32B32A32_FLOAT,
					.SampleDesc = { .Count = 1, .Quality = 0 },
					.Usage = D3D11_USAGE_IMMUTABLE,
					.BindFlags = D3D11_BIND_SHADER_RESOURCE,
					.CPUAccessFlags = 0,
					.MiscFlags = 0
				};
				const D3D11_SUBRESOURCE_DATA initData = {
					.pSysMem = cube.values.data(),
					.SysMemPitch = cube.size * static_cast<UINT>(sizeof(float4)),
					.SysMemSlicePitch = 0
				};
				winrt::com_ptr<ID3D11Texture2D> rawTex;
				DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, &initData, rawTex.put()));
				result->tex2D = eastl::make_unique<Texture2D>(rawTex.detach(), "LUT::Cube1D");

				const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
					.Format = texDesc.Format,
					.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
					.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
				};
				result->tex2D->CreateSRV(srvDesc);

				result->lutType = 1;
				result->dimX = cube.size;
				result->dimY = 1;
				result->dimZ = 1;
			}
			result->generation = nextTextureGeneration++;
		} catch (const std::exception& e) {
			result->tex2D.reset();
			result->tex3D.reset();
			result->lutType = -1;
			result->errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.failed_to_create_texture",
				{ { "error", e.what() } },
				"Failed to create texture! Error: {error}");
			logger::warn("Failed to create .cube LUT texture! Error: {}", e.what());
		}
		return result;
	}

	if (extension == ".dds") {
		winrt::com_ptr<ID3D11Resource> pRsrc;
		winrt::com_ptr<ID3D11ShaderResourceView> pSrv;
		try {
			DX::ThrowIfFailed(DirectX::CreateDDSTextureFromFile(device, path.c_str(), pRsrc.put(), pSrv.put()));
		} catch (const std::exception& e) {
			result->errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.failed_to_create_texture",
				{ { "error", e.what() } },
				"Failed to create texture! Error: {error}");
			logger::warn("Failed to create texture! Error: {}", e.what());
			return result;
		}

		D3D11_RESOURCE_DIMENSION texType = D3D11_RESOURCE_DIMENSION_UNKNOWN;
		pRsrc->GetType(&texType);
		if (texType == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
			result->tex2D = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pRsrc.detach()), "LUT::Tex2D");
			result->tex2D->srv.attach(pSrv.detach());
			Util::SetResourceName(result->tex2D->srv.get(), "LUT::Tex2D SRV");
			result->lutType = result->tex2D->desc.Height == 1 ? 0 : 2;
			result->dimX = result->tex2D->desc.Width;
			result->dimY = result->tex2D->desc.Height;
			result->dimZ = 1;
			result->generation = nextTextureGeneration++;
		} else if (texType == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
			result->tex3D = eastl::make_unique<Texture3D>(reinterpret_cast<ID3D11Texture3D*>(pRsrc.detach()));
			Util::SetResourceName(result->tex3D->resource.get(), "LUT::Tex3D");
			result->tex3D->srv.attach(pSrv.detach());
			Util::SetResourceName(result->tex3D->srv.get(), "LUT::Tex3D SRV");
			result->lutType = 3;
			result->dimX = result->tex3D->desc.Width;
			result->dimY = result->tex3D->desc.Height;
			result->dimZ = result->tex3D->desc.Depth;
			result->generation = nextTextureGeneration++;
		} else {
			result->errMsg = I18n::GetSingleton()->Format(
				"feature.post_processing.lut.invalid_texture_dimension",
				{ { "dimension", std::string(magic_enum::enum_name(texType)) } },
				"Invalid texture dimension: {dimension}! Only 2D/3D textures are supported.");
			logger::warn("Invalid texture dimension: {}! Only 2D/3D textures are supported.", magic_enum::enum_name(texType));
		}
		return result;
	}

	DirectX::ScratchImage image;
	try {
		DX::ThrowIfFailed(DirectX::LoadFromWICFile(path.c_str(), DirectX::WIC_FLAGS_NONE, nullptr, image));
	} catch (const std::exception& e) {
		result->errMsg = I18n::GetSingleton()->Format(
			"feature.post_processing.lut.failed_to_create_texture",
			{ { "error", e.what() } },
			"Failed to create texture! Error: {error}");
		logger::warn("Failed to create texture! Error: {}", e.what());
		return result;
	}

	winrt::com_ptr<ID3D11Resource> pRsrc;
	try {
		DX::ThrowIfFailed(CreateTexture(device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), pRsrc.put()));
	} catch (const std::exception& e) {
		result->errMsg = I18n::GetSingleton()->Format(
			"feature.post_processing.lut.failed_to_create_texture",
			{ { "error", e.what() } },
			"Failed to create texture! Error: {error}");
		logger::warn("Failed to create texture! Error: {}", e.what());
		return result;
	}

	result->tex2D = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pRsrc.detach()), "LUT::Tex2D");
	const D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
		.Format = result->tex2D->desc.Format,
		.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
		.Texture2D = {
			.MostDetailedMip = 0,
			.MipLevels = 1 }
	};
	result->tex2D->CreateSRV(srvDesc);

	result->lutType = result->tex2D->desc.Height == 1 ? 0 : 2;
	result->dimX = result->tex2D->desc.Width;
	result->dimY = result->tex2D->desc.Height;
	result->dimZ = 1;
	result->generation = nextTextureGeneration++;
	return result;
}

std::shared_ptr<LUT::LutResource> LUT::GetOrLoadLut(const std::string& requestedPath, bool forceReload)
{
	if (requestedPath.empty())
		return nullptr;

	const std::string packId = UnifiedPresetCatalog::GetSingleton().GetActivePackId();
	std::string cacheKey;
	cacheKey.reserve(packId.size() + 1 + requestedPath.size());
	cacheKey.append(packId);
	cacheKey.push_back('\0');
	cacheKey.append(requestedPath);

	if (forceReload) {
		std::erase_if(lutCache, [&](const CacheEntry& entry) { return entry.key == cacheKey; });
	} else {
		for (auto& entry : lutCache) {
			if (entry.key == cacheKey) {
				entry.lastUsed = ++cacheTick;
				return entry.resource;
			}
		}
	}

	auto loaded = LoadLutFromDisk(requestedPath);
	if (lutCache.size() >= kMaxCachedLuts) {
		const auto lru = std::min_element(lutCache.begin(), lutCache.end(),
			[](const CacheEntry& a, const CacheEntry& b) { return a.lastUsed < b.lastUsed; });
		if (lru != lutCache.end())
			lutCache.erase(lru);
	}
	lutCache.push_back(CacheEntry{ .key = std::move(cacheKey), .resource = loaded, .lastUsed = ++cacheTick });
	return loaded;
}

void LUT::ReadTexture(std::string requestedPath)
{
	// Keep the path even when loading fails so a preset or scene entry still matches what the feature reports.
	settings.LutPath = requestedPath;
	settings.SceneLut = MakeSingleSceneLut(requestedPath);
	useLegacyLutPath = false;
	lut1DMode = -1;
	lastLoadedLutPath = settings.LutPath;
	lastLoadedSceneLutStates = settings.SceneLut.states;
	lastSyncedPrimaryPath = requestedPath;

	activeSlotA.reset();
	activeSlotB.reset();
	activePathA.clear();
	activePathB.clear();
	activeBlendWeight = 0.f;
	activeSceneCoverage = 0.f;
	errMsg.clear();

	if (!requestedPath.empty()) {
		auto loaded = GetOrLoadLut(requestedPath, true);
		if (loaded && loaded->lutType != -1) {
			activeSlotA = std::move(loaded);
			activePathA = requestedPath;
			activeSceneCoverage = 1.f;
		} else if (loaded) {
			errMsg = loaded->errMsg;
		}
	}

	++settingsVersion;
	resolvedSettingsVersion = settingsVersion;
	resolvedPackId = UnifiedPresetCatalog::GetSingleton().GetActivePackId();
}

void LUT::UpdateTexture()
{
	const std::string activePackId = UnifiedPresetCatalog::GetSingleton().GetActivePackId();
	if (resolvedSettingsVersion == settingsVersion && resolvedPackId == activePackId)
		return;

	resolvedSettingsVersion = settingsVersion;
	resolvedPackId = activePackId;

	activeSlotA.reset();
	activeSlotB.reset();
	activePathA.clear();
	activePathB.clear();
	activeBlendWeight = 0.f;
	activeSceneCoverage = 0.f;
	errMsg.clear();

	try {
		struct WeightedPath
		{
			std::string path;
			float weight = 0.f;
		};
		std::vector<WeightedPath> candidates;

		if (useLegacyLutPath) {
			if (!settings.LutPath.empty())
				candidates.push_back({ settings.LutPath, 1.f });
		} else {
			for (const auto& state : settings.SceneLut.states) {
				if (!state.is_object() || !state.contains("value") || !state.contains("weight") || !state["weight"].is_number())
					continue;
				const float weight = state["weight"].get<float>();
				if (!std::isfinite(weight) || weight <= 0.f)
					continue;
				const std::string path = ExtractStatePath(state["value"]);
				if (path.empty())
					continue;
				auto found = std::find_if(candidates.begin(), candidates.end(),
					[&](const WeightedPath& item) { return item.path == path; });
				if (found != candidates.end())
					found->weight += weight;
				else
					candidates.push_back({ path, weight });
			}
		}

		// Sort descending by weight so dual-LUT slots always take the two strongest active scene endpoints.
		std::stable_sort(candidates.begin(), candidates.end(),
			[](const WeightedPath& a, const WeightedPath& b) { return a.weight > b.weight; });

		struct ResolvedSlot
		{
			std::string path;
			std::shared_ptr<LutResource> resource;
			float weight = 0.f;
		};
		std::array<ResolvedSlot, 2> slots{};
		size_t slotCount = 0;
		float totalValidWeight = 0.f;

		for (const auto& candidate : candidates) {
			auto loaded = GetOrLoadLut(candidate.path, false);
			if (!loaded || loaded->lutType == -1) {
				if (errMsg.empty() && loaded && !loaded->errMsg.empty())
					errMsg = loaded->errMsg;
				continue;
			}
			totalValidWeight += candidate.weight;
			if (slotCount < slots.size()) {
				slots[slotCount++] = { candidate.path, std::move(loaded), candidate.weight };
			}
		}

		if (slotCount == 1) {
			activePathA = std::move(slots[0].path);
			activeSlotA = std::move(slots[0].resource);
			activeBlendWeight = 0.f;
			activeSceneCoverage = std::clamp(totalValidWeight, 0.f, 1.f);
		} else if (slotCount == 2) {
			activePathA = std::move(slots[0].path);
			activeSlotA = std::move(slots[0].resource);
			activePathB = std::move(slots[1].path);
			activeSlotB = std::move(slots[1].resource);
			const float pairWeight = slots[0].weight + slots[1].weight;
			activeBlendWeight = pairWeight > 1e-6f ? std::clamp(slots[1].weight / pairWeight, 0.f, 1.f) : 0.f;
			activeSceneCoverage = std::clamp(totalValidWeight, 0.f, 1.f);
		}
	} catch (const std::exception& e) {
		logger::warn("Failed to load LUT settings: {}", e.what());
	}
}

LUT::BakeState LUT::GetBakeState(bool hdrEnabled) const
{
	BakeState state{};
	state.cb.EnableHDR = hdrEnabled ? 1u : 0u;
	state.cb.Placement = std::clamp(settings.Placement, static_cast<int>(Placement::PostDRT), static_cast<int>(Placement::PreDRT));

	if (!IsActive() || !activeSlotA || activeSlotA->lutType == -1)
		return state;

	const float effectiveIntensity = std::clamp(settings.Intensity, 0.f, 1.f) * std::clamp(activeSceneCoverage, 0.f, 1.f);
	if (effectiveIntensity <= 1e-5f)
		return state;

	const int typeA = ResolveEffectiveLutType(*activeSlotA);
	const float3 minA = ComposeEffectiveMin(*activeSlotA, settings.InputMin);
	const float3 maxA = ComposeEffectiveMax(*activeSlotA, settings.InputMax);

	state.cb.DomainMinA = minA;
	state.cb.DomainMaxA = maxA;
	state.cb.LutTypeA = typeA;
	state.cb.Intensity = effectiveIntensity;
	state.cb.Active = 1u;

	if (typeA == 3)
		state.srv3DA = activeSlotA->tex3D ? activeSlotA->tex3D->srv.get() : nullptr;
	else
		state.srv2DA = activeSlotA->tex2D ? activeSlotA->tex2D->srv.get() : nullptr;

	if (!state.srv2DA && !state.srv3DA) {
		state.cb.Active = 0u;
		state.cb.LutTypeA = -1;
		return state;
	}

	state.key.active = true;
	state.key.textureGenA = activeSlotA->generation;
	state.key.lutTypeA = typeA;
	state.key.domainMinA = { minA.x, minA.y, minA.z };
	state.key.domainMaxA = { maxA.x, maxA.y, maxA.z };
	state.key.intensity = effectiveIntensity;
	state.key.placement = state.cb.Placement;

	if (activeSlotB && activeSlotB->lutType != -1 && activeBlendWeight > 1e-5f) {
		const int typeB = ResolveEffectiveLutType(*activeSlotB);
		ID3D11ShaderResourceView* srv2DB = (typeB != 3 && activeSlotB->tex2D) ? activeSlotB->tex2D->srv.get() : nullptr;
		ID3D11ShaderResourceView* srv3DB = (typeB == 3 && activeSlotB->tex3D) ? activeSlotB->tex3D->srv.get() : nullptr;
		if (srv2DB || srv3DB) {
			const float3 minB = ComposeEffectiveMin(*activeSlotB, settings.InputMin);
			const float3 maxB = ComposeEffectiveMax(*activeSlotB, settings.InputMax);
			state.cb.DomainMinB = minB;
			state.cb.DomainMaxB = maxB;
			state.cb.LutTypeB = typeB;
			state.cb.BlendWeight = std::clamp(activeBlendWeight, 0.f, 1.f);
			state.srv2DB = srv2DB;
			state.srv3DB = srv3DB;

			state.key.textureGenB = activeSlotB->generation;
			state.key.lutTypeB = typeB;
			state.key.domainMinB = { minB.x, minB.y, minB.z };
			state.key.domainMaxB = { maxB.x, maxB.y, maxB.z };
			state.key.blendWeight = state.cb.BlendWeight;
		}
	}

	return state;
}

void LUT::ClearShaderCache()
{
	BumpShaderGeneration();
	const auto shaderPtrs = std::array{
		&lutPS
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

void LUT::CompileRasterShaders()
{
	const std::vector<PixelShaderCompileInfo> shaderInfos = {
		{ &lutPS, "lut.ps.hlsl" },
	};

	CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\LUT", {}, shaderInfos);
}

void LUT::Draw(TextureInfo& inout_tex)
{
	// Zero-pass fast path: when ColorGrading already baked the active LUT into its 64^3 texLUT this frame, no-op cleanly.
	if (owner) {
		if (auto* grading = owner->GetPipelineFeature<ColorGrading>(PostProcessing::FeaturePipelineIndex::ColorGrading);
			grading && grading->HasBakedExternalLutThisFrame()) {
			return;
		}
	}

	auto& hdr = globals::features::hdrDisplay;
	const bool hdrEnabled = hdr.loaded && hdr.settings.enableHDR;
	const BakeState bake = GetBakeState(hdrEnabled);
	if (!bake.key.active)
		return;

	if (!owner || !owner->GetFullscreenVS() || !lutCB || !linearSampler)
		return;
	if (!AllShadersReady({ &lutPS }))
		return;

	auto* texOutput = owner->GetColorTarget(inout_tex.tex, DXGI_FORMAT_R16G16B16A16_FLOAT);
	if (!texOutput)
		return;

	globals::profiler->BeginPass("PostProcessing::LUT");
	auto context = globals::d3d::context;

	float2 res = { static_cast<float>(texOutput->desc.Width), static_cast<float>(texOutput->desc.Height) };
	res = Util::ConvertToDynamic(res);

	lutCB->Update(bake.cb);

	{
		PostProcessingRaster::RasterPass pass(context, 5, 1);

		std::array<ID3D11ShaderResourceView*, 5> srvs = {
			inout_tex.srv,
			bake.srv2DA,
			bake.srv3DA,
			bake.srv2DB,
			bake.srv3DB
		};
		ID3D11Buffer* cb = lutCB->CB();
		ID3D11SamplerState* sampler = linearSampler.get();

		context->PSSetConstantBuffers(1, 1, &cb);
		context->PSSetSamplers(0, 1, &sampler);
		context->PSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		pass.SetTargets({ texOutput->rtv.get() }, res.x, res.y);
		pass.SetShaders(owner->GetFullscreenVS(), lutPS.get());
		pass.Draw();

		// Clean up bound resources.
		srvs.fill(nullptr);
		cb = nullptr;
		sampler = nullptr;
		context->PSSetShaderResources(0, static_cast<UINT>(srvs.size()), srvs.data());
		context->PSSetSamplers(0, 1, &sampler);
		context->PSSetConstantBuffers(1, 1, &cb);
	}

	inout_tex = { texOutput->resource.get(), texOutput->srv.get() };
	globals::profiler->EndPass();
}

#undef I18N_KEY_PREFIX
