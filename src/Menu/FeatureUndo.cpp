#include "Menu/FeatureUndo.h"

#include "CSEditor/SceneManager/SceneSettingsManager.h"
#include "Feature.h"
#include "Globals.h"
#include "State.h"

namespace FeatureUndo
{
	UndoHistory::Target MakeTarget(Feature* feature)
	{
		UndoHistory::Target target{ .key = "feature:" + feature->GetShortName(), .label = feature->GetDisplayName() };
		target.capture = [feature]() -> UndoHistory::SnapshotPtr {
			if (!feature->loaded)
				return nullptr;
			// One selector click can change several Enabled flags. Capture the
			// whole page atomically, retaining each feature's original document.
			nlohmann::json page;
			feature->ForEachPageFeature([&](Feature* member) {
				page[member->GetShortName()] = SceneSettingsManager::ReadFeatureBaseline(*member);
			});
			return UndoHistory::Capture(std::move(page));
		};
		target.restore = [feature](const UndoHistory::Snapshot& snapshot) {
			SceneSettingsManager::SceneLayerGuard sceneLayerGuard;
			auto page = UndoHistory::Get<nlohmann::json>(snapshot);
			feature->ForEachPageFeature([&](Feature* member) {
				if (auto it = page.find(member->GetShortName()); it != page.end()) {
					member->LoadSettings(*it);
					globals::state->CheckFeatureSettingsChanged(member);
				}
			});
		};
		return target;
	}
}
