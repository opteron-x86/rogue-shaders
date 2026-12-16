#include "GIBackendSelection.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Features/RadianceCascadesGI.h"
#include "Features/RayTracedGI.h"
#include "Features/ScreenSpaceGI.h"
#include "Globals.h"
#include "State.h"

namespace GI
{
	Selection GetSelection()
	{
		using namespace globals::features;
		return {
			screenSpaceGI.loaded && screenSpaceGI.settings.Enabled,
			radianceCascadesGI.loaded && radianceCascadesGI.settings.Enabled,
			rayTracedGI.loaded && rayTracedGI.settings.Enabled
		};
	}

	void SelectBackend(Backend backend)
	{
		using namespace globals::features;
		const auto requested = Selection::Exclusive(backend);
		const auto apply = [](auto& feature, bool enabled) {
			if (!feature.loaded || feature.settings.Enabled == enabled)
				return;
			feature.settings.Enabled = enabled;
			// The selector spans multiple settings documents and bypasses the
			// checkbox interceptor. Keep each document's baseline and dirty state.
			globals::sceneSettingsManager->CaptureExternalFeatureChanges(&feature);
			globals::state->CheckFeatureSettingsChanged(&feature);
		};
		apply(screenSpaceGI, requested.screenSpace);
		apply(radianceCascadesGI, requested.radianceCascades);
		apply(rayTracedGI, requested.rayTraced);
	}
}
