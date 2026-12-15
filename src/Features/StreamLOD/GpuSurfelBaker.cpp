#include "GpuSurfelBaker.h"

#include <DirectXTex.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numeric>
#include <string_view>
#include <unordered_map>

#include "streamlod/FoliageAlpha.h"
#include "streamlod/MeshSimplifier.h"
#include "streamlod/OctahedralMath.h"
#include "streamlod/PathUtf8.h"

namespace streamlod::adapter
{
	namespace
	{
		constexpr std::uint32_t kSurfelDdcFormatVersion = 1u;
		constexpr std::uint32_t kMetaFlagReady = 1u << 0;
		constexpr std::uint32_t kMetaFlagTruePbr = 1u << 1;
		constexpr std::uint32_t kMetaFlagHasWoodTrunk = 1u << 2;
		constexpr std::uint32_t kMaxFoliageSamples = 3584u;
		constexpr std::uint32_t kMaxWoodSamples = 768u;
		constexpr std::uint32_t kMaxDdsDecodeDim = 128u;
		constexpr std::size_t kMaxUploadQueueDepth = 16u;
		constexpr float kPi = 3.14159265358979323846f;
		constexpr float kTwoPi = 6.28318530717958647692f;

		struct DrawInstancedIndirectArgs
		{
			std::uint32_t vertexCountPerInstance = 0u;
			std::uint32_t instanceCount = 0u;
			std::uint32_t startVertexLocation = 0u;
			std::uint32_t startInstanceLocation = 0u;
		};
		static_assert(sizeof(DrawInstancedIndirectArgs) == 16u);

		[[nodiscard]] std::uint8_t ClampU8(float v) noexcept
		{
			return static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
		}

		[[nodiscard]] std::uint32_t PackRgba8(float r, float g, float b, float a) noexcept
		{
			const std::uint32_t rb = ClampU8(std::clamp(r, 0.0f, 1.0f) * 255.0f);
			const std::uint32_t gb = ClampU8(std::clamp(g, 0.0f, 1.0f) * 255.0f);
			const std::uint32_t bb = ClampU8(std::clamp(b, 0.0f, 1.0f) * 255.0f);
			const std::uint32_t ab = ClampU8(std::clamp(a, 0.0f, 1.0f) * 255.0f);
			return rb | (gb << 8u) | (bb << 16u) | (ab << 24u);
		}

		[[nodiscard]] std::uint32_t PackMaterialBytes(
			float roughness,
			float translucency,
			float canopyAo,
			std::uint32_t flags) noexcept
		{
			const std::uint32_t r = ClampU8(std::clamp(roughness, 0.0f, 1.0f) * 255.0f);
			const std::uint32_t t = ClampU8(std::clamp(translucency, 0.0f, 1.0f) * 255.0f);
			const std::uint32_t ao = ClampU8(std::clamp(canopyAo, 0.0f, 1.0f) * 255.0f);
			const std::uint32_t fl = flags & 0xFFu;
			return r | (t << 8u) | (ao << 16u) | (fl << 24u);
		}

		// Exact octahedral snorm16x2 encoding matching `GaussianSurfel.hlsl::DecodeOctNormal`.
		[[nodiscard]] std::uint32_t PackOctNormalSnorm16(const Vec3& rawN) noexcept
		{
			const Vec3 n = Normalize(rawN, { 0.0f, 0.0f, 1.0f });
			const float l1 = std::abs(n.x) + std::abs(n.y) + std::abs(n.z);
			float ox = (l1 > 1e-6f) ? (n.x / l1) : 0.0f;
			float oy = (l1 > 1e-6f) ? (n.y / l1) : 0.0f;
			if (n.z < 0.0f) {
				const float tx = (1.0f - std::abs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
				const float ty = (1.0f - std::abs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
				ox = tx;
				oy = ty;
			}
			const std::int16_t ix = static_cast<std::int16_t>(std::clamp(std::lround(ox * 32767.0f), -32767L, 32767L));
			const std::int16_t iy = static_cast<std::int16_t>(std::clamp(std::lround(oy * 32767.0f), -32767L, 32767L));
			return static_cast<std::uint32_t>(static_cast<std::uint16_t>(ix)) |
			       (static_cast<std::uint32_t>(static_cast<std::uint16_t>(iy)) << 16u);
		}

		// Exact Duff et al. (2017) branchless ONB matching `GaussianSurfel.hlsl::BuildDuffONB`.
		void BuildDuffONB(const Vec3& n, Vec3& outB0, Vec3& outB1) noexcept
		{
			const float s = (n.z >= 0.0f) ? 1.0f : -1.0f;
			const float a = -1.0f / (s + n.z);
			const float b = n.x * n.y * a;
			outB0 = { 1.0f + s * n.x * n.x * a, s * b, -s * n.x };
			outB1 = { b, s + n.y * n.y * a, -n.y };
		}

		[[nodiscard]] std::uint32_t PackTangentAngleAndAspect(
			const Vec3& n,
			const Vec3& tangentU,
			float radiusU,
			float radiusV) noexcept
		{
			Vec3 b0{};
			Vec3 b1{};
			BuildDuffONB(n, b0, b1);

			const float c = Dot(tangentU, b0);
			const float s = Dot(tangentU, b1);
			float phi = std::atan2(s, c);
			if (phi < 0.0f) {
				phi += kTwoPi;
			}
			const float angleNorm = std::clamp(phi / kTwoPi, 0.0f, 1.0f);
			const float aspect = (radiusU > 1e-4f) ? std::clamp(radiusV / radiusU, 0.05f, 1.0f) : 1.0f;

			const std::uint32_t angleU16 = static_cast<std::uint32_t>(std::clamp(std::lround(angleNorm * 65535.0f), 0L, 65535L));
			const std::uint32_t aspectU16 = static_cast<std::uint32_t>(std::clamp(std::lround(aspect * 65535.0f), 1L, 65535L));
			return angleU16 | (aspectU16 << 16u);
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

		[[nodiscard]] bool IsFoliageSubmesh(const NifSubmesh& sm) noexcept
		{
			if (sm.material.alphaTestEnabled || sm.material.alphaBlendEnabled ||
				sm.material.pbr.isFoliage || sm.material.isTreeAnim) {
				return true;
			}
			const std::string_view diff = sm.material.textureSlots[0];
			const std::string_view name = sm.name;
			if (ContainsAsciiCaseInsensitive(diff, "bark") || ContainsAsciiCaseInsensitive(diff, "trunk") ||
				ContainsAsciiCaseInsensitive(diff, "stump") || ContainsAsciiCaseInsensitive(name, "trunk") ||
				ContainsAsciiCaseInsensitive(name, "bark")) {
				return false;
			}
			return ContainsAsciiCaseInsensitive(diff, "leaf") ||
			       ContainsAsciiCaseInsensitive(diff, "leaves") ||
			       ContainsAsciiCaseInsensitive(diff, "needle") ||
			       ContainsAsciiCaseInsensitive(diff, "foliage") ||
			       ContainsAsciiCaseInsensitive(diff, "branch") ||
			       ContainsAsciiCaseInsensitive(diff, "frond") ||
			       ContainsAsciiCaseInsensitive(diff, "canopy") ||
			       ContainsAsciiCaseInsensitive(diff, "blossom") ||
			       ContainsAsciiCaseInsensitive(name, "leaf") ||
			       ContainsAsciiCaseInsensitive(name, "leaves") ||
			       ContainsAsciiCaseInsensitive(name, "canopy") ||
			       ContainsAsciiCaseInsensitive(name, "branch");
		}

		[[nodiscard]] BoundingSphere ComputeTightModelSphere(const NifModel& model) noexcept
		{
			if (!model.bounds.IsValid()) {
				return {};
			}
			const Vec3 center = model.bounds.Center();
			float maxDistSq = 0.0f;
			for (const NifSubmesh& sm : model.submeshes) {
				for (const NifVertex& v : sm.vertices) {
					const Vec3 d = v.position - center;
					maxDistSq = std::max(maxDistSq, d.x * d.x + d.y * d.y + d.z * d.z);
				}
			}
			const float radius = maxDistSq > 1e-4f ? (std::sqrt(maxDistSq) * 1.02f) : ComputeFramingSphere(model.bounds).radius;
			return { center, std::max(radius, 1.0f) };
		}

		[[nodiscard]] std::optional<Rgba8Image> DecodeDdsToSmallRgba8(std::span<const std::uint8_t> ddsBytes)
		{
			if (ddsBytes.empty()) {
				return std::nullopt;
			}

			DirectX::TexMetadata meta{};
			DirectX::ScratchImage src;
			if (FAILED(DirectX::LoadFromDDSMemory(ddsBytes.data(), ddsBytes.size(), DirectX::DDS_FLAGS_NONE, &meta, src))) {
				return std::nullopt;
			}
			if (src.GetImageCount() == 0u) {
				return std::nullopt;
			}

			// Select a mip <= 128px to keep CPU decoding under 0.5 ms even for 4K modded tree textures.
			std::size_t mipIdx = 0u;
			while (mipIdx + 1u < meta.mipLevels) {
				const DirectX::Image* cur = src.GetImage(mipIdx, 0u, 0u);
				if (!cur || (cur->width <= kMaxDdsDecodeDim && cur->height <= kMaxDdsDecodeDim)) {
					break;
				}
				++mipIdx;
			}

			const DirectX::Image* mip = src.GetImage(mipIdx, 0u, 0u);
			if (!mip || !mip->pixels || mip->width == 0u || mip->height == 0u) {
				return std::nullopt;
			}

			DirectX::ScratchImage converted;
			const DirectX::Image* rgbaImg = mip;
			if (DirectX::IsCompressed(mip->format)) {
				if (FAILED(DirectX::Decompress(*mip, DXGI_FORMAT_R8G8B8A8_UNORM, converted))) {
					return std::nullopt;
				}
				rgbaImg = converted.GetImage(0u, 0u, 0u);
			} else if (mip->format != DXGI_FORMAT_R8G8B8A8_UNORM && mip->format != DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
				if (FAILED(DirectX::Convert(
						*mip,
						DXGI_FORMAT_R8G8B8A8_UNORM,
						DirectX::TEX_FILTER_DEFAULT,
						DirectX::TEX_THRESHOLD_DEFAULT,
						converted))) {
					return std::nullopt;
				}
				rgbaImg = converted.GetImage(0u, 0u, 0u);
			}

			if (!rgbaImg || !rgbaImg->pixels || rgbaImg->width == 0u || rgbaImg->height == 0u) {
				return std::nullopt;
			}

			// If single-mip texture was larger than kMaxDdsDecodeDim, resize down for fast sampling.
			DirectX::ScratchImage resized;
			if (rgbaImg->width > kMaxDdsDecodeDim || rgbaImg->height > kMaxDdsDecodeDim) {
				const float scale = static_cast<float>(kMaxDdsDecodeDim) /
				                    static_cast<float>(std::max(rgbaImg->width, rgbaImg->height));
				const std::size_t dstW = std::max<std::size_t>(1u, static_cast<std::size_t>(std::lround(static_cast<float>(rgbaImg->width) * scale)));
				const std::size_t dstH = std::max<std::size_t>(1u, static_cast<std::size_t>(std::lround(static_cast<float>(rgbaImg->height) * scale)));
				if (SUCCEEDED(DirectX::Resize(*rgbaImg, dstW, dstH, DirectX::TEX_FILTER_BOX, resized))) {
					if (const DirectX::Image* r = resized.GetImage(0u, 0u, 0u)) {
						rgbaImg = r;
					}
				}
			}

			Rgba8Image out{};
			out.width = static_cast<std::uint32_t>(rgbaImg->width);
			out.height = static_cast<std::uint32_t>(rgbaImg->height);
			out.pixels.resize(static_cast<std::size_t>(out.width) * out.height * 4u);
			const std::size_t dstRowBytes = static_cast<std::size_t>(out.width) * 4u;
			for (std::uint32_t y = 0u; y < out.height; ++y) {
				std::memcpy(
					out.pixels.data() + static_cast<std::size_t>(y) * dstRowBytes,
					rgbaImg->pixels + static_cast<std::size_t>(y) * rgbaImg->rowPitch,
					dstRowBytes);
			}
			return out;
		}

		[[nodiscard]] std::array<float, 4> SampleRgba8Wrap(const Rgba8Image& img, float u, float v) noexcept
		{
			if (!img.IsValid()) {
				return { 1.0f, 1.0f, 1.0f, 1.0f };
			}
			const float wu = u - std::floor(u);
			const float wv = v - std::floor(v);
			const float fx = wu * static_cast<float>(img.width) - 0.5f;
			const float fy = wv * static_cast<float>(img.height) - 0.5f;
			const std::int32_t x0 = static_cast<std::int32_t>(std::floor(fx));
			const std::int32_t y0 = static_cast<std::int32_t>(std::floor(fy));
			const float tx = fx - static_cast<float>(x0);
			const float ty = fy - static_cast<float>(y0);

			const auto wrapCoord = [](std::int32_t c, std::uint32_t dim) noexcept -> std::uint32_t {
				const std::int32_t d = static_cast<std::int32_t>(dim);
				std::int32_t m = c % d;
				if (m < 0) {
					m += d;
				}
				return static_cast<std::uint32_t>(m);
			};

			const std::uint32_t ix0 = wrapCoord(x0, img.width);
			const std::uint32_t ix1 = wrapCoord(x0 + 1, img.width);
			const std::uint32_t iy0 = wrapCoord(y0, img.height);
			const std::uint32_t iy1 = wrapCoord(y0 + 1, img.height);

			const auto fetch = [&](std::uint32_t px, std::uint32_t py) noexcept -> const std::uint8_t* {
				return img.pixels.data() + (static_cast<std::size_t>(py) * img.width + px) * 4u;
			};
			const std::uint8_t* p00 = fetch(ix0, iy0);
			const std::uint8_t* p10 = fetch(ix1, iy0);
			const std::uint8_t* p01 = fetch(ix0, iy1);
			const std::uint8_t* p11 = fetch(ix1, iy1);

			const float w00 = (1.0f - tx) * (1.0f - ty);
			const float w10 = tx * (1.0f - ty);
			const float w01 = (1.0f - tx) * ty;
			const float w11 = tx * ty;
			constexpr float kInv255 = 1.0f / 255.0f;

			std::array<float, 4> res{};
			for (std::size_t c = 0u; c < 4u; ++c) {
				res[c] = (static_cast<float>(p00[c]) * w00 + static_cast<float>(p10[c]) * w10 +
							 static_cast<float>(p01[c]) * w01 + static_cast<float>(p11[c]) * w11) *
				         kInv255;
			}
			return res;
		}

		struct SurfaceSample
		{
			Vec3 pos{};
			Vec3 normal{};
			float albedo[3]{ 0.35f, 0.45f, 0.25f };
			float alpha = 1.0f;
			float roughness = 0.8f;
			float areaWeight = 1.0f;
			bool doubleSided = false;
			bool isTruePbr = false;
		};

		// Exact 3x3 symmetric Jacobi eigensolver returning sorted eigenvalues (desc) and unit eigenvectors.
		void SolveSymmetricEigen3x3(
			const float cov[6],  // xx, xy, xz, yy, yz, zz
			float outVals[3],
			Vec3 outVecs[3]) noexcept
		{
			float a[3][3]{
				{ cov[0], cov[1], cov[2] },
				{ cov[1], cov[3], cov[4] },
				{ cov[2], cov[4], cov[5] }
			};
			float v[3][3]{
				{ 1.0f, 0.0f, 0.0f },
				{ 0.0f, 1.0f, 0.0f },
				{ 0.0f, 0.0f, 1.0f }
			};

			for (int sweep = 0; sweep < 8; ++sweep) {
				for (int p = 0; p < 2; ++p) {
					for (int q = p + 1; q < 3; ++q) {
						const float apq = a[p][q];
						if (std::abs(apq) < 1e-10f) {
							continue;
						}
						const float app = a[p][p];
						const float aqq = a[q][q];
						const float tau = (aqq - app) / (2.0f * apq);
						const float t = (tau >= 0.0f) ? (1.0f / (tau + std::sqrt(1.0f + tau * tau))) : (-1.0f / (-tau + std::sqrt(1.0f + tau * tau)));
						const float c = 1.0f / std::sqrt(1.0f + t * t);
						const float s = t * c;

						a[p][p] = app - t * apq;
						a[q][q] = aqq + t * apq;
						a[p][q] = 0.0f;
						a[q][p] = 0.0f;

						for (int r = 0; r < 3; ++r) {
							if (r != p && r != q) {
								const float arp = a[r][p];
								const float arq = a[r][q];
								a[r][p] = c * arp - s * arq;
								a[p][r] = a[r][p];
								a[r][q] = s * arp + c * arq;
								a[q][r] = a[r][q];
							}
							const float vrp = v[r][p];
							const float vrq = v[r][q];
							v[r][p] = c * vrp - s * vrq;
							v[r][q] = s * vrp + c * vrq;
						}
					}
				}
			}

			int order[3]{ 0, 1, 2 };
			if (a[order[0]][order[0]] < a[order[1]][order[1]])
				std::swap(order[0], order[1]);
			if (a[order[1]][order[1]] < a[order[2]][order[2]])
				std::swap(order[1], order[2]);
			if (a[order[0]][order[0]] < a[order[1]][order[1]])
				std::swap(order[0], order[1]);

			for (int k = 0; k < 3; ++k) {
				const int col = order[k];
				outVals[k] = std::max(0.0f, a[col][col]);
				outVecs[k] = Normalize({ v[0][col], v[1][col], v[2][col] }, (k == 0) ? Vec3{ 1.0f, 0.0f, 0.0f } : ((k == 1) ? Vec3{ 0.0f, 1.0f, 0.0f } : Vec3{ 0.0f, 0.0f, 1.0f }));
			}
		}

		// C4324: the aligned GpuGaussianSurfel member pads the struct
#ifdef _MSC_VER
#	pragma warning(push)
#	pragma warning(disable: 4324)
#endif
		struct SurfelWithImportance
		{
			GpuGaussianSurfel surfel{};
			float importance = 0.0f;
		};
#ifdef _MSC_VER
#	pragma warning(pop)
#endif

		// Recursively partitions sample indices via longest-axis spatial splits into `targetClusters`
		// non-empty leaf spans, runs 3 fast local K-means passes inside sibling spatial buckets,
		// and fits an analytical 2D elliptical Gaussian surfel to each cluster via 3x3 covariance PCA.
		void DistillSamplesToSurfels(
			std::vector<SurfaceSample>& samples,
			std::uint32_t targetClusters,
			bool isFoliageCategory,
			const Aabb& modelBounds,
			const BoundingSphere& framingSphere,
			std::vector<GpuGaussianSurfel>& outSurfels)
		{
			if (samples.empty() || targetClusters == 0u) {
				return;
			}

			const std::uint32_t n = static_cast<std::uint32_t>(samples.size());
			const std::uint32_t kTarget = std::min(targetClusters, n);

			std::vector<std::uint32_t> order(n);
			std::iota(order.begin(), order.end(), 0u);

			struct LeafSpan
			{
				std::uint32_t begin = 0u;
				std::uint32_t end = 0u;
				Aabb box{};
				float priority = 0.0f;
			};

			const auto buildLeaf = [&](std::uint32_t begin, std::uint32_t end) -> LeafSpan {
				LeafSpan leaf{};
				leaf.begin = begin;
				leaf.end = end;
				float totalWeight = 0.0f;
				for (std::uint32_t i = begin; i < end; ++i) {
					const SurfaceSample& s = samples[order[i]];
					leaf.box.Expand(s.pos);
					totalWeight += s.areaWeight;
				}
				const Vec3 span = leaf.box.IsValid() ? (leaf.box.max - leaf.box.min) : Vec3{};
				const float maxDim = std::max({ span.x, span.y, span.z });
				// Split largest spatial/area-weighted leaf cells first for uniform surfel density.
				leaf.priority = (end - begin > 1u) ? (maxDim * std::sqrt(std::max(totalWeight, 1.0f))) : -1.0f;
				return leaf;
			};

			std::vector<LeafSpan> leaves;
			leaves.reserve(kTarget);
			leaves.push_back(buildLeaf(0u, n));

			while (leaves.size() < kTarget) {
				std::size_t bestIdx = leaves.size();
				float bestPri = 0.0f;
				for (std::size_t i = 0u; i < leaves.size(); ++i) {
					if (leaves[i].priority > bestPri && (leaves[i].end - leaves[i].begin) >= 2u) {
						bestPri = leaves[i].priority;
						bestIdx = i;
					}
				}
				if (bestIdx >= leaves.size()) {
					break;
				}

				LeafSpan cur = leaves[bestIdx];
				const Vec3 span = cur.box.max - cur.box.min;
				int axis = 0;
				if (span.y >= span.x && span.y >= span.z) {
					axis = 1;
				} else if (span.z >= span.x && span.z >= span.y) {
					axis = 2;
				}

				const std::uint32_t mid = cur.begin + (cur.end - cur.begin) / 2u;
				std::nth_element(
					order.begin() + cur.begin,
					order.begin() + mid,
					order.begin() + cur.end,
					[&](std::uint32_t a, std::uint32_t b) {
						const Vec3& pa = samples[a].pos;
						const Vec3& pb = samples[b].pos;
						return (axis == 0) ? (pa.x < pb.x) : ((axis == 1) ? (pa.y < pb.y) : (pa.z < pb.z));
					});

				leaves[bestIdx] = buildLeaf(cur.begin, mid);
				leaves.push_back(buildLeaf(mid, cur.end));
			}

			const std::uint32_t kActual = static_cast<std::uint32_t>(leaves.size());
			struct ClusterCenter
			{
				Vec3 pos{};
				Vec3 normal{ 0.0f, 0.0f, 1.0f };
				std::uint32_t bucket = 0u;
			};
			std::vector<ClusterCenter> centers(kActual);
			std::vector<std::uint32_t> assign(n, 0u);

			const Vec3 boundsMin = modelBounds.IsValid() ? modelBounds.min : Vec3{ -128.0f, -128.0f, 0.0f };
			const Vec3 boundsSize = modelBounds.IsValid() ? (modelBounds.max - modelBounds.min) : Vec3{ 256.0f, 256.0f, 512.0f };
			const Vec3 boundsCenter = modelBounds.IsValid() ? modelBounds.Center() : framingSphere.center;

			// Assign each cluster to one of 8 octants around boundsCenter so local K-means stays O(N * K/8).
			std::array<std::vector<std::uint32_t>, 8> octantClusters{};
			for (std::uint32_t c = 0u; c < kActual; ++c) {
				Vec3 sumP{};
				Vec3 sumN{};
				float sumW = 0.0f;
				for (std::uint32_t i = leaves[c].begin; i < leaves[c].end; ++i) {
					const std::uint32_t si = order[i];
					assign[si] = c;
					const SurfaceSample& s = samples[si];
					sumP = sumP + s.pos * s.areaWeight;
					sumN = sumN + s.normal * s.areaWeight;
					sumW += s.areaWeight;
				}
				const float invW = (sumW > 1e-6f) ? (1.0f / sumW) : 1.0f;
				centers[c].pos = sumP * invW;
				centers[c].normal = Normalize(sumN, { 0.0f, 0.0f, 1.0f });
				const std::uint32_t oct =
					((centers[c].pos.x >= boundsCenter.x) ? 1u : 0u) |
					((centers[c].pos.y >= boundsCenter.y) ? 2u : 0u) |
					((centers[c].pos.z >= boundsCenter.z) ? 4u : 0u);
				centers[c].bucket = oct;
				octantClusters[oct].push_back(c);
			}

			// 3 iterations of local position+normal K-means refinement within each sample's octant.
			const float normalMetricWeight = std::max(framingSphere.radius * 0.08f, 4.0f);
			const float normalMetricWeightSq = normalMetricWeight * normalMetricWeight;

			std::vector<Vec3> accP(kActual);
			std::vector<Vec3> accN(kActual);
			std::vector<float> accW(kActual);
			for (int iter = 0; iter < 3; ++iter) {
				for (std::uint32_t si = 0u; si < n; ++si) {
					const SurfaceSample& s = samples[si];
					const std::uint32_t oct =
						((s.pos.x >= boundsCenter.x) ? 1u : 0u) |
						((s.pos.y >= boundsCenter.y) ? 2u : 0u) |
						((s.pos.z >= boundsCenter.z) ? 4u : 0u);
					const auto& candList = octantClusters[oct];
					if (candList.empty()) {
						continue;
					}

					std::uint32_t bestC = assign[si];
					float bestCost = 1e30f;
					for (const std::uint32_t c : candList) {
						const Vec3 d = s.pos - centers[c].pos;
						const float posSq = LengthSq(d);
						const float nd = isFoliageCategory ? (1.0f - std::abs(Dot(s.normal, centers[c].normal))) : (1.0f - std::max(0.0f, Dot(s.normal, centers[c].normal)));
						const float cost = posSq + normalMetricWeightSq * nd;
						if (cost < bestCost) {
							bestCost = cost;
							bestC = c;
						}
					}
					assign[si] = bestC;
				}

				std::fill(accP.begin(), accP.end(), Vec3{});
				std::fill(accN.begin(), accN.end(), Vec3{});
				std::fill(accW.begin(), accW.end(), 0.0f);
				for (std::uint32_t si = 0u; si < n; ++si) {
					const std::uint32_t c = assign[si];
					const SurfaceSample& s = samples[si];
					accP[c] = accP[c] + s.pos * s.areaWeight;
					accN[c] = accN[c] + s.normal * s.areaWeight;
					accW[c] += s.areaWeight;
				}
				for (std::uint32_t c = 0u; c < kActual; ++c) {
					if (accW[c] > 1e-6f) {
						centers[c].pos = accP[c] * (1.0f / accW[c]);
						centers[c].normal = Normalize(accN[c], centers[c].normal);
					}
				}
			}

			// Gather final sample indices per cluster.
			std::vector<std::vector<std::uint32_t>> clusterMembers(kActual);
			for (std::uint32_t si = 0u; si < n; ++si) {
				clusterMembers[assign[si]].push_back(si);
			}

			const float minRadius = std::clamp(framingSphere.radius * (isFoliageCategory ? 0.032f : 0.022f), 6.0f, 36.0f);
			const float maxRadius = std::clamp(framingSphere.radius * (isFoliageCategory ? 0.34f : 0.28f), 48.0f, 260.0f);
			const float invSizeX = (boundsSize.x > 1.0f) ? (1.0f / boundsSize.x) : 0.0f;
			const float invSizeY = (boundsSize.y > 1.0f) ? (1.0f / boundsSize.y) : 0.0f;
			const float invSizeZ = (boundsSize.z > 1.0f) ? (1.0f / boundsSize.z) : 0.0f;

			std::vector<SurfelWithImportance> built;
			built.reserve(kActual);

			for (std::uint32_t c = 0u; c < kActual; ++c) {
				const auto& members = clusterMembers[c];
				if (members.empty()) {
					continue;
				}

				Vec3 meanPos{};
				Vec3 meanNormal{};
				float sumR = 0.0f;
				float sumG = 0.0f;
				float sumB = 0.0f;
				float sumAlpha = 0.0f;
				float sumRough = 0.0f;
				float totalWeight = 0.0f;
				float totalArea = 0.0f;
				bool anyDoubleSided = false;
				bool anyTruePbr = false;

				for (const std::uint32_t si : members) {
					const SurfaceSample& s = samples[si];
					const float w = std::max(s.areaWeight, 1e-4f);
					meanPos = meanPos + s.pos * w;
					meanNormal = meanNormal + s.normal * w;
					sumR += s.albedo[0] * w;
					sumG += s.albedo[1] * w;
					sumB += s.albedo[2] * w;
					sumAlpha += s.alpha * w;
					sumRough += s.roughness * w;
					totalWeight += w;
					totalArea += s.areaWeight;
					anyDoubleSided = anyDoubleSided || s.doubleSided;
					anyTruePbr = anyTruePbr || s.isTruePbr;
				}

				if (totalWeight <= 1e-6f) {
					continue;
				}
				const float invW = 1.0f / totalWeight;
				meanPos = meanPos * invW;

				// Build weighted 3x3 covariance matrix for analytical elliptical Gaussian fit.
				float cov[6]{ 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
				for (const std::uint32_t si : members) {
					const SurfaceSample& s = samples[si];
					const float w = std::max(s.areaWeight, 1e-4f) * invW;
					const Vec3 d = s.pos - meanPos;
					cov[0] += w * d.x * d.x;
					cov[1] += w * d.x * d.y;
					cov[2] += w * d.x * d.z;
					cov[3] += w * d.y * d.y;
					cov[4] += w * d.y * d.z;
					cov[5] += w * d.z * d.z;
				}

				float evals[3]{};
				Vec3 evecs[3]{};
				SolveSymmetricEigen3x3(cov, evals, evecs);

				const Vec3 outwardDir = Normalize(meanPos - boundsCenter, { 0.0f, 0.0f, 1.0f });
				Vec3 avgN = Normalize(meanNormal, outwardDir);
				Vec3 surfelN = evecs[2];
				if (Dot(surfelN, avgN) < 0.0f) {
					surfelN = -surfelN;
				}

				if (isFoliageCategory) {
					// Blend planar PCA normal with average triangle normal and outward canopy spherical normal
					// so crossed leaf cards light smoothly like continuous botanical foliage crowns.
					const float isotropy = (evals[0] > 1e-4f) ? std::clamp(evals[2] / evals[0], 0.0f, 1.0f) : 1.0f;
					const float pcaWeight = (1.0f - isotropy) * 0.45f;
					surfelN = Normalize(surfelN * pcaWeight + avgN * 0.35f + outwardDir * 0.45f, outwardDir);
				} else {
					// Woody trunks/branches keep sharp cylindrical surface normals.
					surfelN = Normalize(avgN * 0.75f + surfelN * 0.25f, outwardDir);
				}

				// Project principal variance axis e0 onto the surfel's tangent plane orthogonal to surfelN.
				Vec3 tangentU = evecs[0] - surfelN * Dot(evecs[0], surfelN);
				if (LengthSq(tangentU) < 1e-6f) {
					Vec3 b0{};
					Vec3 b1{};
					BuildDuffONB(surfelN, b0, b1);
					tangentU = b0;
				} else {
					tangentU = Normalize(tangentU);
				}
				Vec3 tangentV = Normalize(Cross(surfelN, tangentU));

				// Measure exact variance along tangentU and tangentV.
				float varU = 0.0f;
				float varV = 0.0f;
				for (const std::uint32_t si : members) {
					const SurfaceSample& s = samples[si];
					const float w = std::max(s.areaWeight, 1e-4f) * invW;
					const Vec3 d = s.pos - meanPos;
					const float pu = Dot(d, tangentU);
					const float pv = Dot(d, tangentV);
					varU += w * pu * pu;
					varV += w * pv * pv;
				}

				if (varV > varU) {
					std::swap(varU, varV);
					std::swap(tangentU, tangentV);
					if (Dot(Cross(tangentU, tangentV), surfelN) < 0.0f) {
						tangentV = -tangentV;
					}
				}

				const float meanAlpha = std::clamp(sumAlpha * invW, 0.25f, 1.0f);
				const float opacity = isFoliageCategory ? std::clamp(0.58f + 0.42f * meanAlpha, 0.58f, 0.98f) : std::clamp(0.90f + 0.10f * meanAlpha, 0.90f, 1.0f);

				// Match 2-sigma spatial footprint + area-conservation floor so canopies never look sparse.
				constexpr float kSigmaMultiplier = 2.05f;
				float radU = kSigmaMultiplier * std::sqrt(std::max(varU, 1.0f));
				float radV = kSigmaMultiplier * std::sqrt(std::max(varV, 1.0f));

				const float areaEquivRadius = std::sqrt(std::max(totalArea, 16.0f) / (kPi * std::max(opacity, 0.35f)));
				const float curGeoMean = std::sqrt(std::max(radU * radV, 1.0f));
				if (curGeoMean < areaEquivRadius * 0.85f) {
					const float boost = (areaEquivRadius * 0.85f) / curGeoMean;
					radU *= boost;
					radV *= boost;
				}

				radU = std::clamp(radU, minRadius, maxRadius);
				radV = std::clamp(radV, minRadius * 0.45f, radU);

				// Analytical radial + vertical canopy ambient occlusion (rich volumetric depth in diffuse skylight).
				const float nx = (meanPos.x - boundsCenter.x) * (2.0f * invSizeX);
				const float ny = (meanPos.y - boundsCenter.y) * (2.0f * invSizeY);
				const float radial01 = std::clamp(std::sqrt(nx * nx + ny * ny), 0.0f, 1.0f);
				const float height01 = std::clamp((meanPos.z - boundsMin.z) * invSizeZ, 0.0f, 1.0f);
				const float canopyAo = isFoliageCategory ? std::clamp(0.48f + 0.32f * radial01 + 0.22f * height01, 0.45f, 1.0f) : std::clamp(0.60f + 0.30f * height01, 0.55f, 1.0f);

				const float roughness = std::clamp(sumRough * invW, 0.15f, 0.98f);
				const float translucency = isFoliageCategory ? 0.55f : 0.0f;
				std::uint32_t matFlags = SurfelMaterialFlags::None;
				if (isFoliageCategory) {
					matFlags |= SurfelMaterialFlags::Foliage | SurfelMaterialFlags::DoubleSided;
				} else {
					matFlags |= SurfelMaterialFlags::WoodTrunk;
					if (anyDoubleSided) {
						matFlags |= SurfelMaterialFlags::DoubleSided;
					}
				}
				if (anyTruePbr) {
					matFlags |= SurfelMaterialFlags::TruePbr;
				}

				GpuGaussianSurfel gs{};
				gs.posX = meanPos.x;
				gs.posY = meanPos.y;
				gs.posZ = meanPos.z;
				gs.radiusU = radU;
				gs.packedNormalOct = PackOctNormalSnorm16(surfelN);
				gs.packedTangentAspect = PackTangentAngleAndAspect(surfelN, tangentU, radU, radV);
				gs.packedAlbedoOpacity = PackRgba8(sumR * invW, sumG * invW, sumB * invW, opacity);
				gs.packedMaterial = PackMaterialBytes(roughness, translucency, canopyAo, matFlags);

				// Importance score keeps largest outer-silhouette surfels first for VS distance LOD thinning.
				const float importance = (radU * radV) * opacity * (0.60f + 0.40f * std::max(radial01, height01));
				built.push_back({ gs, importance });
			}

			std::sort(built.begin(), built.end(), [](const SurfelWithImportance& a, const SurfelWithImportance& b) {
				return a.importance > b.importance;
			});

			for (const SurfelWithImportance& item : built) {
				outSurfels.push_back(item.surfel);
			}
		}

		void AppendSamplesFromMesh(
			std::span<const NifVertex> vertices,
			std::span<const std::uint32_t> indices,
			const NifMaterial& mat,
			const Rgba8Image* diffuseImg,
			const Rgba8Image* rmaosImg,
			bool isFoliage,
			std::uint32_t sampleBudget,
			std::vector<SurfaceSample>& outSamples)
		{
			const std::size_t triCount = indices.size() / 3u;
			if (triCount == 0u || vertices.empty() || sampleBudget == 0u) {
				return;
			}

			std::vector<float> triAreas;
			triAreas.reserve(triCount);
			double totalArea = 0.0;
			for (std::size_t t = 0u; t < triCount; ++t) {
				const std::uint32_t i0 = indices[t * 3u + 0u];
				const std::uint32_t i1 = indices[t * 3u + 1u];
				const std::uint32_t i2 = indices[t * 3u + 2u];
				if (i0 >= vertices.size() || i1 >= vertices.size() || i2 >= vertices.size()) {
					triAreas.push_back(0.0f);
					continue;
				}
				const Vec3 e1 = vertices[i1].position - vertices[i0].position;
				const Vec3 e2 = vertices[i2].position - vertices[i0].position;
				const float area = 0.5f * Length(Cross(e1, e2));
				const float validArea = (std::isfinite(area) && area > 1e-3f) ? area : 0.0f;
				triAreas.push_back(validArea);
				totalArea += static_cast<double>(validArea);
			}
			if (totalArea <= 1e-3) {
				return;
			}

			const float samplesPerUnitArea = static_cast<float>(sampleBudget) / static_cast<float>(totalArea);
			const float cutoff = mat.pbr.isTruePbr ? mat.pbr.alphaCutoff : mat.alphaTestThreshold;
			const float alphaReject = (mat.alphaTestEnabled || isFoliage) ? std::clamp(cutoff * 0.45f, 0.08f, 0.45f) : 0.0f;

			// Deterministic low-discrepancy R2 sequence for stratified barycentric triangle sampling.
			std::uint32_t seq = 1u;
			const auto nextBary = [&]() noexcept -> std::array<float, 3> {
				constexpr float g1 = 0.7548776662466927f;
				constexpr float g2 = 0.5698402909980532f;
				float u = std::fmod(static_cast<float>(seq) * g1 + 0.5f, 1.0f);
				float v = std::fmod(static_cast<float>(seq) * g2 + 0.5f, 1.0f);
				++seq;
				if (u + v > 1.0f) {
					u = 1.0f - u;
					v = 1.0f - v;
				}
				return { 1.0f - u - v, u, v };
			};

			float carry = 0.5f;
			for (std::size_t t = 0u; t < triCount; ++t) {
				const float area = triAreas[t];
				if (area <= 0.0f) {
					continue;
				}
				carry += area * samplesPerUnitArea;
				const std::uint32_t kSamples = std::min<std::uint32_t>(static_cast<std::uint32_t>(carry), 12u);
				if (kSamples == 0u) {
					continue;
				}
				carry -= static_cast<float>(kSamples);

				const NifVertex& v0 = vertices[indices[t * 3u + 0u]];
				const NifVertex& v1 = vertices[indices[t * 3u + 1u]];
				const NifVertex& v2 = vertices[indices[t * 3u + 2u]];
				const Vec3 faceN = Normalize(Cross(v1.position - v0.position, v2.position - v0.position), { 0.0f, 0.0f, 1.0f });
				const float perSampleArea = area / static_cast<float>(kSamples);

				for (std::uint32_t s = 0u; s < kSamples; ++s) {
					const auto [b0, b1, b2] = nextBary();
					const Vec3 pos = v0.position * b0 + v1.position * b1 + v2.position * b2;
					const Vec3 interpN = Normalize(v0.normal * b0 + v1.normal * b1 + v2.normal * b2, faceN);
					const float u = v0.uv.x * b0 + v1.uv.x * b1 + v2.uv.x * b2;
					const float v = v0.uv.y * b0 + v1.uv.y * b1 + v2.uv.y * b2;

					std::array<float, 4> tex{ 0.35f, 0.45f, 0.25f, 1.0f };
					if (diffuseImg && diffuseImg->IsValid()) {
						tex = SampleRgba8Wrap(*diffuseImg, u, v);
					} else if (!isFoliage) {
						tex = { 0.28f, 0.22f, 0.16f, 1.0f };
					}

					if (alphaReject > 0.0f && tex[3] < alphaReject) {
						continue;
					}

					float r = tex[0] * mat.pbr.colorScale[0];
					float g = tex[1] * mat.pbr.colorScale[1];
					float b = tex[2] * mat.pbr.colorScale[2];
					if (mat.vertexColorsEnabled) {
						const float vr = v0.color.x * b0 + v1.color.x * b1 + v2.color.x * b2;
						const float vg = v0.color.y * b0 + v1.color.y * b1 + v2.color.y * b2;
						const float vb = v0.color.z * b0 + v1.color.z * b1 + v2.color.z * b2;
						r *= vr;
						g *= vg;
						b *= vb;
					}

					float roughness = isFoliage ? 0.78f : 0.88f;
					if (rmaosImg && rmaosImg->IsValid()) {
						const auto rmaos = SampleRgba8Wrap(*rmaosImg, u, v);
						roughness = std::clamp(rmaos[0] * mat.pbr.roughnessScale + mat.pbr.roughnessOffset, 0.10f, 1.0f);
					}

					SurfaceSample sample{};
					sample.pos = pos;
					sample.normal = interpN;
					sample.albedo[0] = std::clamp(r, 0.0f, 1.0f);
					sample.albedo[1] = std::clamp(g, 0.0f, 1.0f);
					sample.albedo[2] = std::clamp(b, 0.0f, 1.0f);
					sample.alpha = std::clamp(tex[3], 0.0f, 1.0f);
					sample.roughness = roughness;
					sample.areaWeight = std::max(perSampleArea * std::max(sample.alpha, 0.25f), 0.1f);
					sample.doubleSided = mat.doubleSided || mat.pbr.twoSided || isFoliage;
					sample.isTruePbr = mat.pbr.isTruePbr;
					outSamples.push_back(sample);
				}
			}
		}

		void WriteBytes(std::vector<std::uint8_t>& dst, const void* src, std::size_t n)
		{
			const auto* p = static_cast<const std::uint8_t*>(src);
			dst.insert(dst.end(), p, p + n);
		}

		template <typename T>
		void WritePod(std::vector<std::uint8_t>& dst, const T& val)
		{
			WriteBytes(dst, &val, sizeof(T));
		}

		template <typename T>
		bool ReadPod(std::span<const std::uint8_t> src, std::size_t& offset, T& outVal) noexcept
		{
			if (offset + sizeof(T) > src.size()) {
				return false;
			}
			std::memcpy(&outVal, src.data() + offset, sizeof(T));
			offset += sizeof(T);
			return true;
		}
	}  // namespace

	// ============================================================================
	// SurfelAssetBlob Binary DDC Serialization ("SSRF" v1)
	// ============================================================================

	std::vector<std::uint8_t> SurfelAssetBlob::Serialize() const
	{
		std::vector<std::uint8_t> out;
		out.reserve(64u + surfels.size() * sizeof(GpuGaussianSurfel));

		WritePod(out, kMagic);
		WritePod(out, kVersion);
		WritePod(out, framingSphere.center.x);
		WritePod(out, framingSphere.center.y);
		WritePod(out, framingSphere.center.z);
		WritePod(out, framingSphere.radius);

		const std::uint32_t flags = (isTruePbr ? 1u : 0u) | (hasWoodTrunk ? 2u : 0u);
		WritePod(out, flags);
		WritePod(out, foliageSurfelCount);
		WritePod(out, woodSurfelCount);
		WritePod(out, simplifiedTrunkTriangles);
		WritePod(out, meanLinearAlbedo[0]);
		WritePod(out, meanLinearAlbedo[1]);
		WritePod(out, meanLinearAlbedo[2]);

		const std::uint32_t count = static_cast<std::uint32_t>(surfels.size());
		WritePod(out, count);
		if (count > 0u) {
			WriteBytes(out, surfels.data(), static_cast<std::size_t>(count) * sizeof(GpuGaussianSurfel));
		}
		return out;
	}

	std::optional<SurfelAssetBlob> SurfelAssetBlob::Deserialize(std::span<const std::uint8_t> bytes)
	{
		std::size_t off = 0u;
		std::uint32_t magic = 0u;
		std::uint32_t ver = 0u;
		if (!ReadPod(bytes, off, magic) || !ReadPod(bytes, off, ver) || magic != kMagic || ver != kVersion) {
			return std::nullopt;
		}

		SurfelAssetBlob blob{};
		std::uint32_t flags = 0u;
		std::uint32_t count = 0u;
		if (!ReadPod(bytes, off, blob.framingSphere.center.x) ||
			!ReadPod(bytes, off, blob.framingSphere.center.y) ||
			!ReadPod(bytes, off, blob.framingSphere.center.z) ||
			!ReadPod(bytes, off, blob.framingSphere.radius) ||
			!ReadPod(bytes, off, flags) ||
			!ReadPod(bytes, off, blob.foliageSurfelCount) ||
			!ReadPod(bytes, off, blob.woodSurfelCount) ||
			!ReadPod(bytes, off, blob.simplifiedTrunkTriangles) ||
			!ReadPod(bytes, off, blob.meanLinearAlbedo[0]) ||
			!ReadPod(bytes, off, blob.meanLinearAlbedo[1]) ||
			!ReadPod(bytes, off, blob.meanLinearAlbedo[2]) ||
			!ReadPod(bytes, off, count)) {
			return std::nullopt;
		}

		if (count == 0u || count > 2048u) {
			return std::nullopt;
		}
		const std::size_t surfelBytes = static_cast<std::size_t>(count) * sizeof(GpuGaussianSurfel);
		if (off + surfelBytes > bytes.size()) {
			return std::nullopt;
		}

		blob.isTruePbr = (flags & 1u) != 0u;
		blob.hasWoodTrunk = (flags & 2u) != 0u;
		blob.surfels.resize(count);
		std::memcpy(blob.surfels.data(), bytes.data() + off, surfelBytes);
		return blob;
	}

	// ============================================================================
	// GpuSurfelBaker Lifecycle & GPU Pool Management
	// ============================================================================

	GpuSurfelBaker::~GpuSurfelBaker()
	{
		StopWorker();
	}

	void GpuSurfelBaker::SetupResources(const SurfelBakeConfig& config)
	{
		config_ = config;
		config_.targetSurfelsPerTree = std::clamp(config_.targetSurfelsPerTree, 64u, 512u);
		config_.maxModels = (config_.maxModels == 0u) ? 1024u : std::clamp(config_.maxModels, 64u, 2048u);
		config_.maxUploadsPerFrame = std::clamp(config_.maxUploadsPerFrame, 1u, 32u);

		auto* device = globals::d3d::device;
		if (!device) {
			initialized_ = false;
			return;
		}

		drawParamsCB_ = std::make_unique<ConstantBuffer>(
			ConstantBufferDesc<SurfelDrawParamsCB>(),
			"StreamLOD::GaussianSurfelDrawParamsCB");

		if (!indirectArgsBuf_) {
			DrawInstancedIndirectArgs initArgs{};
			initArgs.vertexCountPerInstance = config_.targetSurfelsPerTree * 6u;
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = sizeof(DrawInstancedIndirectArgs);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = 0u;
			bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
			D3D11_SUBRESOURCE_DATA initData{ &initArgs, 0u, 0u };
			if (SUCCEEDED(device->CreateBuffer(&bd, &initData, indirectArgsBuf_.put())) && indirectArgsBuf_) {
				Util::SetResourceName(indirectArgsBuf_.get(), "StreamLOD::GaussianSurfelIndirectArgs");
				lastArgsVertexCount_ = initArgs.vertexCountPerInstance;
			}
		}

		initialized_ = (drawParamsCB_ != nullptr && indirectArgsBuf_ != nullptr);
	}

	void GpuSurfelBaker::ClearShaderCache()
	{
		// Shaders are owned and compiled centrally by StreamLOD; nothing to release here.
	}

	void GpuSurfelBaker::StopWorker()
	{
		bakeStop_.request_stop();
		if (worker_.joinable()) {
			worker_.request_stop();
			queueCv_.notify_all();
			worker_.join();
		}
	}

	void GpuSurfelBaker::PauseForCacheClear()
	{
		generation_.fetch_add(1u, std::memory_order_acq_rel);
		StopWorker();
		std::scoped_lock lk(queueMutex_);
		prepareQueue_.clear();
		uploadQueue_.clear();
	}

	void GpuSurfelBaker::Release()
	{
		StopWorker();
		{
			std::scoped_lock lk(queueMutex_);
			prepareQueue_.clear();
			uploadQueue_.clear();
		}

		surfelPoolBuf_.reset();
		modelMetaBuf_.reset();
		modelMetaCPU_.clear();
		modelMeanAlbedosCPU_.clear();
		indirectArgsBuf_ = nullptr;
		drawParamsCB_.reset();

		slotCapacity_ = 0u;
		surfelPoolCapacity_ = 0u;
		lastArgsVertexCount_ = 0u;
		metaDirty_ = false;
		initialized_ = false;
	}

	bool GpuSurfelBaker::AllocatePoolBuffers(
		ID3D11Device* device,
		std::uint32_t modelCount,
		std::uint32_t slotCount,
		std::uint32_t surfelsPerSlot)
	{
		if (!device || modelCount == 0u || slotCount == 0u || surfelsPerSlot == 0u) {
			return false;
		}

		const std::uint32_t poolCount = slotCount * surfelsPerSlot;
		if (!surfelPoolBuf_ || surfelPoolCapacity_ < poolCount || surfelsPerSlot_ != surfelsPerSlot) {
			surfelPoolBuf_.reset();
			surfelPoolCapacity_ = 0u;

			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = poolCount * static_cast<UINT>(sizeof(GpuGaussianSurfel));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGaussianSurfel);

			try {
				surfelPoolBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::GaussianSurfelPool");
				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.FirstElement = 0u;
				sd.Buffer.NumElements = poolCount;
				surfelPoolBuf_->CreateSRV(sd);
				surfelPoolCapacity_ = poolCount;
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate GaussianSurfelPool ({} surfels)", poolCount);
				surfelPoolBuf_.reset();
				return false;
			}
		}

		modelMetaCPU_.assign(modelCount, GpuSurfelModelMeta{});
		modelMeanAlbedosCPU_.assign(modelCount, Vec4{ 0.12f, 0.17f, 0.08f, 0.0f });
		modelMetaBuf_.reset();
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = modelCount * static_cast<UINT>(sizeof(GpuSurfelModelMeta));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuSurfelModelMeta);

			try {
				modelMetaBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::GaussianSurfelModelMeta");
				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_UNKNOWN;
				sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
				sd.Buffer.FirstElement = 0u;
				sd.Buffer.NumElements = modelCount;
				modelMetaBuf_->CreateSRV(sd);
			} catch (...) {
				logger::error("[StreamLOD] Failed to allocate GaussianSurfelModelMeta ({} models)", modelCount);
				modelMetaBuf_.reset();
				return false;
			}
		}

		slotCapacity_ = slotCount;
		surfelsPerSlot_ = surfelsPerSlot;
		metaDirty_ = true;
		return true;
	}

	bool GpuSurfelBaker::BeginWorldspaceModels(
		ID3D11Device* device,
		std::shared_ptr<const VirtualFileSystem> vfs,
		std::shared_ptr<const TruePbrCatalog> pbrCatalog,
		const std::vector<IndexedBaseModel>& allModels,
		const std::vector<std::uint32_t>& activeModelIndices,
		const SurfelBakeConfig& config)
	{
		if (!device || !vfs || allModels.empty() || activeModelIndices.empty()) {
			return false;
		}

		const std::uint64_t newGen = generation_.fetch_add(1u, std::memory_order_acq_rel) + 1u;
		bakeStop_.request_stop();
		bakeStop_ = std::stop_source{};
		{
			std::scoped_lock lk(queueMutex_);
			prepareQueue_.clear();
			uploadQueue_.clear();
		}

		config_ = config;
		config_.targetSurfelsPerTree = std::clamp(config_.targetSurfelsPerTree, 64u, 512u);
		config_.maxModels = (config_.maxModels == 0u) ? 1024u : std::clamp(config_.maxModels, 64u, 2048u);
		config_.maxUploadsPerFrame = std::clamp(config_.maxUploadsPerFrame, 1u, 32u);
		auto inputs = std::make_shared<const BakeInputs>(BakeInputs{ config_, std::move(vfs), std::move(pbrCatalog),
			DiskCache(config_.ddcRoot, kSurfelDdcFormatVersion), bakeStop_.get_token() });

		if (!drawParamsCB_ || !indirectArgsBuf_) {
			SetupResources(config_);
		}
		if (!initialized_) {
			return false;
		}

		// Deduplicate unique canonical tree NIF paths so shared species bake once.
		std::unordered_map<std::string, std::size_t> pathToJob;
		std::vector<PrepareJob> jobs;
		jobs.reserve(std::min<std::size_t>(activeModelIndices.size(), config_.maxModels));

		for (const std::uint32_t mIdx : activeModelIndices) {
			if (mIdx >= allModels.size()) {
				continue;
			}
			const IndexedBaseModel& bm = allModels[mIdx];
			if (bm.modelPath.empty()) {
				continue;
			}
			std::string normPath = NormalizeVfsPath(bm.modelPath);
			if (auto it = pathToJob.find(normPath); it != pathToJob.end()) {
				jobs[it->second].targetModelIndices.push_back(mIdx);
				continue;
			}
			if (jobs.size() >= config_.maxModels) {
				continue;
			}

			PrepareJob job{};
			job.inputs = inputs;
			job.generation = newGen;
			job.slotIndex = static_cast<std::uint32_t>(jobs.size());
			job.modelPath = normPath;
			job.targetModelIndices.push_back(mIdx);
			pathToJob.emplace(std::move(normPath), jobs.size());
			jobs.push_back(std::move(job));
		}

		if (jobs.empty()) {
			return false;
		}

		if (!AllocatePoolBuffers(
				device,
				static_cast<std::uint32_t>(allModels.size()),
				static_cast<std::uint32_t>(jobs.size()),
				config_.targetSurfelsPerTree)) {
			return false;
		}

		totalModelsQueued_.store(static_cast<std::uint32_t>(jobs.size()), std::memory_order_relaxed);
		residentModels_.store(0u, std::memory_order_relaxed);
		totalSurfelsResident_.store(0u, std::memory_order_relaxed);
		totalFoliageSurfels_.store(0u, std::memory_order_relaxed);
		totalWoodSurfels_.store(0u, std::memory_order_relaxed);
		cacheHits_.store(0u, std::memory_order_relaxed);
		bakedOnCpu_.store(0u, std::memory_order_relaxed);
		skippedSmall_.store(0u, std::memory_order_relaxed);
		totalBakeUs_.store(0u, std::memory_order_relaxed);

		{
			std::scoped_lock lk(queueMutex_);
			for (auto& j : jobs) {
				prepareQueue_.push_back(std::move(j));
			}
		}

		if (!worker_.joinable())
			worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
		queueCv_.notify_one();
		return true;
	}

	void GpuSurfelBaker::WorkerLoop(std::stop_token st)
	{
		while (!st.stop_requested()) {
			PrepareJob job{};
			{
				std::unique_lock lk(queueMutex_);
				queueCv_.wait(lk, st, [&]() {
					return !prepareQueue_.empty() && uploadQueue_.size() < kMaxUploadQueueDepth;
				});
				if (st.stop_requested()) {
					break;
				}
				job = std::move(prepareQueue_.front());
				prepareQueue_.pop_front();
			}

			if (job.generation != generation_.load(std::memory_order_acquire)) {
				continue;
			}
			ProcessPrepareJob(std::move(job));
		}
	}

	void GpuSurfelBaker::ProcessPrepareJob(PrepareJob&& job)
	{
		const auto& inputs = *job.inputs;
		const auto cancelled = [&] { return inputs.stop.stop_requested(); };
		const auto recordSkipped = [&] {
			std::scoped_lock lk(queueMutex_);
			if (job.generation == generation_.load(std::memory_order_acquire))
				skippedSmall_.fetch_add(1u, std::memory_order_relaxed);
		};
		if (cancelled())
			return;

		const auto t0 = std::chrono::steady_clock::now();

		auto nifBytesOpt = inputs.vfs->ReadFile(job.modelPath);
		if (!nifBytesOpt || nifBytesOpt->empty()) {
			recordSkipped();
			return;
		}

		NifLoader loader;
		auto modelOpt = loader.LoadFromMemory(*nifBytesOpt, job.modelPath, inputs.pbr.get());
		if (!modelOpt || modelOpt->submeshes.empty() || !modelOpt->bounds.IsValid()) {
			recordSkipped();
			return;
		}

		const NifModel& model = *modelOpt;
		const Vec3 size = model.bounds.max - model.bounds.min;
		const float maxSpan = std::max({ size.x, size.y, size.z });
		if (maxSpan < inputs.config.minTreeSpan) {
			recordSkipped();
			return;
		}

		// Build content-addressed DDC key covering NIF bytes, surfel budget, and submesh texture files.
		ContentHasher hasher;
		hasher.UpdateU32(SurfelAssetBlob::kMagic);
		hasher.UpdateU32(SurfelAssetBlob::kVersion);
		hasher.UpdateU32(kSurfelDdcFormatVersion);
		hasher.UpdateU32(inputs.config.targetSurfelsPerTree);
		hasher.Update(job.modelPath);
		hasher.Update(*nifBytesOpt);

		// Loose replacers have an inexpensive file stamp. Archive members
		// have no individual timestamps, so hash the VFS data and reuse it on misses.
		std::unordered_map<std::string, std::vector<std::uint8_t>> archived;
		const auto hashTexture = [&](const std::string& path) {
			hasher.UpdateU64(path.size());
			hasher.Update(path);
			if (path.empty())
				return;
			std::error_code ec;
			const auto loose = std::filesystem::path("Data") / NormalizeVfsPath(path);
			const auto sizeBytes = std::filesystem::file_size(loose, ec);
			if (!ec) {
				const auto stamp = std::filesystem::last_write_time(loose, ec);
				if (!ec) {
					hasher.UpdateU64(sizeBytes);
					hasher.UpdateU64(static_cast<std::uint64_t>(stamp.time_since_epoch().count()));
					return;
				}
			}
			auto [it, inserted] = archived.try_emplace(path);
			if (inserted) {
				if (auto bytes = inputs.vfs->ReadFile(path))
					it->second = std::move(*bytes);
				hasher.UpdateU64(it->second.size());
				hasher.Update(it->second);
			}
		};
		bool anyTruePbr = false;
		for (const NifSubmesh& sm : model.submeshes) {
			if (cancelled())
				return;
			anyTruePbr = anyTruePbr || sm.material.pbr.isTruePbr;
			hashTexture(sm.material.textureSlots[0]);
			const std::string rmaosPath = ResolveRmaosTexturePath(sm.material, sm.material.pbr.rmaosPath);
			hashTexture(rmaosPath);
			hasher.UpdateU32(sm.material.pbr.isTruePbr ? 1u : 0u);
		}
		const ContentHash cacheKey = hasher.Finalize();

		// 1. Check DDC cache first (`StreamLOD/DDC/surfels/<hh>/<hash>.srf`).
		if (auto cachedBytes = inputs.cache.Get("surfels", cacheKey, "srf")) {
			if (auto blob = SurfelAssetBlob::Deserialize(*cachedBytes)) {
				if (!blob->surfels.empty()) {
					ReadyUploadJob ready{};
					ready.generation = job.generation;
					ready.slotIndex = job.slotIndex;
					ready.targetModelIndices = std::move(job.targetModelIndices);
					ready.blob = std::move(*blob);
					ready.fromCache = true;
					{
						std::scoped_lock lk(queueMutex_);
						if (job.generation == generation_.load(std::memory_order_acquire)) {
							uploadQueue_.push_back(std::move(ready));
						}
					}
					return;
				}
			}
		}

		// 2. Decode unique submesh diffuse & RMAOS DDS textures down to <=128px RGBA8 on CPU.
		std::unordered_map<std::string, Rgba8Image> decodedTextures;
		const auto loadSmallTexture = [&](const std::string& path) -> const Rgba8Image* {
			if (path.empty()) {
				return nullptr;
			}
			if (auto it = decodedTextures.find(path); it != decodedTextures.end()) {
				return it->second.IsValid() ? &it->second : nullptr;
			}
			Rgba8Image img{};
			const auto member = archived.find(path);
			auto bytes = member == archived.end() ? inputs.vfs->ReadFile(path) :
			                                        std::optional{ std::move(member->second) };
			if (bytes && !bytes->empty()) {
				if (auto dec = DecodeDdsToSmallRgba8(*bytes)) {
					img = std::move(*dec);
				}
			}
			auto [it, _] = decodedTextures.emplace(path, std::move(img));
			return it->second.IsValid() ? &it->second : nullptr;
		};

		// 3. Separate foliage submeshes vs woody trunk/branch submeshes.
		std::vector<const NifSubmesh*> foliageSubmeshes;
		std::vector<const NifSubmesh*> woodSubmeshes;
		for (const NifSubmesh& sm : model.submeshes) {
			if (sm.vertices.empty() || sm.indices.size() < 3u) {
				continue;
			}
			if (sm.material.isEffectShader || sm.material.isDecal || sm.material.isRefraction) {
				continue;
			}
			if (IsFoliageSubmesh(sm)) {
				foliageSubmeshes.push_back(&sm);
			} else {
				woodSubmeshes.push_back(&sm);
			}
		}

		if (foliageSubmeshes.empty() && woodSubmeshes.empty()) {
			recordSkipped();
			return;
		}

		const BoundingSphere framingSphere = ComputeTightModelSphere(model);
		std::vector<SurfaceSample> foliageSamples;
		std::vector<SurfaceSample> woodSamples;
		std::uint32_t simplifiedTrunkTris = 0u;

		if (!foliageSubmeshes.empty()) {
			foliageSamples.reserve(kMaxFoliageSamples);
			const std::uint32_t perSubBudget = std::max(
				256u,
				kMaxFoliageSamples / static_cast<std::uint32_t>(foliageSubmeshes.size()));
			for (const NifSubmesh* sm : foliageSubmeshes) {
				if (cancelled())
					return;
				const Rgba8Image* diffImg = loadSmallTexture(sm->material.textureSlots[0]);
				const std::string rmaosPath = ResolveRmaosTexturePath(sm->material, sm->material.pbr.rmaosPath);
				const Rgba8Image* rmaosImg = loadSmallTexture(rmaosPath);
				AppendSamplesFromMesh(
					sm->vertices,
					sm->indices,
					sm->material,
					diffImg,
					rmaosImg,
					true,
					perSubBudget,
					foliageSamples);
			}
		}

		if (!woodSubmeshes.empty()) {
			woodSamples.reserve(kMaxWoodSamples);
			const std::uint32_t perSubBudget = std::max(
				128u,
				kMaxWoodSamples / static_cast<std::uint32_t>(woodSubmeshes.size()));
			for (const NifSubmesh* sm : woodSubmeshes) {
				if (cancelled())
					return;
				// Distill woody trunk/branches through MeshSimplifier for ultra-compact proxy geometry
				// before sampling wood-fallback surfels.
				MeshSimplifyOptions simpOpts{};
				simpOpts.targetIndexRatio = 0.15f;
				simpOpts.maxGeometricError = 0.08f;
				simpOpts.lockBorders = false;
				simpOpts.preserveFoliageSilhouette = false;
				const SimplifiedSubmesh simplified = MeshSimplifier::Simplify(sm->vertices, sm->indices, simpOpts);
				const bool useSimplified = !simplified.vertices.empty() && simplified.indices.size() >= 3u;
				const std::span<const NifVertex> verts = useSimplified ? std::span<const NifVertex>(simplified.vertices) : std::span<const NifVertex>(sm->vertices);
				const std::span<const std::uint32_t> inds = useSimplified ? std::span<const std::uint32_t>(simplified.indices) : std::span<const std::uint32_t>(sm->indices);
				simplifiedTrunkTris += static_cast<std::uint32_t>(inds.size() / 3u);

				const Rgba8Image* diffImg = loadSmallTexture(sm->material.textureSlots[0]);
				const std::string rmaosPath = ResolveRmaosTexturePath(sm->material, sm->material.pbr.rmaosPath);
				const Rgba8Image* rmaosImg = loadSmallTexture(rmaosPath);
				AppendSamplesFromMesh(
					verts,
					inds,
					sm->material,
					diffImg,
					rmaosImg,
					false,
					perSubBudget,
					woodSamples);
			}
		}

		// Allocate surfel budget: ~84% foliage canopy + ~16% woody trunk/boughs (or 100% if single-category).
		const std::uint32_t totalBudget = inputs.config.targetSurfelsPerTree;
		std::uint32_t foliageBudget = 0u;
		std::uint32_t woodBudget = 0u;
		if (!foliageSamples.empty() && !woodSamples.empty()) {
			woodBudget = std::clamp(totalBudget / 6u, 16u, 64u);
			foliageBudget = (totalBudget > woodBudget) ? (totalBudget - woodBudget) : totalBudget;
		} else if (!foliageSamples.empty()) {
			foliageBudget = totalBudget;
		} else {
			woodBudget = totalBudget;
		}

		SurfelAssetBlob blob{};
		blob.framingSphere = framingSphere;
		blob.isTruePbr = anyTruePbr;
		blob.hasWoodTrunk = !woodSubmeshes.empty();
		blob.simplifiedTrunkTriangles = simplifiedTrunkTris;
		blob.surfels.reserve(totalBudget);

		if (cancelled())
			return;
		DistillSamplesToSurfels(foliageSamples, foliageBudget, true, model.bounds, framingSphere, blob.surfels);
		blob.foliageSurfelCount = static_cast<std::uint32_t>(blob.surfels.size());

		if (cancelled())
			return;
		DistillSamplesToSurfels(woodSamples, woodBudget, false, model.bounds, framingSphere, blob.surfels);
		blob.woodSurfelCount = static_cast<std::uint32_t>(blob.surfels.size()) - blob.foliageSurfelCount;

		if (blob.surfels.empty()) {
			recordSkipped();
			return;
		}

		// Compute species-level mean linear albedo from baked surfels for WorldSceneProxy GI bounce.
		double sumLinR = 0.0;
		double sumLinG = 0.0;
		double sumLinB = 0.0;
		double sumW = 0.0;
		const std::uint32_t albedoSampleCount = (blob.foliageSurfelCount > 0u) ? blob.foliageSurfelCount : static_cast<std::uint32_t>(blob.surfels.size());
		for (std::uint32_t i = 0u; i < albedoSampleCount; ++i) {
			const GpuGaussianSurfel& s = blob.surfels[i];
			const float sr = static_cast<float>(s.packedAlbedoOpacity & 0xFFu) / 255.0f;
			const float sg = static_cast<float>((s.packedAlbedoOpacity >> 8u) & 0xFFu) / 255.0f;
			const float sb = static_cast<float>((s.packedAlbedoOpacity >> 16u) & 0xFFu) / 255.0f;
			const float w = std::max(s.radiusU * s.radiusU, 1.0f);
			sumLinR += static_cast<double>(sr * sr) * w;
			sumLinG += static_cast<double>(sg * sg) * w;
			sumLinB += static_cast<double>(sb * sb) * w;
			sumW += w;
		}
		if (sumW > 1e-4) {
			blob.meanLinearAlbedo[0] = static_cast<float>(sumLinR / sumW);
			blob.meanLinearAlbedo[1] = static_cast<float>(sumLinG / sumW);
			blob.meanLinearAlbedo[2] = static_cast<float>(sumLinB / sumW);
		}

		if (cancelled())
			return;
		// 4. Persist compact binary blob into StreamLOD's content-addressed DDC (`surfels/<hh>/<hash>.srf`).
		const std::vector<std::uint8_t> serialized = blob.Serialize();
		if (!inputs.cache.Put("surfels", cacheKey, serialized, "srf")) {
			if (!warnedDdcWriteFail_.exchange(true, std::memory_order_relaxed)) {
				logger::warn("[StreamLOD] Failed to persist Gaussian surfel DDC entry to '{}'", inputs.config.ddcRoot.string());
			}
		}

		const auto t1 = std::chrono::steady_clock::now();
		const double bakeMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

		ReadyUploadJob ready{};
		ready.generation = job.generation;
		ready.slotIndex = job.slotIndex;
		ready.targetModelIndices = std::move(job.targetModelIndices);
		ready.blob = std::move(blob);
		ready.fromCache = false;
		ready.bakeMs = bakeMs;

		{
			std::scoped_lock lk(queueMutex_);
			if (job.generation == generation_.load(std::memory_order_acquire)) {
				uploadQueue_.push_back(std::move(ready));
			}
		}
	}

	void GpuSurfelBaker::UploadModelMetaBuffer(ID3D11DeviceContext* ctx)
	{
		if (!ctx || !modelMetaBuf_ || !modelMetaBuf_->resource || modelMetaCPU_.empty()) {
			return;
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(modelMetaBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, modelMetaCPU_.data(), modelMetaCPU_.size() * sizeof(GpuSurfelModelMeta));
			ctx->Unmap(modelMetaBuf_->resource.get(), 0u);
			metaDirty_ = false;
		}
	}

	bool GpuSurfelBaker::UploadReadyModel(
		ID3D11DeviceContext* ctx,
		const ReadyUploadJob& job,
		float currentTimer)
	{
		if (!ctx || !surfelPoolBuf_ || !surfelPoolBuf_->resource || job.slotIndex >= slotCapacity_) {
			return false;
		}

		const std::uint32_t offset = job.slotIndex * surfelsPerSlot_;
		const std::uint32_t count = std::min<std::uint32_t>(
			static_cast<std::uint32_t>(job.blob.surfels.size()),
			surfelsPerSlot_);
		if (count == 0u || offset + count > surfelPoolCapacity_) {
			return false;
		}

		D3D11_BOX box{};
		box.left = offset * static_cast<UINT>(sizeof(GpuGaussianSurfel));
		box.right = (offset + count) * static_cast<UINT>(sizeof(GpuGaussianSurfel));
		box.top = 0u;
		box.bottom = 1u;
		box.front = 0u;
		box.back = 1u;
		ctx->UpdateSubresource(surfelPoolBuf_->resource.get(), 0u, &box, job.blob.surfels.data(), 0u, 0u);

		GpuSurfelModelMeta meta{};
		meta.boundCenterX = job.blob.framingSphere.center.x;
		meta.boundCenterY = job.blob.framingSphere.center.y;
		meta.boundCenterZ = job.blob.framingSphere.center.z;
		meta.boundRadius = std::max(job.blob.framingSphere.radius, 1.0f);
		meta.surfelOffset = offset;
		meta.surfelCount = count;
		meta.readyTime = currentTimer;
		meta.flags = kMetaFlagReady |
		             (job.blob.isTruePbr ? kMetaFlagTruePbr : 0u) |
		             (job.blob.hasWoodTrunk ? kMetaFlagHasWoodTrunk : 0u);

		for (const std::uint32_t mIdx : job.targetModelIndices) {
			if (mIdx < modelMetaCPU_.size()) {
				modelMetaCPU_[mIdx] = meta;
			}
			if (mIdx < modelMeanAlbedosCPU_.size()) {
				modelMeanAlbedosCPU_[mIdx] = {
					job.blob.meanLinearAlbedo[0],
					job.blob.meanLinearAlbedo[1],
					job.blob.meanLinearAlbedo[2],
					1.0f
				};
			}
		}

		metaDirty_ = true;
		++albedoRevision_;
		residentModels_.fetch_add(1u, std::memory_order_relaxed);
		totalSurfelsResident_.fetch_add(count, std::memory_order_relaxed);
		totalFoliageSurfels_.fetch_add(std::min(count, job.blob.foliageSurfelCount), std::memory_order_relaxed);
		totalWoodSurfels_.fetch_add(
			(count > job.blob.foliageSurfelCount) ? (count - job.blob.foliageSurfelCount) : 0u,
			std::memory_order_relaxed);
		if (job.fromCache) {
			cacheHits_.fetch_add(1u, std::memory_order_relaxed);
		} else {
			bakedOnCpu_.fetch_add(1u, std::memory_order_relaxed);
			totalBakeUs_.fetch_add(static_cast<std::uint64_t>(std::max(0.0, job.bakeMs * 1000.0)), std::memory_order_relaxed);
		}
		return true;
	}

	bool GpuSurfelBaker::Tick(
		ID3D11Device* /*device*/,
		ID3D11DeviceContext* ctx,
		float currentTimer,
		std::uint32_t maxUploadsThisFrame)
	{
		if (!ctx || !IsReady()) {
			return false;
		}

		const std::uint32_t budget = std::max(1u, maxUploadsThisFrame);
		const std::uint64_t activeGen = generation_.load(std::memory_order_acquire);
		std::uint32_t uploaded = 0u;
		bool wokeWorker = false;

		while (uploaded < budget) {
			ReadyUploadJob job{};
			{
				std::scoped_lock lk(queueMutex_);
				if (uploadQueue_.empty()) {
					break;
				}
				job = std::move(uploadQueue_.front());
				uploadQueue_.pop_front();
				wokeWorker = true;
			}

			if (job.generation != activeGen) {
				continue;
			}
			if (UploadReadyModel(ctx, job, currentTimer)) {
				++uploaded;
			}
		}

		if (wokeWorker) {
			queueCv_.notify_all();
		}

		if (metaDirty_) {
			UploadModelMetaBuffer(ctx);
		}
		return uploaded > 0u;
	}

	bool GpuSurfelBaker::PrepareIndirectDrawArgs(
		ID3D11DeviceContext* ctx,
		ID3D11Buffer* treeCullIndirectArgsBuf,
		std::uint32_t activeSurfelBudget)
	{
		if (!ctx || !indirectArgsBuf_ || !treeCullIndirectArgsBuf) {
			return false;
		}

		const std::uint32_t clampedBudget = std::clamp(activeSurfelBudget, 16u, surfelsPerSlot_);
		const std::uint32_t wantVertexCount = clampedBudget * 6u;
		if (wantVertexCount != lastArgsVertexCount_) {
			D3D11_BOX dstBox{ 0u, 0u, 0u, sizeof(std::uint32_t), 1u, 1u };
			ctx->UpdateSubresource(indirectArgsBuf_.get(), 0u, &dstBox, &wantVertexCount, 0u, 0u);
			lastArgsVertexCount_ = wantVertexCount;
		}

		// GPU-to-GPU 4-byte copy of InstanceCount from `GpuCullPipeline`'s indirect args (byte offset 4).
		D3D11_BOX srcBox{ 4u, 0u, 0u, 8u, 1u, 1u };
		ctx->CopySubresourceRegion(indirectArgsBuf_.get(), 0u, 4u, 0u, 0u, treeCullIndirectArgsBuf, 0u, &srcBox);
		return true;
	}

	void GpuSurfelBaker::UpdateDrawParams(const SurfelDrawParamsCB& params)
	{
		if (drawParamsCB_) {
			drawParamsCB_->Update(params);
		}
	}

	SurfelBakerStats GpuSurfelBaker::GetStats() const
	{
		SurfelBakerStats s{};
		s.totalModelsQueued = totalModelsQueued_.load(std::memory_order_relaxed);
		s.residentModels = residentModels_.load(std::memory_order_relaxed);
		s.totalSurfelsResident = totalSurfelsResident_.load(std::memory_order_relaxed);
		s.totalFoliageSurfels = totalFoliageSurfels_.load(std::memory_order_relaxed);
		s.totalWoodSurfels = totalWoodSurfels_.load(std::memory_order_relaxed);
		s.cacheHits = cacheHits_.load(std::memory_order_relaxed);
		s.bakedOnCpu = bakedOnCpu_.load(std::memory_order_relaxed);
		s.skippedSmallOrEmpty = skippedSmall_.load(std::memory_order_relaxed);
		s.surfelPoolCapacity = surfelPoolCapacity_;
		s.targetSurfelsPerTree = surfelsPerSlot_;
		if (s.bakedOnCpu > 0u) {
			s.avgBakeMs = static_cast<float>(totalBakeUs_.load(std::memory_order_relaxed)) /
			              (static_cast<float>(s.bakedOnCpu) * 1000.0f);
		}
		s.gpuBytes = static_cast<std::uint64_t>(surfelPoolCapacity_) * sizeof(GpuGaussianSurfel) +
		             static_cast<std::uint64_t>(modelMetaCPU_.size()) * sizeof(GpuSurfelModelMeta);
		{
			std::scoped_lock lk(queueMutex_);
			s.pendingPrepare = static_cast<std::uint32_t>(prepareQueue_.size());
			s.pendingUpload = static_cast<std::uint32_t>(uploadQueue_.size());
		}
		return s;
	}

}  // namespace streamlod::adapter
