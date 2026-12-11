#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

namespace streamlod
{
	class VirtualFileSystem;
}

namespace StreamLODNamedLod
{
	/**
	 * @brief Finds LOD meshes by file name, following the convention DynDOLOD and the LOD
	 * resource packs (DynDOLOD Resources, FOLIP, Lod Model Library) are built around.
	 *
	 * A full model `house.nif` has its LOD meshes in `house_lod_0.nif` to `house_lod_3.nif`, or in
	 * `house_lod.nif` for levels 0 to 2. Only the LOD folders are indexed, since walking every mesh
	 * in a large load order would stall loading: `meshes\dyndolod` > `meshes\lod` >
	 * `meshes\dlc02\lod` > `meshes\dlc01\lod`, the later folder winning when a name repeats.
	 * Dynamic LOD simplifies further for its own mid and far tiers, so only the most detailed level
	 * is returned. `house_lod_4.nif` is LOD32-only in DynDOLOD and is never used.
	 * Reference: https://dyndolod.info/Mod-Authors
	 */
	class NamedLodMeshIndex
	{
	public:
		/**
		 * @brief Indexes the LOD folders of a virtual file system.
		 * @param a_vfs Mounted loose roots and archives to enumerate.
		 */
		static NamedLodMeshIndex Build(const streamlod::VirtualFileSystem& a_vfs);

		/**
		 * @brief Gets the most detailed named LOD mesh for a full model.
		 * @param a_fullModelPath Data-relative model path, with or without the `meshes\` prefix, any case.
		 * @return Normalized VFS path of the LOD mesh, or empty when none matches.
		 */
		[[nodiscard]] std::string Find(std::string_view a_fullModelPath) const;

		/** @brief Number of full model names with at least one usable LOD mesh. */
		[[nodiscard]] std::size_t Size() const { return bestByName.size(); }

	private:
		// Lowercase full model file name without extension ("farmhouse01") -> chosen LOD mesh path.
		std::unordered_map<std::string, std::string> bestByName;
	};
}
