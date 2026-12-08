#ifndef __RADIANCE_CASCADES_GI_COMMON_HLSLI__
#define __RADIANCE_CASCADES_GI_COMMON_HLSLI__

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"

// Mirrors RadianceCascadesGI::RadianceCascadesCB in src/Features/RadianceCascadesGI.h (304 bytes).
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
	static const float kFirstPersonZ = 18.0;
	static const float kSkyDepthEpsilon = 1e-6;
	static const float kMaxBounceLuminance = 24.0;

	// NaN/Inf guards compatible with FXC SM 5.0 and DXC SM 6.6
	float SanitizeFloat(float v)
	{
		return (isfinite(v)) ? v : 0.0;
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
		return (lenSq > 1e-12 && isfinite(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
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

	// Equal-area octahedral sphere decode: uv in [0, 1]^2 -> unit world-space direction (Z-up friendly).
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
		return saturate((linearDepth - DepthFadeStart) * DepthFadeScaleConst);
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

	// Reads the probe's surface depth and view-space normal, recovering from 1-pixel sky pinholes
	// inside thin foliage canopies (pine needles / grass) without shifting solid or background probes.
	void SampleStableProbeSurface(
		Texture2D<float> depthTex,
		Texture2D<unorm float3> normalRoughnessTex,
		int2 probePixel,
		int2 maxFull,
		out int2 outSamplePixel,
		out float outStdDepth,
		out float3 outNormalVS)
	{
		outSamplePixel = probePixel;
		outStdDepth = FrameBuffer::ToStandardDepth(depthTex.Load(int3(probePixel, 0)).x);

		if (outStdDepth >= 1.0 - kSkyDepthEpsilon) {
			const int2 kCrossOffsets[4] = {
				int2(-1, 0),
				int2(1, 0),
				int2(0, -1),
				int2(0, 1)
			};

			float bestDepth = 1.0;
			int2 bestPixel = probePixel;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				int2 np = clamp(probePixel + kCrossOffsets[k], int2(0, 0), maxFull);
				float nd = FrameBuffer::ToStandardDepth(depthTex.Load(int3(np, 0)).x);
				if (nd < bestDepth) {
					bestDepth = nd;
					bestPixel = np;
				}
			}

			if (bestDepth < 1.0 - kSkyDepthEpsilon) {
				outSamplePixel = bestPixel;
				outStdDepth = bestDepth;
			}
		}

		if (outStdDepth < 1.0 - kSkyDepthEpsilon) {
			outNormalVS = SafeNormalize(GBuffer::DecodeNormal(normalRoughnessTex.Load(int3(outSamplePixel, 0)).xy), float3(0.0, 0.0, -1.0));
		} else {
			outNormalVS = float3(0.0, 0.0, -1.0);
		}
	}

	// Reconstructs view-space position using unjittered projection so TAA sub-pixel jitter
	// never shifts cascade ray starts across swaying foliage edges.
	float3 ReconstructViewPosUnjittered(float2 viewportUV, float stdDepth)
	{
		float nativeDepth = FrameBuffer::ToNativeDepth(stdDepth);
		float4 clipPos = float4(2.0 * float2(viewportUV.x, 1.0 - viewportUV.y) - 1.0, nativeDepth, 1.0);
		float4 viewPos = mul(FrameBuffer::CameraProjUnjitteredInverse, clipPos);
		return viewPos.xyz * rcp(max(abs(viewPos.w), 1e-6)) * (viewPos.w >= 0.0 ? 1.0 : -1.0);
	}

	// Reconstructs camera-relative world position from unjittered projection.
	float3 ReconstructWorldPosUnjittered(float2 viewportUV, float stdDepth)
	{
		float3 viewPos = ReconstructViewPosUnjittered(viewportUV, stdDepth);
		return mul(FrameBuffer::CameraViewInverse, float4(viewPos, 1.0)).xyz;
	}

	// Projects a view-space position (positive Z forward) into viewport UV [0, 1]^2 and Standard-Z [0, 1]
	// using unjittered projection so screen-space cascade marches stay temporally anchored.
	float3 ProjectViewToScreenUnjittered(float3 posVS)
	{
		float4 clipPos = mul(FrameBuffer::CameraProjUnjittered, float4(posVS, 1.0));
		float invW = rcp(max(abs(clipPos.w), 1e-6));
		float2 ndc = clipPos.xy * invW;
		float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
		float stdZ = FrameBuffer::ToStandardDepth(clipPos.z * invW);
		return float3(uv, stdZ);
	}

	// Reconstructs camera-relative world position from viewport UV in [0, 1] and Standard-Z depth in [0, 1].
	float3 ReconstructWorldPos(float2 viewportUV, float stdDepth)
	{
		return ReconstructWorldPosUnjittered(viewportUV, stdDepth);
	}

	// Projects a view-space position (positive Z forward) into viewport UV [0, 1]^2 and Standard-Z [0, 1].
	float3 ProjectViewToScreen(float3 posVS)
	{
		return ProjectViewToScreenUnjittered(posVS);
	}

	// Returns closest Standard-Z depth [0..1] at the given mip level.
	// Mip 0: full-res DepthTexture; Mip 1: 2x2 closest reduction; Mip >= 2: shared HiZPyramid.y (closest depth).
	float LoadHiZStandardDepth(Texture2D<float> depthTex, Texture2D<float2> hiZTex, int2 mipCoord, int mip)
	{
		const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
		if (mip <= 0) {
			return FrameBuffer::ToStandardDepth(depthTex.Load(int3(clamp(mipCoord, int2(0, 0), maxFull), 0)).x);
		}
		if (mip == 1) {
			const int2 base = mipCoord << 1;
			float d0 = depthTex.Load(int3(clamp(base + int2(0, 0), int2(0, 0), maxFull), 0)).x;
			float d1 = depthTex.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maxFull), 0)).x;
			float d2 = depthTex.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maxFull), 0)).x;
			float d3 = depthTex.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maxFull), 0)).x;
#ifdef REVERSE_Z
			return FrameBuffer::ToStandardDepth(max(max(d0, d1), max(d2, d3)));
#else
			return FrameBuffer::ToStandardDepth(min(min(d0, d1), min(d2, d3)));
#endif
		}
		const int hizMip = min(mip - 2, max(int(HiZMipCount) - 3, 0));
		const int2 hizMax = max(int2(HiZTexDim) >> hizMip, int2(1, 1)) - 1;
		return FrameBuffer::ToStandardDepth(hiZTex.Load(int3(clamp(mipCoord, int2(0, 0), hizMax), hizMip)).y);
	}

	// Mirrors PhysicalSky/Common.hlsli SkyViewLutUv without dragging in PhysicalSky's fixed global registers.
	float3 SamplePhysicalSkyLUT(Texture2D<float4> svLut, SamplerState sampSky, float3 rayDirWS)
	{
		uint2 lutDims;
		svLut.GetDimensions(lutDims.x, lutDims.y);
		if (lutDims.x == 0u || lutDims.y == 0u)
			return 0.0;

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
		return max(svLut.SampleLevel(sampSky, float2(u, v), 0).rgb, 0.0);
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

	// Ray-sphere closest positive intersection in [tMin, tMax]; returns -1.0 on miss.
	float IntersectSphereInterval(float3 origin, float3 dir, float3 center, float radius, float tMin, float tMax)
	{
		float3 oc = origin - center;
		float b = dot(oc, dir);
		float c = dot(oc, oc) - radius * radius;
		float disc = b * b - c;
		if (disc < 0.0)
			return -1.0;
		float root = sqrt(disc);
		float t0 = -b - root;
		if (t0 >= tMin && t0 <= tMax)
			return t0;
		float t1 = -b + root;
		if (t1 >= tMin && t1 <= tMax)
			return t1;
		return -1.0;
	}
}

#endif  // __RADIANCE_CASCADES_GI_COMMON_HLSLI__
