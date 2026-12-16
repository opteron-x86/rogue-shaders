#pragma once

namespace Util
{
	/** @brief Layout of the ambient cube passed to the game's directional lighting hook. */
	struct DirectionalAmbientColors
	{
		RE::NiColor directionalAmbientColors[3][2];
	};

	/** @brief Grade a point light with the frame's external lighting parameters, when owned. */
	void ApplyPointLightOverride(float3& color);
}
