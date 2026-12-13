#pragma once

#include <Windows.h>

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Effects11Util::Ini
{
	// An FX preset may have a hundred weather INIs. Opening a profile for
	// every key and every time of day stalls the render thread on switches.
	// Cache sections for just one read of one file. Never retain a snapshot
	// across editor saves, overlay changes or a reload.
	class ProfileReader
	{
	public:
		explicit ProfileReader(const std::string& path) : file(path) {}

		bool Read(const std::string& section, const std::string& key, std::string& value, DWORD capacity = 256)
		{
			value.clear();
			if (capacity <= 1)
				return false;
			auto [it, added] = sections.try_emplace(section);
			auto& data = it->second;
			if (added)
				LoadSection(section, data);
			if (data.truncated || key.find_first_of("=\r\n") != std::string::npos) {
				const auto length = GetPrivateProfileStringA(section.c_str(), key.c_str(), "", buffer.data(),
					std::min(capacity, static_cast<DWORD>(buffer.size())), file.c_str());
				value.assign(buffer.data(), length);
				return length != 0;
			}
			const auto found = data.values.find(Fold(key));
			if (found == data.values.end() || found->second.empty())
				return false;
			value.assign(found->second, 0, capacity - 1);
			return true;
		}

	private:
		struct Section
		{
			bool truncated = false;
			std::unordered_map<std::string, std::string> values;
		};

		static std::string Fold(std::string_view name)
		{
			std::string result(name);
			for (auto& c : result)
				if (c >= 'A' && c <= 'Z')
					c += 'a' - 'A';
			return result;
		}

		static std::string_view Trim(std::string_view text)
		{
			const auto left = text.find_first_not_of(" \t\r\n");
			return left == text.npos ? std::string_view{} : text.substr(left, text.find_last_not_of(" \t\r\n") - left + 1);
		}

		void LoadSection(const std::string& name, Section& data)
		{
			const auto size = static_cast<DWORD>(buffer.size());
			const auto count = GetPrivateProfileSectionA(name.c_str(), buffer.data(), size, file.c_str());
			// A truncated section cannot distinguish absent keys from keys
			// beyond the buffer. Use the original Win32 query for that section.
			if (count >= size - 2) {
				data.truncated = true;
				return;
			}
			for (const char* p = buffer.data(); p < buffer.data() + count && *p;) {
				const std::string_view line(p);
				p += line.size() + 1;
				const auto equal = line.find('=');
				if (equal == line.npos)
					continue;
				const auto key = Trim(line.substr(0, equal));
				auto value = Trim(line.substr(equal + 1));
				if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front())
					value = value.substr(1, value.size() - 2);
				// GetPrivateProfileString uses the first occurrence of a key.
				data.values.try_emplace(Fold(key), value);
			}
		}

		std::string file;
		std::vector<char> buffer = std::vector<char>(32768);
		std::unordered_map<std::string, Section> sections;
	};
}
