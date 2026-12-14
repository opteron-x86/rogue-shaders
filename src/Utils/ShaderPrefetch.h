#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Util::ShaderPrefetch
{
	// The display string flattens null and empty values and cannot distinguish
	// a space inside a value from a second macro. Preserve both and the order.
	template <class Macros>
	[[nodiscard]] std::string Key(std::string_view path, std::string_view target, std::string_view entry, std::uint32_t flags, const Macros& macros)
	{
		std::string key;
		key.append(reinterpret_cast<const char*>(&flags), sizeof(flags));
		const auto field = [&](std::string_view text) {
			key.append(text);
			key.push_back('\0');
		};
		field(path);
		field(target);
		field(entry);
		for (const auto& macro : macros) {
			if (!macro.Name)
				break;
			field(macro.Name);
			key.push_back(macro.Definition ? '1' : '0');
			if (macro.Definition)
				field(macro.Definition);
		}
		return key;
	}

	// A prefetched shader may sit unused until a new cell or weather
	// activates it. Discard the hint if an input changed in the meantime.
	class Sources
	{
	public:
		void Track(const std::filesystem::path& path)
		{
			for (const auto& file : files)
				if (file.path == path)
					return;
			std::error_code error;
			const auto time = std::filesystem::last_write_time(path, error);
			if (error)
				valid = false;
			else
				files.push_back({ path, time });
		}

		[[nodiscard]] bool Unchanged() const
		{
			if (!valid || files.empty())
				return false;
			std::error_code error;
			for (const auto& file : files)
				if (std::filesystem::last_write_time(file.path, error) != file.time || error)
					return false;
			return true;
		}

	private:
		struct File
		{
			std::filesystem::path path;
			std::filesystem::file_time_type time;
		};
		std::vector<File> files;
		bool valid = true;
	};
}
