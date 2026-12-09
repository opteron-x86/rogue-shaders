#pragma once

#include <d3d11.h>
#include <imgui.h>
#include <mutex>
#include <unordered_map>
#include <winrt/base.h>

namespace BackgroundBlur
{
	/**
	 * @brief Initializes blur shaders and GPU resources
	 * @return True if initialization succeeded
	 */
	bool Initialize();

	/**
	 * @brief Decides whether this frame's blur draws frosted glass, and if so clears the WindowBg fill of every
	 * window that gets it, so the glass tint is not darkened again by the window's own background.
	 *
	 * A window gets the glass when it gets the blur and its background is the theme's WindowBg; windows that draw
	 * their own backdrop (status cards, toasts, the screenshot viewer) keep it and get the plain blur. Call once per
	 * frame after the last window is submitted and before ImGui::Render(); RenderBackgroundBlur() draws the glass only
	 * behind the windows chosen here, and none on a frame this was not called for.
	 * @param fillAlphaFloor Fill alpha to keep per window ID (the overlap readability alpha), so a window over
	 * another still hides it; windows not listed are cleared fully.
	 */
	void PrepareGlassFrame(const std::unordered_map<ImGuiID, float>& fillAlphaFloor);

	/**
	 * @brief Renders background blur behind all visible ImGui windows
	 * This is the main entry point - call after ImGui::Render() but before ImGui_ImplDX11_RenderDrawData()
	 */
	void RenderBackgroundBlur();

	/**
	 * @brief Cleans up all blur resources
	 */
	void Cleanup();

	/** @brief Drops the cached source view and texture pointer; the caller must guarantee exclusion. */
	void ReleaseSourceCache();

	/** @brief Turns the blur on or off. */
	void SetEnabled(bool enable);

	/** @brief Scales blur strength from 0 (hidden) to 1 (full); set each frame before RenderBackgroundBlur(). */
	void SetFade(float newFade);

	/** @brief When true, a single fullscreen blur replaces per-window blur (CS editor mode); it never draws glass. */
	void SetCSEditorActive(bool active);
}  // namespace BackgroundBlur
