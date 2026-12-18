// Standalone C++20 test with src, nlohmann and magic_enum on the include path.
#include "PostProcessingSelection.h"
#include "Presets/DefaultPackSelection.h"

#include <cassert>
#include <iostream>

using namespace PostProcessingMode;
using nlohmann::json;

int main()
{
	static_assert(DefaultPackSelection::UsesPostProcessingPipeline("Rogue Default PS"));
	static_assert(DefaultPackSelection::UsesPostProcessingPipeline("Default Physical Sky"));
	static_assert(DefaultPackSelection::UsesPostProcessingPipeline("Default Post Processing"));
	static_assert(!DefaultPackSelection::UsesPostProcessingPipeline("Cabbage CS"));
	static_assert(!DefaultPackSelection::UsesPostProcessingPipeline("e11:Nordic"));

	const auto empty = json::object();
	const auto automatic = Selection::Read(empty, std::nullopt, 0, "");
	assert(!automatic.mode && !automatic.preset);
	assert(automatic.Resolve(true, true, "A") == Mode::Effects11);
	assert(automatic.Resolve(true, false, "A") == Mode::PostProcessing);
	assert(automatic.Resolve(false, false, "") == Mode::Vanilla);

	json settings = empty;
	const auto native = Selection::Read(settings, Mode::PostProcessing, 29, "");
	assert(native.Resolve(true, true, "A") == Mode::PostProcessing);
	native.Write(settings, 29);
	assert(!settings.contains(Selection::kPreset));

	for (const std::string id : { "", "Nordic", "pack:Lighting" }) {
		Selection{ Mode::Effects11, id }.Write(settings, 29);
		const auto saved = Selection::Read(settings, Mode::PostProcessing, 29, "");
		assert(saved.preset == id);
		assert(saved.Resolve(true, true, id) == Mode::Effects11);
		assert(saved.Resolve(true, false, id) == Mode::PostProcessing);
		assert(saved.Resolve(true, true, "Different") == Mode::PostProcessing);
		assert(saved.Resolve(false, true, "Different") == Mode::Vanilla);
		assert(saved.Resolve(false, false, id) == Mode::Vanilla);
		// A temporary fallback must not destroy the user's preference.
		json next = empty;
		saved.Write(next, 29);
		assert(next == settings);

		// Apply each shipped default while Post Processing is disabled, save during fallback and restart.
		for (const auto packName : DefaultPackSelection::kDefaultPackIds) {
			const bool usesPP = DefaultPackSelection::UsesPostProcessingPipeline(packName);
			assert(usesPP);
			const auto packPreset = usesPP ? "" : "pack:" + std::string(packName);
			const auto deferred = Selection::Read(next, Mode::PostProcessing, 30, packPreset);
			assert(deferred.mode == Mode::PostProcessing && deferred.preset == id);
			assert(deferred.Resolve(false, true, id) == Mode::Effects11);
			json restart = empty;
			deferred.Write(restart, 30);
			const auto restored = Selection::Read(restart, Mode::PostProcessing, 30, packPreset);
			assert(restored.Resolve(true, true, id) == Mode::PostProcessing && restored.preset == id);
		}

		const auto newer = Selection::Read(next, Mode::Effects11, 30, "pack:New");
		assert(newer.mode == Mode::Effects11 && newer.preset == "pack:New");
		const auto same = Selection::Read(next, Mode::Effects11, 29, "pack:New");
		assert(same.preset == id);

		Selection{ Mode::Vanilla, id }.Write(settings, 29);
		assert(Selection::Read(settings, Mode::PostProcessing, 29, "").Resolve(true, true, id) == Mode::Vanilla);
		Selection{ Mode::PostProcessing, id }.Write(settings, 29);
		assert(Selection::Read(settings, Mode::Effects11, 29, "pack:Other").Resolve(true, true, id) == Mode::PostProcessing);
	}
	settings[Selection::kMode] = "Unexpected";
	settings[Selection::kPreset] = 17;
	settings[Selection::kRevision] = "bad";
	const auto invalid = Selection::Read(settings, Mode::PostProcessing, 30, "");
	assert(invalid.mode == Mode::PostProcessing && !invalid.preset);
	invalid.Write(settings, 30);
	assert(!settings.contains(Selection::kPreset));
	std::cout << "PASS: pipeline and preset selection, legacy ids, reload, fallback and pack changes\n";
}
