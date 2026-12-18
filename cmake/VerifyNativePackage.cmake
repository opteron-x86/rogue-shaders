# Run with cmake -DARCHIVE=<path-to-zip-or-7z> -P cmake/VerifyNativePackage.cmake.
# Check the published layout, including files added after the original preset.
cmake_minimum_required(VERSION 4.2)

if(NOT DEFINED ARCHIVE OR NOT EXISTS "${ARCHIVE}")
    message(FATAL_ERROR "Missing package archive '${ARCHIVE}'")
endif()

set(root "${CMAKE_CURRENT_LIST_DIR}/..")
set(plugin "SKSE/Plugins/CommunityShaders")
set(title "Rogue Default PS")
set(preset "${plugin}/Presets/${title}")
file(GLOB_RECURSE expected RELATIVE "${root}/package" "${root}/package/${preset}/*")
# Manifest, cover, Rooms, 13 baselines, 5 interiors and 102 exterior overrides.
list(LENGTH expected total)
if(NOT total EQUAL 123)
    message(FATAL_ERROR "Unexpected file count for ${title}: ${total}")
endif()
set(folders Weather TimeOfDay Locations)
set(counts 82 6 14)
foreach(folder count IN ZIP_LISTS folders counts)
    file(GLOB overrides "${root}/package/${preset}/${folder}/*/${title}_*.json")
    list(LENGTH overrides actual)
    if(NOT actual EQUAL count)
        message(FATAL_ERROR "${title} requires ${count} overrides in ${folder}")
    endif()
endforeach()

set(required_files "${preset}/${title}.json" "${preset}/cover.png" "${preset}/Locations/Rooms.json")
if(EXISTS "${root}/features/Sparse Volumetrics/Presets/Hearths.json")
    list(APPEND expected "${preset}/Baseline/SparseVolumetrics.json")
endif()
foreach(feature IN ITEMS
    ExponentialHeightFog ImageBasedLighting LightLimitFix LinearLighting PhysicalSky PostProcessing
    RadianceCascadesGI RainRefraction ScreenSpaceGI SkySync Skylighting SparseVolumetrics ViewAtmosphere VolumetricLighting
)
    list(APPEND required_files "${preset}/Baseline/${feature}.json")
endforeach()
foreach(feature IN ITEMS LinearLighting PostProcessing RadianceCascadesGI ImageBasedLighting ExponentialHeightFog)
    list(APPEND required_files "${preset}/InteriorOnly/${title}_${feature}.json")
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

# Fold only for selecting the archive subtree. Compare the original spellings
# so a second, differently cased member fails on case-insensitive installations.
set(native_entries)
string(TOLOWER "^${preset}/" preset_pattern)
foreach(entry IN LISTS entries)
    string(TOLOWER "${entry}" folded)
    if(
        folded MATCHES "(^|/)arealights(/|$)"
        OR folded MATCHES "(^|/)baseline/upscaling[.]json$"
        OR folded MATCHES "(^|/)presets/lumina[^/]*(/|$)"
        OR folded MATCHES "(^|/)presets/rogue (native( - darker interiors)?|lux|weather)(/|$)"
        OR folded MATCHES "(^|/)presets/rogue look - (filmic|nordic|true hdr)(/|$)"
        OR folded MATCHES "(^|/)presets/rogue quality - (performance|balanced|visuals|cinematic)(/|$)"
        OR folded MATCHES "(^|/)shaders/(features/proceduralsun[.]ini$|proceduralsun(/|$))"
    )
        message(FATAL_ERROR "Obsolete package entry '${entry}'")
    endif()
    if(NOT entry MATCHES "/$" AND folded MATCHES "${preset_pattern}")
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
message(STATUS "Verified ${count} preset files in '${ARCHIVE}'")
