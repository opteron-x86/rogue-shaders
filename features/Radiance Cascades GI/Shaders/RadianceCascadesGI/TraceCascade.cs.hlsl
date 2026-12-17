// Direction-first 3D Hybrid Radiance Cascade Trace Pass (DX11 SM 5.0).
//
// Cascades 0..NearFieldCascades-1 trace screen-space intervals against the shared Hi-Z depth pyramid
// and prefiltered linear radiance with Reverse-Z & thickness disocclusion handling; the part of a ray
// that leaves the screen continues against the world-space proxies and terrain.
// Higher cascades trace world-space intervals against the optional Dynamic LOD world proxy (t25-t27).
// Rays still open after the outermost cascade take PhysicalSky / DynamicCubemaps / ambient sky radiance,
// scaled by Skylighting's directional sky visibility at the probe. Atlas alpha tracks physical
// transport. Only screen hits affect local AO, since Lighting.hlsl already applies Skylighting.

#include "RadianceCascadesGI/Common.hlsli"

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
#endif

#include "RadianceCascadesGI/InteriorEnvironment.hlsli"

// Optional Dynamic LOD far-field geometry bindings (gated by UseWorldSceneProxy).
Texture2D<float> WorldTerrainHeight : register(t25);
Texture2D<float4> WorldTerrainAlbedo : register(t26);
StructuredBuffer<WorldProxyPrimitive> WorldProxyPrimitives : register(t27);
StructuredBuffer<uint> WorldProxyGrid : register(t4);
StructuredBuffer<uint4> WorldProxyMasks : register(t5);

// Six signed origin coordinates followed by 32x32, 8x8 and 2x2 tiles and one
// ranked fallback. Each list has one count and 48 indices (RadianceCascadesProxyGrid.h).
uint ProxyListOffset(float2 midpoint, float length)
{
	uint tile = 1092u;
	if (length <= 65536.0) {
		uint level = length <= 4096.0 ? 0u : (length <= 16384.0 ? 1u : 2u);
		uint dim = 32u >> (level * 2u);
		int2 origin = asint(uint2(WorldProxyGrid[level * 2u], WorldProxyGrid[level * 2u + 1u]));
		int2 local = int2(floor(midpoint * (float(dim) / 131072.0))) - origin;
		if (all(local >= 0) && all(local < int(dim))) {
			uint start = level == 0u ? 0u : (level == 1u ? 1024u : 1088u);
			tile = start + uint(local.y) * dim + uint(local.x);
		}
	}
	return 6u + tile * 49u;
}

RWTexture2D<float4> OutCascadeAtlas : register(u0);  // rgb = linear radiance, a = transmittance
#ifdef RCGI_SEPARATE_AO
RWTexture2D<unorm float> OutCascadeAo : register(u2);
#endif
#if defined(RCGI_CACHED_ORIGIN)
Texture2D<float4> ProbeOrigins : register(t6);
#else
RWTexture2D<float> OutProbeDepth : register(u1);     // Standard-Z depth [0..1] per probe
#endif

// Evaluates far-field sky / environment radiance when a ray escapes the outermost cascade.
rc_half3 EvaluateFarEnvironmentRadiance(float3 rayDirWS)
{
	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
	rc_half3 result = rc_half3(0.0, 0.0, 0.0);
	if (isInterior) {
		result = RcToHalf3(InteriorEnvironmentRadiance(rayDirWS));
	} else {
		// Exterior sky dome + subtle ground bounce below horizon
		const rc_half upMask = RcToHalf(smoothstep(-0.15, 0.15, rayDirWS.z));
		float3 skyColor = 0.0;
#if defined(PHYSICAL_SKY)
		if ((EnablePhysicalSky & RadianceCascades::kPhysicalSkyLutBit) != 0u) {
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
		rc_half3 envH = lerp(groundBounceH, skyColorH, upMask);
		result = RcToHalf3(RadianceCascades::CompressRadiance(float3(envH) * (SkyRadianceWeight * GIStrength)));
	}
	return result;
}

// Screen-space Hi-Z ray march over [tStart, tEnd] for near-field cascades.
// Geometry and depth calculations use FP32. Radiance accumulation uses min16float.
// outExitT receives the world-space distance where the ray left the screen (or tStart when the whole
// interval is behind the camera) so the caller can continue it against world-space geometry; it is -1
// when the ray hit something or stayed on screen for the whole interval.
void TraceNearFieldInterval(
	float3 originWS,
	float3 dirWS,
	float tStart,
	float tEnd,
	uint cascadeIdx,
	uint rayStepBudget,
	float stepJitter,
	out rc_half3 outRadiance,
	out rc_half outTransmittance,
	out float outExitT)
{
	outRadiance = rc_half3(0.0, 0.0, 0.0);
	outTransmittance = rc_half(1.0);
	outExitT = -1.0;

	const float3 originVS = mul(FrameBuffer::CameraView, float4(originWS, 1.0)).xyz;
	const float3 dirVS = mul((float3x3)FrameBuffer::CameraView, dirWS);

	float3 p0VS = originVS + dirVS * tStart;
	float3 p1VS = originVS + dirVS * tEnd;

	// Clip segment against camera near plane so projection never divides by negative or tiny Z.
	const float zNear = max(SharedData::CameraData.y * 1.05, 1.0);
	const bool exitsNear = p1VS.z < zNear;
	if (p0VS.z <= zNear && p1VS.z <= zNear) {
		outExitT = tStart;
		return;
	}
	if (p0VS.z < zNear) {
		float alpha = (zNear - p0VS.z) / max(p1VS.z - p0VS.z, 1e-5);
		p0VS = lerp(p0VS, p1VS, saturate(alpha));
	} else if (exitsNear) {
		float alpha = (zNear - p0VS.z) / min(p1VS.z - p0VS.z, -1e-5);
		p1VS = lerp(p0VS, p1VS, saturate(alpha));
	}

	const float3 s0 = RadianceCascades::ProjectViewToScreen(p0VS);
	const float3 s1 = RadianceCascades::ProjectViewToScreen(p1VS);

	const float2 frameScale = FrameDim * RcpTexDim;
	const uint steps = max(rayStepBudget, 4u);
	const float invSteps = rcp(float(steps));

	// Adaptive Hi-Z coarse mip skips empty space quickly; fine mip validates surface thickness.
	// Without a Hi-Z pyramid (HiZMipCount <= 2) mips >= 2 are unavailable, so the fine mip stops at the
	// 2x2 depth reduction instead of reading an unbound texture as sky.
	const int coarseMip = (HiZMipCount > 2u) ? min(int(cascadeIdx) + 2, int(HiZMipCount) - 1) : 0;
	const int fineMip = (cascadeIdx == 0u) ? 0 : min(int(cascadeIdx), (HiZMipCount > 2u) ? 2 : 1);
	const float radianceMip = clamp(float(cascadeIdx) * 1.15, 0.0, 4.0);
	const float effectiveThickness = Thickness * (1.0 + 0.65 * float(cascadeIdx));

	const float2 coarseMipDim = max(FrameDim * exp2(-float(coarseMip)), 1.0);
	const float2 fineMipDim = max(FrameDim * exp2(-float(fineMip)), 1.0);

	// Step phase jittered per probe-direction and per frame (see StepJitter); the temporal filter
	// averages the varying sample positions instead of leaving fixed banding.
	float fracT = stepJitter * invSteps;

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
				const float hitDist = max(lerp(tStart, tEnd, t), 1.0);
				const float coneRadiusPx = (hitDist / max(rayLinZ, 1.0)) * (FrameDim.y * 0.5 / float(max(AngularRes, 1u)));
				const float coneBoost = RadianceCascades::GlossyEnabled() ? 0.25 : 0.5;
				const float minMip = RadianceCascades::GlossyEnabled() ? radianceMip : max(radianceMip, 1.0);
				const float sampleMip = clamp(max(minMip, log2(max(coneRadiusPx * coneBoost, 1.0))), 0.0, 4.0);
				rc_half3 hitRad = RcToHalf3(RadiancePyramidTexture.SampleLevel(SamplerLinearClamp, sampleScreen.xy * frameScale, sampleMip));
				rc_half3 weightedHit = hitRad * (frontFacing * RcToHalf(GIStrength));
				outRadiance = RcToHalf3(RadianceCascades::CompressRadiance(float3(weightedHit))) * hitWeight;
				outTransmittance = rc_half(1.0) - hitWeight;
				return;
			}
		}
	}

	// A miss can leave the frustum after the last jittered sample, including through
	// the near plane. Continue from the actual boundary so jitter never moves it.
	const float3 upper = float3(1.0, 1.0, 1.0 - RadianceCascades::kSkyDepthEpsilon);
	[branch] if (UseWorldSceneProxy != 0u && (exitsNear || any(s1 < 0.0) || any(s1 >= upper)))
	{
		if (any(s0 < 0.0) || any(s0 >= upper)) {
			outExitT = tStart;
			return;
		}
		// Convert signed screen margins to homogeneous distances with view Z.
		// Only the planes crossed by the far endpoint constrain the exit.
		const float3 from = ((s1 < 0.0) ? s0 : (upper - s0)) * p0VS.z;
		const float3 beyond = max(-s1, s1 - upper) * p1VS.z;
		const float3 fraction = (beyond > 0.0) ? from / max(from + beyond, 1e-6) : 1.0;
		const float u = min(fraction.x, min(fraction.y, fraction.z));
		outExitT = clamp(dot(lerp(p0VS, p1VS, u) - originVS, dirVS), tStart, tEnd);
	}
}

// Coarse proxies lack atmospheric and local sun visibility. Limit unshadowed
// directional bounce to half the ambient luminance, preserving emission.
rc_half3 PhysicalProxyRadiance(float3 albedo, float emissive, float ndotl, float3 sunLinear, float3 ambientFill)
{
	const float3 ambient = max(ambientFill, 0.0);
	float3 direct = max(sunLinear, 0.0) * (ndotl * Math::INV_PI);
	const float directY = Color::RGBToLuminance(direct);
	const float budgetY = max(0.5 * Color::RGBToLuminance(ambient), 0.0);
	direct *= budgetY / max(budgetY + directY, 1e-5);
	const float3 reflected = saturate(albedo) * (0.5 * ambient + direct);
	const float3 emitted = max(albedo, 0.0) * max(emissive, 0.0);
	return RcToHalf3(RadianceCascades::CompressRadiance((reflected + emitted) * WorldProxyWeight * GIStrength));
}

// World-space mid/far-field trace over [tStart, tEnd] against the Dynamic LOD proxies and terrain.
void TraceWorldFieldInterval(
	float3 originWS,
	float3 dirWS,
	float tStart,
	float tEnd,
	uint rayStepBudget,
	float stepJitter,
	out rc_half3 outRadiance,
	out rc_half outTransmittance)
{
	outRadiance = rc_half3(0.0, 0.0, 0.0);
	outTransmittance = rc_half(1.0);

	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
	const float3 sunDir = RadianceCascades::SafeNormalize(SharedData::DirLightDirection.xyz, float3(0.0, 0.0, 1.0));
	const bool physicalLight = (EnablePhysicalSky & RadianceCascades::kPhysicalSkyDirLightBit) != 0u;
	const float3 sunLinear = ColorManagement::SceneToLinear(max(SharedData::DirLightColor.rgb, 0.0));
	const float3 ambientFill = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0)))));
	const rc_half3 sunColorH = RcToHalf3(sunLinear);
	const rc_half3 ambientFillH = RcToHalf3(ambientFill);

	// Dynamic LOD supplies the coarse primitives and terrain heightfield.
	[branch] if (UseWorldSceneProxy != 0u && !isInterior)
	{
		const float3 originAbs = originWS + FrameBuffer::CameraPosAdjust.xyz;

		float bestT = tEnd + 1.0;
		uint bestIndex = 0u;
		if (WorldProxyPrimitiveCount > 0u) {
			const float2 midpoint = originAbs.xy + dirWS.xy * (0.5 * (tStart + tEnd));
			uint list = 0u;
			uint maxCheck = min(WorldProxyPrimitiveCount, 48u);
			[branch] if (UseProxyGrid != 0u)
			{
				list = ProxyListOffset(midpoint, tEnd - tStart);
				maxCheck = min(maxCheck, WorldProxyGrid[list]);
			}

			uint i = 0u;
#if !defined(RCGI_SCALAR_GRID)
			// Masks cover only fine tiles. At extreme coordinates and for long
			// intervals use the full list, as the projection error can exceed the pad.
			[branch] if (UseProxyGrid == 2u && list < 6u + 1024u * 49u && tEnd <= 8192.0 && all(abs(originAbs) <= 4194304.0))
			{
				const float2 local = frac(midpoint * (1.0 / 4096.0)) * 8.0 + 4.0;
				const float2 halfSpan = abs(dirWS.xy) * ((tEnd - tStart) * (0.5 / 512.0));
				const uint2 lo = min(uint2(max(local - halfSpan, 0.0)), 15u);
				const uint2 hi = min(uint2(local + halfSpan), 15u);
				const uint base = ((list - 6u) / 49u) * 32u;
				uint2 bits = WorldProxyMasks[base + lo.x].xy & WorldProxyMasks[base + hi.x].zw &
					WorldProxyMasks[base + 16u + lo.y].xy & WorldProxyMasks[base + 16u + hi.y].zw;
				// The lowest remaining bit is the first sphere in the ranked list.
				// Do not reorder equal-distance hits, including across the 32-bit split.
				[loop] while (any(bits)) {
					const uint rank = bits.x != 0u ? firstbitlow(bits.x) : 32u + firstbitlow(bits.y);
					bits &= bits - (bits.x != 0u ? uint2(1u, 0u) : uint2(0u, 1u));
					const uint index = WorldProxyGrid[list + 1u + rank];
					const float4 sphere = WorldProxyPrimitives[index].centerRadius;
					const float hitT = RadianceCascades::IntersectSphereInterval(originAbs, dirWS, sphere.xyz, sphere.w, tStart, tEnd);
					if (hitT > 0.0 && hitT < bestT) {
						bestT = hitT;
						bestIndex = index;
					}
				}
				i = maxCheck;
			}
			// Overlap four grid and sphere lookups on the far cascades. ProxyGrid::Build
			// excludes invalid radii. All four spheres use the same ray interval, so the strict
			// comparison below retains the original nearest hit and breaks ties in list order.
			else if (UseProxyGrid != 0u && CascadeIndex >= NearFieldCascades)
			{
				[loop] for (; i + 3u < maxCheck; i += 4u)
				{
					const uint first = list + 1u + i;
					const uint4 ids = uint4(WorldProxyGrid[first], WorldProxyGrid[first + 1u],
						WorldProxyGrid[first + 2u], WorldProxyGrid[first + 3u]);
					float4 distances;
					[unroll] for (uint lane = 0u; lane < 4u; ++lane)
					{
						const float4 sphere = WorldProxyPrimitives[ids[lane]].centerRadius;
						distances[lane] = RadianceCascades::IntersectSphereInterval(originAbs, dirWS, sphere.xyz, sphere.w, tStart, tEnd);
					}
					[unroll] for (uint rank = 0u; rank < 4u; ++rank)
					{
						if (distances[rank] > 0.0 && distances[rank] < bestT) {
							bestT = distances[rank];
							bestIndex = ids[rank];
						}
					}
				}
			}
#endif
			// Finish partial batches here. Unmasked near-field rays and direct lists use
			// this loop for all candidates, including the radius check for external data.
			[loop] for (; i < maxCheck; ++i)
			{
				uint index = UseProxyGrid != 0u ? WorldProxyGrid[list + 1u + i] : i;
				float4 sphere = WorldProxyPrimitives[index].centerRadius;
				if (sphere.w <= 0.0)
					continue;
				float hitT = RadianceCascades::IntersectSphereInterval(originAbs, dirWS, sphere.xyz, sphere.w, tStart, min(tEnd, bestT));
				if (hitT > 0.0 && hitT < bestT) {
					bestT = hitT;
					bestIndex = index;
				}
			}
		}

		// Only terrain in front of the nearest sphere can occlude it. Test the
		// endpoint too, so a long jittered step cannot jump over a nearby hill.
		if (TerrainOriginAndScale.z > 0.0 && TerrainOriginAndScale.w > 0.0) {
			const uint terrainSteps = min(max(rayStepBudget, 4u), 12u);
			const float stepLen = (tEnd - tStart) / float(terrainSteps);
			[loop] for (uint s = 0u; s < terrainSteps; ++s)
			{
				float t = tStart + (float(s) + stepJitter) * stepLen;
				if (s > 0u && t - stepLen >= bestT)
					break;
				t = (bestT <= tEnd && s + 1u == terrainSteps) ? bestT : min(t, bestT);
				float3 sampleAbs = originAbs + dirWS * t;
				float2 terrainUV = (sampleAbs.xy - TerrainOriginAndScale.xy) * TerrainOriginAndScale.zw;
				if (any(terrainUV < 0.0) || any(terrainUV > 1.0))
					continue;

				float normH = WorldTerrainHeight.SampleLevel(SamplerLinearClamp, terrainUV, 0).x;
				float terrainZ = lerp(TerrainHeightMinMax.x, TerrainHeightMinMax.y, normH);
				if (sampleAbs.z <= terrainZ) {
					const float3 albedo = WorldTerrainAlbedo.SampleLevel(SamplerLinearClamp, terrainUV, 0).rgb;
					if (physicalLight) {
						outRadiance = PhysicalProxyRadiance(albedo, 0.0, saturate(sunDir.z), sunLinear, ambientFill);
					} else {
						rc_half3 terrainAlbedoH = RcToHalf3(max(albedo, 0.0));
						rc_half sunTerm = RcToHalf(saturate(sunDir.z * 0.7 + 0.3));
						rc_half3 litTerrainH = terrainAlbedoH * (sunColorH * (sunTerm * rc_half(Math::INV_PI)) + ambientFillH * rc_half(0.5));
						outRadiance = RcToHalf3(RadianceCascades::CompressRadiance(float3(litTerrainH) * WorldProxyWeight * GIStrength));
					}
					outTransmittance = rc_half(0.0);
					return;
				}
			}
		}

		if (bestT <= tEnd) {
			WorldProxyPrimitive hit = WorldProxyPrimitives[bestIndex];
			float3 hitPos = originAbs + dirWS * bestT;
			float3 normal = RadianceCascades::SafeNormalize(hitPos - hit.centerRadius.xyz, float3(0.0, 0.0, 1.0));
			if (physicalLight) {
				outRadiance = PhysicalProxyRadiance(hit.albedoEmissive.rgb, hit.albedoEmissive.a, saturate(dot(normal, sunDir)), sunLinear, ambientFill);
			} else {
				rc_half ndotl = RcToHalf(saturate(dot(normal, sunDir)));
				rc_half3 lit = RcToHalf3(hit.albedoEmissive.rgb) * (sunColorH * (ndotl * rc_half(Math::INV_PI)) + ambientFillH * rc_half(0.5) + RcToHalf(hit.albedoEmissive.a));
				outRadiance = RcToHalf3(RadianceCascades::CompressRadiance(float3(lit) * WorldProxyWeight * GIStrength));
			}
			outTransmittance = rc_half(0.0);
		}
	}
}

// Skylighting's directional sky visibility from the probe toward dirWS, blended by SkylightingWeight
// (1 = open sky). Skylighting stores visibility from a point, which already covers every occluder along
// the ray, so it is sampled once at the probe rather than per interval.
float EvaluateSkyVisibility(float3 originWS, float3 dirWS)
{
	float skyVis = 1.0;
#if defined(SKYLIGHTING)
	const bool isInterior = SharedData::InInterior || SharedData::HideSky;
	[branch] if (EnableSkylighting != 0u && !isInterior && SkylightingWeight > 0.0)
	{
		const float fade = Skylighting::GetFadeOutFactor(originWS);
		if (fade > 1e-3) {
			sh2 skySH = Skylighting::Sample(originWS, dirWS);
			const float dirVis = saturate(SphericalHarmonics::Unproject(skySH, dirWS));
			skyVis = lerp(1.0, dirVis, saturate(SkylightingWeight) * fade);
		}
	}
#endif
	return skyVis;
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID, uint3 group : SV_GroupID, uint2 lane : SV_GroupThreadID) {
	uint2 dirCoord, probeCoord;
#if defined(RCGI_CACHED_ORIGIN)
	// Walk all directions of an 8x8 probe tile together. Each group shares
	// one direction and nearby groups reuse the same origins and depth.
	[branch] if (TraceProbeTiles != 0u) {
		dirCoord = uint2(group.x & (AngularRes - 1u), group.x >> firstbitlow(AngularRes));
		probeCoord = group.yz * 8u + lane;
		if (any(probeCoord >= ProbeGridDim))
			return;
		dtid = dirCoord * ProbeGridDim + probeCoord;
	} else
#endif
	{
		// Direct trace and small or distant grids use contiguous atlas rows.
		if (any(dtid >= ProbeGridDim * AngularRes))
			return;
		dirCoord = dtid / ProbeGridDim;
		probeCoord = dtid - dirCoord * ProbeGridDim;
	}

#if defined(RCGI_CACHED_ORIGIN)
	const float4 origin = ProbeOrigins.Load(int3(probeCoord, 0));
#else
	const uint probeSpacing = max(BaseProbeSpacing, 1u) << CascadeIndex;
	const int2 maxFull = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 probePixel = RadianceCascades::ComputeProbePixel(probeCoord, probeSpacing, maxFull);
	const float probeStdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(probePixel, 0)).x);
	if (all(dirCoord == 0u))
		OutProbeDepth[probeCoord] = probeStdDepth;
	const float4 origin = RadianceCascades::TraceOrigin(NormalRoughnessTexture, probePixel, probeStdDepth);
#endif
	if (origin.w == 0.0) {
		OutCascadeAtlas[dtid] = float4(0.0, 0.0, 0.0, 1.0);
#ifdef RCGI_SEPARATE_AO
		OutCascadeAo[dtid] = 1.0;
#endif
		return;
	}

	const float3 originWS = origin.xyz;
	const float2 octUV = (float2(dirCoord) + 0.5) / float(AngularRes);
	const float3 dirWS = RadianceCascades::OctDecode(octUV);

	float tStart, tEnd;
	RadianceCascades::GetCascadeInterval(CascadeIndex, BaseIntervalLength, tStart, tEnd);

	const uint rayStepBudget = max(RaySteps, 4u);

	rc_half3 radiance = rc_half3(0.0, 0.0, 0.0);
	rc_half transmittance = rc_half(1.0);
#ifdef RCGI_SEPARATE_AO
	float aoTrans = 1.0;
#endif
	const float stepJitter = RadianceCascades::StepJitter(probeCoord, dirCoord, FrameIndex);

	if (CascadeIndex < NearFieldCascades) {
		float exitT;
		TraceNearFieldInterval(originWS, dirWS, tStart, tEnd, CascadeIndex, rayStepBudget, stepJitter, radiance, transmittance, exitT);
#ifdef RCGI_SEPARATE_AO
		aoTrans = float(transmittance);
#endif
		// Continue the off-screen remainder against world proxies and terrain.
		[branch] if (exitT >= 0.0 && exitT < tEnd && UseWorldSceneProxy != 0u)
		{
			rc_half3 worldRadiance;
			rc_half worldTransmittance;
			TraceWorldFieldInterval(originWS, dirWS, exitT, tEnd, rayStepBudget, stepJitter, worldRadiance, worldTransmittance);
			radiance += transmittance * worldRadiance;
			transmittance *= worldTransmittance;
		}
	} else {
		TraceWorldFieldInterval(originWS, dirWS, tStart, tEnd, rayStepBudget, stepJitter, radiance, transmittance);
	}

	// Outermost cascade closes open rays with directional sky / interior environment radiance. The share
	// of sky Skylighting reports as blocked off screen is replaced by dim bounced ambient from the occluder.
	if (CascadeIndex == CascadeCount - 1u && transmittance > rc_half(1e-4)) {
		const float skyVis = EvaluateSkyVisibility(originWS, dirWS);
		const float3 ambientFill = ColorManagement::SceneToLinear(Color::Ambient(max(0.0, SharedData::GetAmbient(float3(0.0, 0.0, 1.0)))));
		const float3 occluderFill = RadianceCascades::CompressRadiance(ambientFill * (0.25 * (1.0 - skyVis) * GIStrength));
		radiance += transmittance * (EvaluateFarEnvironmentRadiance(dirWS) * RcToHalf(skyVis) + RcToHalf3(occluderFill));
	}

	OutCascadeAtlas[dtid] = float4(RadianceCascades::SanitizeFloat3(max(float3(radiance), 0.0)), saturate(RadianceCascades::SanitizeFloat(float(transmittance))));
#ifdef RCGI_SEPARATE_AO
	OutCascadeAo[dtid] = saturate(RadianceCascades::SanitizeFloat(aoTrans));
#endif
}
