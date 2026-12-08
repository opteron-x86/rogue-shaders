#pragma once

#include <d3d11.h>
#include <string_view>

/**
 * @brief GPU shader resource outputs produced by a Global Illumination backend.
 *
 * Maps directly onto DeferredCompositeCS.hlsl slots t10-t13 so interchangeable GI backends
 * (ScreenSpaceGI, RadianceCascadesGI, and future DXR/SHaRC GI) share the exact same
 * L1 SH + YCoCg + AO + Specular composite path without shader duplication.
 */
struct GIOutputs
{
	ID3D11ShaderResourceView* ao = nullptr;        ///< t10: Ambient occlusion factor in [0, 1] (0 = unoccluded, 1 = fully occluded)
	ID3D11ShaderResourceView* ilYSh = nullptr;     ///< t11: L1 Spherical Harmonics indirect luminance (Y)
	ID3D11ShaderResourceView* ilCoCg = nullptr;    ///< t12: Indirect chrominance (Co, Cg)
	ID3D11ShaderResourceView* specular = nullptr;  ///< t13: Optional glossy specular indirect radiance (rgb) + occlusion (a)
	bool valid = false;                            ///< True when outputs were produced for the current frame and are valid to bind
};

/**
 * @brief Abstract interface for mutually exclusive Global Illumination backends.
 *
 * Backends are dispatched from Deferred::DeferredPasses() via GetActiveGIBackend(), enabling
 * instant runtime switching and automated DevBench A/B comparison without restarting the game.
 */
struct IGIBackend
{
	virtual ~IGIBackend() = default;

	/** @brief Returns true when this backend is loaded, enabled by the user, and has valid shaders. */
	virtual bool IsGIActive() const = 0;

	/** @brief Executes this backend's per-frame GI compute passes prior to DeferredCompositeCS. */
	virtual void RenderGI() = 0;

	/** @brief Returns the current frame's t10-t13 SRVs, or an empty invalid GIOutputs if inactive. */
	virtual GIOutputs GetGIOutputs() const = 0;

	/** @brief Returns a stable backend identifier for UI notices, logging, and DevBench telemetry. */
	virtual std::string_view GetGIBackendName() const = 0;
};

/**
 * @brief Resolves the single active GI backend for the current frame, enforcing mutual exclusion.
 *
 * Precedence order:
 *   1. RayTracedGI (when loaded, enabled, and shaders compiled)
 *   2. RadianceCascadesGI (when loaded, enabled, and shaders compiled)
 *   3. ScreenSpaceGI (when loaded, enabled, and shaders compiled)
 *   4. nullptr (no GI backend active)
 */
IGIBackend* GetActiveGIBackend();
