// Direction-first 3D Hybrid Radiance Cascade Near-Field Trace Pass — DX12 SM 6.6+ Wave-Accelerated Variant.
//
// Compiled at runtime via DX12ShaderCache (dxcompiler.dll, cs_6_6) when DX12Bridge is active.
// Self-contained (no FXC-only cbuffer-in-namespace includes) with bit-exact mathematical parity
// against DX11 TraceCascade.cs.hlsl for near-field cascades (0..NearFieldCascades-1):
//   - Wave-uniform WaveActiveAllTrue early-out for out-of-bounds, sky/distant, and behind-near-plane tiles
//   - Wave-uniform coarse Hi-Z empty-space lockstep skipping
//   - Exact jittered CameraViewProjInverse / CameraProj depth reconstruction & screen-space projection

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

	float MultiBounce;
	float MaxHistoryFrames;
	uint WriteResolveHistory;
	uint UseProxyGrid;

	float InteriorCacheWeight;
	uint InteriorTimeMS;
	uint TraceProbeTiles;
	uint InteriorPadding;
};

// Mirrors SharedDataCB::CameraData (offset 33 * 16 = 528 bytes) in src/SharedData.h.
cbuffer SharedDataCameraCB : register(b5)
{
	float4 SharedCameraData : packoffset(c33);
};

// Mirrors globals::FrameBuffer in src/Globals.h and package/Shaders/Common/FrameBuffer.hlsli.
cbuffer PerFrameCB : register(b12)
{
	row_major float4x4 CameraView : packoffset(c0);
	row_major float4x4 CameraProj : packoffset(c4);
	row_major float4x4 CameraViewInverse : packoffset(c28);
	row_major float4x4 CameraViewProjInverse : packoffset(c32);
};

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<float2> HiZPyramidTexture : register(t2);
Texture2D<float3> RadiancePyramidTexture : register(t3);

#if defined(ADAPTIVE_VRS)
// Optional conservative 16x16 shading-rate mask (0=1x1, 1=2x1, 2=1x2, 3=2x2).
// Gated behind ADAPTIVE_VRS so the default DX12 root signature (t0..t3) stays exact.
Texture2D<uint> ShadingRateMask : register(t4);
#endif

RWTexture2D<float4> OutCascadeAtlas : register(u0);  // rgb = linear radiance, a = transmittance
RWTexture2D<float> OutProbeDepth : register(u1);     // Standard-Z depth [0..1] per probe

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

#if defined(ADAPTIVE_VRS_DISABLE_FP16)
typedef float rc_half;
typedef float3 rc_half3;
#elif defined(DXC_NATIVE_FP16)
typedef float16_t rc_half;
typedef float16_t3 rc_half3;
#else
typedef min16float rc_half;
typedef min16float3 rc_half3;
#endif

static const float kFirstPersonZ = 18.0;
static const float kSkyDepthEpsilon = 1e-6;
static const float kMaxBounceLuminance = 24.0;
#if !defined(ADAPTIVE_VRS_DISABLE_FP16)
static const float kMaxFiniteFP16 = 65000.0;
#endif

rc_half ToHalf(float v)
{
#if defined(ADAPTIVE_VRS_DISABLE_FP16)
	return v;
#else
	return rc_half(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
#endif
}

rc_half3 ToHalf3(float3 v)
{
#if defined(ADAPTIVE_VRS_DISABLE_FP16)
	return v;
#else
	return rc_half3(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
#endif
}

#if defined(ADAPTIVE_VRS)
uint SampleVrsRate(int2 pixelCoord)
{
	uint2 tileDims;
	ShadingRateMask.GetDimensions(tileDims.x, tileDims.y);
	if (tileDims.x == 0u || tileDims.y == 0u)
		return 0u;
	uint2 tileCoord = min(uint2(max(pixelCoord, int2(0, 0))) >> 4u, tileDims - 1u);
	return min(ShadingRateMask.Load(int3(tileCoord, 0)), 3u);
}

uint AdjustRayStepsForVRS(uint baseSteps, uint cascadeIdx, uint waveMinRate)
{
	// Keep Cascade 0 contact GI at full step count; conservatively reduce steps only on coarse waves.
	if (cascadeIdx == 0u || waveMinRate == 0u)
		return baseSteps;
	if (waveMinRate == 3u)
		return max((baseSteps * 3u + 2u) >> 2u, 4u);
	return max((baseSteps * 7u + 4u) >> 3u, 4u);
}
#endif

bool IsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float SanitizeFloat(float v)
{
	return IsFiniteFloat(v) ? v : 0.0;
}

float3 SanitizeFloat3(float3 v)
{
	return float3(SanitizeFloat(v.x), SanitizeFloat(v.y), SanitizeFloat(v.z));
}

float3 SafeNormalize(float3 v, float3 fallback = float3(0.0, 0.0, 1.0))
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && IsFiniteFloat(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

float RGBToLuminance(float3 color)
{
#if defined(ENABLE_ACESCG)
	return dot(color, float3(0.2722287168, 0.6740817658, 0.0536895174));
#else
	return dot(color, float3(0.2125, 0.7154, 0.0721));
#endif
}

float3 CompressRadiance(float3 radiance)
{
	radiance = max(SanitizeFloat3(radiance), 0.0);
	float lum = RGBToLuminance(radiance);
	if (lum > kMaxBounceLuminance) {
		float compressed = kMaxBounceLuminance * (1.0 + log2(lum / kMaxBounceLuminance) * 0.25);
		radiance *= compressed / max(lum, 1e-5);
	}
	return radiance;
}

float ToNativeDepth(float standardDepth)
{
#ifdef REVERSE_Z
	return 1.0 - standardDepth;
#else
	return standardDepth;
#endif
}

float ToStandardDepth(float depth)
{
#ifdef REVERSE_Z
	return 1.0 - depth;
#else
	return depth;
#endif
}

float StandardDepthToLinear(float stdDepth)
{
	float nativeDepth = ToNativeDepth(stdDepth);
#ifdef REVERSE_Z
	return SharedCameraData.w / (nativeDepth * SharedCameraData.z + SharedCameraData.y);
#else
	return SharedCameraData.w / (-nativeDepth * SharedCameraData.z + SharedCameraData.x);
#endif
}

// Matches GBuffer::DecodeNormal in package/Shaders/Common/GBuffer.hlsli.
float3 DecodeNormal(float2 f)
{
	f = f * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return -SafeNormalize(n, float3(0.0, 0.0, 1.0));
}

float3 OctDecode(float2 uv)
{
	float2 f = uv * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return SafeNormalize(n, float3(0.0, 0.0, 1.0));
}

void GetCascadeInterval(uint cascadeIdx, float baseLen, out float tStart, out float tEnd)
{
	float pow4Curr = exp2(2.0 * float(cascadeIdx));
	float pow4Next = pow4Curr * 4.0;
	tStart = baseLen * ((pow4Curr - 1.0) / 3.0);
	tEnd = baseLen * ((pow4Next - 1.0) / 3.0);
}

int2 ComputeProbePixel(uint2 probeCoord, uint probeSpacing, int2 maxFull)
{
	int2 center = int2(probeCoord * probeSpacing + (probeSpacing >> 1u));
	return clamp(center, int2(0, 0), maxFull);
}

// Reconstructs camera-relative world position using exact jittered CameraViewProjInverse.
float3 ReconstructWorldPos(float2 viewportUV, float stdDepth)
{
	float nativeDepth = ToNativeDepth(stdDepth);
	float4 clipPos = float4(2.0 * float2(viewportUV.x, 1.0 - viewportUV.y) - 1.0, nativeDepth, 1.0);
	float4 worldPos = mul(CameraViewProjInverse, clipPos);
	return worldPos.xyz * rcp(max(abs(worldPos.w), 1e-6)) * (worldPos.w >= 0.0 ? 1.0 : -1.0);
}

// Projects a view-space position using exact jittered CameraProj matching DepthTexture.
float3 ProjectViewToScreen(float3 posVS)
{
	float4 clipPos = mul(CameraProj, float4(posVS, 1.0));
	float invW = rcp(max(abs(clipPos.w), 1e-6));
	float2 ndc = clipPos.xy * invW;
	float2 uv = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
	float stdZ = ToStandardDepth(clipPos.z * invW);
	return float3(uv, stdZ);
}

float LoadHiZStandardDepth(int2 mipCoord, int mip)
{
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	if (mip <= 0) {
		return ToStandardDepth(DepthTexture.Load(int3(clamp(mipCoord, int2(0, 0), maxFull), 0)).x);
	}
	if (mip == 1) {
		const int2 base = mipCoord << 1;
		float d0 = DepthTexture.Load(int3(clamp(base + int2(0, 0), int2(0, 0), maxFull), 0)).x;
		float d1 = DepthTexture.Load(int3(clamp(base + int2(1, 0), int2(0, 0), maxFull), 0)).x;
		float d2 = DepthTexture.Load(int3(clamp(base + int2(0, 1), int2(0, 0), maxFull), 0)).x;
		float d3 = DepthTexture.Load(int3(clamp(base + int2(1, 1), int2(0, 0), maxFull), 0)).x;
#ifdef REVERSE_Z
		return ToStandardDepth(max(max(d0, d1), max(d2, d3)));
#else
		return ToStandardDepth(min(min(d0, d1), min(d2, d3)));
#endif
	}
	const int hizMip = min(mip - 2, max(int(HiZMipCount) - 3, 0));
	const int2 hizMax = max(int2(HiZTexDim) >> hizMip, int2(1, 1)) - 1;
	return ToStandardDepth(HiZPyramidTexture.Load(int3(clamp(mipCoord, int2(0, 0), hizMax), hizMip)).y);
}

// Mirrors RadianceCascades::StepJitter in RadianceCascadesGI/Common.hlsli (keep the two bit-identical).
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

void TraceNearFieldWaveCoherent(
	float3 originWS,
	float3 dirWS,
	float tStart,
	float tEnd,
	uint cascadeIdx,
	uint rayStepBudget,
	float stepJitter,
	bool laneActive,
	out rc_half3 outRadiance,
	out rc_half outTransmittance)
{
	outRadiance = rc_half3(0.0, 0.0, 0.0);
	outTransmittance = rc_half(1.0);

	const float3 originVS = mul(CameraView, float4(originWS, 1.0)).xyz;
	const float3 dirVS = mul((float3x3)CameraView, dirWS);

	float3 p0VS = originVS + dirVS * tStart;
	float3 p1VS = originVS + dirVS * tEnd;

	const float zNear = max(SharedCameraData.y * 1.05, 1.0);
	bool rayValid = laneActive && !(p0VS.z <= zNear && p1VS.z <= zNear);
	if (rayValid) {
		if (p0VS.z < zNear) {
			float alpha = (zNear - p0VS.z) / max(p1VS.z - p0VS.z, 1e-5);
			p0VS = lerp(p0VS, p1VS, saturate(alpha));
		} else if (p1VS.z < zNear) {
			float alpha = (zNear - p0VS.z) / min(p1VS.z - p0VS.z, -1e-5);
			p1VS = lerp(p0VS, p1VS, saturate(alpha));
		}
	}

	// Wave-uniform early skip when every lane in this direction tile points behind the near plane.
	if (WaveActiveAllTrue(!rayValid))
		return;

	const float3 s0 = rayValid ? ProjectViewToScreen(p0VS) : 0.0;
	const float3 s1 = rayValid ? ProjectViewToScreen(p1VS) : 0.0;

	const float2 frameScale = FrameDim * RcpTexDim;
	const uint steps = max(rayStepBudget, 4u);
	const float invSteps = rcp(float(steps));

	const int coarseMip = (HiZMipCount > 2u) ? min(int(cascadeIdx) + 2, int(HiZMipCount) - 1) : 0;
	// Mirrors the DX11 trace: without a Hi-Z pyramid the fine mip stops at the 2x2 depth reduction.
	const int fineMip = (cascadeIdx == 0u) ? 0 : min(int(cascadeIdx), (HiZMipCount > 2u) ? 2 : 1);
	const float radianceMip = clamp(float(cascadeIdx) * 1.15, 0.0, 4.0);
	const float effectiveThickness = Thickness * (1.0 + 0.65 * float(cascadeIdx));

	const float2 coarseMipDim = max(FrameDim * exp2(-float(coarseMip)), 1.0);
	const float2 fineMipDim = max(FrameDim * exp2(-float(fineMip)), 1.0);
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));

	bool laneStillTracing = rayValid;
	float fracT = stepJitter * invSteps;

	[loop] for (uint step = 0u; step < steps; ++step)
	{
		if (WaveActiveAllTrue(!laneStillTracing))
			break;

		float t = fracT;
		fracT += invSteps;

		bool doFineCheck = false;
		float3 sampleScreen = 0.0;
		if (laneStillTracing) {
			sampleScreen = lerp(s0, s1, t);
			if (any(sampleScreen.xy < 0.0) || any(sampleScreen.xy >= 1.0) || sampleScreen.z <= 0.0 || sampleScreen.z >= 1.0 - kSkyDepthEpsilon) {
				laneStillTracing = false;
			} else if (coarseMip > fineMip) {
				int2 coarseCoord = int2(sampleScreen.xy * coarseMipDim);
				float coarseSurfZ = LoadHiZStandardDepth(coarseCoord, coarseMip);
				doFineCheck = !(sampleScreen.z < coarseSurfZ - 1e-4);
			} else {
				doFineCheck = true;
			}
		}

		// Wave-uniform coarse Hi-Z empty-space skip across coherent direction tiles.
		if (WaveActiveAllTrue(!doFineCheck))
			continue;

		if (doFineCheck) {
			int2 fineCoord = int2(sampleScreen.xy * fineMipDim);
			float surfStdZ = LoadHiZStandardDepth(fineCoord, fineMip);
			if (surfStdZ < 1.0 - kSkyDepthEpsilon) {
				float rayLinZ = StandardDepthToLinear(sampleScreen.z);
				float surfLinZ = StandardDepthToLinear(surfStdZ);
				float depthDiff = rayLinZ - surfLinZ;

				float distScale = 1.0 + surfLinZ * 0.0025;
				float maxThick = effectiveThickness * distScale;
				float minDepthDiff = max(0.5, surfLinZ * 0.00025);
				if (depthDiff > minDepthDiff && depthDiff < maxThick) {
					int2 fullPx = clamp(int2(sampleScreen.xy * FrameDim), int2(0, 0), maxFull);
					float3 hitNormalVS = DecodeNormal(NormalRoughnessTexture.Load(int3(fullPx, 0)).xy);
					rc_half frontFacing = ToHalf(saturate(-dot(hitNormalVS, dirVS) * 0.75 + 0.25));

					rc_half thickConfidence = ToHalf(1.0 - smoothstep(maxThick * 0.65, maxThick, depthDiff));
					float2 edgeDist = min(sampleScreen.xy, 1.0 - sampleScreen.xy);
					rc_half edgeFade = ToHalf(saturate(min(edgeDist.x, edgeDist.y) * 20.0));
					rc_half hitWeight = saturate(thickConfidence * edgeFade);

					if (hitWeight > rc_half(1e-3)) {
						rc_half3 hitRad = ToHalf3(RadiancePyramidTexture.SampleLevel(SamplerLinearClamp, sampleScreen.xy * frameScale, radianceMip));
						rc_half3 weightedHit = hitRad * (frontFacing * ToHalf(GIStrength));
						outRadiance = ToHalf3(CompressRadiance(float3(weightedHit))) * hitWeight;
						outTransmittance = rc_half(1.0) - hitWeight;
						laneStillTracing = false;
					}
				}
			}
		}
	}
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 atlasExtent = ProbeGridDim * AngularRes;
	const bool inBounds = all(dtid < atlasExtent);
	if (WaveActiveAllTrue(!inBounds))
		return;

	const uint2 dirCoord = inBounds ? (dtid / ProbeGridDim) : uint2(0u, 0u);
	const uint2 probeCoord = inBounds ? (dtid - dirCoord * ProbeGridDim) : uint2(0u, 0u);

	const uint probeSpacing = max(BaseProbeSpacing, 1u) << CascadeIndex;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 probePixel = ComputeProbePixel(probeCoord, probeSpacing, maxFull);

	const float probeStdDepth = inBounds ? ToStandardDepth(DepthTexture.Load(int3(probePixel, 0)).x) : 1.0;

	if (inBounds && dirCoord.x == 0u && dirCoord.y == 0u) {
		OutProbeDepth[probeCoord] = probeStdDepth;
	}

	const float probeLinZ = (probeStdDepth < 1.0 - kSkyDepthEpsilon) ? StandardDepthToLinear(probeStdDepth) : 0.0;
	const bool laneActive = inBounds &&
	                        (probeStdDepth < 1.0 - kSkyDepthEpsilon) &&
	                        (probeLinZ >= kFirstPersonZ) &&
	                        (probeLinZ <= DepthFadeEnd);

	// Wave-uniform early exit for sky/distant probe tiles.
	if (WaveActiveAllTrue(!laneActive)) {
		if (inBounds)
			OutCascadeAtlas[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	float3 originWS = 0.0;
	float3 dirWS = float3(0.0, 0.0, 1.0);
	if (laneActive) {
		const float2 probeUV = (float2(probePixel) + 0.5) * RcpFrameDim;
		const float3 normalVS = DecodeNormal(NormalRoughnessTexture.Load(int3(probePixel, 0)).xy);
		const float3 normalWS = SafeNormalize(mul(CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
		const float3 surfaceWS = ReconstructWorldPos(probeUV, probeStdDepth);
		originWS = surfaceWS + normalWS * (NormalBias * (1.0 + probeLinZ * 0.002));

		const float2 octUV = (float2(dirCoord) + 0.5) / float(AngularRes);
		dirWS = OctDecode(octUV);
	}

	float tStart, tEnd;
	GetCascadeInterval(CascadeIndex, BaseIntervalLength, tStart, tEnd);

	uint rayStepBudget = max(RaySteps, 4u);
#if defined(ADAPTIVE_VRS)
	// Conservative wave-uniform VRS rate: if any active lane in the wave sits in a 1x1 tile, keep full steps.
	const uint laneRate = laneActive ? SampleVrsRate(probePixel) : 3u;
	const uint waveMinRate = WaveActiveMin(laneRate);
	rayStepBudget = AdjustRayStepsForVRS(rayStepBudget, CascadeIndex, waveMinRate);
#endif

	rc_half3 radiance = rc_half3(0.0, 0.0, 0.0);
	rc_half transmittance = rc_half(1.0);

	const float stepJitter = StepJitter(probeCoord, dirCoord, FrameIndex);
	TraceNearFieldWaveCoherent(originWS, dirWS, tStart, tEnd, CascadeIndex, rayStepBudget, stepJitter, laneActive, radiance, transmittance);

	if (inBounds) {
		OutCascadeAtlas[dtid] = laneActive ?
		                            float4(SanitizeFloat3(max(float3(radiance), 0.0)), saturate(SanitizeFloat(float(transmittance)))) :
		                            float4(0.0, 0.0, 0.0, 1.0);
	}
}
