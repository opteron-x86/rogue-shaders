cmake_minimum_required(VERSION 3.25)

project(
    streamlod
    VERSION 1.0.0
    DESCRIPTION "Dynamic LOD core library for Rogue Shaders"
    LANGUAGES CXX
)

option(STREAMLOD_ENABLE_SANITIZERS "Enable ASan + UBSan on supported compilers" OFF)
option(STREAMLOD_WARNINGS_AS_ERRORS "Treat compiler warnings as errors" OFF)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ---------------------------------------------------------------------------
# Core Library (100% OS- and shader-fork-agnostic C++23; zero D3D11/SKSE/CS headers)
# ---------------------------------------------------------------------------
add_library(streamlod_core STATIC
    core/src/AdaptiveLodController.cpp
    core/src/BosSwapCatalog.cpp
    core/src/BsaArchive.cpp
    core/src/Decompress.cpp
    core/src/DiskCache.cpp
    core/src/FoliageAlpha.cpp
    core/src/GrassCacheGenerator.cpp
    core/src/GrassCacheReader.cpp
    core/src/ImpostorCacheFormat.cpp
    core/src/MeshOptimizerImpl.cpp
    core/src/MeshSimplifier.cpp
    core/src/NifLoader.cpp
    core/src/OctahedralMath.cpp
    core/src/PbrCatalog.cpp
    core/src/PluginScanner.cpp
    core/src/QualityPreset.cpp
    core/src/RuleCatalog.cpp
    core/src/SeasonSwapCatalog.cpp
    core/src/StaticObjectTypes.cpp
    core/src/TerrainBuilder.cpp
    core/src/TreeMeshCacheFormat.cpp
    core/src/Types.cpp
    core/src/WorldIndex.cpp
)
add_library(streamlod::core ALIAS streamlod_core)

target_include_directories(streamlod_core
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/core/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_features(streamlod_core PUBLIC cxx_std_23)

if(MSVC)
    target_compile_options(streamlod_core PRIVATE /W4 /permissive- /Zc:__cplusplus)
    if(STREAMLOD_WARNINGS_AS_ERRORS)
        target_compile_options(streamlod_core PRIVATE /WX)
    endif()
else()
    target_compile_options(streamlod_core PRIVATE
        -Wall
        -Wextra
        -Wpedantic
        -Wconversion
        -Wno-sign-conversion
    )
    if(STREAMLOD_WARNINGS_AS_ERRORS)
        target_compile_options(streamlod_core PRIVATE -Werror)
    endif()
    if(STREAMLOD_ENABLE_SANITIZERS)
        target_compile_options(streamlod_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(streamlod_core PUBLIC -fsanitize=address,undefined)
    endif()
endif()

# Native unit tests live in the top-level tests/ directory.
