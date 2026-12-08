// Direction-first 3D Hybrid Radiance Cascade Trace Pass (DX11 SM 5.0).
//
// Cascades 0..NearFieldCascades-1 trace screen-space intervals against the shared Hi-Z depth pyramid
// and prefiltered linear radiance with Reverse-Z & thickness disocclusion handling.
// Higher cascades trace world-space intervals against Skylighting's 256x256x128 3D sky-visibility
// volume, optional StreamLOD WorldSceneProxy (t25-t27), and PhysicalSky / DynamicCubemaps fallback.

#include "RadianceCascadesGI/Common.hlsli"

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

RWTexture2D<float4> OutCascadeAtlas : register(u0);  // rgb = linear radiance, a = transmittance
RWTexture2D<float4> OutProbeDepth : register(u1);    // x = Standard-Z depth [0..1], yzw = view-space normal per probe

// Evaluates far-field sky / environment radiance when a ray escapes the outermost cascade.
float3 EvaluateFarEnvironmentRadiance(float3 rayDirWS)
{
	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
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
		return RadianceCascades::CompressRadiance(envColor * InteriorFallbackWeight);
	}

	// Exterior sky dome + subtle ground bounce below horizon
	const float upMask = smoothstep(-0.15, 0.15, rayDirWS.z);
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

	float3 groundBounce = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0))))) * 0.2;
	float3 env = lerp(groundBounce, skyColor, upMask) * SkyRadianceWeight;
	return RadianceCascades::CompressRadiance(env);
}

// Screen-space Hi-Z ray march over [tStart, tEnd] for near-field cascades.
void TraceNearFieldInterval(
	float3 originWS,
	float3 dirWS,
	float tStart,
	float tEnd,
	uint cascadeIdx,
	out float3 outRadiance,
	out float outTransmittance)
{
	outRadiance = 0.0;
	outTransmittance = 1.0;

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

	const float3 s0 = RadianceCascades::ProjectViewToScreenUnjittered(p0VS);
	const float3 s1 = RadianceCascades::ProjectViewToScreenUnjittered(p1VS);

	const float2 frameScale = FrameDim * RcpTexDim;
	const uint steps = max(RaySteps, 4u);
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
		float distScale = 1.0 + surfLinZ * 0.0025;
		float maxThick = effectiveThickness * distScale;
		float minDepthDiff = min(max(0.75, surfLinZ * 0.0015), maxThick * 0.25);
		if (depthDiff > minDepthDiff && depthDiff < maxThick) {
			int2 fullPx = clamp(int2(sampleScreen.xy * FrameDim), int2(0, 0), max(int2(FrameDim) - 1, int2(0, 0)));
			float3 hitNormalVS = GBuffer::DecodeNormal(NormalRoughnessTexture.Load(int3(fullPx, 0)).xy);
			float frontFacing = saturate(-dot(hitNormalVS, dirVS) * 0.75 + 0.25);

			// Smooth entry and exit thickness ramps plus volumetric transmittance composition
			// prevent thin swaying grass/pine needles from flipping discontinuously 0 <-> 1.
			float entryRamp = max(0.25, min(max(2.5, surfLinZ * 0.005), maxThick * 0.30));
			float entryConfidence = smoothstep(minDepthDiff, minDepthDiff + entryRamp, depthDiff);
			float thickConfidence = 1.0 - smoothstep(maxThick * 0.55, maxThick, depthDiff);
			float2 edgeDist = min(sampleScreen.xy, 1.0 - sampleScreen.xy);
			float edgeFade = saturate(min(edgeDist.x, edgeDist.y) * 20.0);
			float hitWeight = saturate(entryConfidence * thickConfidence * edgeFade);

			if (hitWeight > 1e-3) {
				float3 hitRad = RadiancePyramidTexture.SampleLevel(SamplerLinearClamp, sampleScreen.xy * frameScale, radianceMip);
				float contrib = outTransmittance * hitWeight;
				outRadiance += RadianceCascades::CompressRadiance(hitRad * frontFacing * GIStrength) * contrib;
				outTransmittance *= (1.0 - hitWeight);
				if (outTransmittance <= 0.02) {
					outTransmittance = 0.0;
					return;
				}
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
	out float3 outRadiance,
	out float outTransmittance)
{
	outRadiance = 0.0;
	outTransmittance = 1.0;

	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
	const float3 sunDir = RadianceCascades::SafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0, 0.0, 1.0));
	const float3 sunColor = ColorManagement::SceneToLinear(max(SharedData::DirLightColor.rgb, 0.0));
	const float3 ambientFill = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0)))));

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
				float ndotl = saturate(dot(bestNormal, sunDir));
				float3 litProxy = bestAlbedoEmissive.rgb * (sunColor * ndotl * Math::INV_PI + ambientFill * 0.5 + bestAlbedoEmissive.a);
				outRadiance = RadianceCascades::CompressRadiance(litProxy * WorldProxyWeight * GIStrength);
				outTransmittance = 0.0;
				return;
			}
		}

		// 1b. CDLOD terrain heightfield + macro albedo clipmap (t25, t26).
		if (TerrainOriginAndScale.z > 0.0 && TerrainOriginAndScale.w > 0.0) {
			const uint terrainSteps = min(max(RaySteps, 4u), 12u);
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
					float3 terrainAlbedo = max(WorldTerrainAlbedo.SampleLevel(SamplerLinearClamp, terrainUV, 0).rgb, 0.0);
					float sunTerm = saturate(sunDir.z * 0.7 + 0.3);
					float3 litTerrain = terrainAlbedo * (sunColor * sunTerm * Math::INV_PI + ambientFill * 0.5);
					outRadiance = RadianceCascades::CompressRadiance(litTerrain * WorldProxyWeight * GIStrength);
					outTransmittance = 0.0;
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
			float skyTrans = lerp(1.0, avgVis, saturate(SkylightingWeight));
			// Occluded off-screen architecture contributes subtle bounced ambient fill proportional to occlusion.
			float occludedFrac = saturate(1.0 - skyTrans);
			outRadiance += RadianceCascades::CompressRadiance(ambientFill * 0.25 * occludedFrac * GIStrength);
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

	int2 samplePixel;
	float probeStdDepth;
	float3 normalVS;
	RadianceCascades::SampleStableProbeSurface(DepthTexture, NormalRoughnessTexture, probePixel, maxFull, samplePixel, probeStdDepth, normalVS);

	// Record probe depth + view-space normal once per spatial probe (dirCoord == 0) for bilateral merge and resolve.
	if (dirCoord.x == 0u && dirCoord.y == 0u) {
		OutProbeDepth[probeCoord] = float4(probeStdDepth, normalVS);
	}

	if (probeStdDepth >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutCascadeAtlas[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	const float2 probeUV = (float2(samplePixel) + 0.5) * RcpFrameDim;
	const float probeLinZ = RadianceCascades::StandardDepthToLinear(probeStdDepth);
	if (probeLinZ < RadianceCascades::kFirstPersonZ || probeLinZ > DepthFadeEnd) {
		OutCascadeAtlas[dtid] = float4(0.0, 0.0, 0.0, 1.0);
		return;
	}

	const float3 normalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float3 surfaceWS = RadianceCascades::ReconstructWorldPosUnjittered(probeUV, probeStdDepth);
	const float3 originWS = surfaceWS + normalWS * (NormalBias * (1.0 + probeLinZ * 0.002));

	const float2 octUV = (float2(dirCoord) + 0.5) / float(AngularRes);
	const float3 dirWS = RadianceCascades::OctDecode(octUV);

	float tStart, tEnd;
	RadianceCascades::GetCascadeInterval(CascadeIndex, BaseIntervalLength, tStart, tEnd);

	float3 radiance = 0.0;
	float transmittance = 1.0;

	if (CascadeIndex < NearFieldCascades) {
		TraceNearFieldInterval(originWS, dirWS, tStart, tEnd, CascadeIndex, radiance, transmittance);
	} else {
		TraceWorldFieldInterval(originWS, dirWS, tStart, tEnd, radiance, transmittance);
	}

	// Outermost cascade closes open rays with directional sky / interior environment radiance.
	if (CascadeIndex == CascadeCount - 1u && transmittance > 1e-4) {
		radiance += transmittance * EvaluateFarEnvironmentRadiance(dirWS);
	}

	OutCascadeAtlas[dtid] = float4(RadianceCascades::SanitizeFloat3(max(radiance, 0.0)), saturate(RadianceCascades::SanitizeFloat(transmittance)));
}
