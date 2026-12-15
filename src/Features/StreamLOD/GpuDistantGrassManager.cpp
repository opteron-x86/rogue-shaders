#include "GpuDistantGrassManager.h"
#include "BoxFrustum.h"
#include "Features/GrassLighting.h"
#include "Features/Skylighting.h"
#include "Features/SnowCover.h"
#include "Globals.h"
#include "ShaderPrograms.h"
#include "State.h"

#include <DirectXTex.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <limits>
#include <string_view>
#include <utility>

namespace streamlod::adapter
{
namespace
{
constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
constexpr float kBuildingMaskTexelWorldUnits = 96.0f;
constexpr std::uint32_t kProceduralGridDim = 512u; // 64x64 groups of 8x8 threads = 262,144 candidates (world-snapped, frustum-culled)
constexpr std::uint32_t kProceduralGroupDim = 64u;
constexpr std::uint32_t kCachedCellGroupThreads = 64u;
constexpr std::uint32_t kCachedCellRequestBudgetPerFrame = 8u;

// Flags matching `GenerateDistantGrass.cs.hlsl` & `DistantGrass.hlsl`.
constexpr std::uint32_t kSpeciesFlagFitToSlope = 1u << 0;
constexpr std::uint32_t kSpeciesFlagUniformScaling = 1u << 1;
constexpr std::uint32_t kSpeciesFlagUnderwater = 1u << 2;
constexpr std::uint32_t kSpeciesFlagResident = 1u << 3;
constexpr std::uint32_t kSpeciesFlagComplexGrass = 1u << 4;
constexpr std::uint32_t kSpeciesFlagTruePbr = 1u << 5;

constexpr std::uint32_t kLutFlagRoadOrExclusion = 1u << 0;
constexpr std::uint32_t kLutFlagHasValidSpecies = 1u << 1;

constexpr std::uint32_t kBladeFlagFromCache = 1u << 1;

constexpr std::uint32_t kGenFlagFrustumCull = 1u << 0;
constexpr std::uint32_t kGenFlagActiveCellCull = 1u << 1;
constexpr std::uint32_t kGenFlagHasBuildingMask = 1u << 2;
constexpr std::uint32_t kGenFlagHasCachedCells = 1u << 3;
constexpr std::uint32_t kGenFlagHasCellFadeCB = 1u << 4;

constexpr std::uint32_t kGrassDrawFlagHasMacroAlbedo = 1u << 0;
constexpr std::uint32_t kGrassDrawFlagHasVertexColor = 1u << 1;
constexpr std::uint32_t kGrassDrawFlagReverseZ = 1u << 2;

constexpr std::uint32_t kGrassBakeFlagAlphaTest = 1u << 0;
constexpr std::uint32_t kGrassBakeFlagVertexColors = 1u << 1;
constexpr std::uint32_t kGrassBakeFlagTruePbr = 1u << 2;
constexpr float kDefaultComplexGrassThreshold = 0.03f;

struct alignas(16) GrassBakeParamsCB
{
	float boundsMinAndCutoff[4]{ 0.0f, 0.0f, 0.0f, 0.35f };
	float boundsSizeAndFlags[4]{ 1.0f, 1.0f, 1.0f, 0.0f };
	float viewRight[2]{ 1.0f, 0.0f };
	float complexGrassThreshold = kDefaultComplexGrassThreshold;
	float halfWidth = 24.0f;
	float viewFwdAndHalfD[4]{ 0.0f, 1.0f, 0.0f, 24.0f };
	float uvScaleOffset[4]{ 1.0f, 1.0f, 0.0f, 0.0f };
};
static_assert(sizeof(GrassBakeParamsCB) == 80);

struct alignas(16) GrassMipGenParamsCB
{
	std::uint32_t srcSize[2]{ 512u, 512u };
	std::uint32_t dstSize[2]{ 256u, 256u };
	float alphaScale = 1.0f;
	std::uint32_t clampHalfFlag = 1u;
	std::uint32_t edgeBleedFlag = 1u;
	std::uint32_t reserved = 0u;
};
static_assert(sizeof(GrassMipGenParamsCB) == 32);

struct DrawInstancedIndirectArgs
{
	std::uint32_t vertexCountPerInstance = 12u; // 2 crossed quads = 4 tris = 12 verts
	std::uint32_t instanceCount = 0u;
	std::uint32_t startVertexLocation = 0u;
	std::uint32_t startInstanceLocation = 0u;
	std::uint32_t proceduralCount = 0u;  // Diagnostic counter following the four indirect arguments
};
static_assert(sizeof(DrawInstancedIndirectArgs) == 20);

[[nodiscard]] std::uint8_t FloatToU8(float v) noexcept
{
	const float clamped = std::isfinite(v) ? std::clamp(v, 0.0f, 1.0f) : 0.0f;
	return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(clamped * 255.0f)), 0, 255));
}

[[nodiscard]] std::uint32_t PackRgba8(float r, float g, float b, float a) noexcept
{
	return static_cast<std::uint32_t>(FloatToU8(r)) |
	       (static_cast<std::uint32_t>(FloatToU8(g)) << 8u) |
	       (static_cast<std::uint32_t>(FloatToU8(b)) << 16u) |
	       (static_cast<std::uint32_t>(FloatToU8(a)) << 24u);
}

[[nodiscard]] std::uint32_t PackBladeNormalBrightnessFade(
	float nx,
	float ny,
	float brightness,
	float fade) noexcept
{
	const std::uint32_t bx = FloatToU8(nx * 0.5f + 0.5f);
	const std::uint32_t by = FloatToU8(ny * 0.5f + 0.5f);
	const std::uint32_t br = FloatToU8(brightness * 0.5f); // [0..2] -> [0..255]
	const std::uint32_t bf = FloatToU8(fade);
	return bx | (by << 8u) | (br << 16u) | (bf << 24u);
}

[[nodiscard]] std::uint32_t HashU32(std::uint32_t v) noexcept
{
	v ^= v >> 16u;
	v *= 0x7FEB352Du;
	v ^= v >> 15u;
	v *= 0x846CA68Bu;
	v ^= v >> 16u;
	return v;
}

[[nodiscard]] std::string NormalizePathKey(std::string_view p)
{
	std::string out;
	out.reserve(p.size());
	for (char c : p) {
		if (c == '/') c = '\\';
		if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
		out.push_back(c);
	}
	return out;
}

// Read only the block containing (0, height - 1) for the live brightness rule.
// The bake shader samples the actual SRV per submesh, without a GPU readback.
[[nodiscard]] bool HasComplexGrassNormal(const DirectX::Image& source, float threshold)
{
	DirectX::Image tile = source;
	tile.format = DirectX::MakeLinear(source.format);
	const bool compressed = DirectX::IsCompressed(tile.format);
	const std::size_t side = compressed ? 4u : 1u;
	tile.width = side;
	tile.height = side;
	tile.pixels += ((source.height - 1u) / side) * source.rowPitch;
	if (FAILED(DirectX::ComputePitch(tile.format, side, side, tile.rowPitch, tile.slicePitch)) ||
		tile.rowPitch > source.rowPitch)
		return false;

	DirectX::ScratchImage decoded;
	constexpr auto rgba = DXGI_FORMAT_R8G8B8A8_UNORM;
	if (tile.format != rgba) {
		const HRESULT hr = compressed ? DirectX::Decompress(tile, rgba, decoded) :
				                        DirectX::Convert(tile, rgba, DirectX::TEX_FILTER_DEFAULT, DirectX::TEX_THRESHOLD_DEFAULT, decoded);
		if (FAILED(hr))
			return false;
		tile = *decoded.GetImage(0, 0, 0);
	}
	const auto* rgb = tile.pixels + ((source.height - 1u) % side) * tile.rowPitch;
	return IsComplexGrass(rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f, false, threshold);
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateGrassBakeSrvFromDdsBytes(
	ID3D11Device* device,
	std::span<const std::uint8_t> ddsBytes,
	bool isTruePbr,
	float threshold,
	std::uint32_t& flags)
{
	if (!device || ddsBytes.empty()) {
		return nullptr;
	}
	DirectX::TexMetadata meta{};
	DirectX::ScratchImage img;
	if (FAILED(DirectX::LoadFromDDSMemory(
			ddsBytes.data(),
			ddsBytes.size(),
			DirectX::DDS_FLAGS_NONE,
			&meta,
			img))) {
		return nullptr;
	}
	// Strip _SRGB (CREATETEX_IGNORE_SRGB) so BC7_UNORM_SRGB & BC7/BC3/BC1_UNORM all bake consistent
	// sRGB values into the RGBA8_UNORM grass atlas, and DistantGrass.hlsl linearizes exactly once!
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (FAILED(DirectX::CreateShaderResourceViewEx(
			device,
			img.GetImages(),
			img.GetImageCount(),
			meta,
			D3D11_USAGE_DEFAULT,
			D3D11_BIND_SHADER_RESOURCE,
			0u,
			0u,
			DirectX::CREATETEX_IGNORE_SRGB,
			srv.put()))) {
		return nullptr;
	}
	winrt::com_ptr<ID3D11Resource> texture;
	srv->GetResource(texture.put());
	Util::SetResourceName(texture.get(), "StreamLOD::GrassBakeDiffuse");
	Util::SetResourceName(srv.get(), "StreamLOD::GrassBakeDiffuseSRV");
	if (isTruePbr)
		flags |= kSpeciesFlagTruePbr;
	else if (const auto* image = img.GetImage(0, 0, 0); image && image->height >= 2u && HasComplexGrassNormal(*image, threshold))
		flags |= kSpeciesFlagComplexGrass;
	return srv;
}

[[nodiscard]] winrt::com_ptr<ID3D11ShaderResourceView> CreateSolidWhiteSRV(ID3D11Device* device)
{
	const std::uint8_t rgba[4]{ 255u, 255u, 255u, 255u };
	D3D11_TEXTURE2D_DESC td{};
	td.Width = 1u;
	td.Height = 1u;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA init{ rgba, 4u, 4u };
	winrt::com_ptr<ID3D11Texture2D> tex;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	if (SUCCEEDED(device->CreateTexture2D(&td, &init, tex.put())) && tex) {
		Util::SetResourceName(tex.get(), "StreamLOD::DistantGrassFallbackWhite");
		if (SUCCEEDED(device->CreateShaderResourceView(tex.get(), nullptr, srv.put())))
			Util::SetResourceName(srv.get(), "StreamLOD::DistantGrassFallbackWhiteSRV");
	}
	return srv;
}

// Generates a natural multi-blade procedural green grass tuft texture (256x256 RGBA8)
// with coverage-preserving FoliageAlpha mips for Slice 0 (zero-stall Frame-1 fallback!).
[[nodiscard]] std::vector<Rgba8Image> BuildProceduralFallbackGrassMipChain(
	std::uint32_t resolution,
	std::uint32_t mipLevels)
{
	Rgba8Image mip0{};
	mip0.width = resolution;
	mip0.height = resolution;
	mip0.pixels.assign(static_cast<std::size_t>(resolution) * resolution * 4u, 0u);

	struct BladeDef
	{
		float baseX;
		float tipHeight;
		float bendX;
		float halfWidth;
		float tint;
	};

	// 22 varied, slightly arched grass blades fanning naturally from the base (v = 1 -> v = 0)
	constexpr std::array<BladeDef, 22> kBlades{ {
		{ 0.08f, 0.56f, -0.05f, 0.022f, 0.88f },
		{ 0.13f, 0.72f, -0.07f, 0.024f, 0.96f },
		{ 0.18f, 0.64f, -0.03f, 0.021f, 0.90f },
		{ 0.22f, 0.84f, -0.06f, 0.025f, 1.04f },
		{ 0.27f, 0.76f, -0.02f, 0.022f, 0.94f },
		{ 0.31f, 0.90f, -0.04f, 0.024f, 1.06f },
		{ 0.36f, 0.68f,  0.02f, 0.022f, 0.92f },
		{ 0.40f, 0.88f, -0.03f, 0.026f, 1.02f },
		{ 0.45f, 0.95f,  0.01f, 0.025f, 1.08f },
		{ 0.49f, 0.80f, -0.02f, 0.023f, 0.96f },
		{ 0.53f, 0.93f,  0.03f, 0.026f, 1.05f },
		{ 0.58f, 0.85f,  0.02f, 0.024f, 0.98f },
		{ 0.62f, 0.70f, -0.01f, 0.021f, 0.91f },
		{ 0.66f, 0.89f,  0.05f, 0.025f, 1.04f },
		{ 0.71f, 0.78f,  0.03f, 0.023f, 0.95f },
		{ 0.75f, 0.86f,  0.06f, 0.024f, 1.02f },
		{ 0.80f, 0.66f,  0.04f, 0.022f, 0.92f },
		{ 0.84f, 0.74f,  0.07f, 0.023f, 0.97f },
		{ 0.89f, 0.58f,  0.06f, 0.021f, 0.89f },
		{ 0.34f, 0.52f, -0.04f, 0.026f, 0.84f },
		{ 0.51f, 0.54f,  0.01f, 0.027f, 0.86f },
		{ 0.68f, 0.50f,  0.04f, 0.026f, 0.85f }
	} };

	const float invRes = 1.0f / static_cast<float>(resolution);
	for (std::uint32_t y = 0u; y < resolution; ++y) {
		const float v = (static_cast<float>(y) + 0.5f) * invRes;
		const float h = 1.0f - v; // 0 at ground root, 1 at top of card
		for (std::uint32_t x = 0u; x < resolution; ++x) {
			const float rawU = (static_cast<float>(x) + 0.5f) * invRes;
			// Pack twin tufts in left [0..0.5] and right [0.5..1.0] halves matching the 2-view GPU-baked atlas layout.
			const float u = (rawU < 0.5f) ? (rawU * 2.0f) : ((rawU - 0.5f) * 2.0f);

			float bestAlpha = 0.0f;
			float bestR = 0.34f;
			float bestG = 0.46f;
			float bestB = 0.24f;

			for (const BladeDef& b : kBlades) {
				if (h > b.tipHeight) {
					continue;
				}
				const float t = std::clamp(h / std::max(b.tipHeight, 0.05f), 0.0f, 1.0f);
				const float centerU = b.baseX + b.bendX * (t * t);
				const float halfW = b.halfWidth * (1.0f - 0.88f * std::pow(t, 1.25f));
				const float dist = std::abs(u - centerU);
				const float feather = 1.5f * invRes;
				if (dist <= halfW + feather) {
					const float cov = std::clamp((halfW + feather - dist) / std::max(feather * 2.0f, 1e-4f), 0.0f, 1.0f);
					if (cov > bestAlpha) {
						bestAlpha = cov;
						// Earthy root grading smoothly to natural Nordic meadow green tips
						const float r = (0.21f + 0.26f * t) * b.tint;
						const float g = (0.29f + 0.29f * t) * b.tint;
						const float bl = (0.14f + 0.16f * t) * b.tint;
						const float midRidge = 1.0f - 0.14f * std::clamp(dist / std::max(halfW, 1e-4f), 0.0f, 1.0f);
						bestR = r * midRidge;
						bestG = g * midRidge;
						bestB = bl * midRidge;
					}
				}
			}

			const std::size_t idx = (static_cast<std::size_t>(y) * resolution + x) * 4u;
			mip0.pixels[idx + 0u] = FloatToU8(bestR);
			mip0.pixels[idx + 1u] = FloatToU8(bestG);
			mip0.pixels[idx + 2u] = FloatToU8(bestB);
			mip0.pixels[idx + 3u] = FloatToU8(bestAlpha);
		}
	}

	FoliageMipOptions opts{};
	opts.alphaCutoff = 0.35f;
	opts.bc7Headroom = 0.02f;
	opts.dilationPasses = 8u;
	opts.transparentAlphaThreshold = 16u;
	opts.maxMipLevels = mipLevels;
	return GenerateCoveragePreservingMipChain(mip0, opts);
}

[[nodiscard]] GpuGrassBlade ConvertCachedBladeToGpu(const CachedGrassBlade& src) noexcept
{
	GpuGrassBlade dst{};
	dst.posX = std::isfinite(src.posX) ? src.posX : 0.0f;
	dst.posY = std::isfinite(src.posY) ? src.posY : 0.0f;
	dst.posZ = std::isfinite(src.posZ) ? src.posZ : 0.0f;
	dst.yawRad = std::isfinite(src.yawRad) ? src.yawRad : 0.0f;
	dst.scale = (std::isfinite(src.scale) && src.scale > 0.05f) ? std::clamp(src.scale, 0.25f, 3.0f) : 1.0f;

	const Vec3 n = Normalize(
		{
			std::isfinite(src.normalX) ? src.normalX : 0.0f,
			std::isfinite(src.normalY) ? src.normalY : 0.0f,
			std::isfinite(src.normalZ) ? std::max(src.normalZ, 0.05f) : 1.0f
		},
		{ 0.0f, 0.0f, 1.0f });
	const float bright = std::isfinite(src.tintBrightness) ? std::clamp(src.tintBrightness, 0.0f, 1.0f) : 1.0f;
	dst.packedNormalFade = PackBladeNormalBrightnessFade(n.x, n.y, bright, 1.0f);

	const std::uint32_t spFlags = (static_cast<std::uint32_t>(src.flags) | kBladeFlagFromCache) & 0xFFFFu;
	dst.speciesAndFlags = static_cast<std::uint32_t>(src.speciesIndex) | (spFlags << 16u);

	const std::uint32_t seedHash = HashU32(
		std::bit_cast<std::uint32_t>(dst.posX) ^ (std::bit_cast<std::uint32_t>(dst.posY) * 2654435761u));
	const std::uint32_t windSeed = seedHash & 0xFFu;
	dst.packedSeedTint = 0x00FFFFFFu | (windSeed << 24u);
	return dst;
}
} // namespace

GpuDistantGrassManager::~GpuDistantGrassManager()
{
	StopWorker();
}

void GpuDistantGrassManager::StopWorker()
{
	if (worker_.joinable()) {
		worker_.request_stop();
		queueCv_.notify_all();
		worker_.join();
	}
	std::scoped_lock lk(queueMutex_);
	speciesPrepareQueue_.clear();
	speciesReadyQueue_.clear();
	cachedCellLoadQueue_.clear();
	cachedCellReadyQueue_.clear();
}

void GpuDistantGrassManager::SetupResources()
{
	auto* device = globals::d3d::device;
	if (!device) {
		return;
	}

	const bool staticOk = CreateStaticPipelineResources(device);
	const bool bakeOk = CreateBakeResources(device);
	if (!bakeOk)
		ReleaseBakeTargets();
	const bool procOk = CreateProceduralBuffers(device);
	initialized_ = staticOk && bakeOk && procOk;

	logger::info(
		"[StreamLOD] M7 GpuDistantGrassManager SetupResources (ready={}, candidates={}, maxRenderedBlades={}, atlas={}x{}@{}max)",
		initialized_,
		kProceduralGridDim * kProceduralGridDim,
		kMaxRenderedBlades,
		atlasResolution_,
		atlasResolution_,
		kMaxAtlasSlices);
}

bool GpuDistantGrassManager::CreateStaticPipelineResources(ID3D11Device* device)
{
	if (!device) {
		return false;
	}

	try {
		if (!genParamsCB_) {
			genParamsCB_ = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<GrassGenParamsCB>(),
				"StreamLOD::GrassGenParamsCB");
		}
		if (!drawParamsCB_) {
			drawParamsCB_ = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<DistantGrassDrawParamsCB>(),
				"StreamLOD::DistantGrassDrawParamsCB");
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to create distant grass constant buffers");
		return false;
	}

	if (!depthWriteStdZ_) {
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, depthWriteStdZ_.put()))) {
			return false;
		}
		Util::SetResourceName(depthWriteStdZ_.get(), "StreamLOD::DistantGrassDepthStdZ");

		ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, depthWriteRevZ_.put()))) {
			return false;
		}
		Util::SetResourceName(depthWriteRevZ_.get(), "StreamLOD::DistantGrassDepthRevZ");
	}

	if (!rsDoubleSided_) {
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_NONE;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, rsDoubleSided_.put()))) {
			return false;
		}
		Util::SetResourceName(rsDoubleSided_.get(), "StreamLOD::DistantGrassRS");
	}

	if (!opaqueBlendState_) {
		D3D11_BLEND_DESC bs{};
		bs.IndependentBlendEnable = FALSE;
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, opaqueBlendState_.put()))) {
			return false;
		}
		Util::SetResourceName(opaqueBlendState_.get(), "StreamLOD::DistantGrassBlendOpaque");
	}

	if (!linearClampSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 1u;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, linearClampSampler_.put()))) {
			return false;
		}
		Util::SetResourceName(linearClampSampler_.get(), "StreamLOD::DistantGrassLinearClamp");
	}

	if (!anisoClampSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 4u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, anisoClampSampler_.put()))) {
			return false;
		}
		Util::SetResourceName(anisoClampSampler_.get(), "StreamLOD::DistantGrassAnisoClamp");
	}

	if (!fallbackNeutralWhiteSRV_) {
		fallbackNeutralWhiteSRV_ = CreateSolidWhiteSRV(device);
	}

	return genParamsCB_ && drawParamsCB_ &&
	       depthWriteStdZ_ && depthWriteRevZ_ &&
	       rsDoubleSided_ && opaqueBlendState_ &&
	       linearClampSampler_ && anisoClampSampler_ &&
	       fallbackNeutralWhiteSRV_;
}

void GpuDistantGrassManager::ReleaseBakeTargets()
{
	bakeColorRTV_ = nullptr;
	bakeColorSRV_ = nullptr;
	bakeColorTex_ = nullptr;
	bakeDepthDSV_ = nullptr;
	bakeDepthTex_ = nullptr;
	for (auto& s : bakeMipSRVs_) s = nullptr;
	for (auto& u : bakeMipUAVs_) u = nullptr;
	bakeMipTex_ = nullptr;
}

bool GpuDistantGrassManager::CreateBakeResources(ID3D11Device* device)
{
	if (!device) {
		return false;
	}

	try {
		if (!bakeParamsCB_) {
			bakeParamsCB_ = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<GrassBakeParamsCB>(),
				"StreamLOD::GrassBakeParamsCB");
		}
		if (!bakeMipGenCB_) {
			bakeMipGenCB_ = std::make_unique<ConstantBuffer>(
				ConstantBufferDesc<GrassMipGenParamsCB>(),
				"StreamLOD::GrassMipGenParamsCB");
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to create grass bake constant buffers");
		return false;
	}

	if (!bakeLinearWrapSampler_) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MipLODBias = -1.0f;
		sd.MaxAnisotropy = 8u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, bakeLinearWrapSampler_.put())) || !bakeLinearWrapSampler_) {
			return false;
		}
		Util::SetResourceName(bakeLinearWrapSampler_.get(), "StreamLOD::GrassBakeLinearWrap");
	}

	if (!bakeColorTex_) {
		D3D11_TEXTURE2D_DESC td{};
		td.Width = atlasResolution_ * 2u;
		td.Height = atlasResolution_ * 2u;
		td.MipLevels = 1u;
		td.ArraySize = 1u;
		td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		td.SampleDesc.Count = 1u;
		td.Usage = D3D11_USAGE_DEFAULT;
		td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
		if (FAILED(device->CreateTexture2D(&td, nullptr, bakeColorTex_.put())) || !bakeColorTex_) {
			return false;
		}
		Util::SetResourceName(bakeColorTex_.get(), "StreamLOD::GrassBakeColorRT");
		if (FAILED(device->CreateRenderTargetView(bakeColorTex_.get(), nullptr, bakeColorRTV_.put())) || !bakeColorRTV_) {
			return false;
		}
		Util::SetResourceName(bakeColorRTV_.get(), "StreamLOD::GrassBakeColorRTV");
		if (FAILED(device->CreateShaderResourceView(bakeColorTex_.get(), nullptr, bakeColorSRV_.put())) || !bakeColorSRV_) {
			return false;
		}
		Util::SetResourceName(bakeColorSRV_.get(), "StreamLOD::GrassBakeColorSRV");
	}

	if (!bakeDepthTex_) {
		D3D11_TEXTURE2D_DESC dd{};
		dd.Width = atlasResolution_ * 2u;
		dd.Height = atlasResolution_ * 2u;
		dd.MipLevels = 1u;
		dd.ArraySize = 1u;
		dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
		dd.SampleDesc.Count = 1u;
		dd.Usage = D3D11_USAGE_DEFAULT;
		dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
		if (FAILED(device->CreateTexture2D(&dd, nullptr, bakeDepthTex_.put())) || !bakeDepthTex_) {
			return false;
		}
		Util::SetResourceName(bakeDepthTex_.get(), "StreamLOD::GrassBakeDepthDS");
		if (FAILED(device->CreateDepthStencilView(bakeDepthTex_.get(), nullptr, bakeDepthDSV_.put())) || !bakeDepthDSV_) {
			return false;
		}
		Util::SetResourceName(bakeDepthDSV_.get(), "StreamLOD::GrassBakeDepthDSV");
	}

	if (!bakeMipTex_) {
		D3D11_TEXTURE2D_DESC md{};
		md.Width = atlasResolution_;
		md.Height = atlasResolution_;
		md.MipLevels = atlasMipLevels_;
		md.ArraySize = 1u;
		md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		md.SampleDesc.Count = 1u;
		md.Usage = D3D11_USAGE_DEFAULT;
		md.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		if (FAILED(device->CreateTexture2D(&md, nullptr, bakeMipTex_.put())) || !bakeMipTex_) {
			return false;
		}
		Util::SetResourceName(bakeMipTex_.get(), "StreamLOD::GrassBakeMipChain");
		for (std::uint32_t m = 0u; m < atlasMipLevels_; ++m) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			srvd.Texture2D.MostDetailedMip = m;
			srvd.Texture2D.MipLevels = 1u;
			if (FAILED(device->CreateShaderResourceView(bakeMipTex_.get(), &srvd, bakeMipSRVs_[m].put()))) {
				return false;
			}
			Util::SetResourceName(bakeMipSRVs_[m].get(), "StreamLOD::GrassBakeMipSRVs");
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
			uavd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavd.Texture2D.MipSlice = m;
			if (FAILED(device->CreateUnorderedAccessView(bakeMipTex_.get(), &uavd, bakeMipUAVs_[m].put()))) {
				return false;
			}
			Util::SetResourceName(bakeMipUAVs_[m].get(), "StreamLOD::GrassBakeMipUAVs");
		}
	}

	return bakeParamsCB_ && bakeMipGenCB_ && bakeLinearWrapSampler_ &&
	       bakeColorRTV_ && bakeColorSRV_ && bakeDepthDSV_ && bakeMipTex_;
}

bool GpuDistantGrassManager::CreateProceduralBuffers(ID3D11Device* device)
{
	if (!device) {
		return false;
	}

	try {
		if (!renderedBladesBuf_) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = kMaxRenderedBlades * static_cast<UINT>(sizeof(GpuGrassBlade));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassBlade);
			renderedBladesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::DistantGrassBlades");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = kMaxRenderedBlades;
			renderedBladesBuf_->CreateSRV(srvd);

			D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
			uavd.Format = DXGI_FORMAT_UNKNOWN;
			uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavd.Buffer.FirstElement = 0u;
			uavd.Buffer.NumElements = kMaxRenderedBlades;
			renderedBladesBuf_->CreateUAV(uavd);
		}

		if (!indirectArgsBuf_ || !instanceCountUAV_) {
			instanceCountUAV_ = nullptr;
			indirectArgsBuf_.reset();

			DrawInstancedIndirectArgs initArgs{};
			initArgs.vertexCountPerInstance = 12u; // 2 crossed quads = 4 triangles = 12 vertices
			initArgs.instanceCount = 0u;
			initArgs.startVertexLocation = 0u;
			initArgs.startInstanceLocation = 0u;

			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = sizeof(DrawInstancedIndirectArgs);
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
			bd.MiscFlags = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
			D3D11_SUBRESOURCE_DATA initData{ &initArgs, 0u, 0u };
			indirectArgsBuf_ = std::make_unique<Buffer>(bd, &initData, "StreamLOD::DistantGrassIndirectArgs");

			// Raw views start on a 16-byte boundary. The first four words
			// are indirect arguments and the fifth tracks procedural coverage.
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
			uavd.Format = DXGI_FORMAT_R32_TYPELESS;
			uavd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavd.Buffer.FirstElement = 0u;
			uavd.Buffer.NumElements = sizeof(DrawInstancedIndirectArgs) / sizeof(std::uint32_t);
			uavd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			if (FAILED(device->CreateUnorderedAccessView(
					indirectArgsBuf_->resource.get(),
					&uavd,
					instanceCountUAV_.put())) ||
				!instanceCountUAV_) {
				indirectArgsBuf_.reset();
				return false;
			}
			Util::SetResourceName(instanceCountUAV_.get(), "StreamLOD::DistantGrassInstanceCountUAV");
		}

		for (std::size_t i = 0u; i < countReadbackBufs_.size(); ++i) {
			if (!countReadbackBufs_[i]) {
				D3D11_BUFFER_DESC rbd{};
				rbd.ByteWidth = sizeof(DrawInstancedIndirectArgs);
				rbd.Usage = D3D11_USAGE_STAGING;
				rbd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				if (SUCCEEDED(device->CreateBuffer(&rbd, nullptr, countReadbackBufs_[i].put())) && countReadbackBufs_[i]) {
					Util::SetResourceName(countReadbackBufs_[i].get(), "StreamLOD::DistantGrassCountReadback");
					countCopied_[i].Create(device);
				}
			}
		}
		readbackWriteIdx_ = 0u;
		readbackPrimed_ = false;
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to allocate procedural grass GPU buffers");
		renderedBladesBuf_.reset();
		indirectArgsBuf_.reset();
		instanceCountUAV_ = nullptr;
		return false;
	}

	return renderedBladesBuf_ != nullptr && indirectArgsBuf_ != nullptr && instanceCountUAV_ != nullptr;
}

void GpuDistantGrassManager::ClearPixelShaderCache()
{
	if (grassPSDeferred_) {
		grassPSDeferred_->Release();
		grassPSDeferred_ = nullptr;
	}
	if (grassPSForward_) {
		grassPSForward_->Release();
		grassPSForward_ = nullptr;
	}
}

void GpuDistantGrassManager::ClearShaderCache()
{
	if (generateCS_) {
		generateCS_->Release();
		generateCS_ = nullptr;
	}
	if (cullCachedCS_) {
		cullCachedCS_->Release();
		cullCachedCS_ = nullptr;
	}
	if (grassVS_) {
		grassVS_->Release();
		grassVS_ = nullptr;
	}
	if (bakeVS_) {
		bakeVS_->Release();
		bakeVS_ = nullptr;
	}
	if (bakePS_) {
		bakePS_->Release();
		bakePS_ = nullptr;
	}
	if (bakeMipCS_) {
		bakeMipCS_->Release();
		bakeMipCS_ = nullptr;
	}
	ClearPixelShaderCache();
}

void GpuDistantGrassManager::Release()
{
	StopWorker();
	ClearShaderCache();

	atlasSRV_ = nullptr;
	atlasTex_ = nullptr;
	atlasSliceCapacity_ = 0u;
	nextAtlasSlice_ = 1u;
	modelKeyToSlice_.clear();

	ReleaseBakeTargets();
	bakeParamsCB_.reset();
	bakeMipGenCB_.reset();
	bakeLinearWrapSampler_ = nullptr;

	speciesMetaCPU_.clear();
	speciesMetaDirty_ = false;
	speciesMetaBuf_.reset();
	materialLutBuf_.reset();
	terrainLayerCount_ = 0u;

	waterHeightSRV_ = nullptr;
	buildingMaskSRV_ = nullptr;
	buildingMaskTex_ = nullptr;
	buildingFootprintsRasterized_ = 0u;

	instanceCountUAV_ = nullptr;
	indirectArgsBuf_.reset();
	renderedBladesBuf_.reset();
	countCopied_ = {};
	for (auto& rb : countReadbackBufs_) {
		rb = nullptr;
	}
	readbackWriteIdx_ = 0u;
	readbackPrimed_ = false;
	speciesDescsCPU_.clear();
	speciesQueuedFlags_.clear();

	cachedBladesBuf_.reset();
	activeCachedSlotsBuf_.reset();
	for (CachedCellSlot& slot : cachedSlots_) {
		slot = {};
	}
	cachedCellState_.clear();
	cachedCellsResidentCount_ = 0u;
	cachedBladesResidentCount_ = 0u;
	cachedCellLoader_ = nullptr;

	genParamsCB_.reset();
	drawParamsCB_.reset();
	depthWriteStdZ_ = nullptr;
	depthWriteRevZ_ = nullptr;
	rsDoubleSided_ = nullptr;
	opaqueBlendState_ = nullptr;
	linearClampSampler_ = nullptr;
	anisoClampSampler_ = nullptr;
	fallbackNeutralWhiteSRV_ = nullptr;

	vfs_.reset();
	pbrCatalog_.reset();
	worldReady_ = false;
	activeWorldspaceId_ = kInvalidFormId;
	speciesResident_.store(0u, std::memory_order_relaxed);
	usedCachedMode_.store(false, std::memory_order_relaxed);
	lastDrawCalls_.store(0u, std::memory_order_relaxed);
	lastEmittedBlades_.store(0u, std::memory_order_relaxed);
	proceduralBlades_.store(0u, std::memory_order_relaxed);
	initialized_ = false;
}

ID3D11ComputeShader* GpuDistantGrassManager::GetGenerateCS()
{
	if (!generateCS_) {
		generateCS_ = static_cast<ID3D11ComputeShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", {}, "cs_5_0"));
		if (!generateCS_) {
			logger::error("[StreamLOD] M7 Failed to compile GenerateDistantGrass.cs.hlsl (procedural)");
		}
	}
	return generateCS_;
}

ID3D11ComputeShader* GpuDistantGrassManager::GetCullCachedCS()
{
	if (!cullCachedCS_) {
		const std::vector<std::pair<const char*, const char*>> defines{ { "CULL_CACHED_BLADES", "1" } };
		cullCachedCS_ = static_cast<ID3D11ComputeShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", defines, "cs_5_0"));
		if (!cullCachedCS_) {
			logger::error("[StreamLOD] M7 Failed to compile GenerateDistantGrass.cs.hlsl (CULL_CACHED_BLADES)");
		}
	}
	return cullCachedCS_;
}

ID3D11VertexShader* GpuDistantGrassManager::GetGrassVS()
{
	if (!grassVS_) {
		std::vector<std::pair<const char*, const char*>> defines;
		host::AppendHostShaderDefines(defines, false, false);
		grassVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", defines, "vs_5_0"));
		if (!grassVS_) {
			logger::error("[StreamLOD] M7 Failed to compile DistantGrass.hlsl (vs_5_0)");
		}
	}
	return grassVS_;
}

ID3D11PixelShader* GpuDistantGrassManager::GetGrassPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? grassPSDeferred_ : grassPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		host::AppendGrassShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", defines, "ps_5_0"));
		if (!slot) {
			logger::error(
				"[StreamLOD] M7 Failed to compile DistantGrass.hlsl (ps_5_0, deferred={}, reverseZ={})",
				deferredPass,
				reverseZ);
		}
	}
	return slot;
}

ID3D11VertexShader* GpuDistantGrassManager::GetBakeVS()
{
	if (!bakeVS_) {
		bakeVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", {}, "vs_5_0"));
		if (!bakeVS_) {
			logger::error("[StreamLOD] M7 Failed to compile BakeGrassCard.hlsl (vs_5_0)");
		}
	}
	return bakeVS_;
}

ID3D11PixelShader* GpuDistantGrassManager::GetBakePS()
{
	if (!bakePS_) {
		bakePS_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", {}, "ps_5_0"));
		if (!bakePS_) {
			logger::error("[StreamLOD] M7 Failed to compile BakeGrassCard.hlsl (ps_5_0)");
		}
	}
	return bakePS_;
}

ID3D11ComputeShader* GpuDistantGrassManager::GetBakeMipCS()
{
	if (!bakeMipCS_) {
		const std::vector<std::pair<const char*, const char*>> defines{ { "CSHADER", "1" } };
		bakeMipCS_ = static_cast<ID3D11ComputeShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", defines, "cs_5_0"));
		if (!bakeMipCS_) {
			logger::error("[StreamLOD] M7 Failed to compile BakeGrassCard.hlsl (cs_5_0)");
		}
	}
	return bakeMipCS_;
}

bool GpuDistantGrassManager::BakeSpeciesNifToSlice(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	const ReadySpeciesUpload& job,
	std::uint32_t targetSlice,
	std::uint32_t& materialFlags)
{
	if (!device || !ctx || !atlasTex_ || !bakeColorRTV_ || !bakeColorSRV_ || !bakeDepthDSV_ || !bakeMipTex_ ||
		targetSlice >= atlasSliceCapacity_ || job.bakeSubmeshes.empty() || !job.modelBounds.IsValid()) {
		return false;
	}

	ID3D11VertexShader* vs = GetBakeVS();
	ID3D11PixelShader* ps = GetBakePS();
	ID3D11ComputeShader* mipCS = GetBakeMipCS();
	if (!vs || !ps || !mipCS) {
		return false;
	}

	const float sizeX = std::max(job.modelBounds.max.x - job.modelBounds.min.x, 1.0f);
	const float sizeY = std::max(job.modelBounds.max.y - job.modelBounds.min.y, 1.0f);
	const float sizeZ = std::max(job.modelBounds.max.z - job.modelBounds.min.z, 1.0f);
	const float halfW = std::max(sizeX, sizeY) * 0.52f;
	const float halfD = std::max({ sizeX, sizeY, sizeZ }) * 0.65f;

	host::ScopedD3D11StateGuard guard(ctx);

	const float clearZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->ClearRenderTargetView(bakeColorRTV_.get(), clearZero);
	ctx->ClearDepthStencilView(bakeDepthDSV_.get(), D3D11_CLEAR_DEPTH, 1.0f, 0u);

	ID3D11RenderTargetView* rtvs[1]{ bakeColorRTV_.get() };
	ctx->OMSetRenderTargets(1u, rtvs, bakeDepthDSV_.get());

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	ctx->OMSetBlendState(opaqueBlendState_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(depthWriteStdZ_.get(), 0u);
	ctx->RSSetState(rsDoubleSided_.get());
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	ctx->VSSetShader(vs, nullptr, 0);
	ctx->PSSetShader(ps, nullptr, 0);
	ID3D11Buffer* bakeCB[1]{ bakeParamsCB_->CB() };
	ctx->VSSetConstantBuffers(0, 1, bakeCB);
	ctx->PSSetConstantBuffers(0, 1, bakeCB);
	ID3D11SamplerState* bakeSampler = bakeLinearWrapSampler_.get();
	ctx->PSSetSamplers(0, 1, &bakeSampler);

	const float halfRes = static_cast<float>(atlasResolution_);
	const float fullRes = static_cast<float>(atlasResolution_ * 2u);
	const D3D11_VIEWPORT viewports[2]{
		{ 0.0f,    0.0f, halfRes, fullRes, 0.0f, 1.0f }, // 0 deg front silhouette
		{ halfRes, 0.0f, halfRes, fullRes, 0.0f, 1.0f }  // 90 deg side silhouette
	};
	constexpr float kViewRight[2][2]{ { 1.0f, 0.0f }, { 0.0f, 1.0f } };
	constexpr float kViewFwd[2][2]{   { 0.0f, 1.0f }, { -1.0f, 0.0f } };

	float threshold = kDefaultComplexGrassThreshold;
#if __has_include("Features/GrassLighting.h")
	if (globals::features::grassLighting.loaded)
		threshold = globals::features::grassLighting.settings.ComplexGrassThreshold;
#endif
	bool drewAny = false;
	for (const GrassBakeSubmeshCpu& sm : job.bakeSubmeshes) {
		if (sm.vertices.empty() || sm.indices.size() < 3u) {
			continue;
		}

		winrt::com_ptr<ID3D11ShaderResourceView> diffSRV = !sm.diffuseDdsBytes.empty() ? CreateGrassBakeSrvFromDdsBytes(device, sm.diffuseDdsBytes, sm.isTruePbr, threshold, materialFlags) : nullptr;
		if (!diffSRV) {
			continue;
		}

		D3D11_BUFFER_DESC vbd{};
		vbd.ByteWidth = static_cast<UINT>(sm.vertices.size() * sizeof(NifVertex));
		vbd.Usage = D3D11_USAGE_IMMUTABLE;
		vbd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		vbd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		vbd.StructureByteStride = sizeof(NifVertex);
		D3D11_SUBRESOURCE_DATA vinit{ sm.vertices.data(), 0u, 0u };
		winrt::com_ptr<ID3D11Buffer> vb;
		if (FAILED(device->CreateBuffer(&vbd, &vinit, vb.put())) || !vb) {
			continue;
		}
		Util::SetResourceName(vb.get(), "StreamLOD::GrassBakeVertices");
		D3D11_SHADER_RESOURCE_VIEW_DESC vsrvd{};
		vsrvd.Format = DXGI_FORMAT_UNKNOWN;
		vsrvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		vsrvd.Buffer.FirstElement = 0u;
		vsrvd.Buffer.NumElements = static_cast<UINT>(sm.vertices.size());
		winrt::com_ptr<ID3D11ShaderResourceView> vbSRV;
		if (FAILED(device->CreateShaderResourceView(vb.get(), &vsrvd, vbSRV.put())) || !vbSRV) {
			continue;
		}
		Util::SetResourceName(vbSRV.get(), "StreamLOD::GrassBakeVerticesSRV");

		D3D11_BUFFER_DESC ibd{};
		ibd.ByteWidth = static_cast<UINT>(sm.indices.size() * sizeof(std::uint32_t));
		ibd.Usage = D3D11_USAGE_IMMUTABLE;
		ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
		D3D11_SUBRESOURCE_DATA iinit{ sm.indices.data(), 0u, 0u };
		winrt::com_ptr<ID3D11Buffer> ib;
		if (FAILED(device->CreateBuffer(&ibd, &iinit, ib.put())) || !ib) {
			continue;
		}
		Util::SetResourceName(ib.get(), "StreamLOD::GrassBakeIndices");

		ID3D11ShaderResourceView* vsSRVs[1]{ vbSRV.get() };
		ID3D11ShaderResourceView* psSRVs[1]{ diffSRV.get() };
		ctx->VSSetShaderResources(0, 1, vsSRVs);
		ctx->PSSetShaderResources(0, 1, psSRVs);
		ctx->IASetIndexBuffer(ib.get(), DXGI_FORMAT_R32_UINT, 0u);

		const std::uint32_t bFlags =
			(sm.alphaTestEnabled ? kGrassBakeFlagAlphaTest : 0u) |
			(sm.vertexColorsEnabled ? kGrassBakeFlagVertexColors : 0u) |
			(sm.isTruePbr ? kGrassBakeFlagTruePbr : 0u);

		for (int vIdx = 0; vIdx < 2; ++vIdx) {
			GrassBakeParamsCB cb{};
			cb.boundsMinAndCutoff[0] = job.modelBounds.min.x;
			cb.boundsMinAndCutoff[1] = job.modelBounds.min.y;
			cb.boundsMinAndCutoff[2] = job.modelBounds.min.z;
			cb.boundsMinAndCutoff[3] = std::clamp(sm.alphaCutoff, 0.15f, 0.65f);
			cb.boundsSizeAndFlags[0] = sizeX;
			cb.boundsSizeAndFlags[1] = sizeY;
			cb.boundsSizeAndFlags[2] = sizeZ;
			cb.boundsSizeAndFlags[3] = std::bit_cast<float>(bFlags);
			cb.viewRight[0] = kViewRight[vIdx][0];
			cb.viewRight[1] = kViewRight[vIdx][1];
			cb.complexGrassThreshold = threshold;
			cb.halfWidth = halfW;
			cb.viewFwdAndHalfD[0] = kViewFwd[vIdx][0];
			cb.viewFwdAndHalfD[1] = kViewFwd[vIdx][1];
			cb.viewFwdAndHalfD[2] = 0.0f;
			cb.viewFwdAndHalfD[3] = halfD;
			cb.uvScaleOffset[0] = sm.uvScale[0];
			cb.uvScaleOffset[1] = sm.uvScale[1];
			cb.uvScaleOffset[2] = sm.uvOffset[0];
			cb.uvScaleOffset[3] = sm.uvOffset[1];
			bakeParamsCB_->Update(cb);

			ctx->RSSetViewports(1u, &viewports[vIdx]);
			ctx->DrawIndexed(static_cast<UINT>(sm.indices.size()), 0u, 0);
		}
		drewAny = true;
	}

	// Unbind RTV/DSV before reading bakeColorSRV_ in compute mipgen.
	ID3D11RenderTargetView* nullRtv[1]{ nullptr };
	ctx->OMSetRenderTargets(1u, nullRtv, nullptr);
	ID3D11ShaderResourceView* nullSrv1[1]{ nullptr };
	ctx->VSSetShaderResources(0, 1, nullSrv1);
	ctx->PSSetShaderResources(0, 1, nullSrv1);

	if (!drewAny) {
		return false;
	}

	// Resolve the supersampled views, then reduce each half independently.
	ctx->CSSetShader(mipCS, nullptr, 0);
	ID3D11Buffer* mipCB[1]{ bakeMipGenCB_->CB() };
	ctx->CSSetConstantBuffers(0, 1, mipCB);

	for (std::uint32_t m = 0u; m < atlasMipLevels_; ++m) {
		const std::uint32_t dstDim = std::max(1u, atlasResolution_ >> m);
		const std::uint32_t srcDim = (m == 0u) ? atlasResolution_ * 2u : std::max(1u, atlasResolution_ >> (m - 1u));
		ID3D11ShaderResourceView* srcSRV = (m == 0u) ? bakeColorSRV_.get() : bakeMipSRVs_[m - 1u].get();
		ID3D11UnorderedAccessView* dstUAV = bakeMipUAVs_[m].get();

		GrassMipGenParamsCB mcb{};
		mcb.srcSize[0] = srcDim;
		mcb.srcSize[1] = srcDim;
		mcb.dstSize[0] = dstDim;
		mcb.dstSize[1] = dstDim;
		mcb.alphaScale = (m == 0u) ? 1.00f : 1.06f;
		mcb.clampHalfFlag = (dstDim >= 2u) ? 1u : 0u;
		mcb.edgeBleedFlag = (m == 0u) ? 1u : 0u;
		bakeMipGenCB_->Update(mcb);

		ctx->CSSetShaderResources(0, 1, &srcSRV);
		ctx->CSSetUnorderedAccessViews(0, 1, &dstUAV, nullptr);
		const UINT groups = (dstDim + 7u) / 8u;
		ctx->Dispatch(groups, groups, 1u);

		ID3D11UnorderedAccessView* nullUav[1]{ nullptr };
		ctx->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
		ctx->CSSetShaderResources(0, 1, nullSrv1);
	}
	ctx->CSSetShader(nullptr, nullptr, 0);

	// Copy all 9 baked mips directly on GPU into atlasTex_ slice targetSlice (zero CPU stall!).
	for (std::uint32_t m = 0u; m < atlasMipLevels_; ++m) {
		const UINT dstSubres = D3D11CalcSubresource(m, targetSlice, atlasMipLevels_);
		ctx->CopySubresourceRegion(atlasTex_.get(), dstSubres, 0u, 0u, 0u, bakeMipTex_.get(), m, nullptr);
	}
	return true;
}

bool GpuDistantGrassManager::AllocateSpeciesAtlas(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	std::uint32_t sliceCapacity)
{
	atlasSRV_ = nullptr;
	atlasTex_ = nullptr;
	atlasSliceCapacity_ = 0u;
	nextAtlasSlice_ = 1u;
	modelKeyToSlice_.clear();

	if (!device || !ctx) {
		return false;
	}

	const std::uint32_t clampedSlices = std::clamp(sliceCapacity, 2u, kMaxAtlasSlices);
	const auto fallbackChain = BuildProceduralFallbackGrassMipChain(atlasResolution_, atlasMipLevels_);
	if (fallbackChain.size() < atlasMipLevels_) {
		return false;
	}

	D3D11_TEXTURE2D_DESC td{};
	td.Width = atlasResolution_;
	td.Height = atlasResolution_;
	td.MipLevels = atlasMipLevels_;
	td.ArraySize = clampedSlices;
	td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_DEFAULT;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	if (FAILED(device->CreateTexture2D(&td, nullptr, atlasTex_.put())) || !atlasTex_) {
		logger::error("[StreamLOD] M7 Failed to create grass species Texture2DArray ({} slices)", clampedSlices);
		return false;
	}
	Util::SetResourceName(atlasTex_.get(), "StreamLOD::DistantGrassSpeciesAtlas");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
	srvd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	srvd.Texture2DArray.MostDetailedMip = 0u;
	srvd.Texture2DArray.MipLevels = atlasMipLevels_;
	srvd.Texture2DArray.FirstArraySlice = 0u;
	srvd.Texture2DArray.ArraySize = clampedSlices;

	if (FAILED(device->CreateShaderResourceView(atlasTex_.get(), &srvd, atlasSRV_.put())) || !atlasSRV_) {
		atlasTex_ = nullptr;
		return false;
	}
	Util::SetResourceName(atlasSRV_.get(), "StreamLOD::DistantGrassSpeciesAtlasSRV");

	// Only slice zero is referenced until all mips of a real slice have been copied.
	for (std::uint32_t mip = 0u; mip < atlasMipLevels_; ++mip) {
		const auto& image = fallbackChain[mip];
		ctx->UpdateSubresource(atlasTex_.get(), mip, nullptr, image.pixels.data(), image.width * 4u, 0u);
	}
	atlasSliceCapacity_ = clampedSlices;
	return true;
}

bool GpuDistantGrassManager::RasterizeBuildingMask(
	ID3D11Device* device,
	const DistantGrassWorldInput& input)
{
	waterHeightSRV_ = nullptr;
	buildingMaskSRV_ = nullptr;
	buildingMaskTex_ = nullptr;
	buildingFootprintsRasterized_ = 0u;

	if (!device || !input.context || !input.context->world)
		return false;
	const auto& world = *input.context;
	const CellCoord origin = WorldToCell(input.atlasMinX, input.atlasMinY);
	const auto cellsX = static_cast<UINT>(input.atlasExtentX * kInvCellSize);
	const auto cellsY = static_cast<UINT>(input.atlasExtentY * kInvCellSize);
	if (!cellsX || !cellsY || cellsX > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
		cellsY > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION)
		return false;
	std::vector<float> water(static_cast<size_t>(cellsX) * cellsY, world.world->defaultWaterHeight);
	for (const auto& [coord, cell] : world.cells) {
		const auto x = static_cast<UINT>(coord.x - origin.x);
		const auto y = static_cast<UINT>(coord.y - origin.y);
		if (x < cellsX && y < cellsY)
			water[static_cast<size_t>(y) * cellsX + x] = cell.water;
	}
	D3D11_TEXTURE2D_DESC wd{};
	wd.Width = cellsX;
	wd.Height = cellsY;
	wd.MipLevels = wd.ArraySize = wd.SampleDesc.Count = 1u;
	wd.Format = DXGI_FORMAT_R32_FLOAT;
	wd.Usage = D3D11_USAGE_IMMUTABLE;
	wd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	D3D11_SUBRESOURCE_DATA waterData{ water.data(), cellsX * static_cast<UINT>(sizeof(float)), 0u };
	winrt::com_ptr<ID3D11Texture2D> waterTex;
	if (FAILED(device->CreateTexture2D(&wd, &waterData, waterTex.put())))
		return false;
	Util::SetResourceName(waterTex.get(), "StreamLOD::GrassCellWater");
	if (FAILED(device->CreateShaderResourceView(waterTex.get(), nullptr, waterHeightSRV_.put())))
		return false;
	Util::SetResourceName(waterHeightSRV_.get(), "StreamLOD::GrassCellWaterSRV");
	if (world.footprints.empty())
		return true;

	const float extentX = std::max(1.0f, input.atlasExtentX);
	const float extentY = std::max(1.0f, input.atlasExtentY);
	const std::uint32_t maskW = std::clamp(
		static_cast<std::uint32_t>(std::ceil(extentX / kBuildingMaskTexelWorldUnits)),
		1u,
		kMaxBuildingMaskDim);
	const std::uint32_t maskH = std::clamp(
		static_cast<std::uint32_t>(std::ceil(extentY / kBuildingMaskTexelWorldUnits)),
		1u,
		kMaxBuildingMaskDim);

	std::vector<std::uint8_t> mask(static_cast<std::size_t>(maskW) * maskH, 0u);

	const float invExtentX = 1.0f / extentX;
	const float invExtentY = 1.0f / extentY;
	const float fW = static_cast<float>(maskW);
	const float fH = static_cast<float>(maskH);
	std::uint32_t rasterized = 0u;

	// Expand along the OBB axes by the projected half-texel, so thin
	// diagonal walls survive rasterization even on a capped world mask.
	const float dx = extentX / fW;
	const float dy = extentY / fH;
	for (const auto& fp : world.footprints) {
		auto maskOptions = input.options;
		maskOptions.exclusionPadding += 0.5f * std::max(
												   std::abs(fp.axis.x) * dx + std::abs(fp.axis.y) * dy,
												   std::abs(fp.axis.y) * dx + std::abs(fp.axis.x) * dy);
		const Vec2 reach = fp.Reach(maskOptions.exclusionPadding);
		const float u0 = (fp.center.x - reach.x - input.atlasMinX) * invExtentX;
		const float u1 = (fp.center.x + reach.x - input.atlasMinX) * invExtentX;
		const float v0 = (fp.center.y - reach.y - input.atlasMinY) * invExtentY;
		const float v1 = (fp.center.y + reach.y - input.atlasMinY) * invExtentY;
		if (u1 < 0.0f || u0 > 1.0f || v1 < 0.0f || v0 > 1.0f) {
			continue;
		}

		const auto tx0 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(u0 * fW)), 0, static_cast<int>(maskW) - 1));
		const auto tx1 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(u1 * fW)), 0, static_cast<int>(maskW) - 1));
		const auto ty0 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(v0 * fH)), 0, static_cast<int>(maskH) - 1));
		const auto ty1 = static_cast<std::uint32_t>(std::clamp(static_cast<int>(std::floor(v1 * fH)), 0, static_cast<int>(maskH) - 1));

		for (auto ty = ty0; ty <= ty1; ++ty) {
			const float wy = input.atlasMinY + (static_cast<float>(ty) + 0.5f) * dy;
			for (auto tx = tx0; tx <= tx1; ++tx) {
				auto& pixel = mask[static_cast<std::size_t>(ty) * maskW + tx];
				if (pixel)
					continue;
				const float wx = input.atlasMinX + (static_cast<float>(tx) + 0.5f) * dx;
				const auto z = world.HeightAt(wx, wy);
				if (z && fp.Intersects({ wx, wy, *z }, maskOptions))
					pixel = 255u;
			}
		}
		++rasterized;
	}

	D3D11_TEXTURE2D_DESC td{};
	td.Width = maskW;
	td.Height = maskH;
	td.MipLevels = 1u;
	td.ArraySize = 1u;
	td.Format = DXGI_FORMAT_R8_UNORM;
	td.SampleDesc.Count = 1u;
	td.Usage = D3D11_USAGE_IMMUTABLE;
	td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	D3D11_SUBRESOURCE_DATA init{ mask.data(), maskW, maskW * maskH };
	if (FAILED(device->CreateTexture2D(&td, &init, buildingMaskTex_.put())) || !buildingMaskTex_) {
		logger::error("[StreamLOD] M7 Failed to create building exclusion mask ({}x{})", maskW, maskH);
		return false;
	}
	Util::SetResourceName(buildingMaskTex_.get(), "StreamLOD::DistantGrassBuildingMask");

	if (FAILED(device->CreateShaderResourceView(buildingMaskTex_.get(), nullptr, buildingMaskSRV_.put())) || !buildingMaskSRV_) {
		buildingMaskTex_ = nullptr;
		return false;
	}
	Util::SetResourceName(buildingMaskSRV_.get(), "StreamLOD::DistantGrassBuildingMaskSRV");

	buildingFootprintsRasterized_ = rasterized;
	return true;
}

bool GpuDistantGrassManager::EnsureCachedRingBuffer(ID3D11Device* device)
{
	if (!device) {
		return false;
	}
	if (cachedBladesBuf_ && activeCachedSlotsBuf_) {
		return true;
	}

	try {
		if (!cachedBladesBuf_) {
			constexpr std::uint32_t totalBlades = kMaxCachedCells * kMaxBladesPerCachedCell;
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = totalBlades * static_cast<UINT>(sizeof(GpuGrassBlade));
			bd.Usage = D3D11_USAGE_DEFAULT;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassBlade);
			cachedBladesBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::DistantGrassCachedBlades");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = totalBlades;
			cachedBladesBuf_->CreateSRV(srvd);
		}

		if (!activeCachedSlotsBuf_) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = kMaxCachedCells * static_cast<UINT>(sizeof(GpuActiveCachedSlot));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuActiveCachedSlot);
			activeCachedSlotsBuf_ = std::make_unique<Buffer>(bd, nullptr, "StreamLOD::DistantGrassActiveCachedSlots");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = kMaxCachedCells;
			activeCachedSlotsBuf_->CreateSRV(srvd);
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to allocate NGIO .cgid cached grass ring buffer");
		cachedBladesBuf_.reset();
		activeCachedSlotsBuf_.reset();
		return false;
	}

	return cachedBladesBuf_ != nullptr && activeCachedSlotsBuf_ != nullptr;
}

void GpuDistantGrassManager::SetCellLoader(CachedCellLoaderFn loader)
{
	cellGeneration_.fetch_add(1u, std::memory_order_acq_rel);
	{
		std::scoped_lock lk(queueMutex_);
		cachedCellLoadQueue_.clear();
		cachedCellReadyQueue_.clear();
	}
	for (CachedCellSlot& slot : cachedSlots_) {
		slot = {};
	}
	cachedCellState_.clear();
	cachedCellsResidentCount_ = 0u;
	cachedBladesResidentCount_ = 0u;
	cachedCellLoader_ = loader ? std::make_shared<const CachedCellLoaderFn>(std::move(loader)) : nullptr;
	if (cachedCellLoader_ && !worker_.joinable())
		worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
}

void GpuDistantGrassManager::RetryMissingCells()
{
	std::erase_if(cachedCellState_, [](const auto& entry) { return entry.second == -2; });
}

void GpuDistantGrassManager::EndWorldspace()
{
	generation_.fetch_add(1u, std::memory_order_acq_rel);
	SetCellLoader({});
	{
		std::scoped_lock lk(queueMutex_);
		speciesPrepareQueue_.clear();
		speciesReadyQueue_.clear();
	}
	vfs_.reset();
	pbrCatalog_.reset();
	cachedBladesBuf_.reset();
	activeCachedSlotsBuf_.reset();
	speciesDescsCPU_.clear();
	speciesQueuedFlags_.clear();
	worldReady_ = false;
	activeWorldspaceId_ = kInvalidFormId;
	atlasSRV_ = nullptr;
	atlasTex_ = nullptr;
	atlasSliceCapacity_ = 0u;
	nextAtlasSlice_ = 1u;
	modelKeyToSlice_.clear();

	speciesMetaCPU_.clear();
	speciesMetaDirty_ = false;
	speciesMetaBuf_.reset();
	materialLutBuf_.reset();
	terrainLayerCount_ = 0u;

	waterHeightSRV_ = nullptr;
	buildingMaskSRV_ = nullptr;
	buildingMaskTex_ = nullptr;
	buildingFootprintsRasterized_ = 0u;

	speciesResident_.store(0u, std::memory_order_relaxed);
	usedCachedMode_.store(false, std::memory_order_relaxed);
	lastDrawCalls_.store(0u, std::memory_order_relaxed);
	lastEmittedBlades_.store(0u, std::memory_order_relaxed);
	proceduralBlades_.store(0u, std::memory_order_relaxed);
	readbackPrimed_ = false;
}

bool GpuDistantGrassManager::BeginWorldspace(
	ID3D11Device* device,
	std::shared_ptr<const VirtualFileSystem> vfs,
	WorldspaceId worldspaceId,
	const DistantGrassWorldInput& input)
{
	EndWorldspace();

	if (!device) {
		return false;
	}
	const auto resolution = input.cardResolution == 512u ? 512u : 256u;
	if (resolution != atlasResolution_) {
		ReleaseBakeTargets();
		atlasResolution_ = resolution;
		atlasMipLevels_ = static_cast<std::uint32_t>(std::bit_width(resolution));
		initialized_ = false;
	}
	if (!initialized_) {
		SetupResources();
		if (!initialized_) {
			return false;
		}
	}

	if (input.species.empty()) {
		return false;
	}

	vfs_ = std::move(vfs);
	pbrCatalog_ = input.pbrCatalog;

	const std::uint32_t sliceNeed = static_cast<std::uint32_t>(std::min<std::size_t>(
		input.species.size() + 1u,
		kMaxAtlasSlices));
	if (!AllocateSpeciesAtlas(device, globals::d3d::context, std::max(2u, sliceNeed))) {
		return false;
	}

	if (!RasterizeBuildingMask(device, input)) {
		return false;
	}

	// Build initial GPU species metadata table (every species starts on Slice 0 fallback until async upload).
	const std::size_t speciesCount = std::max<std::size_t>(1u, input.species.size());
	speciesMetaCPU_.resize(speciesCount);
	for (std::size_t i = 0u; i < input.species.size(); ++i) {
		const GrassSpeciesDesc& desc = input.species[i];
		GpuGrassSpeciesMeta& meta = speciesMetaCPU_[i];
		const float wScale = std::clamp(desc.widthScale, 0.25f, 3.0f);
		const float hScale = std::clamp(desc.heightScale, 0.25f, 3.0f);
		meta.meshWidth = 48.0f * wScale;
		meta.meshHeight = 42.0f * (desc.uniformScaling ? wScale : hScale);

		const float minDeg = std::clamp(desc.minSlopeDeg, 0.0f, 89.0f);
		const float maxDeg = std::clamp(desc.maxSlopeDeg, 0.0f, 90.0f);
		meta.minSlopeCos = std::cos(minDeg * kDegToRad);
		meta.maxSlopeCos = std::cos(maxDeg * kDegToRad);

		meta.densityWeight = (desc.density > 0.0f) ? std::clamp(0.45f + desc.density / 80.0f, 0.45f, 1.0f) : 0.0f;
		meta.atlasSlice = 0u; // Procedural green-blade fallback until real DDS uploads
		meta.flags =
			(desc.fitToSlope ? kSpeciesFlagFitToSlope : 0u) |
			(desc.uniformScaling ? kSpeciesFlagUniformScaling : 0u) |
			(desc.underwater ? kSpeciesFlagUnderwater : 0u);
		meta.packedMedianRgb = 0x59FFFFFFu; // Neutral white + 0.35 alpha cutoff
	}

	// Build terrain LTEX -> GRAS species lookup table.
	const std::size_t layerCount = std::max<std::size_t>(1u, input.terrainLayers.size());
	std::vector<GpuGrassMaterialLutEntry> lutCPU(layerCount);
	for (std::size_t m = 0u; m < input.terrainLayers.size(); ++m) {
		const GrassTerrainLayerLink& link = input.terrainLayers[m];
		GpuGrassMaterialLutEntry& entry = lutCPU[m];
		if (link.isRoadOrExclusion) {
			entry.flags = kLutFlagRoadOrExclusion;
			continue;
		}

		std::array<std::uint16_t, 4> validIdx{ 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu };
		std::array<float, 4> validW{ 0.0f, 0.0f, 0.0f, 0.0f };
		std::uint32_t nValid = 0u;
		float wSum = 0.0f;

		for (std::uint32_t k = 0u; k < 4u; ++k) {
			const std::uint16_t spIdx = link.speciesIndices[k];
			const float w = link.speciesWeights[k];
			if (spIdx < input.species.size() && std::isfinite(w) && w > 1e-5f) {
				validIdx[nValid] = spIdx;
				validW[nValid] = w;
				wSum += w;
				++nValid;
			}
		}

		if (nValid > 0u && wSum > 1e-5f) {
			entry.packedSpecies01 = static_cast<std::uint32_t>(validIdx[0]) | (static_cast<std::uint32_t>(validIdx[1]) << 16u);
			entry.packedSpecies23 = static_cast<std::uint32_t>(validIdx[2]) | (static_cast<std::uint32_t>(validIdx[3]) << 16u);
			entry.flags = kLutFlagHasValidSpecies;
			float accum = 0.0f;
			for (std::uint32_t k = 0u; k < 4u; ++k) {
				if (k < nValid) {
					accum += validW[k] / wSum;
					entry.speciesCdf[k] = (k + 1u == nValid) ? 1.0f : accum;
				} else {
					entry.speciesCdf[k] = 2.0f;
				}
			}
		}
	}

	try {
		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(speciesMetaCPU_.size() * sizeof(GpuGrassSpeciesMeta));
			bd.Usage = D3D11_USAGE_DYNAMIC;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassSpeciesMeta);
			D3D11_SUBRESOURCE_DATA init{ speciesMetaCPU_.data(), 0u, 0u };
			speciesMetaBuf_ = std::make_unique<Buffer>(bd, &init, "StreamLOD::DistantGrassSpeciesMeta");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = static_cast<UINT>(speciesMetaCPU_.size());
			speciesMetaBuf_->CreateSRV(srvd);
		}

		{
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = static_cast<UINT>(lutCPU.size() * sizeof(GpuGrassMaterialLutEntry));
			bd.Usage = D3D11_USAGE_IMMUTABLE;
			bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			bd.StructureByteStride = sizeof(GpuGrassMaterialLutEntry);
			D3D11_SUBRESOURCE_DATA init{ lutCPU.data(), 0u, 0u };
			materialLutBuf_ = std::make_unique<Buffer>(bd, &init, "StreamLOD::DistantGrassMaterialLut");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
			srvd.Format = DXGI_FORMAT_UNKNOWN;
			srvd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvd.Buffer.FirstElement = 0u;
			srvd.Buffer.NumElements = static_cast<UINT>(lutCPU.size());
			materialLutBuf_->CreateSRV(srvd);
		}
	} catch (...) {
		logger::error("[StreamLOD] M7 Failed to upload grass species/material LUT GPU buffers");
		speciesMetaBuf_.reset();
		materialLutBuf_.reset();
		return false;
	}

	terrainLayerCount_ = static_cast<std::uint32_t>(input.terrainLayers.size());
	activeWorldspaceId_ = worldspaceId;
	worldReady_ = true;

	const std::uint64_t gen = generation_.load(std::memory_order_acquire);
	speciesDescsCPU_ = input.species;
	speciesQueuedFlags_.assign(input.species.size(), 0u);

	// Only prioritize GRAS species actually referenced by this worldspace's terrain LTEX layers
	// (~40-120 species in Tamriel instead of all 896 across DLCs/other worlds!) so real textures
	// and optional .cgid cells become resident almost immediately.
	std::vector<std::uint8_t> referencedByTerrain(input.species.size(), 0u);
	for (const GrassTerrainLayerLink& link : input.terrainLayers) {
		if (link.isRoadOrExclusion) {
			continue;
		}
		for (std::uint16_t spIdx : link.speciesIndices) {
			if (spIdx < referencedByTerrain.size()) {
				referencedByTerrain[spIdx] = 1u;
			}
		}
	}

	bool needWorker = false;
	std::size_t queuedTerrainSpecies = 0u;
	if (vfs_) {
		std::scoped_lock lk(queueMutex_);
		for (std::uint32_t i = 0u; i < static_cast<std::uint32_t>(input.species.size()); ++i) {
			if (referencedByTerrain[i] && !input.species[i].modelPath.empty()) {
				SpeciesPrepareJob job{};
				job.generation = gen;
				job.vfs = vfs_;
				job.pbrCatalog = pbrCatalog_;
				job.speciesIndex = i;
				job.modelPath = input.species[i].modelPath;
				job.widthScale = input.species[i].widthScale;
				job.heightScale = input.species[i].uniformScaling
					? input.species[i].widthScale
					: input.species[i].heightScale;
				speciesPrepareQueue_.push_back(std::move(job));
				speciesQueuedFlags_[i] = 1u;
				++queuedTerrainSpecies;
				needWorker = true;
			}
		}
	}

	if (needWorker) {
		if (!worker_.joinable())
			worker_ = std::jthread([this](std::stop_token st) { WorkerLoop(st); });
		queueCv_.notify_one();
	}

	logger::info(
		"[StreamLOD] M7 Distant Grass ready for worldspace 0x{:08X}: {} species ({} active terrain species), {} terrain layers, {} building footprints",
		worldspaceId,
		input.species.size(),
		queuedTerrainSpecies,
		input.terrainLayers.size(),
		buildingFootprintsRasterized_);
	return true;
}

void GpuDistantGrassManager::WorkerLoop(std::stop_token st)
{
	NifLoader nifLoader;
	std::unordered_map<std::string, bool> preparedModelSeen;
	std::uint64_t seenGen = 0u;
	bool preferCellNext = false;

	while (!st.stop_requested()) {
		SpeciesPrepareJob speciesJob{};
		CachedCellLoadJob cellJob{};
		bool hasSpeciesJob = false;
		bool hasCellJob = false;

		{
			std::unique_lock lk(queueMutex_);
			// Bound pending NIF/DDS payloads even when rendering is paused.
			const auto canPrepare = [&] { return !speciesPrepareQueue_.empty() && speciesReadyQueue_.size() < 8u; };
			const auto canLoad = [&] { return !cachedCellLoadQueue_.empty() && cachedCellReadyQueue_.size() < 16u; };
			queueCv_.wait(lk, st, [&] { return canPrepare() || canLoad(); });
			if (st.stop_requested()) {
				break;
			}
			// Interleave .cgid cached cell loading with grass species NIF loading so neither starves!
			if (canLoad() && (preferCellNext || !canPrepare())) {
				cellJob = std::move(cachedCellLoadQueue_.front());
				cachedCellLoadQueue_.pop_front();
				hasCellJob = true;
			} else {
				speciesJob = std::move(speciesPrepareQueue_.front());
				speciesPrepareQueue_.pop_front();
				hasSpeciesJob = true;
			}
			preferCellNext = hasSpeciesJob;
		}

		const std::uint64_t liveGen = generation_.load(std::memory_order_acquire);
		if (seenGen != liveGen) {
			preparedModelSeen.clear();
			seenGen = liveGen;
		}

		if (hasSpeciesJob) {
			if (speciesJob.generation != liveGen || !speciesJob.vfs) {
				continue;
			}

			ReadySpeciesUpload ready{};
			ready.generation = speciesJob.generation;
			ready.speciesIndex = speciesJob.speciesIndex;
			ready.modelKey = NormalizePathKey(speciesJob.modelPath);
			ready.meshWidth = 44.0f * std::clamp(speciesJob.widthScale, 0.25f, 2.0f);
			ready.meshHeight = 36.0f * std::clamp(speciesJob.heightScale, 0.25f, 2.0f);
			// Real NIF vertex colors are baked directly into the 3D ortho card; keep runtime tint neutral white + 0.32 cutoff.
			ready.packedMedianRgb = PackRgba8(1.0f, 1.0f, 1.0f, 0.32f);

			const auto modelOpt = nifLoader.LoadFromVfs(*speciesJob.vfs, speciesJob.modelPath, speciesJob.pbrCatalog.get());
			if (modelOpt && !modelOpt->submeshes.empty() && modelOpt->bounds.IsValid()) {
				ready.modelBounds = modelOpt->bounds;
				const float dx = std::max(0.0f, modelOpt->bounds.max.x - modelOpt->bounds.min.x);
				const float dy = std::max(0.0f, modelOpt->bounds.max.y - modelOpt->bounds.min.y);
				const float dz = std::max(0.0f, modelOpt->bounds.max.z - modelOpt->bounds.min.z);
				const float rawW = std::max(dx, dy);
				if (std::isfinite(rawW) && rawW > 4.0f) {
					ready.meshWidth = std::clamp(rawW * std::clamp(speciesJob.widthScale, 0.25f, 2.0f), 14.0f, 140.0f);
				}
				if (std::isfinite(dz) && dz > 4.0f) {
					ready.meshHeight = std::clamp(dz * std::clamp(speciesJob.heightScale, 0.25f, 2.0f), 10.0f, 110.0f);
				}

				// Deduplicate GPU NIF baking when multiple GRAS forms share the exact same NIF geometry.
				if (preparedModelSeen.find(ready.modelKey) == preparedModelSeen.end()) {
					ready.bakeSubmeshes.reserve(modelOpt->submeshes.size());
					for (const NifSubmesh& sm : modelOpt->submeshes) {
						if (sm.vertices.empty() || sm.indices.size() < 3u || sm.material.textureSlots[0].empty()) {
							continue;
						}
						auto ddsOpt = speciesJob.vfs->ReadFile(sm.material.textureSlots[0]);
						if (!ddsOpt || ddsOpt->empty()) {
							continue;
						}
						GrassBakeSubmeshCpu bsm{};
						bsm.vertices = sm.vertices;
						bsm.indices = sm.indices;
						bsm.diffuseDdsBytes = std::move(*ddsOpt);
						bsm.uvScale[0] = (std::isfinite(sm.material.uvScale[0]) && std::abs(sm.material.uvScale[0]) > 1e-6f) ? sm.material.uvScale[0] : 1.0f;
						bsm.uvScale[1] = (std::isfinite(sm.material.uvScale[1]) && std::abs(sm.material.uvScale[1]) > 1e-6f) ? sm.material.uvScale[1] : 1.0f;
						bsm.uvOffset[0] = std::isfinite(sm.material.uvOffset[0]) ? sm.material.uvOffset[0] : 0.0f;
						bsm.uvOffset[1] = std::isfinite(sm.material.uvOffset[1]) ? sm.material.uvOffset[1] : 0.0f;
						bsm.alphaTestEnabled = true; // Skyrim grass always alpha-tests foliage cutouts (opaque blades pass >= cutoff too)
						bsm.alphaCutoff = (sm.material.alphaTestEnabled && sm.material.alphaTestThreshold > 0.05f)
							? std::clamp(sm.material.alphaTestThreshold, 0.18f, 0.65f)
							: 0.35f;
						bsm.vertexColorsEnabled = sm.material.vertexColorsEnabled;
						bsm.isTruePbr = sm.material.pbr.isTruePbr;
						ready.bakeSubmeshes.push_back(std::move(bsm));
					}
					if (!ready.bakeSubmeshes.empty()) {
						preparedModelSeen.emplace(ready.modelKey, true);
					}
				}
			}

			std::scoped_lock lk(queueMutex_);
			if (speciesJob.generation == generation_.load(std::memory_order_acquire)) {
				speciesReadyQueue_.push_back(std::move(ready));
			}
		} else if (hasCellJob) {
			if (cellJob.generation != cellGeneration_.load(std::memory_order_acquire) || !cellJob.loader) {
				continue;
			}

			ReadyCachedCellUpload ready{};
			ready.generation = cellJob.generation;
			ready.cell = cellJob.cell;

			std::vector<CachedGrassBlade> rawBlades;
			bool ok = false;
			try {
				ok = (*cellJob.loader)(cellJob.cell.x, cellJob.cell.y, rawBlades);
			} catch (...) {
				ok = false;
			}

			if (ok) {
				ready.hasData = true;
				const std::size_t n = rawBlades.size();
				if (n <= kMaxBladesPerCachedCell) {
					ready.blades.reserve(n);
					for (const CachedGrassBlade& b : rawBlades) {
						ready.blades.push_back(ConvertCachedBladeToGpu(b));
					}
				} else {
					// Uniform deterministic subsampling across the full cell preserves coverage cleanly.
					ready.blades.reserve(kMaxBladesPerCachedCell);
					const double stride = static_cast<double>(n) / static_cast<double>(kMaxBladesPerCachedCell);
					for (std::uint32_t i = 0u; i < kMaxBladesPerCachedCell; ++i) {
						const std::size_t srcIdx = std::min(
							n - 1u,
							static_cast<std::size_t>(static_cast<double>(i) * stride));
						ready.blades.push_back(ConvertCachedBladeToGpu(rawBlades[srcIdx]));
					}
				}
			}

			std::scoped_lock lk(queueMutex_);
			if (cellJob.generation == cellGeneration_.load(std::memory_order_acquire)) {
				cachedCellReadyQueue_.push_back(std::move(ready));
			}
		}
	}
}

void GpuDistantGrassManager::FlushSpeciesMetaBuffer(ID3D11DeviceContext* ctx)
{
	if (!ctx || !speciesMetaDirty_ || !speciesMetaBuf_ || speciesMetaCPU_.empty()) {
		return;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(ctx->Map(speciesMetaBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped)) && mapped.pData) {
		std::memcpy(mapped.pData, speciesMetaCPU_.data(), speciesMetaCPU_.size() * sizeof(GpuGrassSpeciesMeta));
		ctx->Unmap(speciesMetaBuf_->resource.get(), 0u);
		speciesMetaDirty_ = false;
	}
}

std::uint32_t GpuDistantGrassManager::SelectOrEvictCachedSlot(const CellCoord& cell, const Vec3& cameraPos)
{
	// 1. Reuse existing slot if cell is already resident.
	if (const auto it = cachedCellState_.find(cell); it != cachedCellState_.end() && it->second >= 0) {
		return static_cast<std::uint32_t>(it->second);
	}

	// 2. Prefer any unoccupied slot.
	for (std::uint32_t s = 0u; s < kMaxCachedCells; ++s) {
		if (!cachedSlots_[s].occupied) {
			return s;
		}
	}

	// 3. Evict the slot furthest from the camera (weighted with LRU age so active cells are never churned).
	std::uint32_t victim = 0u;
	double bestScore = -1.0;
	for (std::uint32_t s = 0u; s < kMaxCachedCells; ++s) {
		const CachedCellSlot& slot = cachedSlots_[s];
		const float cx = (static_cast<float>(slot.cell.x) + 0.5f) * kCellSize;
		const float cy = (static_cast<float>(slot.cell.y) + 0.5f) * kCellSize;
		const double dx = static_cast<double>(cx - cameraPos.x);
		const double dy = static_cast<double>(cy - cameraPos.y);
		const double distSq = dx * dx + dy * dy;
		const double age = static_cast<double>(frameCounter_ > slot.lastUsedFrame ? (frameCounter_ - slot.lastUsedFrame) : 0u);
		const double score = distSq + age * (4096.0 * 4096.0 * 0.25);
		if (score > bestScore) {
			bestScore = score;
			victim = s;
		}
	}

	const CachedCellSlot& oldSlot = cachedSlots_[victim];
	if (oldSlot.occupied) {
		cachedCellState_.erase(oldSlot.cell);
		if (cachedCellsResidentCount_ > 0u) {
			--cachedCellsResidentCount_;
		}
		if (cachedBladesResidentCount_ >= oldSlot.bladeCount) {
			cachedBladesResidentCount_ -= oldSlot.bladeCount;
		} else {
			cachedBladesResidentCount_ = 0u;
		}
		cachedSlots_[victim] = {};
	}
	return victim;
}

void GpuDistantGrassManager::RequestCachedCellsAround(const Vec3& cameraPos, float maxDistance)
{
	if (!cachedCellLoader_ || !worldReady_) {
		return;
	}

	const CellCoord camCell = WorldToCell(cameraPos);
	const std::int32_t radiusCells = std::clamp(
		static_cast<std::int32_t>(std::ceil(std::max(maxDistance, 4096.0f) * kInvCellSize)),
		1,
		6);

	struct CellCand
	{
		CellCoord cell;
		std::int32_t distSq;
	};
	std::vector<CellCand> missing;
	missing.reserve(64u);

	for (std::int32_t dy = -radiusCells; dy <= radiusCells; ++dy) {
		for (std::int32_t dx = -radiusCells; dx <= radiusCells; ++dx) {
			const std::int32_t d2 = dx * dx + dy * dy;
			// Radius six contains 113 cells. Keep the working set below ring capacity.
			if (d2 > radiusCells * radiusCells) {
				continue;
			}
			const CellCoord c{ camCell.x + dx, camCell.y + dy };
			if (cachedCellState_.find(c) == cachedCellState_.end()) {
				missing.push_back({ c, d2 });
			}
		}
	}

	if (missing.empty()) {
		return;
	}

	std::sort(missing.begin(), missing.end(), [](const CellCand& a, const CellCand& b) {
		return a.distSq < b.distSq;
	});

	const std::uint64_t liveGen = cellGeneration_.load(std::memory_order_acquire);
	const std::size_t submitCount = std::min<std::size_t>(missing.size(), kCachedCellRequestBudgetPerFrame);
	{
		std::scoped_lock lk(queueMutex_);
		for (std::size_t i = 0u; i < submitCount; ++i) {
			cachedCellState_.emplace(missing[i].cell, -1); // Marked queued
			cachedCellLoadQueue_.push_back({ cachedCellLoader_, liveGen, missing[i].cell });
		}
	}
	queueCv_.notify_one();
}

bool GpuDistantGrassManager::Tick(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	std::uint32_t maxUploadsPerFrame)
{
	if (!device || !ctx || !IsReady()) {
		return false;
	}

	const std::uint32_t budget = std::max(1u, maxUploadsPerFrame);
	const std::uint64_t curGen = generation_.load(std::memory_order_acquire);
	bool anyUploaded = false;
	std::uint32_t uploaded = 0u;

	// 1. Drain budgeted ready grass species cross-card atlas uploads.
	while (uploaded < budget) {
		ReadySpeciesUpload job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (speciesReadyQueue_.empty()) {
				break;
			}
			job = std::move(speciesReadyQueue_.front());
			speciesReadyQueue_.pop_front();
		}
		queueCv_.notify_one();

		if (job.generation != curGen || job.speciesIndex >= speciesMetaCPU_.size()) {
			continue;
		}

		GpuGrassSpeciesMeta& meta = speciesMetaCPU_[job.speciesIndex];
		meta.meshWidth = job.meshWidth;
		meta.meshHeight = job.meshHeight;
		meta.packedMedianRgb = job.packedMedianRgb;

		BakedSlice baked{};
		if (!job.modelKey.empty()) {
			if (const auto it = modelKeyToSlice_.find(job.modelKey); it != modelKeyToSlice_.end()) {
				baked = it->second;
			} else if (!job.bakeSubmeshes.empty() && atlasTex_ && nextAtlasSlice_ < atlasSliceCapacity_) {
				const std::uint32_t candSlice = nextAtlasSlice_;
				if (BakeSpeciesNifToSlice(device, ctx, job, candSlice, baked.materialFlags)) {
					baked.slice = candSlice;
					++nextAtlasSlice_;
					modelKeyToSlice_.emplace(job.modelKey, baked);
					anyUploaded = true;
				}
			}
		}

		meta.atlasSlice = baked.slice;
		meta.flags |= kSpeciesFlagResident | (baked.slice ? baked.materialFlags : 0u);
		speciesMetaDirty_ = true;
		speciesResident_.fetch_add(1u, std::memory_order_relaxed);
		++uploaded;
	}

	FlushSpeciesMetaBuffer(ctx);

	// 2. Drain budgeted optional NGIO `.cgid` cached cell uploads into the bounded GPU ring buffer.
	std::uint32_t cellUploads = 0u;
	while (cellUploads < budget) {
		ReadyCachedCellUpload job{};
		{
			std::scoped_lock lk(queueMutex_);
			if (cachedCellReadyQueue_.empty()) {
				break;
			}
			job = std::move(cachedCellReadyQueue_.front());
			cachedCellReadyQueue_.pop_front();
		}
		queueCv_.notify_one();

		if (job.generation != cellGeneration_.load(std::memory_order_acquire)) {
			continue;
		}

		if (!job.hasData) {
			cachedCellState_[job.cell] = -2; // Absent -> procedural scatter handles seamlessly
			continue;
		}

		if (!EnsureCachedRingBuffer(device)) {
			cachedCellState_.erase(job.cell);
			break;
		}

		const std::uint32_t slotIdx = SelectOrEvictCachedSlot(job.cell, lastCameraPos_);
		const std::uint32_t bladeCount = static_cast<std::uint32_t>(
			std::min<std::size_t>(job.blades.size(), kMaxBladesPerCachedCell));

		const UINT byteStart = slotIdx * kMaxBladesPerCachedCell * static_cast<UINT>(sizeof(GpuGrassBlade));
		const UINT byteSize = bladeCount * static_cast<UINT>(sizeof(GpuGrassBlade));
		D3D11_BOX box{};
		box.left = byteStart;
		box.right = byteStart + byteSize;
		box.top = 0u;
		box.bottom = 1u;
		box.front = 0u;
		box.back = 1u;
		if (bladeCount)
			ctx->UpdateSubresource(cachedBladesBuf_->resource.get(), 0u, &box, job.blades.data(), 0u, 0u);

		CachedCellSlot& slot = cachedSlots_[slotIdx];
		if (slot.occupied) {
			if (cachedBladesResidentCount_ >= slot.bladeCount) {
				cachedBladesResidentCount_ -= slot.bladeCount;
			}
		} else {
			++cachedCellsResidentCount_;
		}
		slot.cell = job.cell;
		slot.bladeCount = bladeCount;
		slot.lastUsedFrame = frameCounter_;
		slot.occupied = true;
		cachedBladesResidentCount_ += bladeCount;
		cachedCellState_[job.cell] = static_cast<std::int32_t>(slotIdx);

		// Enqueue any grass species referenced by this .cgid cell that wasn't already queued.
		if (vfs_ && !speciesDescsCPU_.empty()) {
			bool anyNewSpecies = false;
			std::scoped_lock lk(queueMutex_);
			for (std::uint32_t bi = 0u; bi < bladeCount; ++bi) {
				const std::uint32_t spIdx = job.blades[bi].speciesAndFlags & 0xFFFFu;
				if (spIdx < speciesQueuedFlags_.size() && !speciesQueuedFlags_[spIdx] &&
					!speciesDescsCPU_[spIdx].modelPath.empty()) {
					SpeciesPrepareJob sjob{};
					sjob.generation = curGen;
					sjob.vfs = vfs_;
					sjob.pbrCatalog = pbrCatalog_;
					sjob.speciesIndex = spIdx;
					sjob.modelPath = speciesDescsCPU_[spIdx].modelPath;
					sjob.widthScale = speciesDescsCPU_[spIdx].widthScale;
					sjob.heightScale = speciesDescsCPU_[spIdx].uniformScaling
						? speciesDescsCPU_[spIdx].widthScale
						: speciesDescsCPU_[spIdx].heightScale;
					speciesPrepareQueue_.push_back(std::move(sjob));
					speciesQueuedFlags_[spIdx] = 1u;
					anyNewSpecies = true;
				}
			}
			if (anyNewSpecies) {
				queueCv_.notify_one();
			}
		}

		anyUploaded = true;
		++cellUploads;
	}

	return anyUploaded;
}

bool GpuDistantGrassManager::GenerateAndRender(
	ID3D11DeviceContext* ctx,
	const DistantGrassRenderInput& input)
{
	if (!ctx || !IsReady() || !input.renderParamsCB) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}
	if (input.densityScale <= 0.001f || input.bladeHeightScale <= 0.001f || input.maxDistance <= input.minDistance + 32.0f) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	ID3D11VertexShader* vs = GetGrassVS();
	ID3D11PixelShader* ps = GetGrassPS(input.deferredPass, input.reverseZ);
	ID3D11ComputeShader* genCS = GetGenerateCS();
	if (!vs || !ps || !genCS) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	ID3D11Buffer* perFrameCB = input.perFrameCBOverride
		? input.perFrameCBOverride
		: (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);
	if (!perFrameCB || !globals::state || !globals::state->permutationCB ||
		!globals::state->sharedDataCB || !globals::state->featureDataCB) {
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	FlushSpeciesMetaBuffer(ctx);

	++frameCounter_;
	lastCameraPos_ = input.cameraPos;

	const float minDist = std::max(0.0f, input.minDistance);
	const float maxDist = std::max(minDist + 256.0f, input.maxDistance);
	const float fadeWidth = std::max(64.0f, input.fadeWidth);

	// 1. Optionally request nearby NGIO .cgid cells and collect visible resident cached slots.
	std::vector<GpuActiveCachedSlot> activeCachedSlots;
	std::uint32_t cachedMask[8]{};
	const CellCoord camCell = WorldToCell(input.cameraPos);
	const std::int32_t cachedOriginX = camCell.x - 8;
	const std::int32_t cachedOriginY = camCell.y - 8;

	const bool useCached = static_cast<bool>(cachedCellLoader_);
	if (useCached) {
		RequestCachedCellsAround(input.cameraPos, maxDist);

		if (cachedCellsResidentCount_ > 0u && cachedBladesBuf_ && activeCachedSlotsBuf_) {
			const BoxFrustum boundsFrustum(input.frustum);
			activeCachedSlots.reserve(cachedCellsResidentCount_);
			const float maxCellDist = maxDist + kCellSize * 0.75f;
			const float maxCellDistSq = maxCellDist * maxCellDist;

			for (std::uint32_t s = 0u; s < kMaxCachedCells; ++s) {
				CachedCellSlot& slot = cachedSlots_[s];
				if (!slot.occupied) {
					continue;
				}

				const std::int32_t lx = slot.cell.x - cachedOriginX;
				const std::int32_t ly = slot.cell.y - cachedOriginY;
				if (lx >= 0 && lx < 16 && ly >= 0 && ly < 16) {
					const std::uint32_t bit = static_cast<std::uint32_t>(ly * 16 + lx);
					cachedMask[bit >> 5u] |= (1u << (bit & 31u));
					slot.lastUsedFrame = frameCounter_;
				} else {
					continue;  // Outside the procedural suppression mask.
				}
				if (!slot.bladeCount)
					continue;

				// Coarse cell XY distance & frustum cull before GPU compaction dispatch.
				const float minX = static_cast<float>(slot.cell.x) * kCellSize;
				const float minY = static_cast<float>(slot.cell.y) * kCellSize;
				const float cx = minX + kCellSize * 0.5f;
				const float cy = minY + kCellSize * 0.5f;
				const float dx = cx - input.cameraPos.x;
				const float dy = cy - input.cameraPos.y;
				if ((dx * dx + dy * dy) > maxCellDistSq) {
					continue;
				}
				if (input.enableFrustumCull) {
					Aabb cellBox{};
					cellBox.min = { minX, minY, std::min(input.minHeight, input.cameraPos.z - 8192.0f) };
					cellBox.max = { minX + kCellSize, minY + kCellSize, std::max(input.maxHeight, input.cameraPos.z + 8192.0f) };
					if (!boundsFrustum.Intersects(cellBox)) {
						continue;
					}
				}
				activeCachedSlots.push_back({ s, slot.bladeCount, slot.cell.x, slot.cell.y });
			}
		}
	}

	const bool canRunProcedural =
		input.srvHeightmap != nullptr &&
		input.srvWorldNormal != nullptr &&
		input.srvVertexColor != nullptr &&
		input.srvQuadPalettes != nullptr &&
		input.srvSplatWeights != nullptr &&
		input.atlasWidth >= 2u &&
		input.atlasHeight >= 2u &&
		input.quadsX > 0u &&
		input.quadsY > 0u &&
		input.splatWidth > 0u &&
		input.splatHeight > 0u &&
		terrainLayerCount_ > 0u;

	ID3D11ComputeShader* cullCachedCS = activeCachedSlots.empty() ? nullptr : GetCullCachedCS();
	if (cullCachedCS) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(ctx->Map(activeCachedSlotsBuf_->resource.get(), 0u, D3D11_MAP_WRITE_DISCARD, 0u, &mapped))) {
			std::memcpy(mapped.pData, activeCachedSlots.data(), activeCachedSlots.size() * sizeof(GpuActiveCachedSlot));
			ctx->Unmap(activeCachedSlotsBuf_->resource.get(), 0u);
		} else {
			cullCachedCS = nullptr;
		}
	}
	const bool canRunCached = cullCachedCS != nullptr;
	if (!canRunProcedural && !canRunCached) {
		usedCachedMode_.store(false, std::memory_order_relaxed);
		lastDrawCalls_.store(0u, std::memory_order_relaxed);
		return false;
	}

	// 2. Populate GrassGenParamsCB (forward-biased, world-snapped grid origin guarantees ZERO swimming!).
	const float cellSpacing = std::max(32.0f, (1.55f * maxDist) / static_cast<float>(kProceduralGridDim));
	float fwdX = input.cameraForward.x;
	float fwdY = input.cameraForward.y;
	const float fwdLenSq = fwdX * fwdX + fwdY * fwdY;
	if (fwdLenSq > 1e-4f) {
		const float invL = 1.0f / std::sqrt(fwdLenSq);
		fwdX *= invL;
		fwdY *= invL;
	} else {
		fwdX = 0.0f;
		fwdY = 0.0f;
	}
	const float centerX = input.cameraPos.x + fwdX * (maxDist * 0.30f);
	const float centerY = input.cameraPos.y + fwdY * (maxDist * 0.30f);
	const std::int32_t baseGridX = static_cast<std::int32_t>(std::floor(centerX / cellSpacing)) - static_cast<std::int32_t>(kProceduralGridDim / 2u);
	const std::int32_t baseGridY = static_cast<std::int32_t>(std::floor(centerY / cellSpacing)) - static_cast<std::int32_t>(kProceduralGridDim / 2u);

	const float extentX = std::max(1.0f, input.atlasExtentX);
	const float extentY = std::max(1.0f, input.atlasExtentY);
	const float heightRange = std::max(1.0f, input.maxHeight - input.minHeight);

	GrassGenParamsCB genCB{};
	for (std::size_t p = 0u; p < 6u; ++p) {
		genCB.frustumPlanes[p][0] = input.frustum.planes[p].x;
		genCB.frustumPlanes[p][1] = input.frustum.planes[p].y;
		genCB.frustumPlanes[p][2] = input.frustum.planes[p].z;
		genCB.frustumPlanes[p][3] = input.frustum.planes[p].w;
	}
	genCB.cameraPos[0] = input.cameraPos.x;
	genCB.cameraPos[1] = input.cameraPos.y;
	genCB.cameraPos[2] = input.cameraPos.z;
	genCB.cameraPos[3] = cellSpacing;
	genCB.gridBaseCoord[0] = baseGridX;
	genCB.gridBaseCoord[1] = baseGridY;
	genCB.gridDim = kProceduralGridDim;
	genCB.maxOutputBlades = kMaxRenderedBlades;

	genCB.atlasWorldMin[0] = input.atlasMinX;
	genCB.atlasWorldMin[1] = input.atlasMinY;
	genCB.atlasInvWorldSize[0] = 1.0f / extentX;
	genCB.atlasInvWorldSize[1] = 1.0f / extentY;

	genCB.atlasTexSize[0] = static_cast<float>(std::max(1u, input.atlasWidth));
	genCB.atlasTexSize[1] = static_cast<float>(std::max(1u, input.atlasHeight));
	genCB.atlasInvTexSize[0] = 1.0f / genCB.atlasTexSize[0];
	genCB.atlasInvTexSize[1] = 1.0f / genCB.atlasTexSize[1];

	genCB.quadsX = std::max(1u, input.quadsX);
	genCB.quadsY = std::max(1u, input.quadsY);
	genCB.splatInvTexSize[0] = 1.0f / static_cast<float>(std::max(1u, input.splatWidth));
	genCB.splatInvTexSize[1] = 1.0f / static_cast<float>(std::max(1u, input.splatHeight));

	genCB.minHeight = input.minHeight;
	genCB.heightRange = heightRange;
	genCB.defaultWaterHeight = input.defaultWaterHeight;
	genCB.densityScale = std::clamp(input.densityScale, 0.0f, 3.0f);

	genCB.minDistance = minDist;
	genCB.maxDistance = maxDist;
	genCB.fadeWidth = fadeWidth;
	genCB.bladeHeightScale = std::clamp(input.bladeHeightScale, 0.1f, 3.0f);

	genCB.activeGridOrigin[0] = input.activeCells.originCellX;
	genCB.activeGridOrigin[1] = input.activeCells.originCellY;
	genCB.activeGridLength = input.activeCells.gridLength;
	genCB.genFlags =
		(input.enableFrustumCull ? kGenFlagFrustumCull : 0u) |
		((input.enableActiveCellCull && input.activeCells.valid && input.activeCells.gridLength > 0u) ? kGenFlagActiveCellCull : 0u) |
		(buildingMaskSRV_ ? kGenFlagHasBuildingMask : 0u) |
		((canRunCached || activeCachedSlots.empty()) && cachedCellsResidentCount_ ? kGenFlagHasCachedCells : 0u) |
		(input.cellFadeCB ? kGenFlagHasCellFadeCB : 0u);

	genCB.activeMaskLo = input.activeCells.MaskLo();
	genCB.activeMaskHi = input.activeCells.MaskHi();
	genCB.speciesCount = static_cast<std::uint32_t>(speciesMetaCPU_.size());
	genCB.terrainLayerCount = terrainLayerCount_;

	genCB.cachedGridOrigin[0] = cachedOriginX;
	genCB.cachedGridOrigin[1] = cachedOriginY;
	genCB.cachedSlotStride = kMaxBladesPerCachedCell;
	genCB.activeCachedSlotCount = static_cast<std::uint32_t>(activeCachedSlots.size());
	for (std::size_t i = 0u; i < 8u; ++i) {
		genCB.cachedCellMask[i] = cachedMask[i];
	}
	genParamsCB_->Update(genCB);

	// Reset both counters and preserve the 12 vertices per instance.
	const DrawInstancedIndirectArgs args{};
	ctx->UpdateSubresource(indirectArgsBuf_->resource.get(), 0u, nullptr, &args, 0u, 0u);

	// Unbind VS SRVs first to prevent any D3D11 SRV->UAV hazard on renderedBladesBuf_.
	ID3D11ShaderResourceView* nullVs2[2]{ nullptr, nullptr };
	ctx->VSSetShaderResources(0, 2, nullVs2);

	ID3D11UnorderedAccessView* csUAVs[2]{
		renderedBladesBuf_->uav.get(),
		instanceCountUAV_.get()
	};
	ctx->CSSetUnorderedAccessViews(0, 2, csUAVs, nullptr);

	ID3D11Buffer* csCBs[2]{ genParamsCB_->CB(), input.cellFadeCB };
	ctx->CSSetConstantBuffers(0, 2, csCBs);
	ctx->CSSetConstantBuffers(12, 1, &perFrameCB);

	ID3D11SamplerState* csSamps[1]{ linearClampSampler_.get() };
	ctx->CSSetSamplers(0, 1, csSamps);

	// 4a. Dispatch 1: World-snapped GPU procedural scatter (skips any cell covered by resident .cgid cache).
	if (canRunProcedural) {
		ID3D11ShaderResourceView* csSRVs[9]{
			input.srvHeightmap,
			input.srvWorldNormal,
			input.srvVertexColor,
			input.srvQuadPalettes,
			input.srvSplatWeights,
			buildingMaskSRV_.get(),
			materialLutBuf_->srv.get(),
			speciesMetaBuf_->srv.get(),
			waterHeightSRV_.get()
		};
		ctx->CSSetShader(genCS, nullptr, 0);
		ctx->CSSetShaderResources(0, 9, csSRVs);
		ctx->Dispatch(kProceduralGroupDim, kProceduralGroupDim, 1u);
	}

	// 4b. Dispatch 2 (optional): Compact visible NGIO .cgid cached blades into the exact same output buffer.
	if (canRunCached) {
		ID3D11ShaderResourceView* cachedSRVs[2]{ cachedBladesBuf_->srv.get(), activeCachedSlotsBuf_->srv.get() };
		ctx->CSSetShader(cullCachedCS, nullptr, 0);
		ctx->CSSetShaderResources(8, 2, cachedSRVs);
		const std::uint32_t groupsX = (kMaxBladesPerCachedCell + kCachedCellGroupThreads - 1u) / kCachedCellGroupThreads;
		ctx->Dispatch(groupsX, static_cast<UINT>(activeCachedSlots.size()), 1u);
	}

	// Unbind CS UAVs & SRVs before binding renderedBladesBuf_ as VS SRV (zero D3D11 hazard!).
	ID3D11UnorderedAccessView* nullUAVs[2]{ nullptr, nullptr };
	ID3D11ShaderResourceView* nullCsSRVs[10]{};
	ctx->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	ctx->CSSetShaderResources(0, 10, nullCsSRVs);
	ctx->CSSetShader(nullptr, nullptr, 0);

	// 5. Render all surviving procedural + cached grass clumps in ONE DrawInstancedIndirect call!
	DistantGrassDrawParamsCB drawCB{};
	drawCB.atlasWorldMin[0] = input.atlasMinX;
	drawCB.atlasWorldMin[1] = input.atlasMinY;
	drawCB.atlasInvWorldSize[0] = 1.0f / extentX;
	drawCB.atlasInvWorldSize[1] = 1.0f / extentY;
	// Keep terrain blending and distance desaturation out of the active grass handoff.
	drawCB.blendStart = minDist + std::min(fadeWidth, (maxDist - minDist) * 0.5f);
	drawCB.invBlendRange = 1.0f / std::max(maxDist - drawCB.blendStart, 1.0f);
	drawCB.atlasInvTexSize[0] = genCB.atlasInvTexSize[0];
	drawCB.atlasInvTexSize[1] = genCB.atlasInvTexSize[1];
	drawCB.bladeHeightScale = std::clamp(input.bladeHeightScale, 0.1f, 3.0f);
	drawCB.brightness = std::clamp(input.brightness, 0.25f, 2.0f);
	drawCB.saturation = std::clamp(input.saturation, 0.0f, 2.0f);
	drawCB.terrainBlend = std::clamp(input.terrainBlend, 0.0f, 1.0f);
	drawCB.subsurfaceScale = std::clamp(input.subsurfaceScale, 0.0f, 2.0f);
	drawCB.rootAO = std::clamp(input.rootAO, 0.0f, 1.0f);
	drawCB.bladeWidthScale = std::clamp(input.widthScale, 0.5f, 2.0f);
	drawCB.windStrength = std::clamp(input.windStrength, 0.0f, 3.0f);
	drawCB.defaultAlphaCutoff = 0.32f;
	drawCB.speciesCount = static_cast<std::uint32_t>(speciesMetaCPU_.size());
	drawCB.maxBlades = kMaxRenderedBlades;
	drawCB.grassFlags =
		(input.srvMacroAlbedo ? kGrassDrawFlagHasMacroAlbedo : 0u) |
		(input.srvVertexColor ? kGrassDrawFlagHasVertexColor : 0u) |
		(input.reverseZ ? kGrassDrawFlagReverseZ : 0u);
	drawParamsCB_->Update(drawCB);

	ID3D11Buffer* vsCBs[3]{ input.renderParamsCB, drawParamsCB_->CB(), input.cellFadeCB };
	ID3D11Buffer* psCBs[2]{ input.renderParamsCB, drawParamsCB_->CB() };
	ID3D11Buffer* hostPSCBs[3]{
		globals::state->permutationCB->CB(), globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB()
	};

	ID3D11ShaderResourceView* vsSRVs[2]{
		renderedBladesBuf_->srv.get(),
		speciesMetaBuf_->srv.get()
	};
	ID3D11ShaderResourceView* psSRVs[3]{
		atlasSRV_.get(),
		input.srvMacroAlbedo ? input.srvMacroAlbedo : fallbackNeutralWhiteSRV_.get(),
		input.srvVertexColor ? input.srvVertexColor : fallbackNeutralWhiteSRV_.get()
	};
	ID3D11SamplerState* psSamps[2]{
		anisoClampSampler_.get(),
		linearClampSampler_.get()
	};

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const bool manualReverseDS = input.reverseZ && !host::HostAutoFlipsDepthStencilState();

	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	ctx->RSSetState(rsDoubleSided_.get());
	ctx->OMSetBlendState(opaqueBlendState_.get(), blendFactor, 0xFFFFFFFFu);
	ctx->OMSetDepthStencilState(manualReverseDS ? depthWriteRevZ_.get() : depthWriteStdZ_.get(), 0u);

	ctx->VSSetShader(vs, nullptr, 0);
	ctx->VSSetConstantBuffers(0, 3, vsCBs);
	ctx->VSSetConstantBuffers(5, 1, &hostPSCBs[1]);
	ctx->VSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->VSSetShaderResources(0, 2, vsSRVs);

	ctx->PSSetShader(ps, nullptr, 0);
	ctx->PSSetConstantBuffers(0, 2, psCBs);
	ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
	ctx->PSSetConstantBuffers(12, 1, &perFrameCB);
	ctx->PSSetShaderResources(0, 3, psSRVs);
	ctx->PSSetSamplers(0, 2, psSamps);

	// Main and reflection prepasses publish cloud/terrain shadows (t25/t60),
	// Physical Sky (t34/t61/t69), IBL (t76/t77) and View Atmosphere (t127).
	// Only the main prepass publishes snow and skylighting. Preserve the
	// previous high slots explicitly for forward draws outside the state guard.
	if (input.deferredPass) {
		ctx->DrawInstancedIndirect(indirectArgsBuf_->resource.get(), 0u);
	} else {
		ID3D11ShaderResourceView* saved[5]{};
		constexpr UINT slots[]{ 38u, 44u, 50u, 51u, 52u };
		ID3D11ShaderResourceView* views[5]{};
		const auto& snow = globals::features::snowCover;
		if (snow.loaded) {
			views[0] = snow.views[0].get();
			views[1] = snow.views[6].get();
		}
		const auto& sky = globals::features::skylighting;
		if (sky.loaded && sky.texProbeArray && sky.texProbeCoverage && sky.texZenithOcclusion) {
			views[2] = sky.texProbeArray->srv.get();
			views[3] = sky.texProbeCoverage->srv.get();
			views[4] = sky.texZenithOcclusion->srv.get();
		}
		for (std::size_t i = 0; i < std::size(slots); ++i) {
			ctx->PSGetShaderResources(slots[i], 1, &saved[i]);
			ctx->PSSetShaderResources(slots[i], 1, &views[i]);
		}
		ctx->DrawInstancedIndirect(indirectArgsBuf_->resource.get(), 0u);
		for (std::size_t i = 0; i < std::size(slots); ++i) {
			ctx->PSSetShaderResources(slots[i], 1, &saved[i]);
			if (saved[i])
				saved[i]->Release();
		}
	}

	// Non-blocking readback of total and procedural counts from the same frame.
	if (countReadbackBufs_[0] && countReadbackBufs_[1]) {
		const std::uint32_t writeIdx = readbackWriteIdx_ & 1u;
		const std::uint32_t readIdx = writeIdx ^ 1u;
		if (readbackPrimed_ && countCopied_[readIdx].Ready(ctx)) {
			D3D11_MAPPED_SUBRESOURCE mapped{};
			if (SUCCEEDED(ctx->Map(countReadbackBufs_[readIdx].get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped)) && mapped.pData) {
				DrawInstancedIndirectArgs counts{};
				std::memcpy(&counts, mapped.pData, sizeof(counts));
				ctx->Unmap(countReadbackBufs_[readIdx].get(), 0u);
				lastEmittedBlades_.store(counts.instanceCount, std::memory_order_relaxed);
				proceduralBlades_.store(counts.proceduralCount, std::memory_order_relaxed);
			}
		}
		ctx->CopyResource(countReadbackBufs_[writeIdx].get(), indirectArgsBuf_->resource.get());
		countCopied_[writeIdx].Signal(ctx);
		readbackWriteIdx_ = readIdx;
		readbackPrimed_ = true;
	}

	// Clean up bindings so downstream passes never see stale grass SRVs.
	ID3D11ShaderResourceView* nullPs3[3]{ nullptr, nullptr, nullptr };
	ctx->VSSetShaderResources(0, 2, nullVs2);
	ctx->PSSetShaderResources(0, 3, nullPs3);
	ctx->VSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(nullptr, nullptr, 0);

	usedCachedMode_.store(canRunCached, std::memory_order_relaxed);
	lastDrawCalls_.store(1u, std::memory_order_relaxed);
	return true;
}

DistantGrassStats GpuDistantGrassManager::GetStats() const noexcept
{
	return {
		static_cast<std::uint32_t>(speciesMetaCPU_.size()),
		speciesResident_.load(std::memory_order_relaxed),
		cachedCellsResidentCount_,
		cachedBladesResidentCount_,
		buildingFootprintsRasterized_,
		usedCachedMode_.load(std::memory_order_relaxed),
		lastDrawCalls_.load(std::memory_order_relaxed),
		lastEmittedBlades_.load(std::memory_order_relaxed),
		proceduralBlades_.load(std::memory_order_relaxed)
	};
}

} // namespace streamlod::adapter
