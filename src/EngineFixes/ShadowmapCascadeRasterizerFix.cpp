#include "ShadowmapCascadeRasterizerFix.h"

#include <algorithm>

void ShadowmapRasterizerFix::Install()
{
	// This function is called once per cascade to begin the updating and rendering process
	stl::write_thunk_call<BSShadowDirectionalLight_RenderShadowmaps_RenderCascade>(REL::RelocationID(101495, 108489).address() + REL::Relocate(0xC6, 0xC6));

	gRasterStates = reinterpret_cast<RasterStateArray*>(REL::RelocationID(524748, 411363).address());

	numCascades = std::clamp(
		static_cast<uint>(Util::GetGameSettingValue<std::int32_t>("iNumSplits:Display", Settings.at("iNumSplits:Display"))),
		1u,
		maxCascades);
	activeCascadeCount = numCascades;
	activeCascadeIndex = 0;
}

void ShadowmapRasterizerFix::BeginRenderShadowmaps(uint32_t a_descriptorCount) noexcept
{
	const uint clampedIni = std::clamp(numCascades, 1u, maxCascades);
	activeCascadeIndex = 0;
	activeCascadeCount = (a_descriptorCount > 0u) ? std::min(a_descriptorCount, maxCascades) : clampedIni;
}

void ShadowmapRasterizerFix::EndRenderShadowmaps() noexcept
{
	if (rasterStatesInitialized && rasterStatesEmplaced && gRasterStates) {
		std::memcpy(*gRasterStates, backupGameRasterStates, sizeof(RasterStateArray));
		rasterStatesEmplaced = false;
	}
	activeCascadeIndex = 0;
	activeCascadeCount = std::clamp(numCascades, 1u, maxCascades);
}

void ShadowmapRasterizerFix::BSShadowDirectionalLight_RenderShadowmaps_RenderCascade::thunk(RE::BSShadowDirectionalLight* light, void* arg1, void* arg2, uint32_t flags)
{
	numCascades = std::clamp(numCascades, 1u, maxCascades);
	const uint cascadeCount = std::clamp(activeCascadeCount > 0u ? activeCascadeCount : numCascades, 1u, maxCascades);
	if (activeCascadeIndex >= cascadeCount)
		activeCascadeIndex = 0;
	const uint cascade = activeCascadeIndex;

	if (!rasterStatesInitialized) {
		// Backup original engine rasterizer states and clone all cascade slots up front
		// so dynamic split counts (1-3) always have initialized states.
		std::memcpy(backupGameRasterStates, *gRasterStates, sizeof(RasterStateArray));
		for (uint c = 0; c < maxCascades; ++c) {
			CloneRasterStates(&backupGameRasterStates, static_cast<int>(c));
		}
		rasterStatesInitialized = true;
	}

	const bool shouldRender = !preRenderCascadeCallback || preRenderCascadeCallback(light, cascade, arg1, arg2, flags);

	if (shouldRender) {
		// Emplace
		std::memcpy(*gRasterStates, shadowmapRasterStates[cascade], sizeof(RasterStateArray));
		rasterStatesEmplaced = true;

		func(light, arg1, arg2, flags);
	}

	if (postRenderCascadeCallback)
		postRenderCascadeCallback(light, cascade, shouldRender, arg1, arg2, flags);

	// Restore vanilla rasterizer states after the final cascade (EndRenderShadowmaps also guards early exits).
	if (cascade + 1u >= cascadeCount) {
		if (rasterStatesEmplaced) {
			std::memcpy(*gRasterStates, backupGameRasterStates, sizeof(RasterStateArray));
			rasterStatesEmplaced = false;
		}
		activeCascadeIndex = 0;
	} else {
		activeCascadeIndex = cascade + 1u;
	}
}

void ShadowmapRasterizerFix::GetUpdatedRasterDesc(D3D11_RASTERIZER_DESC& outputDesc, ShadowMapRasterizerDescriptor shadowmapDesc)
{
	outputDesc.DepthBias = shadowmapDesc.rasterDepthBias;
	outputDesc.DepthBiasClamp = shadowmapDesc.rasterDepthBiasClamp;
	outputDesc.SlopeScaledDepthBias = shadowmapDesc.rasterSlopeScaleBias;
}

// Since state objects are shared globally across the pipeline we make duplicate arrays that cover the same range of states the game does
void ShadowmapRasterizerFix::CloneRasterStates(RasterStateArray* inputArray, int cascade)
{
	for (int fill = 0; fill < 2; fill++) {
		for (int cull = 0; cull < 3; cull++) {
			for (int depth = 0; depth < 12; depth++) {
				for (int scissor = 0; scissor < 2; scissor++) {
					if (auto* gRasterizer = (*inputArray)[fill][cull][depth][scissor]) {
						D3D11_RASTERIZER_DESC desc{};
						gRasterizer->GetDesc(&desc);

						GetUpdatedRasterDesc(desc, cascadeDescriptors[cascade]);

						DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&desc, &shadowmapRasterStates[cascade][fill][cull][depth][scissor]));
					}
				}
			}
		}
	}
}