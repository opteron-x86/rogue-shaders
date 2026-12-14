#include "WorldSceneProxy.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <string_view>
#include <unordered_map>

#include "GpuCullPipeline.h"
#include "GpuStaticObjectManager.h"
#include "GpuTerrainManager.h"

namespace streamlod::adapter
{
	namespace
	{
		constexpr float kTileSize = 8192.0f;  // 2x2 Skyrim exterior cells per spatial tile
		constexpr float kInvTileSize = 1.0f / kTileSize;
		constexpr float kTreeClusterCellSize = 1024.0f;  // 4x4 canopy clusters per cell
		constexpr float kInvTreeClusterCellSize = 1.0f / kTreeClusterCellSize;
		constexpr float kMinStaticProxyRadius = 160.0f;
		constexpr float kRebuildMoveThresholdSq = 2048.0f * 2048.0f;  // Half-cell hysteresis
		constexpr std::uint32_t kMinSurfelRefreshIntervalFrames = 45u;

		// Sign-bias both signed coordinates via XOR 0x80000000 so unsigned uint64 comparison preserves
		// exact signed (ty, tx) lexicographical ordering across zero (e.g. central Skyrim around x = 0).
		[[nodiscard]] std::uint64_t PackTileKey(std::int32_t tx, std::int32_t ty) noexcept
		{
			const std::uint64_t ux = static_cast<std::uint32_t>(tx) ^ 0x80000000u;
			const std::uint64_t uy = static_cast<std::uint32_t>(ty) ^ 0x80000000u;
			return (uy << 32u) | ux;
		}

		[[nodiscard]] bool ContainsAsciiCaseInsensitive(std::string_view haystack, std::string_view needle) noexcept
		{
			if (needle.empty() || haystack.size() < needle.size()) {
				return false;
			}
			for (std::size_t i = 0u; i + needle.size() <= haystack.size(); ++i) {
				bool match = true;
				for (std::size_t j = 0u; j < needle.size(); ++j) {
					unsigned char a = static_cast<unsigned char>(haystack[i + j]);
					unsigned char b = static_cast<unsigned char>(needle[j]);
					if (a >= 'A' && a <= 'Z') {
						a = static_cast<unsigned char>(a - 'A' + 'a');
					}
					if (b >= 'A' && b <= 'Z') {
						b = static_cast<unsigned char>(b - 'A' + 'a');
					}
					if (a != b) {
						match = false;
						break;
					}
				}
				if (match) {
					return true;
				}
			}
			return false;
		}

		[[nodiscard]] float SrgbToLinearApprox(float c) noexcept
		{
			const float clamped = std::clamp(c, 0.0f, 1.0f);
			return clamped * clamped;
		}

		// Rotates a local vector by Skyrim REFR Euler XYZ angles (1:1 mirror of `GpuStaticObjectManager::EulerXyzToQuat`).
		[[nodiscard]] Vec3 RotateEulerXYZ(const Vec3& v, const Vec3& rotRad) noexcept
		{
			const float sx = std::sin(rotRad.x);
			const float cx = std::cos(rotRad.x);
			const float sy = std::sin(rotRad.y);
			const float cy = std::cos(rotRad.y);
			const float sz = std::sin(rotRad.z);
			const float cz = std::cos(rotRad.z);

			const float r00 = cy * cz;
			const float r01 = cy * sz;
			const float r02 = -sy;
			const float r10 = sx * sy * cz - cx * sz;
			const float r11 = sx * sy * sz + cx * cz;
			const float r12 = sx * cy;
			const float r20 = cx * sy * cz + sx * sz;
			const float r21 = cx * sy * sz - sx * cz;
			const float r22 = cx * cy;

			return {
				r00 * v.x + r01 * v.y + r02 * v.z,
				r10 * v.x + r11 * v.y + r12 * v.z,
				r20 * v.x + r21 * v.y + r22 * v.z
			};
		}

		[[nodiscard]] float4x4 BuildSkyrimWorldTransform(
			const float pos[3],
			const float rotRad[3],
			float scale) noexcept
		{
			const float sx = std::sin(rotRad[0]);
			const float cx = std::cos(rotRad[0]);
			const float sy = std::sin(rotRad[1]);
			const float cy = std::cos(rotRad[1]);
			const float sz = std::sin(rotRad[2]);
			const float cz = std::cos(rotRad[2]);
			const float s = std::max(scale, 0.01f);

			const float r00 = (cy * cz) * s;
			const float r01 = (cy * sz) * s;
			const float r02 = (-sy) * s;
			const float r10 = (sx * sy * cz - cx * sz) * s;
			const float r11 = (sx * sy * sz + cx * cz) * s;
			const float r12 = (sx * cy) * s;
			const float r20 = (cx * sy * cz + sx * sz) * s;
			const float r21 = (cx * sy * sz - sx * cz) * s;
			const float r22 = (cx * cy) * s;

			// Row-vector SimpleMath::Matrix (`v * M` applies column-vector `R * v + pos`).
			float4x4 m{};
			m._11 = r00;
			m._12 = r10;
			m._13 = r20;
			m._14 = 0.0f;
			m._21 = r01;
			m._22 = r11;
			m._23 = r21;
			m._24 = 0.0f;
			m._31 = r02;
			m._32 = r12;
			m._33 = r22;
			m._34 = 0.0f;
			m._41 = pos[0];
			m._42 = pos[1];
			m._43 = pos[2];
			m._44 = 1.0f;
			return m;
		}

		void EstimateStaticAlbedoEmissive(
			std::string_view modelPath,
			bool isDirectionalSnow,
			float (&outAlbedo)[3],
			float& outEmissive) noexcept
		{
			outEmissive = 0.0f;
			if (isDirectionalSnow || ContainsAsciiCaseInsensitive(modelPath, "snow") ||
				ContainsAsciiCaseInsensitive(modelPath, "glacier") || ContainsAsciiCaseInsensitive(modelPath, "ice")) {
				outAlbedo[0] = 0.54f;
				outAlbedo[1] = 0.58f;
				outAlbedo[2] = 0.64f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "mountain") || ContainsAsciiCaseInsensitive(modelPath, "cliff") ||
				ContainsAsciiCaseInsensitive(modelPath, "rock") || ContainsAsciiCaseInsensitive(modelPath, "boulder")) {
				outAlbedo[0] = 0.18f;
				outAlbedo[1] = 0.19f;
				outAlbedo[2] = 0.20f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "dwemer") || ContainsAsciiCaseInsensitive(modelPath, "dwe")) {
				outAlbedo[0] = 0.30f;
				outAlbedo[1] = 0.24f;
				outAlbedo[2] = 0.14f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "farmhouse") || ContainsAsciiCaseInsensitive(modelPath, "shack") ||
				ContainsAsciiCaseInsensitive(modelPath, "wood") || ContainsAsciiCaseInsensitive(modelPath, "dock") ||
				ContainsAsciiCaseInsensitive(modelPath, "mill")) {
				outAlbedo[0] = 0.21f;
				outAlbedo[1] = 0.16f;
				outAlbedo[2] = 0.11f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "fort") || ContainsAsciiCaseInsensitive(modelPath, "castle") ||
				ContainsAsciiCaseInsensitive(modelPath, "imperial") || ContainsAsciiCaseInsensitive(modelPath, "nordic") ||
				ContainsAsciiCaseInsensitive(modelPath, "whiterun") || ContainsAsciiCaseInsensitive(modelPath, "solitude") ||
				ContainsAsciiCaseInsensitive(modelPath, "windhelm") || ContainsAsciiCaseInsensitive(modelPath, "markarth") ||
				ContainsAsciiCaseInsensitive(modelPath, "tower") || ContainsAsciiCaseInsensitive(modelPath, "wall")) {
				outAlbedo[0] = 0.25f;
				outAlbedo[1] = 0.24f;
				outAlbedo[2] = 0.22f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "brazier") || ContainsAsciiCaseInsensitive(modelPath, "campfire") ||
				ContainsAsciiCaseInsensitive(modelPath, "lantern") || ContainsAsciiCaseInsensitive(modelPath, "torch")) {
				outAlbedo[0] = 0.95f;
				outAlbedo[1] = 0.45f;
				outAlbedo[2] = 0.14f;
				outEmissive = 2.0f;
				return;
			}
			outAlbedo[0] = 0.22f;
			outAlbedo[1] = 0.21f;
			outAlbedo[2] = 0.20f;
		}

		void EstimateTreeCanopyAlbedo(std::string_view modelPath, float (&outAlbedo)[3]) noexcept
		{
			if (ContainsAsciiCaseInsensitive(modelPath, "snow")) {
				outAlbedo[0] = 0.40f;
				outAlbedo[1] = 0.44f;
				outAlbedo[2] = 0.46f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "aspen") || ContainsAsciiCaseInsensitive(modelPath, "autumn")) {
				outAlbedo[0] = 0.34f;
				outAlbedo[1] = 0.24f;
				outAlbedo[2] = 0.06f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "reach") || ContainsAsciiCaseInsensitive(modelPath, "dead") ||
				ContainsAsciiCaseInsensitive(modelPath, "burned") || ContainsAsciiCaseInsensitive(modelPath, "ash")) {
				outAlbedo[0] = 0.14f;
				outAlbedo[1] = 0.11f;
				outAlbedo[2] = 0.08f;
				return;
			}
			if (ContainsAsciiCaseInsensitive(modelPath, "pine") || ContainsAsciiCaseInsensitive(modelPath, "spruce") ||
				ContainsAsciiCaseInsensitive(modelPath, "fir")) {
				outAlbedo[0] = 0.07f;
				outAlbedo[1] = 0.13f;
				outAlbedo[2] = 0.06f;
				return;
			}
			// Default temperate foliage linear albedo
			outAlbedo[0] = 0.10f;
			outAlbedo[1] = 0.16f;
			outAlbedo[2] = 0.07f;
		}
	}  // namespace

	void WorldSceneProxy::SetupResources(std::uint32_t maxPrimitives)
	{
		proxyCapacity_ = std::clamp(maxPrimitives, kMinPrimitives, kMaxPrimitives);
		auto* device = globals::d3d::device;
		if (!device) {
			initialized_ = false;
			return;
		}
		initialized_ = EnsureProxyBuffer(device, proxyCapacity_);
	}

	void WorldSceneProxy::Release()
	{
		proxyBoundsBuf_.reset();
		indexedItems_.clear();
		spatialTiles_.clear();
		primitivesCPU_.clear();
		meshRefsCPU_.clear();
		totalIndexedStatics_ = 0u;
		totalIndexedTreeClusters_ = 0u;
		activeStaticPrimitives_ = 0u;
		activeTreeCanopyPrimitives_ = 0u;
		worldspaceId_ = kInvalidFormId;
		proxyDirty_ = true;
		hasLastBuildCam_ = false;
		lastQueryRadius_ = 0.0f;
		lastBuildFrame_ = 0u;
		lastTerrainAtlasGen_ = 0u;
		lastMacroAlbedoReady_ = false;
		lastStaticGeoRev_ = 0u;
		lastProxySurfelRev_ = 0u;
		snapshot_ = {};
		initialized_ = false;
	}

	void WorldSceneProxy::ResetWorldspace()
	{
		indexedItems_.clear();
		spatialTiles_.clear();
		primitivesCPU_.clear();
		meshRefsCPU_.clear();
		totalIndexedStatics_ = 0u;
		totalIndexedTreeClusters_ = 0u;
		activeStaticPrimitives_ = 0u;
		activeTreeCanopyPrimitives_ = 0u;
		worldspaceId_ = kInvalidFormId;
		proxyDirty_ = true;
		hasLastBuildCam_ = false;
		lastTerrainAtlasGen_ = 0u;
		lastMacroAlbedoReady_ = false;
		lastStaticGeoRev_ = 0u;
		lastProxySurfelRev_ = 0u;
		snapshot_ = {};
	}

	bool WorldSceneProxy::EnsureProxyBuffer(ID3D11Device* device, std::uint32_t capacity)
	{
		if (!device || capacity == 0u) {
			return false;
		}
		if (proxyBoundsBuf_ && proxyCapacity_ == capacity) {
			return true;
		}

		proxyBoundsBuf_.reset();
		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = capacity * static_cast<UINT>(sizeof(WorldProxyPrimitive));
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		bd.StructureByteStride = sizeof(WorldProxyPrimitive);

		try {
			proxyBoundsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::WorldSceneProxyBounds");
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = DXGI_FORMAT_UNKNOWN;
			sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			sd.Buffer.FirstElement = 0u;
			sd.Buffer.NumElements = capacity;
			proxyBoundsBuf_->CreateSRV(sd);
			proxyCapacity_ = capacity;
			return proxyBoundsBuf_->srv != nullptr;
		} catch (...) {
			logger::error("[StreamLOD] Failed to allocate WorldSceneProxyBounds StructuredBuffer ({} primitives)", capacity);
			proxyBoundsBuf_.reset();
			return false;
		}
	}

	WorldSceneProxy::SpatialIndex WorldSceneProxy::BuildIndex(
		const WorldIndex& worldIndex,
		const WorldspaceSection& ws,
		std::span<const GpuInstanceData> treeInstances)
	{
		struct TaggedItem
		{
			std::uint64_t tileKey = 0u;
			IndexedProxyItem item{};
		};

		std::vector<TaggedItem> tagged;
		tagged.reserve(std::min<std::size_t>(ws.staticPlacements.size() / 2u + treeInstances.size() / 4u, 65536u));

		// A model's path, bounds and surface properties are invariant for
		// this activation. Its world radius and transform vary per placement.
		struct ModelInfo
		{
			Vec3 center{};
			float radius = -1.0f;
			bool landmark = false;
			bool materialReady = false;
			float albedo[3]{ 0.22f, 0.21f, 0.20f };
			float emissive = 0.0f;
			bool canopyReady = false;
			float canopy[3]{ 0.10f, 0.16f, 0.07f };
		};
		std::vector<ModelInfo> models(worldIndex.models.size());

		// 1. Index coarse static architecture, cliffs, mountains, and landmarks.
		std::uint32_t staticCount = 0u;
		for (const WorldPlacement& pl : ws.staticPlacements) {
			if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::Deleted)) != 0u) {
				continue;
			}
			if ((pl.flags & static_cast<std::uint16_t>(PlacementFlags::InitiallyDisabled)) != 0u &&
				pl.enableParentFormId == kInvalidFormId) {
				continue;
			}
			if (IsParkedOutOfWorldPlacement(ws, pl.position)) {
				continue;
			}
			if (pl.modelIndex >= worldIndex.models.size()) {
				continue;
			}

			const IndexedBaseModel& bm = worldIndex.models[pl.modelIndex];
			if (!bm.localBounds.IsValid() || bm.modelPath.empty()) {
				continue;
			}

			auto& model = models[pl.modelIndex];
			if (model.radius < 0.0f) {
				model.center = bm.localBounds.Center();
				model.radius = Length(bm.localBounds.Extents());
				if (const auto* extra = worldIndex.FindStaticExtra(pl.modelIndex))
					model.landmark = IsLandmarkStaticModel(bm.modelPath, *extra, 0.0f, false);
			}

			const float scale = std::max(pl.scale, 0.05f);
			const float worldRadius = model.radius * scale;
			const bool isLandmark = model.landmark || IsLandmarkRadius(worldRadius);
			if (worldRadius < kMinStaticProxyRadius && !isLandmark)
				continue;

			const Vec3 rotOffset = RotateEulerXYZ(model.center * scale, pl.rotation);
			const Vec3 worldCenter = pl.position + rotOffset;

			IndexedProxyItem item{};
			item.centerX = worldCenter.x;
			item.centerY = worldCenter.y;
			item.centerZ = worldCenter.z;
			// Tighten proxy sphere slightly vs. full corner-diagonal AABB so empty corners don't over-occlude GI.
			item.radius = std::clamp(worldRadius * 0.78f, 96.0f, 32768.0f);
			if (!model.materialReady) {
				const auto* extra = worldIndex.FindStaticExtra(pl.modelIndex);
				EstimateStaticAlbedoEmissive(bm.modelPath, extra && extra->isDirectionalSnow, model.albedo, model.emissive);
				model.materialReady = true;
			}
			item.albedoR = model.albedo[0];
			item.albedoG = model.albedo[1];
			item.albedoB = model.albedo[2];
			item.emissive = model.emissive;
			item.modelIndex = pl.modelIndex;
			item.kind = 0u;
			item.isLandmark = isLandmark ? 1u : 0u;

			const std::int32_t tx = static_cast<std::int32_t>(std::floor(worldCenter.x * kInvTileSize));
			const std::int32_t ty = static_cast<std::int32_t>(std::floor(worldCenter.y * kInvTileSize));
			tagged.push_back({ PackTileKey(tx, ty), item });
			++staticCount;
		}

		// 2. Aggregate tree instances into cohesive 1024u macro canopy clusters for smooth far-field GI bounce & occlusion.
		struct TreeClusterAccum
		{
			double sumX = 0.0;
			double sumY = 0.0;
			double sumZ = 0.0;
			double sumW = 0.0;
			double sumR = 0.0;
			double sumG = 0.0;
			double sumB = 0.0;
			Aabb bounds{};
			std::uint32_t dominantModel = 0xFFFFFFFFu;
			float dominantWeight = -1.0f;
			std::uint32_t count = 0u;
		};

		std::unordered_map<std::uint64_t, TreeClusterAccum> clusters;
		clusters.reserve(std::min<std::size_t>(treeInstances.size() / 2u + 64u, 32768u));

		for (const GpuInstanceData& inst : treeInstances) {
			if ((inst.flags & static_cast<std::uint32_t>(InstanceFlags::Active)) == 0u) {
				continue;
			}
			const float scale = std::max(inst.scale, 0.1f);
			const float treeRad = std::clamp(inst.boundRadius * scale, 96.0f, 2048.0f);
			// Shift center upward into the tree's foliage canopy crown (~0.62 * radius above trunk base).
			const Vec3 crownPos{ inst.posX, inst.posY, inst.posZ + treeRad * 0.62f };

			const std::int32_t cx = static_cast<std::int32_t>(std::floor(crownPos.x * kInvTreeClusterCellSize));
			const std::int32_t cy = static_cast<std::int32_t>(std::floor(crownPos.y * kInvTreeClusterCellSize));
			const std::uint64_t key = PackTileKey(cx, cy);

			constexpr float fallback[3]{ 0.10f, 0.16f, 0.07f };
			const float* albedo = fallback;
			if (inst.modelIndex < models.size()) {
				auto& model = models[inst.modelIndex];
				if (!model.canopyReady) {
					EstimateTreeCanopyAlbedo(worldIndex.models[inst.modelIndex].modelPath, model.canopy);
					model.canopyReady = true;
				}
				albedo = model.canopy;
			}
			const float w = treeRad * treeRad;

			TreeClusterAccum& acc = clusters[key];
			acc.sumX += static_cast<double>(crownPos.x) * w;
			acc.sumY += static_cast<double>(crownPos.y) * w;
			acc.sumZ += static_cast<double>(crownPos.z) * w;
			acc.sumW += w;
			acc.sumR += static_cast<double>(albedo[0]) * w;
			acc.sumG += static_cast<double>(albedo[1]) * w;
			acc.sumB += static_cast<double>(albedo[2]) * w;
			acc.bounds.Expand({ crownPos.x - treeRad * 0.65f, crownPos.y - treeRad * 0.65f, crownPos.z - treeRad * 0.55f });
			acc.bounds.Expand({ crownPos.x + treeRad * 0.65f, crownPos.y + treeRad * 0.65f, crownPos.z + treeRad * 0.55f });
			if (w > acc.dominantWeight) {
				acc.dominantWeight = w;
				acc.dominantModel = inst.modelIndex;
			}
			++acc.count;
		}

		std::uint32_t treeClusterCount = 0u;
		for (const auto& [clusterKey, acc] : clusters) {
			if (acc.count == 0u || acc.sumW <= 1e-3 || !acc.bounds.IsValid()) {
				continue;
			}
			const float invW = static_cast<float>(1.0 / acc.sumW);
			const Vec3 c{
				static_cast<float>(acc.sumX * invW),
				static_cast<float>(acc.sumY * invW),
				static_cast<float>(acc.sumZ * invW)
			};
			const Vec3 ext = acc.bounds.Extents();
			const float r = std::clamp(Length(ext) * 0.72f, 110.0f, 1280.0f);

			IndexedProxyItem item{};
			item.centerX = c.x;
			item.centerY = c.y;
			item.centerZ = c.z;
			item.radius = r;
			item.albedoR = static_cast<float>(acc.sumR * invW);
			item.albedoG = static_cast<float>(acc.sumG * invW);
			item.albedoB = static_cast<float>(acc.sumB * invW);
			item.emissive = 0.0f;
			item.modelIndex = acc.dominantModel;
			item.kind = 1u;
			item.isLandmark = 0u;

			const std::int32_t tx = static_cast<std::int32_t>(std::floor(c.x * kInvTileSize));
			const std::int32_t ty = static_cast<std::int32_t>(std::floor(c.y * kInvTileSize));
			tagged.push_back({ PackTileKey(tx, ty), item });
			++treeClusterCount;
		}

		// 3. Flatten into sorted contiguous SpatialTileSpan table for cache-friendly local queries.
		std::sort(tagged.begin(), tagged.end(), [](const TaggedItem& a, const TaggedItem& b) {
			return a.tileKey < b.tileKey;
		});

		SpatialIndex index;
		index.items.reserve(tagged.size());
		index.tiles.reserve(tagged.size() / 8u + 32u);

		std::size_t idx = 0u;
		while (idx < tagged.size()) {
			const std::uint64_t key = tagged[idx].tileKey;
			const std::uint32_t first = static_cast<std::uint32_t>(index.items.size());
			while (idx < tagged.size() && tagged[idx].tileKey == key) {
				index.items.push_back(tagged[idx].item);
				++idx;
			}
			const std::uint32_t count = static_cast<std::uint32_t>(index.items.size()) - first;
			index.tiles.push_back({ key, first, count });
		}

		index.staticCount = staticCount;
		index.treeClusterCount = treeClusterCount;
		return index;
	}

	void WorldSceneProxy::BeginWorldspace(WorldspaceId worldspaceId, SpatialIndex index)
	{
		ResetWorldspace();
		worldspaceId_ = worldspaceId;
		indexedItems_ = std::move(index.items);
		spatialTiles_ = std::move(index.tiles);
		totalIndexedStatics_ = index.staticCount;
		totalIndexedTreeClusters_ = index.treeClusterCount;
		proxyDirty_ = true;
		hasLastBuildCam_ = false;
		snapshot_.worldspaceId = worldspaceId_;
	}

	void WorldSceneProxy::RebuildProxyPrimitives(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const Vec3& cameraPos,
		float queryRadius,
		std::span<const Vec4> modelMeanAlbedos)
	{
		if (!device || !ctx) {
			return;
		}
		if (!EnsureProxyBuffer(device, proxyCapacity_)) {
			return;
		}

		primitivesCPU_.clear();
		activeStaticPrimitives_ = 0u;
		activeTreeCanopyPrimitives_ = 0u;

		if (!spatialTiles_.empty()) {
			const float radius = std::clamp(queryRadius, 16384.0f, 196608.0f);
			const float radiusSq = radius * radius;
			const std::int32_t minTx = static_cast<std::int32_t>(std::floor((cameraPos.x - radius) * kInvTileSize));
			const std::int32_t maxTx = static_cast<std::int32_t>(std::floor((cameraPos.x + radius) * kInvTileSize));
			const std::int32_t minTy = static_cast<std::int32_t>(std::floor((cameraPos.y - radius) * kInvTileSize));
			const std::int32_t maxTy = static_cast<std::int32_t>(std::floor((cameraPos.y + radius) * kInvTileSize));

			struct ScoredCandidate
			{
				std::uint32_t itemIndex = 0u;
				float score = 0.0f;
			};
			std::vector<ScoredCandidate> candidates;
			candidates.reserve(std::min<std::size_t>(indexedItems_.size(), proxyCapacity_ * 4u));

			for (std::int32_t ty = minTy; ty <= maxTy; ++ty) {
				const std::uint64_t rowKeyMin = PackTileKey(minTx, ty);
				const std::uint64_t rowKeyMax = PackTileKey(maxTx, ty);
				auto it = std::lower_bound(
					spatialTiles_.begin(),
					spatialTiles_.end(),
					rowKeyMin,
					[](const SpatialTileSpan& s, std::uint64_t key) { return s.tileKey < key; });

				for (; it != spatialTiles_.end() && it->tileKey <= rowKeyMax; ++it) {
					const std::uint32_t endIdx = it->firstItem + it->itemCount;
					for (std::uint32_t i = it->firstItem; i < endIdx; ++i) {
						const IndexedProxyItem& item = indexedItems_[i];
						const float dx = item.centerX - cameraPos.x;
						const float dy = item.centerY - cameraPos.y;
						const float dz = item.centerZ - cameraPos.z;
						const float distSq = dx * dx + dy * dy + dz * dz;
						const float maxAllow = radius + item.radius;
						if (distSq > maxAllow * maxAllow && item.isLandmark == 0u) {
							continue;
						}
						if (distSq > radiusSq * 4.0f) {
							continue;
						}
						const float dist = std::sqrt(distSq);
						// Prioritize by solid angle (projected angular size from camera) with a mild landmark boost.
						float score = item.radius / std::max(dist, 256.0f);
						if (item.isLandmark != 0u) {
							score *= 1.85f;
						}
						if (item.emissive > 0.01f) {
							score *= 1.5f;
						}
						candidates.push_back({ i, score });
					}
				}
			}

			if (candidates.size() > proxyCapacity_) {
				std::nth_element(
					candidates.begin(),
					candidates.begin() + proxyCapacity_,
					candidates.end(),
					[](const ScoredCandidate& a, const ScoredCandidate& b) { return a.score > b.score; });
				candidates.resize(proxyCapacity_);
			}

			primitivesCPU_.reserve(candidates.size());
			for (const ScoredCandidate& c : candidates) {
				const IndexedProxyItem& item = indexedItems_[c.itemIndex];
				WorldProxyPrimitive p{};
				p.centerRadius = float4(item.centerX, item.centerY, item.centerZ, item.radius);

				float r = item.albedoR;
				float g = item.albedoG;
				float b = item.albedoB;
				if (item.kind == 1u && item.modelIndex < modelMeanAlbedos.size() &&
					modelMeanAlbedos[item.modelIndex].w > 0.5f) {
					r = modelMeanAlbedos[item.modelIndex].x;
					g = modelMeanAlbedos[item.modelIndex].y;
					b = modelMeanAlbedos[item.modelIndex].z;
				}
				p.albedoEmissive = float4(r, g, b, item.emissive);
				primitivesCPU_.push_back(p);

				if (item.kind == 0u) {
					++activeStaticPrimitives_;
				} else {
					++activeTreeCanopyPrimitives_;
				}
			}
		}

		if (!primitivesCPU_.empty() && proxyBoundsBuf_ && proxyBoundsBuf_->resource) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(ctx->Map(proxyBoundsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
				std::memcpy(mapped.pData, primitivesCPU_.data(), primitivesCPU_.size() * sizeof(WorldProxyPrimitive));
				ctx->Unmap(proxyBoundsBuf_->resource.get(), 0u);
			} else {
				// Never publish new CPU indices against the previous GPU contents.
				snapshot_.proxyBoundsSRV = nullptr;
				snapshot_.proxyPrimitiveCount = 0u;
				proxyDirty_ = true;
				return;
			}
		}

		snapshot_.proxyBoundsSRV = proxyBoundsBuf_ ? proxyBoundsBuf_->srv.get() : nullptr;
		snapshot_.proxyPrimitiveCount = static_cast<std::uint32_t>(primitivesCPU_.size());
		snapshot_.proxyRevision = ++proxySerial_;
		lastBuildCamPos_ = cameraPos;
		lastQueryRadius_ = queryRadius;
		hasLastBuildCam_ = true;
		proxyDirty_ = false;
	}

	void WorldSceneProxy::RefreshMeshRefs(const GpuStaticObjectManager& staticManager)
	{
		meshRefsCPU_.clear();
		const auto& submeshes = staticManager.GetResidentSubmeshes();
		if (submeshes.empty()) {
			snapshot_.meshRefs = {};
			++snapshot_.meshRevision;
			return;
		}

		meshRefsCPU_.reserve(submeshes.size());
		ID3D11Buffer* instBuf = staticManager.GetInstancesBuffer();

		for (const ResidentStaticSubmesh& sub : submeshes) {
			ID3D11Buffer* vb = staticManager.GetMegaVertSlabBuffer(sub.vertSlabIdx);
			if (!vb || sub.vertexCount == 0u) {
				continue;
			}

			// Prefer Mid LOD1 when available for compact Phase 3 DXR BLAS footprint; otherwise Near LOD0.
			std::uint32_t selectedTier = 0u;
			if (sub.indexCount[1] > 0u && sub.idxSlabIdx[1] != 0xFFFFFFFFu) {
				selectedTier = 1u;
			} else if (sub.indexCount[0] == 0u || sub.idxSlabIdx[0] == 0xFFFFFFFFu) {
				if (sub.indexCount[2] > 0u && sub.idxSlabIdx[2] != 0xFFFFFFFFu) {
					selectedTier = 2u;
				} else {
					continue;
				}
			}

			ID3D11Buffer* ib = staticManager.GetMegaIdxSlabBuffer(sub.idxSlabIdx[selectedTier]);
			if (!ib || sub.indexCount[selectedTier] == 0u) {
				continue;
			}

			GpuStaticObjectManager::VariantProxyInfo varInfo{};
			const bool hasVarInfo = staticManager.QueryVariantProxyInfo(sub.variantId, varInfo);

			WorldProxyMeshRef ref{};
			ref.vertexBuffer = vb;
			ref.indexBuffer = ib;
			ref.vertexStride = static_cast<std::uint32_t>(sizeof(PackedStaticVertex));
			ref.baseVertex = sub.baseVertex;
			ref.vertexCount = sub.vertexCount;
			ref.startIndex = sub.startIndex[selectedTier];
			ref.indexCount = sub.indexCount[selectedTier];
			ref.lodTier = selectedTier;
			ref.variantId = sub.variantId;
			ref.materialFlags = sub.materialFlags;
			ref.boundCenterRadius = float4(0.0f, 0.0f, 0.0f, sub.boundRadius);

			float estAlbedo[3]{ 0.25f, 0.25f, 0.25f };
			float estEmissive = 0.0f;
			if (hasVarInfo) {
				EstimateStaticAlbedoEmissive(varInfo.modelPath, varInfo.isDirectionalSnow, estAlbedo, estEmissive);
			}
			const float linR = estAlbedo[0] * SrgbToLinearApprox(sub.colorScale[0]);
			const float linG = estAlbedo[1] * SrgbToLinearApprox(sub.colorScale[1]);
			const float linB = estAlbedo[2] * SrgbToLinearApprox(sub.colorScale[2]);
			const float emLuma = (0.2126f * sub.emissiveColor[0] + 0.7152f * sub.emissiveColor[1] + 0.0722f * sub.emissiveColor[2]) *
			                     std::max(sub.emissiveMultiple, 0.0f);
			ref.albedoEmissive = float4(linR, linG, linB, std::max(estEmissive, emLuma));

			ref.instanceBuffer = instBuf;
			ref.instanceOffset = sub.instanceOffset;
			ref.instanceCapacity = sub.instanceCapacity;

			if (hasVarInfo && varInfo.hasFirstInst) {
				ref.representativeTransform = BuildSkyrimWorldTransform(
					varInfo.firstInstPos,
					varInfo.firstInstRot,
					varInfo.firstInstScale);
			}
			if (hasVarInfo && varInfo.worldBoxValid) {
				ref.worldBoundsMin = float4(varInfo.worldBox.min.x, varInfo.worldBox.min.y, varInfo.worldBox.min.z, 0.0f);
				ref.worldBoundsMax = float4(varInfo.worldBox.max.x, varInfo.worldBox.max.y, varInfo.worldBox.max.z, 0.0f);
			}

			meshRefsCPU_.push_back(ref);
		}

		snapshot_.meshRefs = meshRefsCPU_;
		++snapshot_.meshRevision;
	}

	void WorldSceneProxy::Update(
		ID3D11Device* device,
		ID3D11DeviceContext* ctx,
		const Vec3& cameraPos,
		float queryRadius,
		std::uint32_t frameCount,
		bool enabled,
		const GpuTerrainManager& terrainManager,
		const GpuStaticObjectManager& staticManager,
		const GpuCullPipeline& treeCullPipeline,
		std::span<const Vec4> modelMeanAlbedos,
		std::uint64_t surfelAlbedoRevision)
	{
		// A loading frame can have no usable camera. Avoid converting it into integer tile bounds.
		constexpr float worldLimit = 2147483648.f;
		if (!enabled || !initialized_ || worldspaceId_ == kInvalidFormId || !std::isfinite(queryRadius) ||
			!(std::abs(cameraPos.x) < worldLimit && std::abs(cameraPos.y) < worldLimit && std::abs(cameraPos.z) < worldLimit)) {
			snapshot_.valid = false;
			return;
		}

		// 1. O(1) terrain heightfield + macro RVT albedo metadata refresh.
		const bool terrainReady = terrainManager.IsAtlasReady();
		const std::uint64_t terrainGen = terrainManager.GetAtlasUploadGeneration();
		const bool macroReady = terrainManager.IsMacroAtlasReadyForSampling();

		if (terrainReady) {
			const WorldTerrainAtlas& meta = terrainManager.GetAtlasMeta();
			const float extX = meta.WorldExtentX();
			const float extY = meta.WorldExtentY();
			snapshot_.terrainHeightSRV = terrainManager.GetHeightmapSRV();
			snapshot_.terrainAlbedoSRV = terrainManager.GetProxyAlbedoSRV();
			snapshot_.terrainNormalSRV = terrainManager.GetWorldNormalSRV();
			snapshot_.terrainOriginAndScale = float4(
				meta.WorldOriginX(),
				meta.WorldOriginY(),
				(extX > 1.0f) ? (1.0f / extX) : 0.0f,
				(extY > 1.0f) ? (1.0f / extY) : 0.0f);
			snapshot_.terrainHeightMinMax = float2(meta.minHeight, meta.maxHeight);

			if (terrainGen != lastTerrainAtlasGen_ || macroReady != lastMacroAlbedoReady_) {
				lastTerrainAtlasGen_ = terrainGen;
				lastMacroAlbedoReady_ = macroReady;
				++snapshot_.terrainRevision;
			}
		} else {
			snapshot_.terrainHeightSRV = nullptr;
			snapshot_.terrainAlbedoSRV = nullptr;
			snapshot_.terrainNormalSRV = nullptr;
			snapshot_.terrainOriginAndScale = float4(0.0f, 0.0f, 0.0f, 0.0f);
			snapshot_.terrainHeightMinMax = float2(0.0f, 0.0f);
		}

		// 2. O(1) resident GPU instance stream pointers.
		snapshot_.staticInstancesSRV = staticManager.GetInstancesSRV();
		snapshot_.staticInstanceCount = staticManager.GetInstanceCount();
		snapshot_.treeInstancesSRV = treeCullPipeline.GetInstancesSRV();
		snapshot_.treeInstanceCount = treeCullPipeline.GetInstanceCount();

		// Streaming changes residency on most frames during a load. Invalidate
		// immediately, then let the first DXR consumer collect current buffers.
		if (staticManager.GetGeometryRevision() != lastStaticGeoRev_) {
			snapshot_.meshRefs = {};
			meshRefsCPU_.clear();
		}

		// 4. Budgeted incremental update of `proxyBoundsSRV` (zero per-frame stall).
		bool needProxyRebuild = proxyDirty_ || !hasLastBuildCam_;
		if (!needProxyRebuild) {
			const Vec3 d = cameraPos - lastBuildCamPos_;
			if (LengthSq(d) >= kRebuildMoveThresholdSq) {
				needProxyRebuild = true;
			} else if (std::abs(queryRadius - lastQueryRadius_) >= 4096.0f) {
				needProxyRebuild = true;
			} else if (surfelAlbedoRevision != lastProxySurfelRev_ &&
					   (frameCount - lastBuildFrame_) >= kMinSurfelRefreshIntervalFrames) {
				needProxyRebuild = true;
			}
		}

		if (needProxyRebuild) {
			RebuildProxyPrimitives(device, ctx, cameraPos, queryRadius, modelMeanAlbedos);
			lastBuildFrame_ = frameCount;
			lastProxySurfelRev_ = surfelAlbedoRevision;
		}

		snapshot_.worldspaceId = worldspaceId_;
		snapshot_.valid =
			(snapshot_.terrainHeightSRV != nullptr) ||
			(snapshot_.proxyBoundsSRV != nullptr && snapshot_.proxyPrimitiveCount > 0u);
	}

	WorldSceneProxySnapshot WorldSceneProxy::GetRayTracingSnapshot(const GpuStaticObjectManager& staticManager)
	{
		const auto revision = staticManager.GetGeometryRevision();
		if (snapshot_.valid && revision != lastStaticGeoRev_) {
			RefreshMeshRefs(staticManager);
			lastStaticGeoRev_ = revision;
		}
		return GetSnapshot();
	}

	WorldSceneProxySnapshot WorldSceneProxy::GetSnapshot() const noexcept
	{
		auto result = snapshot_;
		if (result.valid && result.proxyPrimitiveCount == primitivesCPU_.size()) {
			result.proxyPrimitives = primitivesCPU_;
			result.proxyCameraXY = float2(lastBuildCamPos_.x, lastBuildCamPos_.y);
		}
		return result;
	}

	WorldSceneProxyStats WorldSceneProxy::GetStats() const noexcept
	{
		WorldSceneProxyStats s{};
		s.valid = snapshot_.valid;
		s.terrainReady = snapshot_.terrainHeightSRV != nullptr;
		s.macroAlbedoReady = lastMacroAlbedoReady_;
		s.proxyPrimitiveCount = snapshot_.proxyPrimitiveCount;
		s.proxyCapacity = proxyCapacity_;
		s.staticPrimitiveCount = activeStaticPrimitives_;
		s.treeCanopyPrimitiveCount = activeTreeCanopyPrimitives_;
		s.meshRefCount = static_cast<std::uint32_t>(meshRefsCPU_.size());
		s.totalIndexedStatics = totalIndexedStatics_;
		s.totalIndexedTreeClusters = totalIndexedTreeClusters_;
		s.terrainRevision = snapshot_.terrainRevision;
		s.proxyRevision = snapshot_.proxyRevision;
		s.meshRevision = snapshot_.meshRevision;
		s.gpuBytes = proxyBoundsBuf_ ? static_cast<std::uint64_t>(proxyCapacity_) * sizeof(WorldProxyPrimitive) : 0ull;
		return s;
	}

}  // namespace streamlod::adapter
