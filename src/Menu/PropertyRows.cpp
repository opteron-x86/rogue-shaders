#include "Menu/PropertyRows.h"

#include <algorithm>
#include <string>
#include <utility>

#include <imgui.h>
#include <imgui_internal.h>

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "Globals.h"
#include "Menu.h"
#include "Menu/Fonts.h"
#include "Menu/ThemeManager.h"
#include "Utils/UI.h"
#include "Utils/UIAnim.h"

namespace
{
	using C = ThemeManager::Constants;

	PropertyRows::ScopeState g_armed;

	/// The last row laid out, until anything else is: a SameLine straight after it continues the row's line.
	struct PendingRow
	{
		ImGuiWindow* window = nullptr;
		ImGuiID trailingKey = 0;
		float lineY = 0.0f;      ///< The row's line, as CursorPosPrevLine.y reads right after it
		float nextLineY = 0.0f;  ///< Where the next line starts, as CursorPos.y reads right after it
	};
	PendingRow g_pending;

	/** @brief RAII ImGui style colour push. */
	class StyleColor
	{
	public:
		StyleColor(ImGuiCol a_idx, const ImVec4& a_color) { ImGui::PushStyleColor(a_idx, a_color); }
		~StyleColor() { ImGui::PopStyleColor(); }

		StyleColor(const StyleColor&) = delete;
		StyleColor& operator=(const StyleColor&) = delete;
	};

	/// Popups, menus, tooltips and windows that size themselves to their content keep ImGui's layout: a row fills
	/// the width it is given, which would feed back into a self-sizing window.
	bool IsLayoutWindow(const ImGuiWindow* a_window)
	{
		constexpr ImGuiWindowFlags kOwnLayout =
			ImGuiWindowFlags_Popup | ImGuiWindowFlags_Tooltip | ImGuiWindowFlags_ChildMenu | ImGuiWindowFlags_AlwaysAutoResize;
		return !(a_window->Flags & kOwnLayout) && !(a_window->ChildFlags & ImGuiChildFlags_AutoResizeX);
	}

	/** @brief The current window is inside the armed body and lays out a plain vertical stack: no table, legacy
	 *  columns or horizontal layout, and the last item did not ask for the next one beside it. A Scene Manager
	 *  replica keeps ImGui's layout even if it were ever drawn inside an armed body. */
	bool InArmedLayout(const ImGuiContext& a_context, const ImGuiWindow* a_window)
	{
		return g_armed.armed && !SceneWidgetInterceptor::IsArmed() && !a_window->SkipItems &&
		       a_window->RootWindow == g_armed.root && IsLayoutWindow(a_window) && !a_context.CurrentTable &&
		       !a_window->DC.CurrentColumns && a_window->DC.LayoutType == ImGuiLayoutType_Vertical &&
		       !a_window->DC.IsSameLine;
	}

	/** @brief The cursor is where ItemSize starts a new line at the current indent: nothing moved it sideways. */
	bool AtLineStart(const ImGuiWindow* a_window)
	{
		const float lineStartX = IM_TRUNC(a_window->Pos.x + a_window->DC.Indent.x + a_window->DC.ColumnsOffset.x);
		return ImAbs(a_window->DC.CursorPos.x - lineStartX) < 1.0f;
	}

	/** @brief The feature opened a group in this window; a full-width row would widen it under whatever sits beside it. */
	bool InFeatureGroup(const ImGuiContext& a_context, const ImGuiWindow* a_window)
	{
		return a_context.GroupStack.Size > g_armed.groupDepth && a_context.GroupStack.back().WindowID == a_window->ID;
	}
}

bool PropertyRows::EnabledForCurrentWindow()
{
	// Menu.cpp begins the main menu as "<title>###CommunityShaders"; "###" makes the window ID that suffix's alone
	static const ImGuiID menuWindowId = ImHashStr("###CommunityShaders");
	const ImGuiWindow* window = ImGui::GetCurrentContext()->CurrentWindow;
	return globals::menu && globals::menu->GetSettings().UseRailLayout && window && window->RootWindow &&
	       window->RootWindow->ID == menuWindowId;
}

PropertyRows::Scope::Scope(bool a_enabled) :
	previous(g_armed)
{
	g_armed = {};
	g_pending = {};
	if (!a_enabled)
		return;

	const ImGuiContext& context = *ImGui::GetCurrentContext();
	const ImGuiWindow* window = context.CurrentWindow;
	if (!window)
		return;
	g_armed = { true, window->RootWindow, window, context.GroupStack.Size, window->DC.ItemWidthStack.Size };
}

PropertyRows::Scope::~Scope()
{
	g_armed = previous;
	g_pending = {};
}

bool PropertyRows::IsArmed()
{
	return g_armed.armed;
}

PropertyRows::Row::Row(const char* a_label, Kind a_kind, ImGuiColorEditFlags a_colorFlags) :
	label(a_label), kind(a_kind), colorFlags(a_colorFlags)
{
	if (!g_armed.armed)
		return;
	// Whatever this call draws ends the line a SameLine could still have continued
	g_pending = {};
	if (kind == Kind::None || !label)
		return;

	ImGuiContext& g = *ImGui::GetCurrentContext();
	ImGuiWindow* window = g.CurrentWindow;
	if (!InArmedLayout(g, window) || !AtLineStart(window) || InFeatureGroup(g, window) ||
		(g.NextItemData.ItemFlags & ImGuiItemFlags_IsMultiSelect))
		return;

	labelEnd = ImGui::FindRenderedTextEnd(label);
	if (labelEnd == label || std::find(label, labelEnd, '\n') != labelEnd)
		return;
	// A colour control told to hide its label, or with nothing left to show, keeps the caller's own arrangement
	if (kind == Kind::Color && ((colorFlags & ImGuiColorEditFlags_NoLabel) ||
								   ((colorFlags & ImGuiColorEditFlags_NoInputs) && (colorFlags & ImGuiColorEditFlags_NoSmallPreview))))
		return;

	const ImGuiStyle& style = g.Style;
	const float fontSize = g.FontSize;
	rowMin = window->DC.CursorPos;
	rowMaxX = rowMin.x + ImGui::GetContentRegionAvail().x;
	// Measured from the window's unindented edge, so rows under a tree node keep their controls in the same column
	const float base = window->ContentRegionRect.Min.x;
	const float column = std::clamp((rowMaxX - base) * C::PROPERTY_ROW_LABEL_RATIO,
		C::PROPERTY_ROW_LABEL_MIN_FONT_SIZES * fontSize, C::PROPERTY_ROW_LABEL_MAX_FONT_SIZES * fontSize);
	columnX = IM_TRUNC(base + column);
	labelMaxX = columnX - style.ItemSpacing.x;
	if (labelMaxX - rowMin.x < C::PROPERTY_ROW_MIN_LABEL_FONT_SIZES * fontSize ||
		rowMaxX - columnX < C::PROPERTY_ROW_MIN_CONTROL_FONT_SIZES * fontSize)
		return;

	id = window->GetID(label);
	trailingKey = ImHashStr("PropertyRows.Trailing", 0, id);
	tracked = true;
	// Set by NoteSameLine when the caller continued the row's line last time; cleared here so it always describes
	// the latest draw, and a line that stops continuing becomes a row again a frame later
	ImGuiStorage* storage = window->DC.StateStorage;
	if (storage->GetInt(trailingKey, 0) != 0) {
		storage->SetInt(trailingKey, 0);
		return;
	}

	// A width the caller set for this control, or pushed inside the body, is kept if it is narrower than the row
	if (g.NextItemData.HasFlags & ImGuiNextItemDataFlags_HasWidth)
		callerWidth = g.NextItemData.Width;
	else if (window->DC.ItemWidthStack.Size > (window == g_armed.window ? g_armed.itemWidthDepth : 0))
		callerWidth = window->DC.ItemWidth;

	active = true;
	DrawHoverFill();

	// The label, cut with an ellipsis where the column ends; EndControl shows the whole of a cut one on hover
	const ImVec2 labelSize = ImGui::CalcTextSize(label, labelEnd);
	labelTruncated = labelSize.x > labelMaxX - rowMin.x;
	ImGui::RenderTextEllipsis(window->DrawList, ImVec2(rowMin.x, rowMin.y + style.FramePadding.y),
		ImVec2(labelMaxX, rowMin.y + ImGui::GetFrameHeight()), labelMaxX, label, labelEnd, &labelSize);

	// Same line, control column: a scene gutter and then the control continue from here
	ImGui::SetCursorScreenPos(ImVec2(columnX, rowMin.y));
}

PropertyRows::Row::~Row()
{
	// Only an exception thrown out of the widget leaves the clip pushed
	if (clipPushed)
		ImGui::PopClipRect();
	if (!tracked)
		return;

	ImGuiWindow* window = ImGui::GetCurrentContext()->CurrentWindow;
	g_pending = { window, trailingKey, window->DC.CursorPosPrevLine.y, window->DC.CursorPos.y };
}

void PropertyRows::Row::DrawHoverFill() const
{
	const ImGuiContext& g = *ImGui::GetCurrentContext();
	const ImGuiStyle& style = g.Style;
	const float padX = C::PROPERTY_ROW_HOVER_PAD_X * Util::GetUIScale();
	// Half the item spacing above and below, so neighbouring rows' fills meet without a gap
	const ImVec2 fillMin(rowMin.x - padX, rowMin.y - style.ItemSpacing.y * 0.5f);
	const ImVec2 fillMax(rowMaxX + padX, rowMin.y + ImGui::GetFrameHeight() + style.ItemSpacing.y * 0.5f);
	// Stays lit while the row's control is held, e.g. a slider dragged past the row's edge
	const bool hovered = g.ActiveId == id || (ImGui::IsMouseHoveringRect(fillMin, fillMax) && ImGui::IsWindowHovered());
	const float strength = Util::Anim::Approach(ImHashStr("PropertyRows.Hover", 0, id), hovered ? 1.0f : 0.0f, C::ANIM_HOVER_RATE, 0.0f);
	if (strength > C::ANIM_EPSILON)
		g.CurrentWindow->DrawList->AddRectFilled(fillMin, fillMax, ImGui::GetColorU32(ImGuiCol_Text, C::HOVER_FILL_ALPHA * strength),
			style.FrameRounding);
}

void PropertyRows::Row::BeginControl()
{
	ImGuiContext& g = *ImGui::GetCurrentContext();
	ImGuiWindow* window = g.CurrentWindow;
	controlX = window->DC.CursorPos.x;
	savedCursorMaxX = window->DC.CursorMaxPos.x;
	if (kind == Kind::Switch)
		return;

	// The rest of the row from the column's left edge, or the caller's narrower width. A negative width only made
	// room for ImGui's own label to the right, which this layout moved to the left.
	const float avail = std::max(rowMaxX - controlX, 1.0f);
	const float width = callerWidth > 0.0f ? std::min(callerWidth, avail) : avail;
	ImGui::SetNextItemWidth(width);
	const bool swatchOnly = kind == Kind::Color && (colorFlags & ImGuiColorEditFlags_NoInputs);
	frameMaxX = controlX + (swatchOnly ? ImGui::GetFrameHeight() : width);

	// ImGui draws its label an inner spacing past the control; clipping halfway there hides the label while the
	// frame's border and its one-pixel shadow stay whole. The widget still gets the caller's label, so its ID does too.
	const float clipMaxX = frameMaxX + std::max(1.0f, IM_TRUNC(g.Style.ItemInnerSpacing.x * 0.5f));
	ImGui::PushClipRect(window->ClipRect.Min, ImVec2(clipMaxX, window->ClipRect.Max.y), true);
	clipPushed = true;
}

void PropertyRows::Row::EndControl()
{
	ImGuiContext& g = *ImGui::GetCurrentContext();
	ImGuiWindow* window = g.CurrentWindow;
	if (clipPushed) {
		ImGui::PopClipRect();
		clipPushed = false;
	}
	if (kind != Kind::Switch) {
		// ImGui still measured its hidden label: keep it out of the content size, and out of the line a SameLine continues
		window->DC.CursorMaxPos.x = std::max(savedCursorMaxX, std::min(window->DC.CursorMaxPos.x, rowMaxX));
		window->DC.CursorPosPrevLine.x = std::min(window->DC.CursorPosPrevLine.x, frameMaxX);
	}

	// The row stands for the control, as a widget's label does in ImGui's layout: hovering the label column counts as
	// hovering the item (its tooltip, a middle-click reset, a palette drop), and the "Go to" outline wraps the row.
	// Only the reported hover moves; the control's own hit area, and so where a press activates it, is ImGui's.
	ImGuiLastItemData& item = g.LastItemData;
	item.Rect.Min.x = std::min(item.Rect.Min.x, rowMin.x);
	if (kind != Kind::Switch)
		item.Rect.Max.x = std::max(item.Rect.Min.x, std::min(item.Rect.Max.x, frameMaxX));
	const bool overLabel = ImGui::IsMouseHoveringRect(rowMin, ImVec2(columnX, rowMin.y + ImGui::GetFrameHeight()));
	if (overLabel)
		item.StatusFlags |= ImGuiItemStatusFlags_HoveredRect;

	// Drawn before the binding's and the feature's tooltips, which then append below the full label
	if (labelTruncated && overLabel) {
		const std::string fullLabel(label, labelEnd);
		Util::HoverTip(fullLabel.c_str());
	}
}

bool PropertyRows::Row::Checkbox(CheckboxFn a_real, bool* a_value)
{
	if (!active)
		return Util::Anim::EasedCheckbox(a_real, label, a_value);
	BeginControl();
	const bool pressed = DrawSwitch(a_value);
	EndControl();
	return pressed;
}

bool PropertyRows::Row::DrawSwitch(bool* a_value)
{
	ImGuiContext& g = *ImGui::GetCurrentContext();
	ImGuiWindow* window = g.CurrentWindow;
	const float frameHeight = ImGui::GetFrameHeight();

	// Laid out from the control column to the row's end. As with a checkbox, a click on the label toggles it, unless
	// a scene gutter sits between the label and the switch and owns that space.
	const bool gutterDrawn = controlX > columnX + 0.5f;
	const ImRect bb(ImVec2(gutterDrawn ? controlX : rowMin.x, rowMin.y), ImVec2(rowMaxX, rowMin.y + frameHeight));
	ImGui::ItemSize(ImVec2(rowMaxX - controlX, frameHeight), g.Style.FramePadding.y);
	if (!ImGui::ItemAdd(bb, id)) {
		IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Checkable | (*a_value ? ImGuiItemStatusFlags_Checked : 0));
		return false;
	}

	// Same press, edit marking and return value as ImGui::Checkbox, so IsItemEdited, IsItemDeactivatedAfterEdit and
	// the feature page's edit tracking see no difference
	bool hovered = false;
	bool pressed = ImGui::ButtonBehavior(bb, id, &hovered, nullptr);
	if (pressed) {
		*a_value = !*a_value;
		ImGui::MarkItemEdited(id);
	}
	ImGui::RenderNavCursor(bb, id);

	// A mixed value parks the knob halfway
	const bool mixed = (g.LastItemData.ItemFlags & ImGuiItemFlags_MixedValue) != 0;
	const float target = mixed ? 0.5f : (*a_value ? 1.0f : 0.0f);
	const float on = Util::Anim::Approach(ImHashStr("PropertyRows.Switch", 0, id), target, C::ANIM_TOGGLE_RATE, target);
	const float hover = Util::Anim::Approach(ImHashStr("PropertyRows.SwitchHover", 0, id), hovered ? 1.0f : 0.0f, C::ANIM_HOVER_RATE, 0.0f);

	// Mirrors Util::FeatureToggle's Material switch: a thin pill track under a larger knob that overhangs its ends
	const ImVec2 size(frameHeight * C::FEATURE_TOGGLE_WIDTH_RATIO, frameHeight * C::FEATURE_TOGGLE_HEIGHT_RATIO);
	const ImVec2 min(rowMaxX - size.x, rowMin.y + (frameHeight - size.y) * 0.5f);
	const float knobRadius = size.y * 0.5f;
	const float trackHeight = size.y * C::TOGGLE_TRACK_HEIGHT_RATIO;
	const float trackInset = knobRadius * C::TOGGLE_TRACK_INSET_RATIO;
	const float centerY = min.y + knobRadius;
	const float knobX = min.x + knobRadius + (size.x - knobRadius * 2.0f) * on;

	const ImVec4 accent = Util::Colors::GetAccent();
	const ImVec4 trackOff = ImGui::GetStyleColorVec4(ImGuiCol_FrameBg);
	const ImVec4 trackOn = Util::Anim::ScaleAlpha(accent, C::TOGGLE_TRACK_ON_ALPHA);
	const ImVec4 knobOff = Util::Anim::Lerp(Util::Colors::GetSecondary(), ImGui::GetStyleColorVec4(ImGuiCol_Text), hover);
	const ImVec4 knobOn = Util::Anim::Lerp(accent, ImVec4(1.0f, 1.0f, 1.0f, accent.w), hover * C::TOGGLE_KNOB_HOVER_LIFT);

	ImDrawList* drawList = window->DrawList;
	drawList->AddRectFilled(ImVec2(min.x + trackInset, centerY - trackHeight * 0.5f),
		ImVec2(min.x + size.x - trackInset, centerY + trackHeight * 0.5f),
		ImGui::GetColorU32(Util::Anim::Lerp(trackOff, trackOn, on)), trackHeight * 0.5f);
	drawList->AddCircleFilled(ImVec2(knobX, centerY + C::TOGGLE_SHADOW_OFFSET_RATIO * knobRadius), knobRadius,
		ImGui::GetColorU32(ImVec4(0.0f, 0.0f, 0.0f, C::TOGGLE_SHADOW_ALPHA)));
	drawList->AddCircleFilled(ImVec2(knobX, centerY), knobRadius, ImGui::GetColorU32(Util::Anim::Lerp(knobOff, knobOn, on)));

	IMGUI_TEST_ENGINE_ITEM_INFO(id, label, g.LastItemData.StatusFlags | ImGuiItemStatusFlags_Checkable | (*a_value ? ImGuiItemStatusFlags_Checked : 0));
	return pressed;
}

void PropertyRows::NoteSameLine()
{
	if (!g_pending.window)
		return;
	ImGuiWindow* window = ImGui::GetCurrentContext()->CurrentWindow;
	// Another window's SameLine (a tooltip's, say) leaves the row's own line open
	if (window != g_pending.window)
		return;

	const PendingRow pending = std::exchange(g_pending, {});
	// Nothing was laid out since the row, so this SameLine puts the next item on the row's own line
	if (!window->DC.IsSameLine && window->DC.CursorPos.y == pending.nextLineY && window->DC.CursorPosPrevLine.y == pending.lineY)
		window->DC.StateStorage->SetInt(pending.trailingKey, 1);
}

void PropertyRows::SeparatorText(SeparatorTextFn a_real, const char* a_label)
{
	if (!g_armed.armed)
		return a_real(a_label);
	g_pending = {};

	const ImGuiContext& g = *ImGui::GetCurrentContext();
	const ImGuiWindow* window = g.CurrentWindow;
	const Menu* menu = globals::menu;
	// A caller that pushed its own font (Util::SeparatorTextWithFont) already chose how its section reads
	if (!menu || !InArmedLayout(g, window) || ImGui::GetFont() != menu->GetFont(Menu::FontRole::Body))
		return a_real(a_label);

	ImGui::SetCursorPosY(ImGui::GetCursorPosY() + C::PROPERTY_SECTION_GAP_FONT_SIZES * g.FontSize);
	const MenuFonts::FontRoleGuard font(Menu::FontRole::Subtext);
	const StyleColor text(ImGuiCol_Text, Util::Colors::GetSecondary());
	ImVec4 rule = ImGui::GetStyleColorVec4(ImGuiCol_Separator);
	rule.w *= C::PROPERTY_SECTION_RULE_ALPHA;
	const StyleColor separator(ImGuiCol_Separator, rule);
	a_real(a_label);
}
