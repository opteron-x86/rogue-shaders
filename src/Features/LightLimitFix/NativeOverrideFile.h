#pragma once

#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>

namespace NativeOverrideFile
{
	inline constexpr std::size_t MaxBytes = 4 * 1024 * 1024;

	/** @brief Never replace a readable override file with one the next launch would reject. */
	inline std::error_code Save(const std::filesystem::path& target, const std::filesystem::path& temporary,
		const nlohmann::json& document)
	{
		std::string text;
		try {
			text = document.dump(2);
			if (text.size() > MaxBytes)
				text = document.dump();
		} catch (const nlohmann::json::exception&) {
			return std::make_error_code(std::errc::illegal_byte_sequence);
		}
		if (text.size() > MaxBytes)
			return std::make_error_code(std::errc::file_too_large);

		std::error_code ec;
		if (!target.parent_path().empty()) {
			std::filesystem::create_directories(target.parent_path(), ec);
			if (ec)
				return ec;
		}
		// A VFS can deny replacement. Leave the old file intact and the edits pending
		// instead of retrying through a truncating write to the profile.
		std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
		if (!output)
			return std::make_error_code(std::errc::io_error);
		output.write(text.data(), static_cast<std::streamsize>(text.size()));
		output.close();
		if (output.fail())
			ec = std::make_error_code(std::errc::io_error);
		else
			std::filesystem::rename(temporary, target, ec);
		if (ec) {
			std::error_code ignored;
			std::filesystem::remove(temporary, ignored);
		}
		return ec;
	}
}
