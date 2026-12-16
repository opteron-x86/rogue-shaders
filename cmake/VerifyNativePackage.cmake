# Run with cmake -DARCHIVE=<path-to-zip-or-7z> -P cmake/VerifyNativePackage.cmake.
# Check the published layout, including files added after the original preset.
cmake_minimum_required(VERSION 4.2)

if(NOT DEFINED ARCHIVE OR NOT EXISTS "${ARCHIVE}")
    message(FATAL_ERROR "Missing package archive '${ARCHIVE}'")
endif()

set(root "${CMAKE_CURRENT_LIST_DIR}/..")
set(plugin "SKSE/Plugins/CommunityShaders")
set(catalogs "features/Light Limit Fix/AreaLights")

file(GLOB_RECURSE lights RELATIVE "${root}/${catalogs}" "${root}/${catalogs}/*")
list(TRANSFORM lights PREPEND "${plugin}/AreaLights/")
set(expected ${lights})
# A missing source directory must not turn into an empty, passing comparison.
set(required_files
    "${plugin}/AreaLights/defaults.json"
    "${plugin}/AreaLights/native.json"
    "${plugin}/AreaLights/rogue-rooms.json"
)
set(native_paths "AreaLights/" "${plugin}/AreaLights/")
foreach(title IN ITEMS "Rogue Native" "Rogue Native - Darker Interiors" "Rogue Lux")
    set(preset "${plugin}/Presets/${title}")
    list(APPEND native_paths "${preset}/")
    file(GLOB_RECURSE pack_files RELATIVE "${root}/package" "${root}/package/${preset}/*")
    list(APPEND expected ${pack_files})
    if(EXISTS "${root}/features/Sparse Volumetrics/Presets/Hearths.json")
        list(APPEND expected "${preset}/Baseline/SparseVolumetrics.json")
    endif()
    list(APPEND required_files "${preset}/${title}.json" "${preset}/cover.png"
        "${preset}/Weather/Families.json" "${preset}/Locations/Rooms.json")
    foreach(feature IN ITEMS CloudShadows ExponentialHeightFog ImageBasedLighting LightLimitFix LinearLighting
        PhysicalSky PostProcessing RadianceCascadesGI ScreenSpaceGI SkySync Skylighting
        SparseVolumetrics Upscaling VolumetricLighting WetnessEffects)
        list(APPEND required_files "${preset}/Baseline/${feature}.json")
    endforeach()
    foreach(feature IN ITEMS LinearLighting PostProcessing RadianceCascadesGI)
        list(APPEND required_files "${preset}/InteriorOnly/${title}_${feature}.json")
    endforeach()
endforeach()
foreach(required IN LISTS required_files)
    if(NOT required IN_LIST expected)
        message(FATAL_ERROR "Missing native package input '${required}'")
    endif()
endforeach()

execute_process(
    COMMAND "${CMAKE_COMMAND}" -E tar tf "${ARCHIVE}"
    COMMAND_ERROR_IS_FATAL ANY
    OUTPUT_VARIABLE entries
    OUTPUT_STRIP_TRAILING_WHITESPACE
)
string(REPLACE "\\" "/" entries "${entries}")
string(REPLACE "\n" ";" entries "${entries}")
list(TRANSFORM entries REPLACE "^\\./" "")
list(FILTER entries EXCLUDE REGEX "/$")
# Fold only for selecting the archive subtree. Compare the original spellings
# so a second, differently cased member fails on case-insensitive installations.
set(native_entries)
list(JOIN native_paths "|" alternatives)
string(TOLOWER "^(${alternatives})" native_paths)
foreach(entry IN LISTS entries)
    string(TOLOWER "${entry}" folded)
    if(folded MATCHES "${native_paths}")
        list(APPEND native_entries "${entry}")
    endif()
endforeach()
set(entries ${native_entries})
list(SORT entries)
list(SORT expected)
if(NOT entries STREQUAL expected)
    set(missing ${expected})
    set(extra ${entries})
    if(entries)
        list(REMOVE_ITEM missing ${entries})
    endif()
    list(REMOVE_ITEM extra ${expected})
    message(FATAL_ERROR "Native assets differ in '${ARCHIVE}'. Check for missing [${missing}], unexpected [${extra}] or duplicate files.")
endif()
list(LENGTH expected count)
message(STATUS "Verified ${count} native scene and area-light files in '${ARCHIVE}'")
