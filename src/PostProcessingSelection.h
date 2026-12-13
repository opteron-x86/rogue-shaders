#pragma once

#include <cstdint>
#include <magic_enum/magic_enum.hpp>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>

namespace PostProcessingMode
{
	enum class Mode
	{
		Vanilla,
		PostProcessing,
		Effects11
	};

	/** @brief The user's pipeline and FX library choice, independent of the current lighting layers. */
	struct Selection
	{
		std::optional<Mode> mode;
		// Absence means automatic. The empty string is an explicit Legacy selection.
		std::optional<std::string> preset;

		static constexpr auto kMode = "Post Processing Mode";
		static constexpr auto kRevision = "Post Processing Mode Pack Revision";
		static constexpr auto kPreset = "Effects 11 Preset";

		static Selection Read(const nlohmann::json& general, std::optional<Mode> packMode, uint32_t revision, const std::string& packPreset)
		{
			Selection choice;
			if (const auto it = general.find(kMode); it != general.end() && it->is_string())
				choice.mode = magic_enum::enum_cast<Mode>(it->get<std::string>());
			if (const auto it = general.find(kPreset); it != general.end() && it->is_string())
				choice.preset = it->get<std::string>();
			const auto it = general.find(kRevision);
			const auto saved = it != general.end() && it->is_number_unsigned() ? it->get<uint32_t>() : 0u;
			// A newly applied pack chooses its own pipeline. Native lighting
			// packs have no FX payload, so remember the user's other look.
			const bool usePack = packMode && (!choice.mode || saved != revision);
			if (usePack)
				choice.mode = packMode;
			if (!packPreset.empty() && (usePack || !choice.preset))
				choice.preset = packPreset;
			return choice;
		}

		void Write(nlohmann::json& general, uint32_t revision) const
		{
			if (mode) {
				general[kMode] = magic_enum::enum_name(*mode);
				general[kRevision] = revision;
			}
			if (preset)
				general[kPreset] = *preset;
			else
				general.erase(kPreset);
		}

		/** @brief Only an exact match may drive a saved FX choice. Never run a different preset on its behalf. */
		Mode Resolve(bool postProcessing, bool compiled, const std::string& loadedId) const
		{
			if (mode == Mode::Vanilla)
				return Mode::Vanilla;
			if (mode == Mode::PostProcessing && postProcessing)
				return Mode::PostProcessing;
			if (compiled && (!preset || *preset == loadedId))
				return Mode::Effects11;
			return postProcessing ? Mode::PostProcessing : Mode::Vanilla;
		}
	};
}
