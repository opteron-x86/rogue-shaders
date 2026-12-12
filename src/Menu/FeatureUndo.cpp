#include "Menu/FeatureUndo.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Feature.h"
#include "Globals.h"
#include "State.h"

namespace FeatureUndo
{
	UndoHistory::Target MakeTarget(Feature* feature)
	{
		UndoHistory::Target target{ .key = "feature:" + feature->GetShortName(), .label = feature->GetName() };
		target.capture = [feature]() -> UndoHistory::SnapshotPtr {
			if (!feature->loaded)
				return nullptr;
			return UndoHistory::Capture(SceneSettingsManager::ReadFeatureBaseline(*feature));
		};
		target.restore = [feature](const UndoHistory::Snapshot& snapshot) {
			SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
			nlohmann::json values = UndoHistory::Get<nlohmann::json>(snapshot);
			feature->LoadSettings(values);
			globals::state->CheckFeatureSettingsChanged(feature);
		};
		return target;
	}
}
