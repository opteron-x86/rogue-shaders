#ifndef __EXPONENTIAL_HEIGHT_FOG_HLSLI__
#define __EXPONENTIAL_HEIGHT_FOG_HLSLI__

#include "Common/Color.hlsli"
#include "Common/ColorManagement.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/ViewAtmosphere.hlsli"
#include "ExponentialHeightFog/VolumetricFogCommon.hlsli"

#if defined(DYNAMIC_CUBEMAPS)
#	include "DynamicCubemaps/DynamicCubemaps.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#endif

#if defined(PHYSICAL_SKY)
#	include "PhysicalSky/Common.hlsli"
#endif

namespace ExponentialHeightFog
{
	float GetVanillaFogFade(float vanillaFogFade)
	{
		return SharedData::exponentialHeightFogSettings.respectVanillaFogFade != 0 ? vanillaFogFade : 1.0f;
	}

	bool ShouldDisableVanillaFog()
	{
		return SharedData::exponentialHeightFogSettings.enabled && SharedData::exponentialHeightFogSettings.disableVanillaFog != 0;
	}

	float4 GetExponentialHeightFogInternal(float3 positionWS, float3 cameraWS, float3 fogColor, bool useScreenPosition, float4 screenPosition, bool applyVolumetricFog)
	{
#if defined(PHYSICAL_SKY)
		// Reflection AP already includes this fog, including its extinction.
		if (ViewAtmosphere::ReflectionEnabled())
			return 0.0;
#endif
		float fogHeightFalloff = SharedData::exponentialHeightFogSettings.fogHeightFalloff * 0.001f;
		float fogDensity = SharedData::exponentialHeightFogSettings.fogDensity * 0.001f;
		float fogHeightFalloff2 = SharedData::exponentialHeightFogSettings.fogHeightFalloff2 * 0.001f;
		float fogDensity2 = SharedData::exponentialHeightFogSettings.fogDensity2 * 0.001f;
		if (fogDensity <= 0.0f && fogDensity2 <= 0.0f) {
			return 0.0f;
		}
		float3 viewToPos = positionWS;
		float viewToPosLength = length(viewToPos);
		float viewToPosLengthInv = rcp(max(viewToPosLength, 1e-4f));

		float rayStartHeight = cameraWS.z;
		float rayLength = viewToPosLength;

		float excludeDistance = SharedData::exponentialHeightFogSettings.startDistance;
		float4 local = float4(0, 0, 0, 1);
		// The main view ends at the local range without aerial perspective. Continue analytically
		// from that plane. Reflections and frames awaiting shaders integrate the entire ray here.
		[branch] if (applyVolumetricFog && ViewAtmosphere::LocalFogEnabled())
		{
			const float4 clip = mul(FrameBuffer::CameraViewProjUnjittered, float4(positionWS, 1));
			if (clip.w > 0.0) {
				float2 uv = clip.xy / clip.w * float2(0.5, -0.5) + 0.5;
				if (useScreenPosition && SharedData::viewAtmosphereSettings.lookupJitter > 0.0) {
					const float2 noise = float2(Random::InterleavedGradientNoise(screenPosition.xy, SharedData::FrameCount),
						Random::InterleavedGradientNoise(screenPosition.yx + 19.19, SharedData::FrameCount));
					uv += (noise * 2.0 - 1.0) * SharedData::viewAtmosphereSettings.lookupJitter / ViewAtmosphere::Data[0].grids[0].size.xy;
				}
				local = ViewAtmosphere::SampleLocalFog(uv, clip.w, SampColorSampler);
				const float endDepth = ViewAtmosphere::Data[0].grids[1].depth.y;
				if (clip.w <= endDepth)
					return float4(local.rgb / max(1.0 - local.a, 1e-4), saturate(1.0 - local.a));
				excludeDistance = max(excludeDistance, endDepth * viewToPosLength / clip.w);
			}
		}

		if (excludeDistance > 0) {
			excludeDistance = min(excludeDistance, viewToPosLength);
			float excludeIntersectionTime = excludeDistance * viewToPosLengthInv;
			float cameraToExclusionIntersectionZ = excludeIntersectionTime * viewToPos.z;
			float exclusionIntersectionZ = cameraWS.z + cameraToExclusionIntersectionZ;
			rayLength = (1.0f - excludeIntersectionTime) * viewToPosLength;
			rayStartHeight = exclusionIntersectionZ;
		}

		const float rayEndHeight = cameraWS.z + viewToPos.z;
		const float2 fogHeights = float2(SharedData::exponentialHeightFogSettings.fogHeight, SharedData::exponentialHeightFogSettings.fogHeight2);
		const float2 layerIntegrals = HeightDensityIntegral(rayStartHeight - fogHeights, rayEndHeight - fogHeights, float2(fogHeightFalloff, fogHeightFalloff2));
		float exponentialHeightLineIntegralCalc = fogDensity * layerIntegrals.x + fogDensity2 * layerIntegrals.y;
		float exponentialHeightLineIntegral = exponentialHeightLineIntegralCalc * rayLength;

		float expFogFactor = saturate(exp2(-exponentialHeightLineIntegral));

		float3 originalFogColor = lerp(fogColor, SharedData::exponentialHeightFogSettings.originalFogColorOverride.rgb, SharedData::exponentialHeightFogSettings.originalFogColorOverride.a);
		float3 fogInscatteringColor = originalFogColor * SharedData::exponentialHeightFogSettings.originalFogColorAmount;
		fogInscatteringColor += SharedData::exponentialHeightFogSettings.fogInscatteringColor.rgb * SharedData::exponentialHeightFogSettings.fogInscatteringColor.a;

#if defined(IBL) || defined(DYNAMIC_CUBEMAPS)
		float cubemapMipLevel = SharedData::exponentialHeightFogSettings.cubemapMipLevel;
		float3 cubemapDirection = normalize(lerp(positionWS, float3(0, 0, 1), saturate((cubemapMipLevel + 1) / 9)));
		float3 inscattering = 0.0;
		[branch] if (SharedData::InInterior)
		{
#	if defined(DYNAMIC_CUBEMAPS)
			if (SharedData::exponentialHeightFogSettings.useDynamicCubemaps > 0)
				inscattering = DynamicCubemaps::EnvTexture.SampleLevel(SampColorSampler, cubemapDirection, cubemapMipLevel).xyz;
#	endif
		}
		else
		{
#	if defined(IBL)
			if (SharedData::exponentialHeightFogSettings.useSkyIBL > 0)
				inscattering = ImageBasedLighting::GetSkyIBLColor(cubemapDirection);
#	endif
		}
		fogInscatteringColor += inscattering * SharedData::exponentialHeightFogSettings.inscatteringTint.rgb * SharedData::exponentialHeightFogSettings.inscatteringTint.a;
#endif

		// Callers blend with the returned opacity (.w), so the color must not be pre-weighted by it.
		fogColor = fogInscatteringColor;

		float3 directionalInscattering = 0;

		float3 viewDirection = viewToPos * viewToPosLengthInv;

		// Calculate directional light inscattering using Henyey-Greenstein phase function
		if (SharedData::exponentialHeightFogSettings.directionalInscatteringMultiplier > 0) {
			float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz);
#if defined(PHYSICAL_SKY) && defined(COMMON_HLSLI)
			if (SharedData::physSkyData.enabled) {
				float3 physSkyTransmittance = PhysSky::SampleDirLightTr(SampColorSampler);
				dirLightColor *= saturate(physSkyTransmittance);
			}
#endif
			float3 lightDirection = normalize(SharedData::DirLightDirection.xyz);
			float cosTheta = dot(lightDirection, viewDirection);
			float phase = HenyeyGreenstein(cosTheta, SharedData::exponentialHeightFogSettings.directionalInscatteringAnisotropy);
			float3 directionalLightInscattering = dirLightColor * phase;
			directionalInscattering = directionalLightInscattering * SharedData::exponentialHeightFogSettings.directionalInscatteringMultiplier;
		}

		fogColor += directionalInscattering;
		const float opacity = 1.0f - expFogFactor;
		if (local.a == 1.0 && !any(local.rgb))
			return float4(fogColor, opacity);
		const float combinedOpacity = saturate(1.0 - local.a * expFogFactor);
		return float4((local.rgb + local.a * fogColor * opacity) / max(combinedOpacity, 1e-4), combinedOpacity);
	}

	float4 GetExponentialHeightFog(float3 positionWS, float3 cameraWS, float3 fogColor)
	{
		return GetExponentialHeightFogInternal(positionWS, cameraWS, fogColor, false, 0.0f.xxxx, true);
	}

	float4 GetExponentialHeightFog(float3 positionWS, float3 cameraWS, float3 fogColor, float4 screenPosition)
	{
		return GetExponentialHeightFogInternal(positionWS, cameraWS, fogColor, true, screenPosition, true);
	}

	float4 GetExponentialHeightFogNoVolumetric(float3 positionWS, float3 cameraWS, float3 fogColor)
	{
		return GetExponentialHeightFogInternal(positionWS, cameraWS, fogColor, false, 0.0f.xxxx, false);
	}

	float4 GetExponentialHeightFogNoVolumetric(float3 positionWS, float3 cameraWS, float3 fogColor, float4 screenPosition)
	{
		return GetExponentialHeightFogInternal(positionWS, cameraWS, fogColor, true, screenPosition, false);
	}

	float GetSunlightFogAttenuation(float3 positionWS, float3 cameraWS)
	{
		float fogHeightFalloff = SharedData::exponentialHeightFogSettings.fogHeightFalloff * 0.001f;
		float fogDensity = SharedData::exponentialHeightFogSettings.fogDensity * 0.001f;
		float fogHeightFalloff2 = SharedData::exponentialHeightFogSettings.fogHeightFalloff2 * 0.001f;
		float fogDensity2 = SharedData::exponentialHeightFogSettings.fogDensity2 * 0.001f;
		if (fogDensity <= 0.0f && fogDensity2 <= 0.0f) {
			return 1.0f;
		}

		float exponent = fogHeightFalloff * max(positionWS.z + cameraWS.z - SharedData::exponentialHeightFogSettings.fogHeight, 0.0f);
		float localDensity = fogDensity * exp2(-exponent);
		float exponent2 = fogHeightFalloff2 * max(positionWS.z + cameraWS.z - SharedData::exponentialHeightFogSettings.fogHeight2, 0.0f);
		float localDensity2 = fogDensity2 * exp2(-exponent2);

		float3 lightDir = SharedData::DirLightDirection.xyz;
		float lightDirZ = lightDir.z;

		float sunlightFogAttenuation = 0.0f;

		// Integral = Density * (1 - exp2(-slope * inf)) / slope
		if (lightDirZ > 0.001f) {
			float slope = max(fogHeightFalloff * lightDirZ, 1e-8f);
			float slope2 = max(fogHeightFalloff2 * lightDirZ, 1e-8f);
			float exponentialHeightLineIntegral = localDensity / slope + localDensity2 / slope2;
			sunlightFogAttenuation = saturate(exp2(-exponentialHeightLineIntegral));
		}

		return lerp(1.0f, sunlightFogAttenuation, SharedData::exponentialHeightFogSettings.sunlightAttenuationAmount);
	}

	float GetSunFogAttenuation(float3 cameraWS)
	{
		float fogHeightFalloff = SharedData::exponentialHeightFogSettings.fogHeightFalloff * 0.001f;
		float fogDensity = SharedData::exponentialHeightFogSettings.fogDensity * 0.001f;
		float fogHeightFalloff2 = SharedData::exponentialHeightFogSettings.fogHeightFalloff2 * 0.001f;
		float fogDensity2 = SharedData::exponentialHeightFogSettings.fogDensity2 * 0.001f;
		if (fogDensity <= 0.0f && fogDensity2 <= 0.0f) {
			return 1.0f;
		}

		float exponent = fogHeightFalloff * max(cameraWS.z - SharedData::exponentialHeightFogSettings.fogHeight, 0.0f);
		float localDensity = fogDensity * exp2(-exponent);
		float exponent2 = fogHeightFalloff2 * max(cameraWS.z - SharedData::exponentialHeightFogSettings.fogHeight2, 0.0f);
		float localDensity2 = fogDensity2 * exp2(-exponent2);

		float3 lightDir = SharedData::DirLightDirection.xyz;
		float lightDirZ = lightDir.z;

		float sunFogAttenuation = 0.0f;

		// Integral = Density * (1 - exp2(-slope * inf)) / slope
		if (lightDirZ > 0.001f) {
			float slope = max(fogHeightFalloff * lightDirZ, 1e-8f);
			float slope2 = max(fogHeightFalloff2 * lightDirZ, 1e-8f);
			float exponentialHeightLineIntegral = localDensity / slope + localDensity2 / slope2;
			sunFogAttenuation = saturate(exp2(-exponentialHeightLineIntegral));
		}
		return sunFogAttenuation;
	}
}
#endif
