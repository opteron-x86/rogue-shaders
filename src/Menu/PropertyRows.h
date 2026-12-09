#pragma once

#include <cstdint>

#include <imgui.h>

struct ImGuiWindow;

/**
 * @brief Label-left "property rows" for the main menu's feature pages (Menu::Settings::UseRailLayout).
 *
 * Features draw their settings with plain ImGui widgets, which put the label to the right of the control. While a
 * Scope is armed, the widget detours in SceneWidgetInterceptor lay each plain, stacked setting out as one row: the
 * label in a fixed column on the left, the control filling the rest of the row, and a checkbox as a switch at the
 * row's right end. The real widget still receives the caller's label, so IDs, scene bindings, the "Go to" reveal
 * and anything else keyed off the label are unchanged; ImGui's own label is only clipped away.
 *
 * A call keeps ImGui's layout unless it is the outermost intercepted call, starts its own line at the current
 * indent (not after SameLine, not in a table, legacy columns, a group the feature opened, a popup or an
 * auto-resizing window), and has visible label text. A row whose line the caller continues with SameLine is
 * noticed after its first frame and drawn in ImGui's layout from then on, so compound lines stay intact.
 */
namespace PropertyRows
{
	/** @brief How a row draws its control. */
	enum class Kind : std::uint8_t
	{
		None,    ///< Not laid out: custom controls and radio buttons keep ImGui's layout
		Frame,   ///< Slider, drag, input or combo: one framed control as wide as the item width
		Color,   ///< ColorEdit3/4: inputs plus swatch, or the swatch alone with NoInputs
		Switch,  ///< Checkbox, drawn as a switch at the row's right end
	};

	/** @brief Signature of ImGui::Checkbox, which the switch row falls back to. */
	using CheckboxFn = bool (*)(const char*, bool*);
	/** @brief Signature of ImGui::SeparatorText. */
	using SeparatorTextFn = void (*)(const char*);

	/**
	 * @brief Whether rows should lay out the feature body drawing now: the rail layout is on and the body draws
	 * inside the main menu window, not the CS Editor's feature window or a Scene Manager replica.
	 */
	bool EnabledForCurrentWindow();

	/** @brief Where an armed Scope was armed, so rows can tell the feature's own layout state from the menu's. */
	struct ScopeState
	{
		bool armed = false;
		const ImGuiWindow* root = nullptr;    ///< Root window of the body; rows never leave it
		const ImGuiWindow* window = nullptr;  ///< Window the scope was armed in
		int groupDepth = 0;                   ///< Groups already open when armed
		int itemWidthDepth = 0;               ///< Item widths already pushed in `window` when armed
	};

	/** @brief Arms the row layout for the widgets drawn inside it; restores the previous state on exit. */
	class Scope
	{
	public:
		/** @param a_enabled Arms the layout; false leaves every widget in ImGui's layout. */
		explicit Scope(bool a_enabled);
		~Scope();

		Scope(const Scope&) = delete;
		Scope& operator=(const Scope&) = delete;

	private:
		ScopeState previous;
	};

	/** @brief Whether a Scope is armed, so the detours know to wrap the call. */
	bool IsArmed();

	/**
	 * @brief Lays out one intercepted widget call as a row when it qualifies; otherwise inert.
	 *
	 * Construct it before SceneWidgetBinding::Guard, so a scene gutter lands between the label and the control, and
	 * draw the real widget through Control() or Checkbox() so the control column, clipping and hover apply to it.
	 */
	class Row
	{
	public:
		/**
		 * @param a_label The label the real widget receives; its text up to "##" is drawn in the label column.
		 * @param a_kind How the control draws.
		 * @param a_colorFlags The ColorEdit flags, for Kind::Color.
		 */
		Row(const char* a_label, Kind a_kind, ImGuiColorEditFlags a_colorFlags = ImGuiColorEditFlags_None);
		~Row();

		Row(const Row&) = delete;
		Row& operator=(const Row&) = delete;

		/** @brief Whether this call is drawn as a row. */
		bool IsActive() const { return active; }

		/**
		 * @brief Draws the control in the row's control column.
		 * @param a_draw Calls the real widget with the caller's label; returns what the widget returned.
		 */
		template <typename Draw>
		bool Control(Draw&& a_draw)
		{
			if (!active)
				return a_draw();
			BeginControl();
			const bool result = a_draw();
			EndControl();
			return result;
		}

		/**
		 * @brief The checkbox: a switch at the row's right end when active, else the eased checkbox.
		 * @param a_real ImGui's Checkbox (the detour's trampoline).
		 * @param a_value The value the binding hands the control.
		 */
		bool Checkbox(CheckboxFn a_real, bool* a_value);

	private:
		/** @brief Sets the control's width and hides ImGui's own label behind a clip rect. */
		void BeginControl();
		/** @brief Undoes BeginControl and makes the row, label column included, the last item. */
		void EndControl();
		/** @brief The switch item: same ID as the checkbox, as a real item with nav and edit marking. */
		bool DrawSwitch(bool* a_value);
		/** @brief Fill behind the hovered row, eased. */
		void DrawHoverFill() const;

		const char* label;
		const char* labelEnd = nullptr;
		Kind kind;
		ImGuiColorEditFlags colorFlags;
		ImGuiID id = 0;
		ImGuiID trailingKey = 0;
		/// Took part in the layout: drawn as a row, or kept in ImGui's layout because its line continues.
		bool tracked = false;
		bool active = false;
		bool labelTruncated = false;
		bool clipPushed = false;
		ImVec2 rowMin;
		float rowMaxX = 0.0f;
		float columnX = 0.0f;  ///< Where the control column starts
		float labelMaxX = 0.0f;
		float controlX = 0.0f;  ///< Where the control starts, after any scene gutter
		float frameMaxX = 0.0f;
		float callerWidth = 0.0f;  ///< The caller's SetNextItemWidth / PushItemWidth, or 0
		float savedCursorMaxX = 0.0f;
	};

	/** @brief Called from the SameLine detour: a row whose line continues keeps ImGui's layout from the next frame. */
	void NoteSameLine();

	/**
	 * @brief SeparatorText under an armed Scope: a muted, smaller section label with a little more space above.
	 * Untouched where rows would not apply, or where the caller already chose the font.
	 * @param a_real ImGui's SeparatorText (the detour's trampoline).
	 * @param a_label The caller's label, passed through unchanged.
	 */
	void SeparatorText(SeparatorTextFn a_real, const char* a_label);
}
