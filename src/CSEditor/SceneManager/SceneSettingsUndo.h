#pragma once

#include <map>
#include <utility>
#include <vector>

/// Undo changes the user's layer. The active preset may have changed since the edit.
namespace SceneSettingsUndo
{
	template <class Entry>
	std::vector<Entry> CaptureEntries(const std::vector<Entry>& source)
	{
		std::vector<Entry> result;
		for (const auto& entry : source)
			if (entry.source == decltype(entry.source)::User)
				result.push_back(entry);
		return result;
	}

	/// Weather and location share a mode switch. Locations also have a user-editable target.
	template <class Config>
	void CopyUserFields(Config& target, const Config& source)
	{
		target.userTimeOfDayEnabled = source.userTimeOfDayEnabled;
		if constexpr (requires { source.userAuthored; }) {
			target.userAuthored = source.userAuthored;
			target.type = source.type;
			target.formKey = source.formKey;
			target.name = source.name;
			target.editorId = source.editorId;
			target.cocCode = source.cocCode;
		}
	}

	template <class Targets>
	Targets CaptureTargets(const Targets& current)
	{
		Targets snapshot;
		for (const auto& [id, config] : current) {
			auto entries = CaptureEntries(config.entries);
			bool keep = !entries.empty() || config.userTimeOfDayEnabled.has_value();
			if constexpr (requires { config.userAuthored; })
				keep = keep || config.userAuthored;
			if (!keep)
				continue;
			auto& saved = snapshot[id];
			saved.entries = std::move(entries);
			CopyUserFields(saved, config);
		}
		return snapshot;
	}

	template <class Targets, class HasPresetBinding>
	void RestoreTargets(Targets& current, const Targets& snapshot, HasPresetBinding hasPresetBinding)
	{
		for (auto& [id, config] : current) {
			config.ClearUserLayer();
			if constexpr (requires { config.userAuthored; })
				config.userAuthored = false;
		}
		std::erase_if(current, [&](const auto& item) {
			const auto& [id, config] = item;
			return config.entries.empty() && !config.overwriteTimeOfDayEnabled && !hasPresetBinding(id, config) && !snapshot.contains(id);
		});
		for (const auto& [id, saved] : snapshot) {
			auto& config = current[id];
			config.entries.insert(config.entries.end(), saved.entries.begin(), saved.entries.end());
			CopyUserFields(config, saved);
		}
	}
}
