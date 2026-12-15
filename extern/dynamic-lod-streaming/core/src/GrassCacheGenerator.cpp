#include "streamlod/GrassCacheGenerator.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <fstream>
#include <mutex>
#include <numbers>
#include <random>
#include <thread>

namespace streamlod
{
namespace
{
constexpr float kMaxPadding = 256.0f;
constexpr float kSpacing = kCellSize / (kLandVertsPerSide - 1u);

std::string Lower(std::string value)
{
    for (char& c : value)
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return value;
}

bool ExcludedSurface(std::string_view name)
{
    for (const auto token : { "road", "cobble", "path", "pave", "plaza", "stonefloor", "walkway",
                              "flagstone", "brick", "bridge", "ice", "glacier", "riverbed", "seabed" })
        if (name.find(token) != std::string_view::npos) return true;
    return false;
}

bool ExcludingModel(const IndexedBaseModel& model)
{
    if (!model.localBounds.IsValid()) return false;
    const auto name = Lower(model.modelPath + " " + model.editorId);
    for (const auto token : { "architecture", "dungeon", "building", "fort", "ruin", "tower", "wall",
                              "house", "foundation", "castle", "dock", "pier", "boulder", "rock", "monolith" })
        if (name.find(token) != std::string::npos) return true;
    return ExcludedSurface(name);
}

void IndexFootprints(GrassCacheWorldContext& ctx, const WorldIndex& index, const SeasonSwapCatalog* swaps)
{
    std::vector<const Aabb*> bounds(index.models.size());
    std::unordered_map<FormId, const IndexedBaseModel*> byId;
    std::unordered_map<std::string, const IndexedBaseModel*> byName;
    if (swaps)
    {
        for (const auto& model : index.models)
        {
            byId.emplace(model.baseFormId, &model);
            if (!model.editorId.empty()) byName.emplace(Lower(model.editorId), &model);
        }
    }
    for (std::size_t i = 0; i < bounds.size(); ++i)
    {
        const auto* model = &index.models[i];
        if (swaps)
        {
            if (const auto swap = swaps->ResolveFormSwap(ctx.season, model->baseFormId, model->editorId, ctx.landEditorId))
            {
                if (swap->remove) continue;
                if (const auto it = byId.find(swap->targetFormId); it != byId.end()) model = it->second;
                else if (const auto named = byName.find(Lower(swap->targetEditorId)); named != byName.end()) model = named->second;
            }
        }
        if (ExcludingModel(*model)) bounds[i] = &model->localBounds;
    }

    for (const auto& pl : ctx.world->staticPlacements)
    {
        constexpr auto skip = static_cast<std::uint16_t>(PlacementFlags::Deleted) |
                              static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled);
        if ((pl.flags & skip) || pl.modelIndex >= bounds.size() || !bounds[pl.modelIndex]) continue;
        const auto& box = *bounds[pl.modelIndex];
        const Vec3 local = box.Center() * pl.scale;
        const Vec3 ext = box.Extents() * pl.scale;
        const float radius = std::hypot(ext.x, ext.y);
        if (!(pl.scale > 0.0f && radius >= 64.0f && radius <= 65536.0f)) continue;
        // REFR yaw is clockwise. Match the XY block of the static renderer's
        // NiMatrix3::SetEulerAnglesXYZ(0, 0, rotZ), including off-center meshes.
        const float c = std::cos(pl.rotation.z);
        const float s = -std::sin(pl.rotation.z);
        const GrassFootprint fp{
            { pl.position.x + c * local.x - s * local.y, pl.position.y + s * local.x + c * local.y },
            { ext.x, ext.y }, { c, s }, pl.position.z + local.z - ext.z, pl.position.z + local.z + ext.z
        };
        if (!(std::abs(fp.center.x) < 1e10f && std::abs(fp.center.y) < 1e10f)) continue;
        // Include neighboring cells even if the reference itself lives outside LAND.
        const Vec2 reach = fp.Reach(kMaxPadding);
        const auto lo = WorldToCell(fp.center.x - reach.x, fp.center.y - reach.y);
        const auto hi = WorldToCell(fp.center.x + reach.x, fp.center.y + reach.y);
        const auto id = ctx.footprints.size();
        for (auto y = lo.y; y <= hi.y; ++y)
            for (auto x = lo.x; x <= hi.x; ++x)
                if (auto it = ctx.cells.find({ x, y }); it != ctx.cells.end())
                    it->second.footprints.push_back(id);
        ctx.footprints.push_back(fp);
    }
}

// GpuTerrainManager splits each LAND square SW-SE-NE / SW-NE-NW.
// Use the same triangle for VHGT, VNML, VCLR and the unshared 17x17 VTXT palette.
struct Triangle
{
    std::array<unsigned, 3> vertex;
    std::array<unsigned, 3> splat;
    std::array<float, 3> weight;
    unsigned quad;

    Triangle(float localX, float localY)
    {
        const float gx = localX / kSpacing;
        const float gy = localY / kSpacing;
        const auto x = std::min(31u, static_cast<unsigned>(std::max(0.0f, gx)));
        const auto y = std::min(31u, static_cast<unsigned>(std::max(0.0f, gy)));
        const float u = gx - static_cast<float>(x);
        const float v = gy - static_cast<float>(y);
        quad = x / 16u + 2u * (y / 16u);
        const unsigned i = x + y * 33u;
        const unsigned j = x % 16u + (y % 16u) * 17u;
        vertex = { i, i + (u >= v ? 1u : 33u), i + 34u };
        splat = { j, j + (u >= v ? 1u : 17u), j + 18u };
        weight = { 1.0f - std::max(u, v), std::abs(u - v), std::min(u, v) };
    }

    float Height(const LandCellData& land) const noexcept
    {
        return land.heights[vertex[0]] * weight[0] + land.heights[vertex[1]] * weight[1] +
               land.heights[vertex[2]] * weight[2];
    }
};

Vec3 VertexNormal(const LandCellData& land, unsigned i)
{
    if (land.hasNormals)
    {
        const auto* n = land.normals.data() + i * 3u;
        return Normalize({ static_cast<float>(n[0]), static_cast<float>(n[1]), std::abs(static_cast<float>(n[2])) });
    }
    // TerrainBuilder's clamped finite differences when VNML is absent.
    const auto& h = land.heights;
    const auto l = i % 33u ? i - 1u : i;
    const auto r = i % 33u < 32u ? i + 1u : i;
    const auto b = i >= 33u ? i - 33u : i;
    const auto t = i < 32u * 33u ? i + 33u : i;
    return Normalize({ (h[l] - h[r]) / (kSpacing * static_cast<float>(r - l)),
                       (h[b] - h[t]) / (kSpacing * static_cast<float>((t - b) / 33u)), 1.0f });
}

bool WaterMatches(const GrassFormRecord& form, float dz)
{
    const float d = static_cast<float>(form.unitsFromWater);
    switch (static_cast<GrassWaterRelation>(form.unitsFromWaterType))
    {
        case GrassWaterRelation::AboveAtLeast: return dz >= d;
        case GrassWaterRelation::AboveAtMost: return dz >= 0 && dz <= d;
        case GrassWaterRelation::BelowAtLeast: return dz <= -d;
        case GrassWaterRelation::BelowAtMost: return dz <= 0 && dz >= -d;
        case GrassWaterRelation::EitherAtLeast: return std::abs(dz) >= d;
        case GrassWaterRelation::EitherAtMost: return std::abs(dz) <= d;
        case GrassWaterRelation::EitherAtMostAbove: return dz <= d;
        case GrassWaterRelation::EitherAtMostBelow: return dz >= -d;
    }
    return false;
}

using Material = GrassCacheWorldContext::Material;

struct Palette
{
    struct Layer
    {
        const Material* material;
        const LandQuadLayer* alpha;
    };
    std::vector<Layer> layers;

    const Material* Pick(const Triangle& tri, float roll) const
    {
        // Composite top to bottom at each vertex before interpolating, as in
        // TerrainBuilder. Unpainted bare ground consumes its share of the roll.
        auto remaining = tri.weight;
        const Material* picked = nullptr;
        float road = 0.0f;
        for (const auto& layer : layers)
        {
            float coverage = 0.0f;
            for (unsigned k = 0; k < 3; ++k)
            {
                const float alpha = layer.alpha ? layer.alpha->weights[tri.splat[k]] / 255.0f : 1.0f;
                const float w = remaining[k] * alpha;
                coverage += w;
                remaining[k] -= w;
            }
            if (layer.material && layer.material->excluded) road += coverage;
            if (roll >= 0.0f && roll < coverage) picked = layer.material;
            roll -= coverage;
        }
        return road > 0.25f || !picked || picked->excluded || picked->species.empty() ? nullptr : picked;
    }
};

void FinishGroup(CachedGrassShape& shape, CachedGrassGroup group, Vec2 origin)
{
    if (group.instances.empty()) return;
    double sum = 0;
    Aabb box;
    for (const auto& instance : group.instances)
    {
        sum += instance.position.z;
        box.Expand(instance.position);
    }
    const float z = static_cast<float>(sum / static_cast<double>(group.instances.size()));
    const float dz = std::max(z - box.min.z, box.max.z - z);
    if (dz > 1024.0f)
    {
        // A cliff can span multiple FP16 ranges in one quadrant.
        CachedGrassGroup upper;
        upper.quadOrFlags = group.quadOrFlags;
        const double mid = 0.5 * (static_cast<double>(box.min.z) + box.max.z);
        const auto split = std::partition(group.instances.begin(), group.instances.end(),
            [mid](const auto& inst) { return inst.position.z < mid; });
        upper.instances.assign(split, group.instances.end());
        group.instances.erase(split, group.instances.end());
        FinishGroup(shape, std::move(group), origin);
        FinishGroup(shape, std::move(upper), origin);
        return;
    }
    const float x = origin.x + ((group.quadOrFlags & 1u) ? 3072.0f : 1024.0f);
    const float y = origin.y + ((group.quadOrFlags & 2u) ? 3072.0f : 1024.0f);
    group.center = { x, y, z };
    group.halfExtent = { std::max(x - box.min.x, box.max.x - x), std::max(y - box.min.y, box.max.y - y), dz };
    shape.groups.push_back(std::move(group));
}
} // namespace

Vec2 GrassFootprint::Reach(float padding) const noexcept
{
    const auto x = halfSize.x + padding;
    const auto y = halfSize.y + padding;
    return { std::abs(axis.x) * x + std::abs(axis.y) * y, std::abs(axis.y) * x + std::abs(axis.x) * y };
}

bool GrassFootprint::Intersects(Vec3 root, const GrassGenOptions& opts) const noexcept
{
    if (root.z + opts.verticalClearance < minZ || root.z > maxZ + 4.0f) return false;
    const float dx = root.x - center.x;
    const float dy = root.y - center.y;
    const float pad = std::clamp(opts.exclusionPadding, 0.0f, kMaxPadding);
    return std::abs(dx * axis.x + dy * axis.y) <= halfSize.x + pad &&
           std::abs(dy * axis.x - dx * axis.y) <= halfSize.y + pad;
}

std::optional<float> GrassCacheWorldContext::HeightAt(float x, float y) const noexcept
{
    const auto cell = WorldToCell(x, y);
    const auto it = cells.find(cell);
    if (it == cells.end()) return std::nullopt;
    return Triangle(x - static_cast<float>(cell.x) * kCellSize,
                    y - static_cast<float>(cell.y) * kCellSize).Height(*it->second.land);
}

GrassCacheWorldContext GrassCacheGenerator::BuildContext(const WorldIndex& index,
    std::shared_ptr<const WorldspaceSection> world, Season season, const SeasonSwapCatalog* swaps,
    std::string_view landEditorId)
{
    GrassCacheWorldContext ctx;
    if (!world) return ctx;
    ctx.world = std::move(world);
    ctx.season = season;
    // Generated cells are in child coordinates. Never export them using the
    // parent's filename, even when the landscape was inherited.
    const auto validName = [](std::string_view name) {
        return !name.empty() && name != "." && name != ".." &&
               name.find_first_of("/\\:*?\"<>|") == std::string_view::npos && name.find('\0') == std::string_view::npos;
    };
    ctx.editorId = validName(ctx.world->editorId) ? ctx.world->editorId : "World" + std::to_string(ctx.world->worldspaceId);
    ctx.landEditorId = validName(landEditorId) ? std::string(landEditorId) : ctx.editorId;

    ContentHasher key;
    key.UpdateU32(1u); // Generator version
    key.UpdateU32(WorldIndex::kFormatVersion);
    key.Update(index.loadOrderFingerprint.bytes);
    key.UpdateU32(ctx.world->worldspaceId);
    key.Update(ctx.editorId);
    key.Update(ctx.landEditorId);
    key.UpdateU32(static_cast<std::uint32_t>(season));
    if (season == Season::Default || (swaps && !swaps->RuleCount())) swaps = nullptr;
    if (swaps) key.Update(swaps->ComputeFingerprint().bytes);
    ctx.signature = key.Finalize();

    std::unordered_map<FormId, std::size_t> speciesById;
    std::unordered_map<std::string, FormId> speciesNames;
    std::unordered_map<std::string, FormId> textureNames;
    for (const auto& form : index.grassForms)
    {
        if (form.modelPath.empty()) continue;
        speciesById.emplace(form.formId, ctx.species.size());
        if (!form.editorId.empty()) speciesNames.emplace(Lower(form.editorId), form.formId);
        ctx.species.push_back(form);
    }
    if (swaps)
    {
        for (const auto& [id, texture] : index.landTextures)
            if (!texture.editorId.empty()) textureNames.emplace(Lower(texture.editorId), id);
    }
    const auto resolve = [&](FormId id, const std::string& name, SeasonFormCategory category,
                             const std::unordered_map<std::string, FormId>& names) {
        if (!swaps) return id;
        const auto target = swaps->ResolveFormSwap(season, id, name, ctx.landEditorId, category);
        if (!target) return id;
        if (target->remove) return kInvalidFormId;
        if (target->targetFormId) return target->targetFormId;
        const auto it = names.find(Lower(target->targetEditorId));
        return it != names.end() ? it->second : id;
    };
    for (const auto& [id, original] : index.landTextures)
    {
        const auto target = resolve(id, original.editorId, SeasonFormCategory::LandTexture, textureNames);
        auto& material = ctx.materials[id];
        if (!target) continue;
        const auto replacement = index.landTextures.find(target);
        const auto& texture = replacement == index.landTextures.end() ? original : replacement->second;
        const auto tx = index.textureSets.find(texture.textureSetFormId);
        material.excluded = ExcludedSurface(Lower(texture.editorId)) ||
            (tx != index.textureSets.end() && ExcludedSurface(Lower(tx->second.diffusePath)));
        if (material.excluded) continue;
        for (FormId formId : texture.grassFormIds)
        {
            auto it = speciesById.find(formId);
            if (it == speciesById.end()) continue;
            const auto resolved = resolve(formId, ctx.species[it->second].editorId, SeasonFormCategory::Flora, speciesNames);
            if (!resolved) continue;
            if (const auto match = speciesById.find(resolved); match != speciesById.end()) it = match;
            const auto& form = ctx.species[it->second];
            if (!form.density) continue;
            material.species.push_back(it->second);
            material.totalDensity += form.density;
        }
    }
    ctx.cells.reserve(ctx.world->landCells.size());
    for (const auto& land : ctx.world->landCells)
    {
        if (!land.hasHeights) continue;
        auto& cell = ctx.cells[land.cell];
        cell.land = &land;
        // Missing XCLW is NaN. Test the magnitude bits so /fp:fast cannot
        // optimize out this sentinel check in the shipping DLL.
        const auto waterBits = std::bit_cast<std::uint32_t>(land.waterHeight) & 0x7fffffffu;
        cell.water = waterBits <= std::bit_cast<std::uint32_t>(500000.0f) ?
            land.waterHeight : ctx.world->defaultWaterHeight;
    }
    IndexFootprints(ctx, index, swaps);
    return ctx;
}

std::optional<CachedCellGrass> GrassCacheGenerator::GenerateCell(
    const GrassCacheWorldContext& ctx, CellCoord cell, const GrassGenOptions& opts)
{
    const auto found = ctx.cells.find(cell);
    if (found == ctx.cells.end()) return std::nullopt;
    const auto& bucket = found->second;
    const auto& land = *bucket.land;
    const Vec2 origin{ static_cast<float>(cell.x) * kCellSize, static_cast<float>(cell.y) * kCellSize };
    const auto lookup = [&](FormId id) -> const Material* {
        const auto it = ctx.materials.find(id ? id : kSkyrimDefaultLandTextureFormId);
        return it != ctx.materials.end() ? &it->second : nullptr;
    };
    std::array<Palette, 4> palettes;
    for (const auto& alpha : land.alphaLayers)
        if (alpha.quadrant < 4u)
            palettes[alpha.quadrant].layers.push_back({ lookup(alpha.landTextureFormId), &alpha });
    for (unsigned q = 0; q < 4; ++q)
    {
        auto& layers = palettes[q].layers;
        std::stable_sort(layers.begin(), layers.end(), [](const auto& a, const auto& b) {
            return a.alpha->layerIndex < b.alpha->layerIndex;
        });
        std::reverse(layers.begin(), layers.end());
        layers.push_back({ lookup(land.baseTextures[q]), nullptr });
    }

    std::array<Vec3, kLandVertCount> normals;
    for (unsigned i = 0; i < kLandVertCount; ++i) normals[i] = VertexNormal(land, i);
    std::unordered_map<std::size_t, std::size_t> shapeIndices;
    CachedCellGrass result;
    // One deterministic random stream per cell. Use the top 24 bits directly so
    // the float distribution is identical across C++ standard libraries.
    std::mt19937 random(static_cast<std::uint32_t>(CellCoordHash{}(cell)) ^ ctx.world->worldspaceId);
    const auto unit = [&]() { return static_cast<float>(random() >> 8u) * (1.0f / 16777216.0f); };
    constexpr unsigned side = 64u;
    constexpr float step = kCellSize / side;
    for (unsigned i = 0; i < side * side; ++i)
    {
        float x = (static_cast<float>(i % side) + 0.1f + 0.8f * unit()) * step;
        float y = (static_cast<float>(i / side) + 0.1f + 0.8f * unit()) * step;
        Triangle tri(x, y);
        const float paint = unit();
        const auto* material = palettes[tri.quad].Pick(tri, paint);
        if (!material || unit() >= std::min(1.0f, material->totalDensity * opts.density / 100.0f)) continue;
        float pick = unit() * material->totalDensity;
        auto species = material->species.back();
        for (const auto idx : material->species)
        {
            pick -= ctx.species[idx].density;
            if (pick < 0.0f)
            {
                species = idx;
                break;
            }
        }

        const auto& form = ctx.species[species];
        const float jitter = std::clamp(form.posRange, 0.0f, 1.0f) * step;
        if (jitter > 0.0f)
        {
            x += (unit() - 0.5f) * jitter;
            y += (unit() - 0.5f) * jitter;
            if (x < 0 || y < 0 || x >= kCellSize || y >= kCellSize) continue;
            tri = Triangle(x, y);
            if (palettes[tri.quad].Pick(tri, paint) != material) continue;
        }
        const Vec3 root{ origin.x + x, origin.y + y, tri.Height(land) };
        if (!std::isfinite(root.z) || !WaterMatches(form, root.z - bucket.water)) continue;
        Vec3 normal{};
        float tint = 1.0f;
        for (unsigned k = 0; k < 3; ++k)
        {
            normal = normal + normals[tri.vertex[k]] * tri.weight[k];
            if (land.hasColors)
            {
                const auto* rgb = land.colors.data() + tri.vertex[k] * 3u;
                const float lum = (0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2]) / 255.0f;
                tint += (lum - 1.0f) * tri.weight[k];
            }
        }
        normal = Normalize(normal);
        const float slope = std::acos(std::clamp(normal.z, 0.0f, 1.0f)) * (180.0f / std::numbers::pi_v<float>);
        if (slope < form.minSlope || slope > form.maxSlope) continue;
        if (std::any_of(bucket.footprints.begin(), bucket.footprints.end(),
                [&](auto id) { return ctx.footprints[id].Intersects(root, opts); })) continue;

        CachedGrassInstance inst;
        inst.position = root;
        inst.scale = 1.0f + (unit() * 2.0f - 1.0f) * std::clamp(form.heightRange, 0.0f, 0.95f);
        inst.brightness = std::clamp(tint * (1.0f - unit() * std::clamp(form.colorRange, 0.0f, 1.0f)), 0.0f, 1.0f);
        if (form.FitToSlope()) inst.normal = normal;
        const float yaw = unit() * 2.0f * std::numbers::pi_v<float>;
        const Vec3 tangent{ std::cos(yaw), std::sin(yaw), 0.0f };
        inst.basisY = Normalize(Cross(inst.normal, tangent), { 0.0f, 0.0f, 1.0f });
        inst.basisX = Cross(inst.basisY, inst.normal);
        inst.yawRad = std::atan2(inst.basisX.y, inst.basisX.x);

        const auto [it, inserted] = shapeIndices.emplace(species, result.shapes.size());
        if (inserted)
        {
            auto& shape = result.shapes.emplace_back();
            shape.grassFormId = form.formId;
            shape.nifPath = form.modelPath;
            shape.rawNifPath = form.modelPath.starts_with("meshes\\") ? form.modelPath.substr(7) : form.modelPath;
            shape.maxDistance = 64000.0f;
            // The live scale mask applies the scalar delta to Z only unless uniform.
            shape.flags = { static_cast<std::uint8_t>(form.VertexLighting()),
                            static_cast<std::uint8_t>(form.UniformScaling()), static_cast<std::uint8_t>(form.FitToSlope()) };
            shape.groups.resize(4);
            for (unsigned q = 0; q < 4; ++q) shape.groups[q].quadOrFlags = q;
        }
        result.shapes[it->second].groups[tri.quad].instances.push_back(inst);
    }
    for (auto& shape : result.shapes)
    {
        auto groups = std::move(shape.groups);
        shape.groups.clear();
        for (auto& group : groups) FinishGroup(shape, std::move(group), origin);
    }
    return result;
}

std::filesystem::path GrassCacheGenerator::CacheDirectory(const std::filesystem::path& ddcRoot,
    const GrassCacheWorldContext& ctx, const GrassGenOptions& opts)
{
    ContentHasher key;
    key.Update(ctx.signature.bytes);
    key.UpdateU32(std::bit_cast<std::uint32_t>(opts.density));
    key.UpdateU32(std::bit_cast<std::uint32_t>(opts.exclusionPadding));
    key.UpdateU32(std::bit_cast<std::uint32_t>(opts.verticalClearance));
    return ddcRoot / "grass" / ctx.editorId / key.Finalize().ToHex();
}

bool GrassCacheGenerator::SaveAtomic(const std::filesystem::path& path, const CachedCellGrass& data, bool overwrite)
{
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
    static std::atomic<std::uint64_t> sequence{ 0u };
    auto temp = path;
    temp += "." + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) +
            "." + std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".tmp";
    const auto bytes = GrassCacheReader::SerializeCgidBytes(data);
    if (bytes.empty()) return false;
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out) return false;
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (out && overwrite)
    {
        std::filesystem::rename(temp, path, ec);
        if (!ec) return true;
    }
    // A hard link publishes a completed export atomically and fails if a user
    // file appeared between the existence check and publication.
    if (out && !overwrite)
    {
        std::filesystem::create_hard_link(temp, path, ec);
        if (ec)
        {
            // FAT/exFAT lack hard links. Serialize the fallback check and rename
            // across exporters, and preserve existing files and dangling links.
            static std::mutex exportMutex;
            std::scoped_lock lock(exportMutex);
            std::error_code existsEc;
            if (!std::filesystem::exists(path, existsEc) && !existsEc &&
                std::filesystem::symlink_status(path, existsEc).type() == std::filesystem::file_type::not_found)
            {
                std::filesystem::rename(temp, path, ec);
                if (!ec) return true;
            }
        }
    }
    const bool published = out && !overwrite && !ec;
    std::filesystem::remove(temp, ec);
    return published;
}

void GrassCacheGenerator::GenerateWorldspace(const GrassCacheWorldContext& ctx, const GrassGenOptions& opts,
    const std::filesystem::path& directory, const std::filesystem::path& exportDirectory,
    GrassCacheProgress& progress, std::stop_token stop)
{
    if (stop.stop_requested() || ctx.cells.empty()) return;
    std::vector<CellCoord> cells;
    cells.reserve(ctx.cells.size());
    for (const auto& entry : ctx.cells) cells.push_back(entry.first);

    const auto workerCount = std::min<std::size_t>(cells.size(),
        std::clamp(std::thread::hardware_concurrency() / 2u, 1u, 8u));
    std::atomic<std::size_t> next{ 0 };
    std::vector<std::jthread> workers;
    workers.reserve(workerCount);
    for (std::size_t i = 0; i < workerCount && !stop.stop_requested(); ++i)
    {
        workers.emplace_back([&](std::stop_token localStop) {
            const auto cancelled = [&] { return stop.stop_requested() || localStop.stop_requested(); };
            while (!cancelled())
            {
                const auto index = next.fetch_add(1, std::memory_order_relaxed);
                if (index >= cells.size()) return;
                const auto coord = cells[index];
                bool ok = true;
                try
                {
                    const auto file = GrassCacheReader::BuildCgidFilename(ctx.editorId, coord.x, coord.y, ctx.season);
                    const auto path = directory / file;
                    auto data = GrassCacheReader::LoadCellFromFile(path);
                    if (cancelled()) return;
                    if (!data)
                    {
                        data = GenerateCell(ctx, coord, opts);
                        if (cancelled()) return;
                        ok = data && SaveAtomic(path, *data);
                    }
                    if (data && !exportDirectory.empty())
                    {
                        if (cancelled()) return;
                        std::error_code ec;
                        const auto target = exportDirectory / file;
                        if (!std::filesystem::exists(target, ec) && (ec || !SaveAtomic(target, *data, false))) ok = false;
                    }
                }
                catch (const std::exception&)
                {
                    // A failed cell must not terminate the process or stop other workers.
                    ok = false;
                }
                if (!ok) ++progress.failed;
                ++progress.done;
            }
        });
    }
    // A jthread destructor requests stop first. Join explicitly for normal completion.
    for (auto& worker : workers) worker.join();
}
} // namespace streamlod
