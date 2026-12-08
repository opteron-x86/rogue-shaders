#pragma once

/**
 * @brief Overrides shadow cascade rasterizer states to fix peter-panning and self-shadowing.
 *
 * The vanilla engine shares a single set of rasterizer states across all shadow cascades.
 * This fix clones those states per-cascade and applies tuned depth-bias, depth-bias-clamp,
 * and slope-scaled-bias values to reduce shadow acne on near cascades and peter-panning
 * on far cascades.
 */
struct ShadowmapRasterizerFix : EngineFix
{
	/** @brief Returns the human-readable name of this fix. */
	std::string GetName() override { return "Shadowmap Cascade Rasterizer Fix"; }

	/** @brief Installs the per-cascade rasterizer state hook into the shadow rendering pipeline. */
	void Install() override;

	using RasterStateArray = ID3D11RasterizerState* [2][3][12][2];

	/**
	 * @brief Clones the global rasterizer state array and applies cascade-specific depth bias settings.
	 * @param inputArray Pointer to the game's global rasterizer state array.
	 * @param cascade Zero-based cascade index whose descriptor values are applied to the cloned states.
	 */
	static void CloneRasterStates(RasterStateArray* inputArray, int cascade);

	static constexpr uint maxCascades = 3;
	static inline uint numCascades = 0;

	static inline RasterStateArray* gRasterStates = nullptr;
	static inline RasterStateArray backupGameRasterStates = {};
	static inline RasterStateArray shadowmapRasterStates[maxCascades] = {};

	static constexpr int firstCascadeDepthBias = 160;
	static constexpr float firstCascadeDepthBiasClamp = 0.015f;
	static constexpr float firstCascadeSlopeScaleBias = 3.2f;

	static constexpr int secondCascadeDepthBias = 100;
	static constexpr float secondCascadeDepthBiasClamp = 0.015f;
	static constexpr float secondCascadeSlopeScaleBias = 3.8f;

	static constexpr int thirdCascadeDepthBias = 100;
	static constexpr float thirdCascadeDepthBiasClamp = 0.015f;
	static constexpr float thirdCascadeSlopeScaleBias = 3.8f;

	struct ShadowMapRasterizerDescriptor
	{
		int rasterDepthBias;
		float rasterDepthBiasClamp;
		float rasterSlopeScaleBias;
	};
	/**
	 * @brief Applies shadow-map-specific depth bias values to a rasterizer descriptor.
	 * @param outputDesc Rasterizer descriptor whose depth bias fields will be overwritten.
	 * @param desc Shadow map bias parameters to apply.
	 */
	static void GetUpdatedRasterDesc(D3D11_RASTERIZER_DESC& outputDesc, ShadowMapRasterizerDescriptor desc);

	static constexpr ShadowMapRasterizerDescriptor cascadeDescriptors[maxCascades] = {
		{ firstCascadeDepthBias, firstCascadeDepthBiasClamp, firstCascadeSlopeScaleBias },
		{ secondCascadeDepthBias, secondCascadeDepthBiasClamp, secondCascadeSlopeScaleBias },
		{ thirdCascadeDepthBias, thirdCascadeDepthBiasClamp, thirdCascadeSlopeScaleBias }
	};

	struct BSShadowDirectionalLight_RenderShadowmaps_RenderCascade
	{
		static void thunk(RE::BSShadowDirectionalLight* light, void* arg1, void* arg2, uint32_t flags);
		static inline REL::Relocation<decltype(thunk)> func;
	};

	/**
	 * @brief Optional pre-cascade callback invoked once rasterizer states are initialized.
	 * @param a_light First argument forwarded to the engine's cascade render call.
	 * @param a_cascade Zero-based shadow cascade index currently being rendered.
	 * @param a_arg1 Second argument forwarded to the engine's cascade render call.
	 * @param a_arg2 Third argument forwarded to the engine's cascade render call.
	 * @param a_flags Render flags forwarded to the engine's cascade render call.
	 * @return True to execute the engine's cascade render call, false to skip it.
	 */
	using PreRenderCascadeCallback = bool (*)(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, void* a_arg1, void* a_arg2, uint32_t a_flags);

	/**
	 * @brief Optional post-cascade callback invoked immediately after the cascade render step.
	 * @param a_light First argument forwarded to the engine's cascade render call.
	 * @param a_cascade Zero-based shadow cascade index that just completed.
	 * @param a_rendered True if the engine's cascade render call executed, false if skipped.
	 * @param a_arg1 Second argument forwarded to the engine's cascade render call.
	 * @param a_arg2 Third argument forwarded to the engine's cascade render call.
	 * @param a_flags Render flags forwarded to the engine's cascade render call.
	 */
	using PostRenderCascadeCallback = void (*)(RE::BSShadowDirectionalLight* a_light, uint32_t a_cascade, bool a_rendered, void* a_arg1, void* a_arg2, uint32_t a_flags);

	/**
	 * @brief Registers cooperation callbacks invoked around each directional cascade render without conflicting hooks.
	 * @param a_preCallback Callback executed before cascade rendering (may return false to skip).
	 * @param a_postCallback Callback executed after cascade rendering.
	 */
	static void SetCascadeCallbacks(PreRenderCascadeCallback a_preCallback, PostRenderCascadeCallback a_postCallback) noexcept
	{
		preRenderCascadeCallback = a_preCallback;
		postRenderCascadeCallback = a_postCallback;
	}

	/** @brief Returns the configured directional shadow cascade count (clamped to maxCascades after init). */
	static uint32_t GetNumCascades() noexcept { return numCascades; }

	/**
	 * @brief Synchronizes cascade indexing at the start of a BSShadowDirectionalLight::RenderShadowmaps call.
	 * @param a_descriptorCount Active cascade descriptor count for this render pass (0 falls back to iNumSplits:Display).
	 */
	static void BeginRenderShadowmaps(uint32_t a_descriptorCount = 0) noexcept;

	/** @brief Restores vanilla rasterizer states if a RenderShadowmaps pass exited early and resets cascade tracking. */
	static void EndRenderShadowmaps() noexcept;

	static inline PreRenderCascadeCallback preRenderCascadeCallback = nullptr;
	static inline PostRenderCascadeCallback postRenderCascadeCallback = nullptr;

	static inline uint activeCascadeIndex = 0;
	static inline uint activeCascadeCount = 0;
	static inline bool rasterStatesInitialized = false;
	static inline bool rasterStatesEmplaced = false;

	std::map<std::string, Util::GameSetting> Settings{
		{ "iNumSplits:Display", { "Number of Shadow Map Cascades (INI) ",
									"Controls the number of shadow map cascades used for directional lighting. "
									"Higher values provide better shadow quality but use more GPU resources. "
									"Maximum of 3 cascades supported. ",
									static_cast<uintptr_t>(0), 2, 1, 3 } },
	};
};
