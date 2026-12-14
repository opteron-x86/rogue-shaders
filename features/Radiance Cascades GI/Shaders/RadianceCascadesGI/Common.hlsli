#ifndef __RADIANCE_CASCADES_GI_COMMON_HLSLI__
#define __RADIANCE_CASCADES_GI_COMMON_HLSLI__

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

// Mirrors RadianceCascadesGI::RadianceCascadesCB in src/Features/RadianceCascadesGI.h (336 bytes).
cbuffer RadianceCascadesCB : register(b1)
{
	row_major float4x4 PrevViewProjUnjittered;

	float2 TexDim;
	float2 RcpTexDim;

	float2 FrameDim;
	float2 RcpFrameDim;

	uint2 HiZTexDim;
	uint HiZMipCount;
	uint FrameIndex;

	uint CascadeIndex;
	uint CascadeCount;
	uint BaseProbeSpacing;
	uint BaseAngularRes;

	uint2 ProbeGridDim;
	uint2 NextProbeGridDim;

	uint AngularRes;
	uint NextAngularRes;
	uint NearFieldCascades;
	uint RaySteps;

	float2 AtlasTexDim;
	float2 RcpAtlasTexDim;

	float BaseIntervalLength;
	float Thickness;
	float NormalBias;
	float DepthFadeStart;

	float DepthFadeEnd;
	float GIStrength;
	float GISaturation;
	float AOPower;

	float SpecularStrength;
	float SkyRadianceWeight;
	float SkylightingWeight;
	float WorldProxyWeight;

	float TemporalBlend;
	float BilateralDepthSigma;
	float BilateralNormalPower;
	float InteriorFallbackWeight;

	uint EnableSpecularGI;
	uint EnableSkylighting;
	uint EnablePhysicalSky;
	uint EnableDynamicCubemaps;

	uint UseWorldSceneProxy;
	uint WorldProxyPrimitiveCount;
	uint ResetHistory;
	uint ActiveBackendMode;

	float4 TerrainOriginAndScale;

	float2 TerrainHeightMinMax;
	float DepthFadeScaleConst;
	uint EnableBilateralFilter;

	float MultiBounce;       // Effective feedback share of last frame's GI (0 when history is invalid)
	float MaxHistoryFrames;  // Accumulated-frame cap for the temporal filter (>= 1)
	uint WriteResolveHistory;
	uint UseProxyGrid;  // 0: direct, 1: ranked lists, 2: lists with conservative XY masks

	float InteriorCacheWeight;
	uint InteriorTimeMS;
	uint TraceProbeTiles;
	uint InteriorPadding;
};

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);
SamplerState SamplerSkyWrapLinear : register(s2);

// Mirrors streamlod::WorldProxyPrimitive (32 bytes) bound on t27 when UseWorldSceneProxy != 0.
struct WorldProxyPrimitive
{
	float4 centerRadius;    // xyz = absolute world center, w = bounding radius (Skyrim units)
	float4 albedoEmissive;  // rgb = coarse surface linear albedo, a = emissive multiplier
};

namespace RadianceCascades
{
	bool GlossyEnabled()
	{
#ifdef RCGI_DIFFUSE_ONLY
		return false;
#else
		return EnableSpecularGI != 0u;
#endif
	}

	static const float kFirstPersonZ = 18.0;
	static const float kSkyDepthEpsilon = 1e-6;
	static const float kMaxBounceLuminance = 24.0;

	// IEEE-754 exponent-mask finite check: guaranteed not stripped by FXC without /Gis and matches DXC SM 6.6.
	bool IsFiniteFloat(float v)
	{
		return (asuint(v) & 0x7F800000u) != 0x7F800000u;
	}

	float SanitizeFloat(float v)
	{
		return IsFiniteFloat(v) ? v : 0.0;
	}

	float2 SanitizeFloat2(float2 v)
	{
		return float2(SanitizeFloat(v.x), SanitizeFloat(v.y));
	}

	float3 SanitizeFloat3(float3 v)
	{
		return float3(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z));
	}

	float4 SanitizeFloat4(float4 v)
	{
		return float4(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z), SanitizeFloat(v.w));
	}

	// Zero-length-safe vector normalization that never produces NaNs (e.g. zero interior DirLightDirection or coincident positions).
	float3 SafeNormalize(float3 v, float3 fallback = float3(0.0, 0.0, 1.0))
	{
		float lenSq = dot(v, v);
		return (lenSq > 1e-12 && IsFiniteFloat(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
	}

	// Luma-preserving soft firefly compression for HDR bounce stability.
	float3 CompressRadiance(float3 radiance)
	{
		radiance = max(SanitizeFloat3(radiance), 0.0);
		float lum = Color::RGBToLuminance(radiance);
		if (lum > kMaxBounceLuminance) {
			float compressed = kMaxBounceLuminance * (1.0 + log2(lum / kMaxBounceLuminance) * 0.25);
			radiance *= compressed / max(lum, 1e-5);
		}
		return radiance;
	}

	// Standard (not equal-area) octahedral sphere decode: uv in [0, 1]^2 -> unit world-space direction (Z-up friendly).
	// ResolveGI normalizes the hemisphere response of this grid at each surface.
	float3 OctDecode(float2 uv)
	{
		float2 f = uv * 2.0 - 1.0;
		float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
		float t = saturate(-n.z);
		n.x += (n.x >= 0.0) ? -t : t;
		n.y += (n.y >= 0.0) ? -t : t;
		return SafeNormalize(n, float3(0.0, 0.0, 1.0));
	}

	float2 OctEncode(float3 n)
	{
		float invL1 = rcp(max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6));
		n *= invL1;
		if (n.z < 0.0) {
			float2 signNotZero = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
			n.xy = (1.0 - abs(n.yx)) * signNotZero;
		}
		return n.xy * 0.5 + 0.5;
	}

	// One integer fetch per history tap. The low 16 bits store scaled linear depth (up to
	// 131008 units), the next 10 store a world-space normal, the upper 6 count half frames.
	// Zero is reserved for sky, hands and invalid history.
	uint PackHistory(float depth, float3 normalWS, float frames)
	{
		uint2 oct = uint2(round(saturate(OctEncode(normalWS)) * 31.0));
		uint count = uint(round(clamp(frames * 2.0, 2.0, 63.0)));
		return f32tof16(depth * 0.5) | (oct.x << 16u) | (oct.y << 21u) | (count << 26u);
	}

	float HistoryFrames(uint packed)
	{
		return float(packed >> 26u) * 0.5;
	}

	float HistoryConfidence(uint packed, float predictedDepth, float3 normalWS)
	{
		float depth = 2.0 * f16tof32(packed & 0xffffu);
		if ((packed >> 26u) == 0u || !IsFiniteFloat(depth) || !IsFiniteFloat(predictedDepth) || predictedDepth < kFirstPersonZ)
			return 0.0;

		// Allow small subpixel depth differences on a sloped surface. The previous
		// 15% cutoff accepted a background plane behind a projecting doorframe.
		float relDiff = abs(predictedDepth - depth) / max(predictedDepth, 64.0);
		float2 oct = float2((packed >> 16u) & 31u, (packed >> 21u) & 31u) / 31.0;
		float alignment = dot(normalWS, OctDecode(oct));
		return (1.0 - smoothstep(0.01, 0.04, relDiff)) * smoothstep(0.75, 0.95, alignment);
	}

	// Direction-first probe atlas indexing: each angular cell owns a contiguous (probeGridDim.x x probeGridDim.y) spatial tile.
	uint2 AtlasCoord(uint2 probeCoord, uint2 dirCoord, uint2 probeGridDim)
	{
		return dirCoord * probeGridDim + probeCoord;
	}

	// Exact telescoping 4^c interval partition so cascade c ends exactly where cascade c+1 starts.
	// tStart(c) = L0 * (4^c - 1) / 3, tEnd(c) = L0 * (4^(c+1) - 1) / 3.
	void GetCascadeInterval(uint cascadeIdx, float baseLen, out float tStart, out float tEnd)
	{
		float pow4Curr = exp2(2.0 * float(cascadeIdx));
		float pow4Next = pow4Curr * 4.0;
		tStart = baseLen * ((pow4Curr - 1.0) / 3.0);
		tEnd = baseLen * ((pow4Next - 1.0) / 3.0);
	}

	float GetDepthFade(float linearDepth)
	{
		float t = saturate((linearDepth - DepthFadeStart) * DepthFadeScaleConst);
		return t * t * (3.0 - 2.0 * t);
	}

	// Converts Standard-Z depth [0..1] (0 = near, 1 = far) to linear positive view-space Z in Skyrim units.
	float StandardDepthToLinear(float stdDepth)
	{
		return SharedData::GetScreenDepth(FrameBuffer::ToNativeDepth(stdDepth));
	}

	// Deterministic integer-aligned probe center texel inside each probe cell.
	int2 ComputeProbePixel(uint2 probeCoord, uint probeSpacing, int2 maxFull)
	{
		int2 center = int2(probeCoord * probeSpacing + (probeSpacing >> 1u));
		return clamp(center, int2(0, 0), maxFull);
	}

	// Reconstructs camera-relative world position from viewport UV in [0, 1] and Standard-Z depth in [0, 1].
	// Uses the exact jittered CameraViewProjInverse that matches Skyrim's rasterized DepthTexture so
	// world-space positions remain exact at all distances (including distant LOD terrain and objects).
	float3 ReconstructWorldPos(float2 viewportUV, float stdDepth)
	{
		float nativeDepth = FrameBuffer::ToNativeDepth(stdDepth);
		float4 clipPos = float4(2.0 * float2(viewportUV.x, 1.0 - viewportUV.y) - 1.0, nativeDepth, 1.0);
		float4 worldPos = mul(FrameBuffer::CameraViewProjInverse, clipPos);
		return worldPos.xyz * rcp(max(abs(worldPos.w), 1e-6)) * (worldPos.w >= 0.0 ? 1.0 : -1.0);
	}

	// Shared by the single-dispatch trace and the per-probe pass. The validity
	// bit must stay separate from the actual depth used by the cascade merge.
	float4 TraceOrigin(Texture2D<unorm float3> normalTex, int2 probePixel, float depth)
	{
		if (depth >= 1.0 - kSkyDepthEpsilon)
			return 0.0;

		const float2 probeUV = (float2(probePixel) + 0.5) * RcpFrameDim;
		const float probeLinZ = StandardDepthToLinear(depth);
		if (probeLinZ < kFirstPersonZ || probeLinZ > DepthFadeEnd)
			return 0.0;

		const float3 normalVS = SafeNormalize(GBuffer::DecodeNormal(normalTex.Load(int3(probePixel, 0)).xy), float3(0.0, 0.0, -1.0));
		const float3 normalWS = SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
		const float3 surfaceWS = ReconstructWorldPos(probeUV, depth);
		const float3 originWS = surfaceWS + normalWS * (NormalBias * (1.0 + probeLinZ * 0.002));
		return float4(originWS, 1.0);
	}

	// Projects a view-space position (positive Z forward) into viewport UV [0, 1]^2 and Standard-Z [0, 1]
	// using the exact jittered CameraProj matching DepthTexture and HiZPyramidTexture.
	float3 ProjectViewToScreen(float3 posVS)
	{
		float4 clipPos = mul(FrameBuffer::CameraProj, float4(posVS, 1.0));
		float invW = rcp(max(abs(clipPos.w), 1e-6));
		float2 ndc = clipPos.xy * invW;
		float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
		float stdZ = FrameBuffer::ToStandardDepth(clipPos.z * invW);
		return float3(uv, stdZ);
	}

	// Returns closest Standard-Z depth [0..1] at the given mip level.
	// Mip 0: full-res DepthTexture; Mip 1: 2x2 closest reduction; Mip >= 2: shared HiZPyramid.y (closest depth).
	float LoadHiZStandardDepth(Texture2D<float> depthTex, Texture2D<float2> hiZTex, int2 mipCoord, int mip)
	{
		const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
		float nativeDepth = 0.0;
		if (mip <= 0) {
			nativeDepth = depthTex.Load(int3(clamp(mipCoord, int2(0, 0), maxFull), 0)).x;
		} else if (mip == 1) {
			const int2 base = mipCoord << 1;
			float d0 = depthTex.Load(int3(clamp(base + int2(0, 0), int2(0, 0), maxFull), 0)).x;
			float d1 = depthTex.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maxFull), 0)).x;
			float d2 = depthTex.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maxFull), 0)).x;
			float d3 = depthTex.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maxFull), 0)).x;
#ifdef REVERSE_Z
			nativeDepth = max(max(d0, d1), max(d2, d3));
#else
			nativeDepth = min(min(d0, d1), min(d2, d3));
#endif
		} else {
			const int hizMip = min(mip - 2, max(int(HiZMipCount) - 3, 0));
			const int2 hizMax = max(int2(HiZTexDim) >> hizMip, int2(1, 1)) - 1;
			nativeDepth = hiZTex.Load(int3(clamp(mipCoord, int2(0, 0), hizMax), hizMip)).y;
		}
		return FrameBuffer::ToStandardDepth(nativeDepth);
	}

	// Mirrors PhysicalSky/Common.hlsli SkyViewLutUv without dragging in PhysicalSky's fixed global registers.
	float3 SamplePhysicalSkyLUT(Texture2D<float4> svLut, SamplerState sampSky, float3 rayDirWS)
	{
		uint2 lutDims;
		svLut.GetDimensions(lutDims.x, lutDims.y);
		float3 result = 0.0;
		if (lutDims.x > 0u && lutDims.y > 0u) {
			const float radius = max(SharedData::physSkyData.rPlanet, 1.0);
			const float viewRadius = max(SharedData::physSkyData.zCameraPlanet, radius);
			const float horizonDist = sqrt(max(0.0, (viewRadius - radius) * (viewRadius + radius)));
			const float horizonZenith = acos(clamp(-horizonDist / viewRadius, -1.0, 0.0));

			const float u = frac(atan2(rayDirWS.y, rayDirWS.x) * (0.5 * Math::INV_PI));
			const float zenith = acos(clamp(rayDirWS.z, -1.0, 1.0));
			const float vRaw = (zenith <= horizonZenith) ?
			                       0.5 * (1.0 - sqrt(saturate(1.0 - zenith / max(horizonZenith, 1e-4)))) :
			                       0.5 + 0.5 * sqrt(saturate((zenith - horizonZenith) / max(Math::PI - horizonZenith, 1e-4)));
			const float v = (0.5 + vRaw * (float(lutDims.y) - 1.0)) / float(lutDims.y);
			result = max(svLut.SampleLevel(sampSky, float2(u, v), 0).rgb, 0.0);
		}
		return result;
	}

	// Converts raw occlusion in [0, 1] into AOPower-shaped occlusion matching ScreenSpaceGI's ResolveAO.
	float ApplyAOPower(float rawOcclusion)
	{
		return 1.0 - pow(max(1.0 - saturate(rawOcclusion), 1e-6), AOPower);
	}

	// Enforces physical L1 SH realizability (|L1| <= sqrt(3) * L0) and prevents normalize(0) NaNs in ZH3 hallucination.
	void EnforceL1SHRealizability(inout float4 shY, inout float2 coCg, float3 normalWS)
	{
		shY.x = max(SanitizeFloat(shY.x), 0.0);
		if (shY.x <= 1e-6) {
			shY = 0.0;
			coCg = 0.0;
			return;
		}
		shY.yzw = SanitizeFloat3(shY.yzw);
		float l1Norm = length(shY.yzw);
		float maxL1 = shY.x * 1.7320508;
		if (l1Norm > maxL1 && l1Norm > 1e-6) {
			shY.yzw *= (maxL1 / l1Norm);
		} else if (l1Norm <= 1e-5) {
			shY.yzw = SphericalHarmonics::Evaluate(normalWS).yzw * (1e-4 * shY.x);
		}
	}

	// Ray entry into a proxy bounding sphere within [tMin, tMax]; returns -1.0 on miss.
	// Only the entry point counts: a ray that starts inside the sphere would otherwise "hit" the sphere's
	// far wall, which is not geometry, so a probe inside a large proxy (a mountain) would read as enclosed.
	float IntersectSphereInterval(float3 origin, float3 dir, float3 center, float radius, float tMin, float tMax)
	{
		float3 oc = origin - center;
		float b = dot(oc, dir);
		float c = dot(oc, oc) - radius * radius;
		if (c <= 0.0)
			return -1.0;
		float disc = b * b - c;
		if (disc < 0.0)
			return -1.0;
		float t0 = -b - sqrt(disc);
		return (t0 >= tMin && t0 <= tMax) ? t0 : -1.0;
	}

	// Per-frame step phase in [0, 1) for a probe direction: a hashed per-(probe, direction) offset plus a
	// golden-ratio advance each frame, so a fixed step count samples different depths every frame and the
	// temporal filter averages the result instead of leaving fixed banding.
	float StepJitter(uint2 probeCoord, uint2 dirCoord, uint frameIndex)
	{
		uint h = probeCoord.x * 73856093u ^ probeCoord.y * 19349663u ^ dirCoord.x * 83492791u ^ dirCoord.y * 2654435761u;
		h ^= h >> 16u;
		h *= 0x7feb352du;
		h ^= h >> 15u;
		h *= 0x846ca68bu;
		h ^= h >> 16u;
		return frac(float(h & 0x00FFFFFFu) * (1.0 / 16777216.0) + float(frameIndex & 1023u) * 0.61803399);
	}
}

#endif  // __RADIANCE_CASCADES_GI_COMMON_HLSLI__
