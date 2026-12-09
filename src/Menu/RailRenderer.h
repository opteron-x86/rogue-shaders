#pragma once

#include "Menu/IconLoader.h"

/**
 * @brief The rail layout's icon rail (Menu::Settings::UseRailLayout): a column down the window's left edge holding the
 * logo, the pages (Home, Features, Presets, Profiling, the issues when there are any, CS Editor), the feature sidebar
 * collapse/expand toggle, and, at its foot, Clear Shader Cache, Restore Saved Settings and Settings. It takes over the
 * classic header's navigation and actions and the status bar's page buttons; the status bar keeps the issue count,
 * Save and the system details.
 */
namespace RailRenderer
{
	/** @brief Width the rail takes from the window's content region, at the current font size. */
	float GetWidth();

	/**
	 * @brief Draws the rail at the cursor and moves the cursor to the rail's top-right, where the body starts.
	 * Its background reaches the window's left and top edges, under the window padding.
	 * @param height Height of the rail; the status bar, when shown, sits below it.
	 * @param uiIcons The menu's icon textures, for the logo.
	 */
	void Render(float height, const Util::IconLoader::UIIcons& uiIcons);
}
