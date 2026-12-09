#include "Menu/RailRenderer.h"

#include <imgui.h>
#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <string>

#include "CSEditor/EditorWindow.h"
#include "Features/CSEditor.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "IconsTabler.h"
#include "Menu.h"
#include "Menu/FeatureListRenderer.h"
#include "Menu/HomePageRenderer.h"
#include "Menu/Icons/helpers/IconFonts.h"
#include "Menu/IssuesPageRenderer.h"
#include "Menu/MenuHeaderRenderer.h"
#include "Menu/MenuIcons.h"
#include "Menu/ThemeManager.h"
#include "Util.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"

namespace
{
	using Constants = ThemeManager::Constants;

	float ButtonSize()
	{
		return std::round(ImGui::GetFontSize() * Constants::RAIL_BUTTON_FONT_RATIO);
	}

	float SidePad()
	{
		return ImGui::GetStyle().ItemSpacing.x;
	}

	/** @brief What a rail button shows and how it behaves. */
	struct RailButtonSpec
	{
		const char* id = nullptr;
		Icons::GlyphRef glyph{};
		const char* tooltip = nullptr;
		bool current = false;          ///< The page it opens is the one shown: keeps the hover fill and turns the glyph accent
		const ImVec4* tint = nullptr;  ///< Replaces the glyph colour, e.g. the error colour for the issues button
		bool disabled = false;         ///< Greyed and not clickable; its tooltip still shows
		bool pulse = false;            ///< The glyph breathes gently to draw the eye
	};

	/**
	 * @brief A square icon button on the rail with the header's eased highlight. A real ImGui item, so keyboard and
	 * gamepad navigation reach it.
	 * @param outHovered Optional output set to whether the button is hovered this frame.
	 * @return True when clicked.
	 */
	bool RailButton(const RailButtonSpec& spec, ImVec2 pos, float size, bool* outHovered = nullptr)
	{
		ImGui::SetCursorScreenPos(pos);
		bool clicked = false;
		{
			Util::DisableGuard disable(spec.disabled);
			clicked = ImGui::InvisibleButton(spec.id, ImVec2(size, size));
		}
		const bool hovered = ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled);
		if (outHovered)
			*outHovered = hovered;
		const bool held = ImGui::IsItemActive();
		const ImRect rect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax());
		auto* drawList = ImGui::GetWindowDrawList();
		if (!spec.disabled) {
			if (hovered)
				ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
			Util::DrawAnimatedButtonHighlight(rect, ImGui::GetItemID(), hovered, held, spec.current, drawList);
		}

		ImVec4 color = spec.tint ? *spec.tint : (spec.current ? Util::Colors::GetAccent() : ImGui::GetStyleColorVec4(ImGuiCol_Text));
		if (!spec.current && !hovered)
			color.w *= Constants::HEADER_ICON_IDLE_ALPHA;
		if (spec.disabled)
			color.w *= ImGui::GetStyle().DisabledAlpha;
		if (spec.pulse)
			color.w *= 1.0f - Constants::ANIM_PULSE_AMPLITUDE * Util::Anim::Pulse();
		const float glyphSize = ImGui::GetFontSize() * Constants::RAIL_GLYPH_FONT_RATIO;
		Icons::DrawCenteredGlyph(drawList, rect.Min, rect.GetSize(), glyphSize, spec.glyph, ImGui::GetColorU32(color));

		if (spec.tooltip)
			Util::AddTooltip(spec.tooltip, Util::kTooltipWhenDisabled);
		return clicked && !spec.disabled;
	}

	/** @brief The issue count on a small error-coloured disc at the button's top-right corner. */
	void DrawCountBadge(ImVec2 buttonMin, float size, size_t count)
	{
		const std::string text = count > 99 ? std::string("99+") : std::to_string(count);
		ImFont* font = ImGui::GetFont();
		const float fontSize = ImGui::GetFontSize() * Constants::RAIL_BADGE_FONT_RATIO;
		const ImVec2 textSize = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text.c_str());
		const float height = fontSize * 1.25f;
		const float width = std::max(height, textSize.x + height * 0.5f);
		const ImVec2 max(buttonMin.x + size - size * 0.08f, buttonMin.y + height + size * 0.08f);
		const ImVec2 min(max.x - width, max.y - height);
		auto* drawList = ImGui::GetWindowDrawList();
		drawList->AddRectFilled(min, max, ImGui::GetColorU32(Util::Colors::GetError()), height * 0.5f);
		// Dark text on the light error tint reads at every theme's error colour
		drawList->AddText(font, fontSize, ImVec2(min.x + (width - textSize.x) * 0.5f, min.y + (height - textSize.y) * 0.5f),
			ImGui::GetColorU32(ImVec4(0.06f, 0.03f, 0.03f, 1.0f)), text.c_str());
	}
}

namespace RailRenderer
{
	float GetWidth()
	{
		return ButtonSize() + SidePad() * 2.0f;
	}

	void Render(float height, const Util::IconLoader::UIIcons& uiIcons)
	{
		ImGuiWindow* window = ImGui::GetCurrentWindow();
		const ImVec2 origin = ImGui::GetCursorScreenPos();
		const float width = GetWidth();
		const float size = ButtonSize();
		const float pad = SidePad();
		const float gap = ImGui::GetStyle().ItemSpacing.y;
		const float x = origin.x + pad;

		// The background runs under the window padding to the window's left and top edges, rounded with the window
		{
			auto* drawList = ImGui::GetWindowDrawList();
			const ImRect outer = window->Rect();
			drawList->PushClipRect(outer.Min, outer.Max, false);
			const ImVec2 bgMin(outer.Min.x, window->DockIsActive ? origin.y : outer.Min.y);
			const ImVec2 bgMax(origin.x + width, origin.y + height);
			const ImDrawFlags corners = window->DockIsActive ? ImDrawFlags_RoundCornersNone : ImDrawFlags_RoundCornersTopLeft;
			drawList->AddRectFilled(bgMin, bgMax, ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, Constants::RAIL_BACKGROUND_ALPHA)), window->WindowRounding, corners);
			ImVec4 divider = ImGui::GetStyleColorVec4(ImGuiCol_Separator);
			divider.w *= Constants::RAIL_DIVIDER_ALPHA;
			drawList->AddLine(ImVec2(bgMax.x - 0.5f, bgMin.y), ImVec2(bgMax.x - 0.5f, bgMax.y), ImGui::GetColorU32(divider), 1.0f);
			drawList->PopClipRect();
		}

		ImGui::PushID("##Rail");
		float y = origin.y;

		// Logo, as wide as a button, keeping its aspect
		if (uiIcons.logo.texture && uiIcons.logo.size.x > 0.0f && uiIcons.logo.size.y > 0.0f) {
			const float edge = ImGui::GetFontSize() * Constants::RAIL_LOGO_FONT_RATIO;
			const float aspect = uiIcons.logo.size.x / uiIcons.logo.size.y;
			const ImVec2 logoSize = aspect >= 1.0f ? ImVec2(edge, edge / aspect) : ImVec2(edge * aspect, edge);
			const ImVec2 logoMin(x + (size - logoSize.x) * 0.5f, y + (size - logoSize.y) * 0.5f);
			ImGui::GetWindowDrawList()->AddImage(uiIcons.logo.texture, logoMin, ImVec2(logoMin.x + logoSize.x, logoMin.y + logoSize.y),
				ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), ImGui::GetColorU32(IM_COL32_WHITE));
			// The rail layout has no title row, so the logo names the build
			ImGui::SetCursorScreenPos(ImVec2(x, y));
			ImGui::Dummy(ImVec2(size, size));
			const auto buildTag = MenuHeaderRenderer::GetBuildTagText();
			const auto title = buildTag.empty() ? MenuHeaderRenderer::GetTitleText() : std::format("{}\n{}", MenuHeaderRenderer::GetTitleText(), buildTag);
			Util::HoverTip(title.c_str());
			y += size + size * Constants::RAIL_GROUP_GAP_RATIO;
		}

		const auto next = [&](const RailButtonSpec& spec) {
			const bool clicked = RailButton(spec, ImVec2(x, y), size);
			y += size + gap;
			return clicked;
		};

		const bool homeShown = HomePageRenderer::IsShowing();
		if (next({ .id = "##Home", .glyph = Icons::TI(MenuIcons::kHome), .tooltip = T("menu.header.home_tooltip", "Home"), .current = homeShown && !HomePageRenderer::IsAttentionFocused() }))
			globals::menu->SelectFeatureMenu(std::string(MenuPageIds::kHome));

		{
			bool featuresHovered = false;
			const bool clicked = RailButton(
				{ .id = "##Features", .glyph = Icons::TI(ICON_TI_STACK_2), .tooltip = T("menu.rail.features_tooltip", "Features"), .current = FeatureListRenderer::IsFeatureShown() },
				ImVec2(x, y), size, &featuresHovered);
			y += size + gap;
			FeatureListRenderer::NotifyRailFeaturesHovered(featuresHovered);
			if (clicked) {
				if (FeatureListRenderer::IsSidebarCollapsed()) {
					if (FeatureListRenderer::IsFeatureShown()) {
						FeatureListRenderer::ToggleSidebarFlyout();
					} else {
						FeatureListRenderer::RequestFeatures();
						FeatureListRenderer::OpenSidebarFlyout();
					}
				} else {
					FeatureListRenderer::RequestFeatures();
				}
			}
		}

		if (next({ .id = "##Presets", .glyph = Icons::TI(MenuIcons::kPresets), .tooltip = T("menu.rail.presets_tooltip", "Presets"), .current = FeatureListRenderer::IsPageOpen(MenuPageIds::kPresets) }))
			FeatureListRenderer::RequestPage(MenuPageIds::kPresets);

		{
			// The overlay toggle key is named in the tooltip: the Performance Overlay is managed on this page
			const auto& overlayToggleKey = globals::menu->GetSettings().OverlayToggleKey;
			const std::string overlayKey = overlayToggleKey.empty() ? std::string() : Util::Input::KeyIdToString(overlayToggleKey);
			const char* base = T("menu.status.profiling_tooltip", "Performance Metrics & Overlay");
			const std::string tooltip = overlayKey.empty() ? std::string(base) : std::format("{} ({})", base, overlayKey);
			if (next({ .id = "##Profiling", .glyph = Icons::TI(MenuIcons::kProfiling), .tooltip = tooltip.c_str(), .current = FeatureListRenderer::IsPageOpen(MenuPageIds::kProfiling) }))
				FeatureListRenderer::RequestPage(MenuPageIds::kProfiling);
		}

		if (const size_t issues = IssuesPageRenderer::GetFeatureIssueCount()) {
			const ImVec4 error = Util::Colors::GetError();
			const auto tooltip = I18n::GetSingleton()->Format("menu.header.issues_tooltip", { { "count", std::to_string(issues) } },
				"{count} feature issue(s) - click to view");
			const ImVec2 buttonMin(x, y);
			if (next({ .id = "##Issues", .glyph = Icons::TI(MenuIcons::kIssues), .tooltip = tooltip.c_str(), .current = homeShown && HomePageRenderer::IsAttentionFocused(), .tint = &error, .pulse = true }))
				HomePageRenderer::FocusNeedsAttention();
			DrawCountBadge(buttonMin, size, issues);
		}

		{
			const bool canOpenEditor = EditorWindow::CanBeOpen();
			const char* tooltip = canOpenEditor ? T("menu.features.cs_editor_tooltip", "Opens the CS Editor window") :
			                                      T("menu.features.cs_editor_needs_save", "Load a save to open the CS Editor");
			if (next({ .id = "##CSEditor", .glyph = Icons::TI(MenuIcons::kCSEditor), .tooltip = tooltip, .disabled = !canOpenEditor }))
				CSEditor::OpenEditorWindow();
		}

		// Subtle divider separating navigation pages from the sidebar collapse/expand control
		{
			const float dividerY = std::floor(y) + 0.5f;
			ImVec4 divider = ImGui::GetStyleColorVec4(ImGuiCol_Separator);
			divider.w *= Constants::RAIL_DIVIDER_ALPHA;
			ImGui::GetWindowDrawList()->AddLine(ImVec2(x + pad * 0.5f, dividerY), ImVec2(x + size - pad * 0.5f, dividerY), ImGui::GetColorU32(divider), 1.0f);
			y += gap;
		}
		{
			const bool settingsOpen = FeatureListRenderer::IsPageOpen(MenuPageIds::kSettings);
			const bool collapsed = FeatureListRenderer::IsSidebarCollapsed() && !settingsOpen;
			const char* tooltip = settingsOpen ? T("menu.rail.sidebar_pinned_settings", "Settings keeps the section list open") :
			                      collapsed    ? T("menu.rail.expand_sidebar", "Expand feature list") :
			                                     T("menu.rail.collapse_sidebar", "Collapse feature list");
			if (next({ .id = "##SidebarToggle",
					.glyph = Icons::TI(collapsed ? ICON_TI_LAYOUT_SIDEBAR_LEFT_EXPAND : ICON_TI_LAYOUT_SIDEBAR_LEFT_COLLAPSE),
					.tooltip = tooltip,
					.disabled = settingsOpen }))
				FeatureListRenderer::ToggleSidebarCollapsed();
		}

		// Foot of the rail, from the bottom up: Settings, Restore Saved Settings, Clear Shader Cache
		float footY = origin.y + height - pad - size;
		const auto foot = [&](const RailButtonSpec& spec) {
			if (footY < y)  // a short window keeps the pages and drops the foot buttons that no longer fit
				return false;
			const bool clicked = RailButton(spec, ImVec2(x, footY), size);
			footY -= size + gap;
			return clicked;
		};
		if (foot({ .id = "##Settings", .glyph = Icons::TI(MenuIcons::kSettings), .tooltip = T("menu.features.settings", "Settings"), .current = FeatureListRenderer::IsPageOpen(MenuPageIds::kSettings) }))
			FeatureListRenderer::RequestPage(MenuPageIds::kSettings);
		if (foot({ .id = "##Restore", .glyph = Icons::TI(MenuIcons::kRestore), .tooltip = T("menu.restore_settings", "Restore Saved Settings") }))
			Util::RequestRestoreSavedSettingsConfirmation();
		if (foot({ .id = "##ClearCache", .glyph = Icons::TI(MenuIcons::kClearCache), .tooltip = T("menu.clear_shader_cache", "Clear Shader Cache") }))
			Util::RequestClearShaderCacheConfirmation();

		ImGui::PopID();

		// The body starts at the rail's top-right
		ImGui::SetCursorScreenPos(ImVec2(origin.x + width, origin.y));
	}
}
