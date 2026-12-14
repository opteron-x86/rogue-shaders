#pragma once

#include "Utils/ShaderWarmup.h"

namespace streamlod::host
{
	// One render-thread owner for the shared tree, terrain and static passes.
	// Each manager takes its own COM reference when the variant is first used.
	inline Util::ShaderWarmup& ShaderPrograms()
	{
		static Util::ShaderWarmup shaders;
		return shaders;
	}
}
