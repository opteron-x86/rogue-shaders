// Direction-first 3D Hybrid Radiance Cascade Trace Pass (DX11 SM 5.0).
//
// Cascades 0..NearFieldCascades-1 trace screen-space intervals against the shared Hi-Z depth pyramid
// and prefiltered linear radiance with Reverse-Z & thickness disocclusion handling.
// Higher cascades trace world-space intervals against Skylighting's 256x256x128 3D sky-visibility
// volume, optional StreamLOD WorldSceneProxy (t25-t27), and PhysicalSky / DynamicCubemaps fallback.

#include "RadianceCascadesGI/Common.hlsli"

#if defined(ADAPTIVE_VRS)
#	include "AdaptiveVRS/AdaptiveVRS.hlsli"
#endif

// Respect ADAPTIVE_VRS_DISABLE_FP16 on both standalone and Adaptive VRS builds so toggling
// AdaptiveVRS::settings.EnableFP16FastPath switches radiance accumulation between FP16 and FP32.
#if defined(ADAPTIVE_VRS_DISABLE_FP16)
typedef float rc_half;
typedef float3 rc_half3;

rc_half RcToHalf(float v)
{
	return v;
}

rc_half3 RcToHalf3(float3 v)
{
	return v;
}
#elif defined(ADAPTIVE_VRS)
typedef vrs_half rc_half;
typedef vrs_half3 rc_half3;

rc_half RcToHalf(float v)
{
	return AdaptiveVRS::ToHalf(v);
}

rc_half3 RcToHalf3(float3 v)
{
	return AdaptiveVRS::ToHalf3(v);
}
#else
typedef min16float rc_half;
typedef min16float3 rc_half3;
static const float kMaxFiniteFP16 = 65000.0;

rc_half RcToHalf(float v)
{
	return rc_half(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
}

rc_half3 RcToHalf3(float3 v)
{
	return rc_half3(clamp(v, -kMaxFiniteFP16, kMaxFiniteFP16));
}
#endif

#if defined(SKYLIGHTING)
#	define SKYLIGHTING_PROBE_REGISTER t8
#	define SKYLIGHTING_COVERAGE_REGISTER t21
#	define SKYLIGHTING_ZENITH_REGISTER t22
#	include "Skylighting/Skylighting.hlsli"
#endif

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float3> NormalRoughnessTexture : register(t1);
Texture2D<float2> HiZPyramidTexture : register(t2);
Texture2D<float3> RadiancePyramidTexture : register(t3);

#if defined(PHYSICAL_SKY)
Texture2D<float4> PhysSkySvLut : register(t16);
#endif

#if defined(DYNAMIC_CUBEMAPS)
TextureCube<float3> EnvReflectionsTexture : register(t17);
TextureCube<float3> EnvTexture : register(t18);
#endif

// Optional StreamLOD WorldSceneProxy far-field geometry bindings (gated by UseWorldSceneProxy).
Texture2D<float> WorldTerrainHeight : register(t25);
Texture2D<float4> WorldTerrainAlbedo : register(t26);
StructuredBuffer<WorldProxyPrimitive> WorldProxyPrimitives : register(t27);

#if defined(ADAPTIVE_VRS)
// Optional conservative 16x16 shading-rate mask bound when ADAPTIVE_VRS is enabled.
Texture2D<uint> ShadingRateMask : register(t28);

uint AdjustRayStepsForVRS(uint baseSteps, uint cascadeIdx, uint vrsRate)
{
	// Keep Cascade 0 contact GI at full step count; conservatively reduce steps only on coarse higher cascades.
	if (cascadeIdx == 0u || vrsRate == AdaptiveVRS::kRate1x1) {
		return baseSteps;
	}
	if (vrsRate == AdaptiveVRS::kRate2x2) {
		return max((baseSteps * 3u + 2u) >> 2u, 4u);
	}
	return max((baseSteps * 7u + 4u) >> 3u, 4u);
}
#endif

RWTexture2D<float4> OutCascadeAtlas : register(u0);  // rgb = linear radiance, a = transmittance
RWTexture2D<float> OutProbeDepth : register(u1);     // Standard-Z depth [0..1] per probe

// Evaluates far-field sky / environment radiance when a ray escapes the outermost cascade.
rc_half3 EvaluateFarEnvironmentRadiance(float3 rayDirWS)
{
	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
	rc_half3 result = rc_half3(0.0, 0.0, 0.0);
	if (isInterior) {
		float3 envColor = 0.0;
#if defined(DYNAMIC_CUBEMAPS)
		if (EnableDynamicCubemaps != 0u) {
			envColor = ColorManagement::SceneToLinear(max(EnvTexture.SampleLevel(SamplerLinearClamp, rayDirWS, 4.0), 0.0));
		} else
#endif
		{
			envColor = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(rayDirWS))));
		}
		result = RcToHalf3(RadianceCascades::CompressRadiance(envColor * InteriorFallbackWeight));
	} else {
		// Exterior sky dome + subtle ground bounce below horizon
		const rc_half upMask = RcToHalf(smoothstep(-0.15, 0.15, rayDirWS.z));
		float3 skyColor = 0.0;
#if defined(PHYSICAL_SKY)
		if (EnablePhysicalSky != 0u) {
			skyColor = RadianceCascades::SamplePhysicalSkyLUT(PhysSkySvLut, SamplerSkyWrapLinear, rayDirWS);
		} else
#endif
#if defined(DYNAMIC_CUBEMAPS)
			if (EnableDynamicCubemaps != 0u) {
			skyColor = ColorManagement::SceneToLinear(max(EnvReflectionsTexture.SampleLevel(SamplerLinearClamp, rayDirWS, 3.0), 0.0));
		} else
#endif
		{
			skyColor = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(rayDirWS))));
		}

		rc_half3 skyColorH = RcToHalf3(skyColor);
		rc_half3 groundBounceH = RcToHalf3(ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0))))) * 0.2);
		rc_half3 envH = lerp(groundBounceH, skyColorH, upMask) * RcToHalf(SkyRadianceWeight);
		result = RcToHalf3(RadianceCascades::CompressRadiance(float3(envH)));
	}
	return result;
}

// Screen-space Hi-Z ray march over [tStart, tEnd] for near-field cascades.
// All ray origins, directions, projections, Hi-Z coordinates, and depths remain strictly FP32;
// radiance accumulation is safely promoted to min16float unless ADAPTIVE_VRS_DISABLE_FP16 is set.
void TraceNearFieldInterval(
	float3 originWS,
	float3 dirWS,
	float tStart,
	float tEnd,
	uint cascadeIdx,
	uint rayStepBudget,
	out rc_half3 outRadiance,
	out rc_half outTransmittance)
{
	outRadiance = rc_half3(0.0, 0.0, 0.0);
	outTransmittance = rc_half(1.0);

	const float3 originVS = mul(FrameBuffer::CameraView, float4(originWS, 1.0)).xyz;
	const float3 dirVS = mul((float3x3)FrameBuffer::CameraView, dirWS);

	float3 p0VS = originVS + dirVS * tStart;
	float3 p1VS = originVS + dirVS * tEnd;

	// Clip segment against camera near plane so projection never divides by negative or tiny Z.
	const float zNear = max(SharedData::CameraData.y * 1.05, 1.0);
	if (p0VS.z <= zNear && p1VS.z <= zNear)
		return;
	if (p0VS.z < zNear) {
		float alpha = (zNear - p0VS.z) / max(p1VS.z - p0VS.z, 1e-5);
		p0VS = lerp(p0VS, p1VS, saturate(alpha));
	} else if (p1VS.z < zNear) {
		float alpha = (zNear - p0VS.z) / min(p1VS.z - p0VS.z, -1e-5);
		p1VS = lerp(p0VS, p1VS, saturate(alpha));
	}

	const float3 s0 = RadianceCascades::ProjectViewToScreen(p0VS);
	const float3 s1 = RadianceCascades::ProjectViewToScreen(p1VS);

	const float2 frameScale = FrameDim * RcpTexDim;
	const uint steps = max(rayStepBudget, 4u);
	const float invSteps = rcp(float(steps));

	// Adaptive Hi-Z coarse mip skips empty space quickly; fine mip validates surface thickness.
	const int coarseMip = (HiZMipCount > 2u) ? min(int(cascadeIdx) + 2, int(HiZMipCount) - 1) : 0;
	const int fineMip = (cascadeIdx == 0u) ? 0 : min(int(cascadeIdx), 2);
	const float radianceMip = clamp(float(cascadeIdx) * 1.15, 0.0, 4.0);
	const float effectiveThickness = Thickness * (1.0 + 0.65 * float(cascadeIdx));

	const float2 coarseMipDim = max(FrameDim * exp2(-float(coarseMip)), 1.0);
	const float2 fineMipDim = max(FrameDim * exp2(-float(fineMip)), 1.0);

	// Stratified step phase anchored per probe-direction avoids banding while staying temporally static.
	float fracT = 0.5 * invSteps;

	[loop] for (uint step = 0u; step < steps; ++step)
	{
		float t = fracT;
		fracT += invSteps;

		float3 sampleScreen = lerp(s0, s1, t);
		if (any(sampleScreen.xy < 0.0) || any(sampleScreen.xy >= 1.0) || sampleScreen.z <= 0.0 || sampleScreen.z >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
			break;

		// Coarse Hi-Z empty-space check: if ray is strictly in front of the closest depth in the Hi-Z tile, skip immediately.
		if (coarseMip > fineMip) {
			int2 coarseCoord = int2(sampleScreen.xy * coarseMipDim);
			float coarseSurfZ = RadianceCascades::LoadHiZStandardDepth(DepthTexture, HiZPyramidTexture, coarseCoord, coarseMip);
			if (sampleScreen.z < coarseSurfZ - 1e-4)
				continue;
		}

		int2 fineCoord = int2(sampleScreen.xy * fineMipDim);
		float surfStdZ = RadianceCascades::LoadHiZStandardDepth(DepthTexture, HiZPyramidTexture, fineCoord, fineMip);
		if (surfStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
			continue;

		float rayLinZ = RadianceCascades::StandardDepthToLinear(sampleScreen.z);
		float surfLinZ = RadianceCascades::StandardDepthToLinear(surfStdZ);
		float depthDiff = rayLinZ - surfLinZ;

		// Valid intersection when ray goes behind the visible surface within the allowed occluder thickness.
		// Keep crisp 0.5-unit entry on near/mid foliage and scale gently only on distant LOD geometry.
		float distScale = 1.0 + surfLinZ * 0.0025;
		float maxThick = effectiveThickness * distScale;
		float minDepthDiff = max(0.5, surfLinZ * 0.00025);
		if (depthDiff > minDepthDiff && depthDiff < maxThick) {
			int2 fullPx = clamp(int2(sampleScreen.xy * FrameDim), int2(0, 0), max(int2(FrameDim) - 1, int2(0, 0)));
			float3 hitNormalVS = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(fullPx, 0)).xy);
			rc_half frontFacing = RcToHalf(saturate(-dot(hitNormalVS, dirVS) * 0.75 + 0.25));

			rc_half thickConfidence = RcToHalf(1.0 - smoothstep(maxThick * 0.65, maxThick, depthDiff));
			float2 edgeDist = min(sampleScreen.xy, 1.0 - sampleScreen.xy);
			rc_half edgeFade = RcToHalf(saturate(min(edgeDist.x, edgeDist.y) * 20.0));
			rc_half hitWeight = saturate(thickConfidence * edgeFade);

			if (hitWeight > rc_half(1e-3)) {
				rc_half3 hitRad = RcToHalf3(RadiancePyramidTexture.SampleLevel(SamplerLinearClamp, sampleScreen.xy * frameScale, radianceMip));
				rc_half3 weightedHit = hitRad * (frontFacing * RcToHalf(GIStrength));
				outRadiance = RcToHalf3(RadianceCascades::CompressRadiance(float3(weightedHit))) * hitWeight;
				outTransmittance = rc_half(1.0) - hitWeight;
				return;
			}
		}
	}
}

// World-space mid/far-field trace over [tStart, tEnd] using StreamLOD WorldSceneProxy and Skylighting 3D volume.
void TraceWorldFieldInterval(
	float3 originWS,
	float3 dirWS,
	float tStart,
	float tEnd,
	uint rayStepBudget,
	out rc_half3 outRadiance,
	out rc_half outTransmittance)
{
	outRadiance = rc_half3(0.0, 0.0, 0.0);
	outTransmittance = rc_half(1.0);

	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
	const float3 sunDir = RadianceCascades::SafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0, 0.0, 1.0));
	const rc_half3 sunColorH = RcToHalf3(ColorManagement::SceneToLinear(max(SharedData::DirLightColor.rgb, 0.0)));
	const rc_half3 ambientFillH = RcToHalf3(ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0))))));

	// 1. Optional StreamLOD WorldSceneProxy: coarse proxy primitives + terrain heightfield intersection.
	[branch] if (UseWorldSceneProxy != 0u && !isInterior)
	{
		const float3 originAbs = originWS + FrameBuffer::CameraPosAdjust.xyz;

		// 1a. Coarse mountain/building/tree bounding sphere proxy list (t27).
		if (WorldProxyPrimitiveCount > 0u) {
			const uint maxCheck = min(WorldProxyPrimitiveCount, 48u);
			float bestT = tEnd + 1.0;
			float4 bestAlbedoEmissive = 0.0;
			float3 bestNormal = float3(0.0, 0.0, 1.0);

			[loop] for (uint i = 0u; i < maxCheck; ++i)
			{
				WorldProxyPrimitive prim = WorldProxyPrimitives[i];
				if (prim.centerRadius.w <= 0.0)
					continue;
				float hitT = RadianceCascades::IntersectSphereInterval(originAbs, dirWS, prim.centerRadius.xyz, prim.centerRadius.w, tStart, min(tEnd, bestT));
				if (hitT > 0.0 && hitT < bestT) {
					bestT = hitT;
					bestAlbedoEmissive = prim.albedoEmissive;
					float3 hitPos = originAbs + dirWS * hitT;
					bestNormal = RadianceCascades::SafeNormalize(hitPos - prim.centerRadius.xyz, float3(0.0, 0.0, 1.0));
				}
			}

			if (bestT <= tEnd) {
				rc_half ndotl = RcToHalf(saturate(dot(bestNormal, sunDir)));
				rc_half3 proxyAlbedoH = RcToHalf3(bestAlbedoEmissive.rgb);
				rc_half proxyEmissiveH = RcToHalf(bestAlbedoEmissive.a);
				rc_half3 litProxyH = proxyAlbedoH * (sunColorH * (ndotl * rc_half(Math::INV_PI)) + ambientFillH * rc_half(0.5) + proxyEmissiveH);
				outRadiance = RcToHalf3(RadianceCascades::CompressRadiance(float3(litProxyH) * WorldProxyWeight * GIStrength));
				outTransmittance = rc_half(0.0);
				return;
			}
		}

		// 1b. CDLOD terrain heightfield + macro albedo clipmap (t25, t26).
		if (TerrainOriginAndScale.z > 0.0 && TerrainOriginAndScale.w > 0.0) {
			const uint terrainSteps = min(max(rayStepBudget, 4u), 12u);
			const float stepLen = (tEnd - tStart) / float(terrainSteps);
			[loop] for (uint s = 0u; s < terrainSteps; ++s)
			{
				float t = tStart + (float(s) + 0.5) * stepLen;
				float3 sampleAbs = originAbs + dirWS * t;
				float2 terrainUV = (sampleAbs.xy - TerrainOriginAndScale.xy) * TerrainOriginAndScale.zw;
				if (any(terrainUV < 0.0) || any(terrainUV > 1.0))
					continue;

				float normH = WorldTerrainHeight.SampleLevel(SamplerLinearClamp, terrainUV, 0).x;
				float terrainZ = lerp(TerrainHeightMinMax.x, TerrainHeightMinMax.y, normH);
				if (sampleAbs.z <= terrainZ) {
					rc_half3 terrainAlbedoH = RcToHalf3(max(WorldTerrainAlbedo.SampleLevel(SamplerLinearClamp, terrainUV, 0).rgb, 0.0));
					rc_half sunTerm = RcToHalf(saturate(sunDir.z * 0.7 + 0.3));
					rc_half3 litTerrainH = terrainAlbedoH * (sunColorH * (sunTerm * rc_half(Math::INV_PI)) + ambientFillH * rc_half(0.5));
					outRadiance = RcToHalf3(RadianceCascades::CompressRadiance(float3(litTerrainH) * WorldProxyWeight * GIStrength));
					outTransmittance = rc_half(0.0);
					return;
				}
			}
		}
	}

	// 2. Skylighting 256x256x128 3D sky-visibility probe volume for off-screen world occlusion.
#if defined(SKYLIGHTING)
	[branch] if (EnableSkylighting != 0u && !isInterior && SkylightingWeight > 0.0)
	{
		// Sample two stratified points along the world-space interval inside the probe volume.
		float visAccum = 0.0;
		float weightAccum = 0.0;
		[unroll] for (uint s = 0u; s < 2u; ++s)
		{
			float fracS = (s == 0u) ? 0.3 : 0.75;
			float3 sampleMS = originWS + dirWS * lerp(tStart, tEnd, fracS);
			float fade = Skylighting::GetFadeOutFactor(sampleMS);
			if (fade > 1e-3) {
				sh2 skySH = Skylighting::Sample(sampleMS, dirWS);
				float dirVis = saturate(SphericalHarmonics::Unproject(skySH, dirWS));
				visAccum += lerp(1.0, dirVis, fade);
				weightAccum += 1.0;
			}
		}

		if (weightAccum > 0.0) {
			float avgVis = visAccum / weightAccum;
			rc_half skyTrans = RcToHalf(lerp(1.0, avgVis, saturate(SkylightingWeight)));
			// Occluded off-screen architecture contributes subtle bounced ambient fill proportional to occlusion.
			rc_half occludedFrac = saturate(rc_half(1.0) - skyTrans);
			outRadiance += RcToHalf3(RadianceCascades::CompressRadiance(float3(ambientFillH) * (0.25 * float(occludedFrac) * GIStrength)));
			outTransmittance *= skyTrans;
		}
	}
#endif
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 atlasExtent = ProbeGridDim * AngularRes;
	if (any(dtid >= atlasExtent))
		return;

	// Direction-first indexing: contiguous spatial probe tiles per octahedral direction.
	const uint2 dirCoord = dtid / ProbeGridDim;
	const uint2 probeCoord = dtid - dirCoord * ProbeGridDim;

	const uint probeSpacing = max(BaseProbeSpacing, 1u) << CascadeIndex;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 probePixel = RadianceCascades::ComputeProbePixel(probeCoord, probeSpacing, maxFull);

	const float probeStdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(probePixel, 0)).x);

	// Record probe depth once per spatial probe (dirCoord == 0) for bilateral merge and resolve.
	if (dirCoord.x == 0u && dirCoord.y == 0u) {
		OutProbeDepth[probeCoord] = probeStdDepth;
	}

	if (probeStdDepth >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutCascadeAtlas[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	const float2 probeUV = (float2(probePixel) + 0.5) * RcpFrameDim;
	const float probeLinZ = RadianceCascades::StandardDepthToLinear(probeStdDepth);
	if (probeLinZ < RadianceCascades::kFirstPersonZ || probeLinZ > DepthFadeEnd) {
		OutCascadeAtlas[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	const float3 normalVS = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(probePixel, 0)).xy), float3(0.0, 0.0, -1.0));
	const float3 normalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float3 surfaceWS = RadianceCascades::ReconstructWorldPos(probeUV, probeStdDepth);
	const float3 originWS = surfaceWS + normalWS * (NormalBias * (1.0 + probeLinZ * 0.002));

	const float2 octUV = (float2(dirCoord) + 0.5) / float(AngularRes);
	const float3 dirWS = RadianceCascades::OctDecode(octUV);

	float tStart, tEnd;
	RadianceCascades::GetCascadeInterval(CascadeIndex, BaseIntervalLength, tStart, tEnd);

	uint rayStepBudget = max(RaySteps, 4u);
#if defined(ADAPTIVE_VRS)
	const uint probeVrsRate = AdaptiveVRS::SampleShadingRate(ShadingRateMask, uint2(probePixel));
	rayStepBudget = AdjustRayStepsForVRS(rayStepBudget, CascadeIndex, probeVrsRate);
#endif

	rc_half3 radiance = rc_half3(0.0, 0.0, 0.0);
	rc_half transmittance = rc_half(1.0);

	if (CascadeIndex < NearFieldCascades) {
		TraceNearFieldInterval(originWS, dirWS, tStart, tEnd, CascadeIndex, rayStepBudget, radiance, transmittance);
	} else {
		TraceWorldFieldInterval(originWS, dirWS, tStart, tEnd, rayStepBudget, radiance, transmittance);
	}

	// Outermost cascade closes open rays with directional sky / interior environment radiance.
	if (CascadeIndex == CascadeCount - 1u && transmittance > rc_half(1e-4)) {
		radiance += transmittance * EvaluateFarEnvironmentRadiance(dirWS);
	}

	OutCascadeAtlas[dtid] = float4(RadianceCascades::SanitizeFloat3(max(float3(radiance), 0.0)), saturate(RadianceCascades::SanitizeFloat(float(transmittance))));
}
