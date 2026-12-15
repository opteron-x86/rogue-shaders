#pragma once

#include "streamlod/GrassCacheReader.h"
#include "streamlod/WorldIndex.h"

#include <atomic>
#include <memory>
#include <stop_token>

namespace streamlod
{
struct GrassGenOptions
{
    float density = 1.0f;
    float exclusionPadding = 12.0f;
    float verticalClearance = 64.0f;
};

struct GrassFootprint
{
    Vec2 center;
    Vec2 halfSize;
    Vec2 axis;
    float minZ;
    float maxZ;

    /// Project local bounds onto world axes, including horizontal padding.
    [[nodiscard]] Vec2 Reach(float padding) const noexcept;
    /// Test the blade root and vertical clearance against the oriented prism.
    [[nodiscard]] bool Intersects(Vec3 root, const GrassGenOptions& opts) const noexcept;
};

// Immutable after construction. The section can alias its owning WorldIndex or
// own the composited LAND for a child world without copying all its vertices.
struct GrassCacheWorldContext
{
    struct Material
    {
        bool excluded = false;
        std::vector<std::size_t> species;
        float totalDensity = 0.0f;
    };
    struct Cell
    {
        const LandCellData* land = nullptr;
        float water = 0.0f;
        std::vector<std::size_t> footprints;
    };

    std::shared_ptr<const WorldspaceSection> world;
    std::string editorId;
    std::string landEditorId; // Seasonal rules and inherited NGIO cells may belong to a parent.
    Season season = Season::Default;
    ContentHash signature;
    std::vector<GrassFormRecord> species;
    std::unordered_map<FormId, Material> materials;
    std::unordered_map<CellCoord, Cell, CellCoordHash> cells;
    std::vector<GrassFootprint> footprints;

    /// Return terrain elevation at a mask sample, or no value outside LAND.
    [[nodiscard]] std::optional<float> HeightAt(float x, float y) const noexcept;
};

struct GrassCacheProgress
{
    std::atomic<std::size_t> done{ 0 };
    std::atomic<std::size_t> failed{ 0 };
};

class GrassCacheGenerator
{
public:
    /// Resolve seasonal materials and build a read-only spatial index shared by all jobs.
    [[nodiscard]] static GrassCacheWorldContext BuildContext(const WorldIndex& index,
        std::shared_ptr<const WorldspaceSection> world, Season season = Season::Default,
        const SeasonSwapCatalog* swaps = nullptr, std::string_view landEditorId = {});

    /// Missing LAND returns nullopt. A valid cell with no grass has zero shapes.
    [[nodiscard]] static std::optional<CachedCellGrass> GenerateCell(
        const GrassCacheWorldContext& ctx, CellCoord cell, const GrassGenOptions& opts = {});

    /// Resolve the directory below the supplied Dynamic LOD DDC root.
    [[nodiscard]] static std::filesystem::path CacheDirectory(const std::filesystem::path& ddcRoot,
        const GrassCacheWorldContext& ctx, const GrassGenOptions& opts);

    /// Publish complete files only. Export mode leaves user files untouched.
    [[nodiscard]] static bool SaveAtomic(const std::filesystem::path& path, const CachedCellGrass& data,
        bool overwrite = true);

    /// Fill missing cells on a caller-owned worker. Optionally export to a separate Grass folder.
    static void GenerateWorldspace(const GrassCacheWorldContext& ctx, const GrassGenOptions& opts,
        const std::filesystem::path& directory, const std::filesystem::path& exportDirectory,
        GrassCacheProgress& progress, std::stop_token stop);
};
} // namespace streamlod
