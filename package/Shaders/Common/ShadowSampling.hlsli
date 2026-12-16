#ifndef __SHADOW_SAMPLING_DEPENDENCY_HLSL__
#define __SHADOW_SAMPLING_DEPENDENCY_HLSL__

#include "Common/ColorManagement.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"

#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"
#endif

#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"
#endif

#if defined(IBL)
#	include "IBL/IBL.hlsli"
#elif defined(SKYLIGHTING)
#	include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#endif

#include "Common/DirectionalShadowData.hlsli"

#if defined(LIGHTING) && defined(PSHADER)
#	include "Common/LightDisk.hlsli"
#	include "Common/PCSS.hlsli"
Texture2DArray<float> SunShadowMap : register(t19);
#endif

#if defined(VOLUMETRIC_SHADOWS)
#	include "VolumetricShadows/VolumetricShadows.hlsli"
#endif

namespace ShadowSampling
{
	static const float3 LightingSampleNormal = float3(0, 0, 1);
	static const float3 ImageBasedLightingNormal = float3(0, 0, -1);

	bool HasDirectionalShadows()
	{
		return SharedData::HasDirectionalShadows;
	}

#if defined(LIGHTING) && defined(PSHADER)
	// Choose one cascade stochastically, so the expected visibility is the
	// smooth crossfade without doubling the two-pass filter in the overlap.
	float SampleDirectionalPCSS(float3 position, float noise, float fallback, float3 surfaceNormal = float3(0.0, 0.0, 0.0))
	{
		float visibility = fallback;
		uint width, height, layers;
		SunShadowMap.GetDimensions(width, height, layers);
		[branch] if (HasDirectionalShadows() && !SharedData::InMapMenu && SharedData::ShadowUVPerDepth.x > 0.0 && width && width == height && layers >= 2) {
			const DirectionalShadowLightData sun = DirectionalShadowLights[0];
			const float depth = SharedData::GetScreenDepth(FrameBuffer::GetShadowDepth(position));
			const float limit = max(sun.EndSplitDistances.y, sun.DistantEndSplit);
			[branch] if ((sun.ShadowFlags & 1u) && depth < limit && sun.EndSplitDistances.x > 0.0) {
				uint cascade = depth >= sun.EndSplitDistances.y ? 2u : uint(depth >= sun.EndSplitDistances.x);
				if (sun.ShadowFlags & 2u) {
					float start = cascade == 0 ? sun.StartSplitDistances.y : sun.DistantStartSplit;
					float end = cascade == 0 ? sun.EndSplitDistances.x : sun.EndSplitDistances.y;
					if (cascade < 2 && start > 0.0 && depth > start && end > start && (cascade == 0 || sun.DistantEndSplit > end))
						cascade += uint(noise < smoothstep(start, end, depth));
				}

				const uint slice = (sun.ShadowFlags >> (8u * (cascade + 1u))) & 255u;
				const float scale = SharedData::ShadowUVPerDepth[cascade];
				[branch] if (slice < layers && scale > 0.0) {
					const float4x4 proj = cascade == 2 ? sun.DistantShadowProj : sun.ShadowProj[min(cascade, 1u)];
					const float texel = rcp(float(width));
					float3 worldPos = position + FrameBuffer::CameraPosAdjust.xyz;
					float2 receiverPlaneDZ = 0.0;
					const float normalLenSq = dot(surfaceNormal, surfaceNormal);
					if (normalLenSq > 1e-6) {
						const float3 gU = proj[0].xyz;
						const float3 gV = proj[1].xyz;
						const float3 gZ = proj[2].xyz;
						const float invDu = rsqrt(max(dot(gU, gU), 1e-12));
						const float invDv = rsqrt(max(dot(gV, gV), 1e-12));
						const float dz = sqrt(max(dot(gZ, gZ), 1e-12));
						const float3 N = surfaceNormal * rsqrt(max(normalLenSq, 1e-12));
						const float nDotL = saturate(dot(N, -gZ / dz));
						const float sinTheta = sqrt(saturate(1.0 - nDotL * nDotL));
						const float worldTexel = texel * max(invDu, invDv);
						worldPos += N * (worldTexel * (0.75 + 1.75 * sinTheta));
						const float nU = dot(N, gU * invDu);
						const float nV = dot(N, gV * invDv);
						receiverPlaneDZ = float2(nU * invDu, nV * invDv) * (dz / max(nDotL, 0.35));
					}
					const float3 ls = mul(proj, float4(worldPos, 1.0)).xyz;
					[branch] if (all(ls >= 0.0) && all(ls <= 1.0)) {
						// LightDisk returns sin/cos of half the angular diameter. Use the
						// solar half-angle (0.266 degrees) when Physical Sky is unavailable.
						float2 disk = LightDisk::DirectionalSource();
						float tangent = disk.x > 0.0 ? disk.x / max(disk.y, 0.01) : 0.00465;
						float receiver = ls.z - max(1.0 * texel / scale, 4.0 / 65535.0);
						float shadow = PCSS::Filter(SunShadowMap, LinearSampler, slice, ls.xy, receiver, frac(noise + 0.37),
							texel, 1.0 - texel, texel, tangent * sun.WeatherScale * scale, 1.0, 1u, true, 0.0, receiverPlaneDZ, 1.5 * texel);
						visibility = lerp(shadow, fallback, smoothstep(0.94 * limit, limit, depth));
					}
				}
			}
		}
		return visibility;
	}
#endif

	float GetWorldShadow(float3 positionWS, float3 offset)
	{
		if (SharedData::InInterior || SharedData::HideSky || SharedData::InMapMenu)
			return 1.0;

		float worldShadow = 1.0;
#if defined(TERRAIN_SHADOWS)
		worldShadow = TerrainShadows::GetTerrainShadow(positionWS + offset, LinearSampler);
#endif

#if defined(CLOUD_SHADOWS)
		worldShadow *= CloudShadows::GetCloudShadowMult(positionWS, LinearSampler);
#endif

		return worldShadow;
	}

	float Get3DFilteredShadow(float3 positionWS, float3 viewDirection, float2 screenPosition, out float surfaceShadow)
	{
#if defined(EFFECT)
		float viewRayLength = min(Permutation::EffectRadius * 0.2, 256);
		float3 startPosition = positionWS - viewDirection * viewRayLength;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#elif defined(UNDERWATER)
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS - viewDirection * viewRayLength;
#else
		float viewRayLength = 128.0;
		float3 startPosition = positionWS;
		float3 endPosition = positionWS + viewDirection * viewRayLength;
#endif

		float totalRayLength = distance(endPosition, startPosition);

		const float stepSize = 32.0;  // Fixed step size in world units

		uint sampleCount = clamp(uint(totalRayLength / stepSize + 0.5), 1, 4);
		float rcpSampleCount = rcp(sampleCount);

		float noise = Random::InterleavedGradientNoise(screenPosition, SharedData::FrameCount);

		float worldShadow = 0.0;
		for (uint i = 0; i < sampleCount; i++) {
			float t = (float(i) + noise) * rcpSampleCount;
			float3 sampledPositionWS = lerp(endPosition, startPosition, t);
			float worldShadowSample = ShadowSampling::GetWorldShadow(sampledPositionWS, FrameBuffer::CameraPosAdjust.xyz);
			surfaceShadow = worldShadowSample;
			worldShadow += worldShadowSample;
		}

		if (worldShadow == 0.0 && surfaceShadow == 0.0)
			return 0.0;

		worldShadow *= rcpSampleCount;

#if defined(VOLUMETRIC_SHADOWS)
		if (HasDirectionalShadows()) {
			float vsmSurfaceShadow;
			float shadow = VolumetricShadows::GetVSMShadow3D(startPosition, endPosition, noise, sampleCount, vsmSurfaceShadow);
			surfaceShadow *= vsmSurfaceShadow;
			return worldShadow * shadow;
		}
#else
		return worldShadow;
#endif

		return worldShadow;
	}

	float GetLightingShadow(float3 worldPosition, out float detailedShadow)
	{
		if (!HasDirectionalShadows()) {
			detailedShadow = 1.0;
			return 1.0;
		}

#if defined(VOLUMETRIC_SHADOWS)
		float shadow = VolumetricShadows::GetVSMShadow2D(worldPosition, detailedShadow);
		return shadow;
#else
		detailedShadow = 1.0;
		return 1.0;
#endif
	}

	float3 GetRawAmbientLighting()
	{
		return Color::Ambient(max(0, SharedData::GetAmbient(LightingSampleNormal)));
	}

	float3 GetAmbientLighting(float3 positionMS)
	{
		float3 ambientColor = GetRawAmbientLighting();

#if defined(IBL)
		if (SharedData::iblSettings.EnableIBL) {
			ambientColor = ImageBasedLighting::GetDiffuseIBL(ambientColor, ImageBasedLightingNormal, positionMS);
		}
#endif

		return ambientColor;
	}

	float3 GetDirectionalLighting()
	{
		return Color::DirectionalLight(SharedData::DirLightColor.xyz);
	}

	float3 GetSceneLightingColor(float3 positionMS)
	{
		return GetAmbientLighting(positionMS) + GetDirectionalLighting();
	}

	void ExtractLightingWithAmbient(float3 inputColor, float3 ambientColorAmb, out float3 dirColor, out float3 ambientColor)
	{
		float3 dirLightColorDir = GetDirectionalLighting();

		float inputLuma = Color::RGBToLuminance(inputColor);
		float ambientLuma = Color::RGBToLuminance(ambientColorAmb);
		float dirLightLuma = Color::RGBToLuminance(dirLightColorDir);

		float totalLuma = ambientLuma + dirLightLuma;

		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientColorAmb *= inputLuma / totalLuma;

		float3 dirLightColorAmb = max(0.0, inputColor - ambientColorAmb);

		dirColor = dirLightColorAmb;
		ambientColor = ambientColorAmb;
	}

	void ExtractLighting(float3 inputColor, float3 positionMS, out float3 dirColor, out float3 ambientColor)
	{
		ExtractLightingWithAmbient(inputColor, GetAmbientLighting(positionMS), dirColor, ambientColor);
	}
}

#endif  // __SHADOW_SAMPLING_DEPENDENCY_HLSL__
