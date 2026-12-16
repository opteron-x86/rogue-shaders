#define COMPUTESHADER
#define PS_LINEAR_SHADOW_SAMPLER
#include "Common/Random.hlsli"
#include "Common/ViewAtmosphere.hlsli"
#ifdef PHYSICAL_SKY
#	include "PhysicalSky/Common.hlsli"
#elif defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif

SamplerState LinearSampler : register(s0);
SamplerComparisonState ShadowSampler : register(s1);
Texture3D<float4> MediumHistory : register(t0);
Texture2DArray<float4> DirectionalShadowMap : register(t1);
Texture2D<float4> MediumMsLut : register(t2);
RWTexture3D<float4> MediumSource : register(u0);
cbuffer MediumDispatch : register(b0)
{
	uint MediumLevel;
	uint DepthMipPlusOne;
	float2 TexelsPerCell;
};
Texture2D<float2> MediumHiZ : register(t6);

// The shared pyramid stores farthest native depth in red. Reject only if the
// entire interpolation footprint is behind geometry, with a half-slice guard.
bool BehindScene(ViewAtmosphere::Grid grid, uint3 coord)
{
	const int mip = int(DepthMipPlusOne) - 1;
	const int2 lo = int2(max(float2(coord.xy) - 0.5, 0.0) * TexelsPerCell);
	const int2 hi = max(lo, int2(ceil(min(float2(coord.xy) + 1.5, float2(grid.size.xy)) * TexelsPerCell)) - 1);
	const float4 depths = float4(MediumHiZ.Load(int3(lo, mip)).x, MediumHiZ.Load(int3(hi.x, lo.y, mip)).x,
		MediumHiZ.Load(int3(lo.x, hi.y, mip)).x, MediumHiZ.Load(int3(hi, mip)).x);
#ifdef REVERSE_Z
	const float farthest = min(min(depths.x, depths.y), min(depths.z, depths.w));
#else
	const float farthest = max(max(depths.x, depths.y), max(depths.z, depths.w));
#endif
	return ViewAtmosphere::Distance(grid, max(0.0, float(coord.z) - 0.5)) > SharedData::GetScreenDepth(farthest) * 1.01;
}

#include "Common/DirectionalShadowData.hlsli"
#include "Common/WindowShadow.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif

#ifdef EXP_HEIGHT_FOG
#	include "ExponentialHeightFog/VolumetricFogCommon.hlsli"
#	include "IBL/IBL.hlsli"
TextureCube<float3> MediumEnvironment : register(t31);
#	define SKYLIGHTING_PROBE_REGISTER t50
#	include "Skylighting/Skylighting.hlsli"
#	ifdef LIGHT_LIMIT_FIX
#		include "LightLimitFix/LightLimitFix.hlsli"
Texture2DArray<float> EngineLocalShadowMaps : register(t5);
cbuffer EngineLocalShadowCB : register(b1)
{
	LightLimitFix::LocalShadowData EngineLocalShadows[4];
};
#	endif
#	define VolumetricFogGridSize ViewAtmosphere::Data[0].grids[MediumLevel].size.xyz
#	define VolumetricFogInvGridSize (1.0 / VolumetricFogGridSize)
#	define VolumetricFogHasDirectionalShadowMap ((ViewAtmosphere::Data[0].flags.z & 1u) != 0u)
#	define VolumetricFogHasIBL ((ViewAtmosphere::Data[0].flags.z & 4u) != 0u)
#	define VolumetricFogHasSkylighting ((ViewAtmosphere::Data[0].flags.z & 8u) != 0u)
#	define VolumetricFogHasLocalLights ((ViewAtmosphere::Data[0].flags.z & 32u) != 0u)
#	define VolumetricFogHasLocalShadowCache ((ViewAtmosphere::Data[0].flags.z & 64u) != 0u)
#	define VolumetricFogHasEngineLocalShadows ((ViewAtmosphere::Data[0].flags.z & 128u) != 0u)
#	define VolumetricFogStateFrameIndexMod8 (SharedData::FrameCount & 7u)
uint4 Rand4DPCG32(int4 p)
{
	uint4 v = uint4(p) * 1664525u + 1013904223u;
	v.x += v.y * v.w;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v.w += v.y * v.z;
	v ^= v >> 16u;
	v.x += v.y * v.w;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v.w += v.y * v.z;
	return v;
}
#	include "ExponentialHeightFog/VolumetricFogLighting.hlsli"

float4 AnalyticalFogSource(float3 position, float3 materialPosition, float3 visibility)
{
	const SharedData::ExponentialHeightFogSettings fog = SharedData::exponentialHeightFogSettings;
	if (length(materialPosition) < fog.startDistance)
		return 0.0;
	const float height = materialPosition.z + FrameBuffer::CameraPosAdjust.z;
	const float density = 0.001 * (fog.fogDensity * exp2(-fog.fogHeightFalloff * 0.001 * max(height - fog.fogHeight, 0.0)) +
									  fog.fogDensity2 * exp2(-fog.fogHeightFalloff2 * 0.001 * max(height - fog.fogHeight2, 0.0)));
	const float extinction = density * 0.48045301392;
	if (extinction <= 0.0)
		return 0.0;
	float3 color = fog.fogInscatteringColor.rgb * fog.fogInscatteringColor.a;
	const float3 direction = normalize(position);
	const float3 cubeDirection = normalize(lerp(position, float3(0, 0, 1), saturate((fog.cubemapMipLevel + 1.0) / 9.0)));
	float3 environment = 0.0;
	if (!SharedData::InInterior && fog.useSkyIBL && VolumetricFogHasIBL)
		environment = ImageBasedLighting::GetSkyIBLColor(cubeDirection);
	if (SharedData::InInterior && fog.useDynamicCubemaps && (ViewAtmosphere::Data[0].flags.z & 1024u))
		environment = MediumEnvironment.SampleLevel(LinearSampler, cubeDirection, fog.cubemapMipLevel).rgb;
	color += environment * fog.inscatteringTint.rgb * fog.inscatteringTint.a;
	color += ComputeDirectionalLightColor(position) * ExponentialHeightFog::HenyeyGreenstein(dot(GetFogLightDirection(), direction), fog.directionalInscatteringAnisotropy) * fog.directionalInscatteringMultiplier * visibility;
	return float4(max(ColorManagement::SceneToLinear(color), 0.0) * extinction, extinction);
}
#endif

float MediumVisibility(float3 position, out float atmosphereVisibility, out float3 diffuseVisibility)
{
	float visibility = 1.0;
	atmosphereVisibility = 1.0;
	diffuseVisibility = 1.0;
#ifdef EXP_HEIGHT_FOG
	if (ViewAtmosphere::Data[0].flags.x == 2u) {
		visibility = SampleDirectionalShadow(position);
	} else
#endif
	if (ViewAtmosphere::Data[0].flags.z & 1u) {
		const DirectionalShadowLightData light = DirectionalShadowLights[0];
		const float depth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(position));
		if (light.EndSplitDistances.y > 0.0 && depth < light.EndSplitDistances.y) {
			const uint cascade = depth >= light.EndSplitDistances.x ? 1u : 0u;
			const float3 posLS = mul(light.ShadowProj[cascade], float4(position + FrameBuffer::CameraPosAdjust.xyz, 1)).xyz;
			if (all(posLS.xy >= 0.0) && all(posLS.xy <= 1.0)) {
				const float bias = SharedData::viewAtmosphereSettings.shadowBias;
				visibility *= dot(float4(DirectionalShadowMap.GatherRed(LinearSampler, float3(posLS.xy, cascade)) > posLS.z - bias), 0.25);
			}
		}
	}
#ifdef TERRAIN_SHADOWS
	if (!SharedData::InInterior && !SharedData::HideSky && (ViewAtmosphere::Data[0].flags.z & 256u))
		visibility *= TerrainShadows::GetTerrainShadow(position + FrameBuffer::CameraPosAdjust.xyz, LinearSampler);
#endif
	atmosphereVisibility = visibility;
	float layerShadow = 1.0;
#ifdef CLOUD_SHADOWS
	if (!SharedData::InInterior && !SharedData::HideSky && (ViewAtmosphere::Data[0].flags.z & 512u) && CloudShadows::IntersectCloudDist(position, SharedData::DirLightDirection.xyz) >= 0.0)
		layerShadow = CloudShadows::GetCloudShadowMult(position, LinearSampler);
#endif
#ifdef PHYSICAL_SKY
	[branch] if (SharedData::physSkyData.enabled)
	{
		const float volumeShadow = PhysSky::SampleCloudTransmittance(position + FrameBuffer::CameraPosAdjust.xyz, LinearSampler, true).x;
		const float2 remap = SharedData::physSkyData.cloudShadowRemapRange;
		// MS LUTs assume clear-sky illumination. Keep cloud transport on that source
		// beyond the direct-shadow box, including light scattered by the clouds.
		diffuseVisibility = atmosphereVisibility * PhysSky::Remap(layerShadow, remap.x, remap.y, 0, 1) * PhysSky::GetCloudDiffuseTransmittance(position + FrameBuffer::CameraPosAdjust.xyz);
		atmosphereVisibility *= PhysSky::Remap(layerShadow, remap.x, remap.y, 0, 1) * PhysSky::Remap(volumeShadow, remap.x, remap.y, 0, 1);
		visibility *= SharedData::physSkyData.directionalLightEnabled ? volumeShadow : 1.0;
	}
#endif
	return saturate(visibility * layerShadow);
}

#ifdef PHYSICAL_SKY
float3 AtmosphereLight(uint lightIndex, float3 position, float3 direction, float3 lightDir, float3 color, float3 rayleigh, float3 mie, float3 directVisibility, float3 diffuseVisibility)
{
	if (!any(color > 0.0) || dot(lightDir, lightDir) < 0.5 || !any(rayleigh + mie > 0.0))
		return 0.0;
	const float3 planet = PhysSky::GetMediumPlanetPosition(position);
	const float radius = length(planet);
	const float cosine = dot(direction, lightDir);
	const float3 tr = PhysSky::SampleAtmosphereLightTr(PhysSky::TexTrLut, LinearSampler, planet, lightDir, SharedData::physSkyData.diskAngularRadius[lightIndex]);
	const float3 ms = MediumMsLut.SampleLevel(LinearSampler, PhysSky::MsLutUv(radius, dot(planet / radius, lightDir)), 0).rgb;
	float fogTransmittance = 1.0;
#ifdef EXP_HEIGHT_FOG
	if (ViewAtmosphere::Data[0].flags.y != 0u)
		fogTransmittance = ExponentialHeightFog::EvaluateHeightFogLightTransmittance(position, FrameBuffer::CameraPosAdjust.xyz, lightDir);
#endif
	return color * (directVisibility * fogTransmittance * tr * (rayleigh * PhysSky::DiskRayleigh(cosine, lightIndex) + mie * PhysSky::SampleDiskPhase(cosine, lightIndex).z) + diffuseVisibility * (rayleigh + mie) * ms);
}

#endif

// One depth slice per group keeps the full sky + local shadow path within the SM5 register budget.
[numthreads(8, 8, 1)] void main(uint3 coord : SV_DispatchThreadID) {
	const ViewAtmosphere::Parameters info = ViewAtmosphere::Data[0];
	const ViewAtmosphere::Grid grid = info.grids[MediumLevel];
	if (any(coord >= grid.size.xyz))
		return;
	[branch] if (DepthMipPlusOne != 0u)
	{
		if (BehindScene(grid, coord)) {
			MediumSource[coord + grid.offset.xyz] = 0.0;
			return;
		}
	}
	const float3 center = ViewAtmosphere::Position(grid, coord, 0.5);
	float density = 0.0;
#ifdef EXP_HEIGHT_FOG
	if (info.flags.y && SharedData::exponentialHeightFogSettings.volumetricFogEnabled) {
		const SharedData::ExponentialHeightFogSettings fog = SharedData::exponentialHeightFogSettings;
		float pathLength = length(center);
		if (info.flags.x == 2u) {
			const float centerDepth = 0.5 * (ViewAtmosphere::Distance(grid, coord.z) + ViewAtmosphere::Distance(grid, coord.z + 1u));
			pathLength *= saturate(1.0 - info.grids[0].depth.x / centerDepth);
		} else {
			pathLength -= fog.volumetricFogStartDistance;
		}
		const float fade = saturate(pathLength / max(fog.volumetricFogNearFadeInDistance, 1.0));
		density = ExponentialHeightFog::EvaluateHeightFogExtinction(center, FrameBuffer::CameraPosAdjust.xyz) * fade;
		if (info.flags.x == 2u && density <= 0.0) {
			MediumSource[coord + grid.offset.xyz] = 0.0;
			return;
		}
	}
#endif
	const float3 previous = center + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
	const float4 clip = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(previous, 1));
	const float2 uv = clip.xy / max(clip.w, 1e-6) * float2(0.5, -0.5) + 0.5;
	const float previousDistance = info.flags.x == 2u ? clip.w : length(previous);
	const bool historyValid = info.history.x > 0.0 && SharedData::ResetHistory == 0u && clip.w > 0.0 && all(uv > 0.0) && all(uv < 1.0) && previousDistance >= grid.depth.x && previousDistance < grid.depth.y;
	const uint samples = info.flags.x == 2u && !historyValid && info.history.y > 0.0 ? clamp(SharedData::viewAtmosphereSettings.historyMissSamples, 1u, 16u) : 1u;
	const uint2 seed = Random::pcg2d(coord.xy + uint2(coord.z * 313u, MediumLevel * 997u));
	float4 source = 0.0;
	[loop] for (uint sampleIndex = 0; sampleIndex < samples; ++sampleIndex)
	{
		const float jitter = lerp(0.5, Random::R2Modified(SharedData::FrameCountAlwaysActive + sampleIndex, seed / 4294967295.0).x, info.history.y);
		const float2 xyJitter = Random::R2Modified(SharedData::FrameCountAlwaysActive + sampleIndex, seed.yx / 4294967295.0) - 0.5;
		const float3 offset = float3(0.5 + xyJitter * info.history.z, jitter);
		const float3 position = ViewAtmosphere::Position(grid, coord, offset);
		const float3 direction = normalize(position);
		float atmosphereVisibility;
		float3 diffuseVisibility;
		const float visibility = MediumVisibility(position, atmosphereVisibility, diffuseVisibility);
		float3 transmittance = 1.0;
		// Both the current sun projection and its transmittance map must be bound.
		const uint coloredSun = 1u | 2048u;
		[branch] if (SharedData::HasColoredShadows && (info.flags.z & coloredSun) == coloredSun)
			transmittance = WindowShadow::SceneTransmittance(position);
		const float3 directVisibility = visibility * transmittance;
		float3 light = 0.0;
#ifdef PHYSICAL_SKY
		[branch] if (info.flags.x == 3u)
		{
			const SharedData::PhysSkyData sky = SharedData::physSkyData;
			float3 rayleigh, mie, extinction;
			PhysSky::GetMediumCoefficients(position, rayleigh, mie, extinction);
			light = AtmosphereLight(0u, position, direction, sky.sunDir, sky.sunlightColor, rayleigh, mie, atmosphereVisibility * transmittance, diffuseVisibility);
			light += AtmosphereLight(1u, position, direction, sky.masserDir, sky.masserColor, rayleigh, mie, atmosphereVisibility, diffuseVisibility);
			light += AtmosphereLight(2u, position, direction, sky.secundaDir, sky.secundaColor, rayleigh, mie, atmosphereVisibility, diffuseVisibility);
			light *= sky.apLumMix;
		}
#endif
		float fogExtinction = 0.0;
#ifdef EXP_HEIGHT_FOG
		if (info.flags.y != 0u) {
			float4 fog;
			if (SharedData::exponentialHeightFogSettings.volumetricFogEnabled) {
				fog = ComputeLightScattering(coord, offset, position, directVisibility, density);
			} else {
				fog = AnalyticalFogSource(position, center, directVisibility);
			}
			fog *= 1000.0 / GAME_UNIT_TO_M;
			light += fog.rgb;
			fogExtinction = fog.a;
		}
#endif
		source += float4(max(light, 0.0), max(fogExtinction, 0.0));
	}
	source /= samples;
	if (historyValid) {
		const float slice = ViewAtmosphere::SourceSlice(grid, previousDistance);
		const float3 historyUv = ViewAtmosphere::AtlasUv(grid, uv, clamp(slice, 0.0, float(grid.size.z - 1u)));
		const float4 old = MediumHistory.SampleLevel(LinearSampler, historyUv, 0);
		const float extinctionChange = abs(old.a - source.a) / max(max(old.a, source.a), 1e-6);
		const float historyWeight = info.history.x * saturate(1.0 - extinctionChange * 4.0);
		if (all(isfinite(old)))
			source = lerp(source, old, historyWeight);
	}
	MediumSource[coord + grid.offset.xyz] = min(source, 65504.0);
}
