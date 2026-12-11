#include "NamedLodMeshIndex.h"

#include "streamlod/BsaArchive.h"

#include <array>
#include <optional>

namespace StreamLODNamedLod
{
	namespace
	{
		// Later folders win when the same LOD file name exists in several (DynDOLOD's precedence).
		constexpr std::array<std::string_view, 4> kLodFolders{
			"meshes\\dlc01\\lod\\",
			"meshes\\dlc02\\lod\\",
			"meshes\\lod\\",
			"meshes\\dyndolod\\",
		};

		struct Ranked
		{
			std::string path;
			int rank = -1;

			void Offer(const std::string& a_path, int a_rank)
			{
				// Higher folder rank wins; equal ranks keep the lexically smallest path so results do not depend on enumeration order.
				if (a_rank > rank || (a_rank == rank && a_path < path)) {
					path = a_path;
					rank = a_rank;
				}
			}
			[[nodiscard]] bool Has() const { return rank >= 0; }
		};

		// Every LOD file found for one full model name: numbered levels 0-3 and the generic name_lod.nif.
		struct NameEntry
		{
			std::array<Ranked, 4> levels;
			Ranked generic;
		};

		struct ParsedLodName
		{
			std::string baseName;
			// 0-4 for name_lod_N.nif, -1 for name_lod.nif.
			int level = -1;
		};

		// Splits "house_lod_2.nif" into ("house", 2) and "house_lod.nif" into ("house", -1). Input is lowercase.
		std::optional<ParsedLodName> ParseLodFileName(std::string_view a_fileName)
		{
			constexpr std::string_view kExt = ".nif";
			if (a_fileName.size() <= kExt.size() || !a_fileName.ends_with(kExt))
				return std::nullopt;
			std::string_view stem = a_fileName.substr(0, a_fileName.size() - kExt.size());

			int level = -1;
			if (stem.size() >= 2 && stem[stem.size() - 2] == '_' && stem.back() >= '0' && stem.back() <= '4') {
				level = stem.back() - '0';
				stem.remove_suffix(2);
			}
			constexpr std::string_view kLodSuffix = "_lod";
			if (stem.size() <= kLodSuffix.size() || !stem.ends_with(kLodSuffix))
				return std::nullopt;
			stem.remove_suffix(kLodSuffix.size());
			return ParsedLodName{ std::string(stem), level };
		}

		std::string_view FileNameOf(std::string_view a_path)
		{
			const auto slash = a_path.find_last_of('\\');
			return slash == std::string_view::npos ? a_path : a_path.substr(slash + 1);
		}
	}

	NamedLodMeshIndex NamedLodMeshIndex::Build(const streamlod::VirtualFileSystem& a_vfs)
	{
		std::unordered_map<std::string, NameEntry> entries;
		for (std::size_t folder = 0; folder < kLodFolders.size(); ++folder) {
			const int rank = static_cast<int>(folder);
			for (const std::string& path : a_vfs.EnumerateFiles(kLodFolders[folder], ".nif")) {
				const auto parsed = ParseLodFileName(FileNameOf(path));
				// name_lod_4.nif fills only DynDOLOD's LOD32 slot; it is too coarse to stand in for level 0.
				if (!parsed || parsed->level == 4)
					continue;
				NameEntry& entry = entries[parsed->baseName];
				if (parsed->level < 0)
					entry.generic.Offer(path, rank);
				else
					entry.levels[static_cast<std::size_t>(parsed->level)].Offer(path, rank);
			}
		}

		NamedLodMeshIndex index;
		index.bestByName.reserve(entries.size());
		for (auto& [name, entry] : entries) {
			// Level 0 as DynDOLOD assigns it: the numbered file, or name_lod.nif when that sits in a later folder;
			// a missing level 0 falls back to the next higher numbered level that exists.
			const Ranked* chosen = nullptr;
			if (entry.levels[0].Has() || entry.generic.Has()) {
				chosen = entry.generic.rank > entry.levels[0].rank ? &entry.generic : &entry.levels[0];
			} else {
				for (std::size_t level = 1; level < entry.levels.size() && !chosen; ++level) {
					if (entry.levels[level].Has())
						chosen = &entry.levels[level];
				}
			}
			if (chosen)
				index.bestByName.emplace(name, chosen->path);
		}
		return index;
	}

	std::string NamedLodMeshIndex::Find(std::string_view a_fullModelPath) const
	{
		if (bestByName.empty())
			return {};
		const std::string normalized = streamlod::NormalizeVfsPath(a_fullModelPath);
		std::string_view name = FileNameOf(normalized);
		if (name.ends_with(".nif"))
			name.remove_suffix(4);
		// A model that is itself a LOD mesh has nothing to look up.
		if (ParseLodFileName(std::string(name) + ".nif"))
			return {};
		const auto it = bestByName.find(std::string(name));
		return it != bestByName.end() ? it->second : std::string{};
	}
}
