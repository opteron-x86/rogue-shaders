if(NOT DEFINED MODE)
    message(FATAL_ERROR "CleanupStaleEntries.cmake requires MODE")
endif()

if(NOT DEFINED AIO_DIR)
    message(FATAL_ERROR "CleanupStaleEntries.cmake requires AIO_DIR")
endif()

if(NOT DEFINED SOURCE_DIR)
    message(FATAL_ERROR "CleanupStaleEntries.cmake requires SOURCE_DIR")
endif()

# Read feature paths from a file (one path per line) to avoid command-line
# quoting issues with paths that contain spaces.
macro(read_paths_file _var _file_var)
    set(${_var} "")
    if(DEFINED ${_file_var} AND EXISTS "${${_file_var}}")
        file(STRINGS "${${_file_var}}" ${_var})
    endif()
endmacro()

if(MODE STREQUAL "AIO" OR MODE STREQUAL "DEPLOY" OR MODE STREQUAL "SHADERS")
    # Effects 11 still uses its own ProceduralSun.hlsli.
    file(REMOVE "${AIO_DIR}/Shaders/Features/ProceduralSun.ini")
    file(REMOVE_RECURSE "${AIO_DIR}/Shaders/ProceduralSun")
endif()

if(MODE STREQUAL "AIO" OR MODE STREQUAL "DEPLOY")
    set(_plugin "${AIO_DIR}/SKSE/Plugins/CommunityShaders")
    set(_scene_packs "Rogue Default PS")
    file(REMOVE_RECURSE "${_plugin}/AreaLights")
    foreach(_preset IN LISTS _scene_packs)
        file(REMOVE "${_plugin}/Presets/${_preset}/Baseline/Upscaling.json")
    endforeach()
    foreach(_legacy IN ITEMS
        "Lumina Native" "Lumina Weather" "Lumina Lighting"
        "Rogue Native"
        "Rogue Native - Darker Interiors"
        "Rogue Lux"
        "Rogue Weather"
        "Rogue Look - Filmic"
        "Rogue Look - Nordic"
        "Rogue Look - True HDR"
        "Rogue Quality - Performance"
        "Rogue Quality - Balanced"
        "Rogue Quality - Visuals"
        "Rogue Quality - Cinematic"
    )
        file(REMOVE_RECURSE "${_plugin}/Presets/${_legacy}")
    endforeach()
    if(MODE STREQUAL "DEPLOY")
        return()
    endif()

    read_paths_file(FEATURE_PATHS FEATURE_PATHS_FILE)
    file(
        GLOB_RECURSE _current_aio_sources
        LIST_DIRECTORIES FALSE
        "${SOURCE_DIR}/package/*"
    )
    list(FILTER _current_aio_sources EXCLUDE REGEX "/Tests/")
    list(FILTER _current_aio_sources EXCLUDE REGEX "/Shaders/")

    foreach(_fpath IN LISTS FEATURE_PATHS)
        if(EXISTS "${_fpath}")
            file(GLOB_RECURSE _tmp LIST_DIRECTORIES FALSE "${_fpath}/*")
            list(FILTER _tmp EXCLUDE REGEX "/Tests/")
            list(FILTER _tmp EXCLUDE REGEX "/(Shaders|AreaLights)/")
            list(APPEND _current_aio_sources ${_tmp})
        endif()
    endforeach()

    set(_current_aio_rels)
    foreach(_src IN LISTS _current_aio_sources)
        string(FIND "${_src}" "${SOURCE_DIR}/package/" _is_package_path)
        if(_is_package_path EQUAL 0)
            file(RELATIVE_PATH _rel "${SOURCE_DIR}/package" "${_src}")
            list(APPEND _current_aio_rels "${_rel}")
        else()
            foreach(_fpath IN LISTS FEATURE_PATHS)
                string(FIND "${_src}" "${_fpath}/" _is_feature_path)
                if(_is_feature_path EQUAL 0)
                    file(RELATIVE_PATH _rel "${_fpath}" "${_src}")
                    if(_fpath STREQUAL "${SOURCE_DIR}/features/Sparse Volumetrics")
                        string(REGEX REPLACE "^Emitters/" "SKSE/Plugins/CommunityShaders/VolumetricEmitters/" _rel "${_rel}")
                    endif()
                    list(APPEND _current_aio_rels "${_rel}")
                    break()
                endif()
            endforeach()
        endif()
    endforeach()
    if(EXISTS "${SOURCE_DIR}/features/Sparse Volumetrics/Presets/Hearths.json")
        foreach(_preset IN LISTS _scene_packs)
            list(
                APPEND _current_aio_rels
                "SKSE/Plugins/CommunityShaders/Presets/${_preset}/Baseline/SparseVolumetrics.json"
            )
        endforeach()
    endif()
    list(REMOVE_DUPLICATES _current_aio_rels)

    file(GLOB_RECURSE _existing_aio_files LIST_DIRECTORIES FALSE "${AIO_DIR}/*")
    set(_stale_aio_files)
    foreach(_existing IN LISTS _existing_aio_files)
        file(RELATIVE_PATH _rel "${AIO_DIR}" "${_existing}")
        # Own these shipped trees inside the build staging area only. Keep
        # skipping binaries, generated files and unrelated SKSE plugin data.
        if(
            _rel MATCHES "^SKSE/Plugins/CommunityShaders/(VolumetricEmitters|Presets/Rogue Default PS)/"
            OR NOT _rel MATCHES "^(SKSE/Plugins|Shaders)/"
        )
            list(FIND _current_aio_rels "${_rel}" _idx)
            if(_idx EQUAL -1)
                list(APPEND _stale_aio_files "${_existing}")
            endif()
        endif()
    endforeach()

    foreach(_stale IN LISTS _stale_aio_files)
        file(REMOVE "${_stale}")
    endforeach()

elseif(MODE STREQUAL "SHADERS")
    read_paths_file(FEATURE_SHADER_PATHS FEATURE_SHADER_PATHS_FILE)

    file(
        GLOB_RECURSE _package_shaders
        LIST_DIRECTORIES FALSE
        "${SOURCE_DIR}/package/Shaders/*"
    )
    list(FILTER _package_shaders EXCLUDE REGEX "/Tests/")

    set(_current_shader_rels)
    foreach(_src IN LISTS _package_shaders)
        file(RELATIVE_PATH _rel "${SOURCE_DIR}/package/Shaders" "${_src}")
        list(APPEND _current_shader_rels "${_rel}")
    endforeach()

    foreach(_shader_path IN LISTS FEATURE_SHADER_PATHS)
        if(EXISTS "${_shader_path}")
            file(
                GLOB_RECURSE _feat_shaders
                LIST_DIRECTORIES FALSE
                "${_shader_path}/*"
            )
            list(FILTER _feat_shaders EXCLUDE REGEX "/Tests/")
            foreach(_src IN LISTS _feat_shaders)
                file(RELATIVE_PATH _rel "${_shader_path}" "${_src}")
                list(APPEND _current_shader_rels "${_rel}")
            endforeach()
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _current_shader_rels)

    file(
        GLOB_RECURSE _aio_shaders
        LIST_DIRECTORIES FALSE
        "${AIO_DIR}/Shaders/*"
    )
    set(_stale_shader_files)
    foreach(_existing IN LISTS _aio_shaders)
        file(RELATIVE_PATH _rel "${AIO_DIR}/Shaders" "${_existing}")
        if(_rel STREQUAL "Effects11/ProceduralSun.hlsli")
            continue()
        endif()
        list(FIND _current_shader_rels "${_rel}" _idx)
        if(_idx EQUAL -1)
            list(APPEND _stale_shader_files "${_existing}")
        endif()
    endforeach()

    foreach(_stale IN LISTS _stale_shader_files)
        file(REMOVE "${_stale}")
    endforeach()
else()
    message(FATAL_ERROR "CleanupStaleEntries.cmake MODE must be AIO, SHADERS or DEPLOY")
endif()
