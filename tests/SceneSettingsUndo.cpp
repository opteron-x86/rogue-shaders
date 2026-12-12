// Standalone regression for undo across scene pack switches. No game data needed.
#include "CSEditor/SceneManager/SceneSettingsUndo.h"

#include <cassert>
#include <optional>
#include <string>

namespace
{
	struct Entry
	{
		enum class Source
		{
			User,
			Overwrite
		};
		Source source;
		int value;
	};

	struct Weather
	{
		std::vector<Entry> entries;
		std::optional<bool> userTimeOfDayEnabled, overwriteTimeOfDayEnabled;

		void ClearUserLayer()
		{
			std::erase_if(entries, [](const Entry& entry) { return entry.source == Entry::Source::User; });
			userTimeOfDayEnabled.reset();
		}
	};

	struct Room : Weather
	{
		bool userAuthored = false;
		std::string type, formKey, name, editorId, cocCode;
		int roomDefaults = 0;
	};
}

int main()
{
	using namespace SceneSettingsUndo;
	constexpr Entry shipped{ Entry::Source::Overwrite, 10 }, edited{ Entry::Source::User, 20 }, alternate{ Entry::Source::Overwrite, 30 };
	const auto bound = [](int, const Room& room) { return room.roomDefaults != 0; };

	std::map<int, Room> rooms;
	for (int i = 0; i < 515; ++i) {
		rooms[i].roomDefaults = 1;
		rooms[i].entries = { shipped };
	}
	const auto before = CaptureTargets(rooms);
	assert(before.empty());
	rooms[12].entries.push_back(edited);
	rooms[12].userAuthored = true;
	rooms[12].userTimeOfDayEnabled = false;
	rooms[12].name = "Custom room";
	rooms[13].userAuthored = true;
	const auto after = CaptureTargets(rooms);
	assert(after.size() == 2 && after.at(12).entries.size() == 1);
	assert(!after.at(12).roomDefaults && after.at(13).entries.empty());

	// Disable the pack, undo, then redo. Only the two authored cells return.
	rooms.clear();
	RestoreTargets(rooms, before, bound);
	assert(rooms.empty());
	RestoreTargets(rooms, after, bound);
	assert(rooms.size() == 2 && rooms.at(12).entries.at(0).value == edited.value);
	assert(rooms.at(12).name == "Custom room" && rooms.at(12).userTimeOfDayEnabled == false);

	// A replacement pack can supply a different base at the exact same key.
	rooms[12].roomDefaults = 2;
	rooms[12].entries.insert(rooms[12].entries.begin(), alternate);
	rooms[14].roomDefaults = 2;
	RestoreTargets(rooms, before, bound);
	assert(!rooms.contains(13) && rooms.at(14).roomDefaults == 2);
	assert(!rooms.at(12).userAuthored && !rooms.at(12).userTimeOfDayEnabled.has_value());
	RestoreTargets(rooms, after, bound);
	const auto& room = rooms.at(12);
	assert(room.roomDefaults == 2 && room.entries.size() == 2);
	assert(room.entries.front().value == alternate.value && room.entries.back().value == edited.value);

	std::map<int, Weather> weather;
	weather[1].userTimeOfDayEnabled = true;
	weather[2].entries = { shipped, edited };
	weather[3].entries = { shipped };
	const auto saved = CaptureTargets(weather);
	assert(saved.size() == 2 && saved.at(1).entries.empty());
	weather.clear();
	weather[2].entries = { alternate };
	weather[4].overwriteTimeOfDayEnabled = false;
	weather[5].userTimeOfDayEnabled = true;
	weather[6].userTimeOfDayEnabled = true;
	RestoreTargets(weather, saved, [](int id, const Weather&) { return id == 5; });
	assert(weather.at(1).userTimeOfDayEnabled == true);
	assert(weather.at(2).entries.size() == 2 && weather.at(2).entries.front().value == alternate.value);
	assert(!weather.contains(3) && weather.at(4).overwriteTimeOfDayEnabled == false);
	assert(!weather.at(5).userTimeOfDayEnabled.has_value() && !weather.contains(6));
}
