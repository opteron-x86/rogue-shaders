#include "Common/FrameBuffer.hlsli"
#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/PCSS.hlsli"
#include "Common/SharedData.hlsli"

#include "Common/Game.hlsli"
#include "LightLimitFix/Attenuation.hlsli"

namespace LightLimitFix
{

#include "LightLimitFix/Common.hlsli"

	cbuffer StrictLightData : register(b3)
	{
		uint NumStrictLights;
		int RoomIndex;
		uint ShadowBitMask;
		uint FirstPerson;
		float4 WorldEyePosition;
		Light StrictLights[15];
		float4 NativeWindowDelta;
	};

	StructuredBuffer<Light> lights : register(t35);
	StructuredBuffer<uint> lightList : register(t36);       //MAX_CLUSTER_LIGHTS * 16^3
	StructuredBuffer<LightGrid> lightGrid : register(t37);  //16^3

	struct LocalShadowData
	{
		column_major float4x4 ShadowProj;
		float4 Params;   // x: 0 spot / 1 hemisphere / 2 omni, y: radius (<= 0 = no data), z: depth bias, w: fade-in
		float4 Params2;  // x: spot cone falloff exponent, y: skinned receiver offset toward the light
		float4 Origin;
	};

	StructuredBuffer<LocalShadowData> LocalShadows : register(t102);
	Texture2DArray<float> LocalShadowMaps : register(t103);

	// Precomputed 64x64 GGX LTC LUTs (t75 & t124 are conflict-free across all PS/CS features).
	Texture2D<float4> LTC_Mat : register(t75);
	Texture2D<float2> LTC_Amp : register(t124);

	static const uint LOCAL_SHADOW_TYPE_SPOT = 0;
	static const uint LOCAL_SHADOW_TYPE_HEMISPHERE = 1;
	static const uint LOCAL_SHADOW_TYPE_OMNI = 2;

	// Mirrors LightLimitFix::PerFrame::LTCPointLightRadiusScale / LTCPointLightStrength (packed in SharedData::lightLimitFixSettings.pad0.xy).
	float GetLTCPointLightRadiusScale()
	{
		return SharedData::lightLimitFixSettings.pad0.x;
	}

	float GetLTCPointLightStrength()
	{
		return SharedData::lightLimitFixSettings.pad0.y;
	}

	/** @brief Derives a physical spherical emitter radius (game units) for a local or particle light. */
	float GetPointLightEmitterRadius(Light light, float radiusScale)
	{
		float baseRadius;
		if (light.lightFlags & LightFlags::Lightning) {
			baseRadius = sqrt(max(light.sizeBias, 0.0));
		} else if (light.lightFlags & LightFlags::InverseSquare) {
			baseRadius = clamp(sqrt(max(light.sizeBias, 0.0)) * 0.28, 5.0, min(light.radius * 0.12, 32.0));
		} else if (light.lightFlags & LightFlags::Simple) {
			baseRadius = clamp(light.radius * 0.07, 4.0, 18.0);
		} else {
			baseRadius = clamp(light.radius * 0.035, 6.0, 28.0);
		}
		return baseRadius * radiusScale;
	}

	bool GetClusterIndex(in float2 uv, in float z, inout uint clusterIndex)
	{
		const uint3 clusterSize = SharedData::lightLimitFixSettings.ClusterSize.xyz;

		if (!FrameBuffer::FrameParams.y)  // Fix first person lights
			uv = 0.5;

		z = max(z, SharedData::CameraData.y);

		uint clusterZ = log(z / SharedData::CameraData.y) * clusterSize.z / log(SharedData::CameraData.x / SharedData::CameraData.y);
		uint3 cluster = uint3(uint2(uv * clusterSize.xy), clusterZ);

		// Bounds validation to prevent out-of-range cluster indices
		if (any(cluster >= clusterSize))
			return false;

		clusterIndex = cluster.x + (clusterSize.x * cluster.y) + (clusterSize.x * clusterSize.y * cluster.z);
		return true;
	}

	bool IsLightIgnored(Light light)
	{
		if (light.lightFlags & LightLimitFix::LightFlags::Shadow) {
			return !(ShadowBitMask & (1 << light.shadowLightIndex));
		}

		bool lightIgnored = false;
		if ((light.lightFlags & LightFlags::PortalStrict) && RoomIndex >= 0) {
			lightIgnored = true;
			int roomIndex = RoomIndex;
			[unroll] for (int flagsIndex = 0; flagsIndex < 4; ++flagsIndex)
			{
				if (roomIndex < 32) {
					if (((light.roomFlags[flagsIndex] >> roomIndex) & 1) == 1) {
						lightIgnored = false;
					}
					break;
				}
				roomIndex -= 32;
			}
		}
		return lightIgnored;
	}

	float2x2 GetShadowRotationMatrix(float noise)
	{
		float angle = noise * Math::TAU;
		float sinAngle, cosAngle;
		sincos(angle, sinAngle, cosAngle);
		return float2x2(cosAngle, sinAngle, -sinAngle, cosAngle);
	}

	float SampleLocalShadowPCF(Texture2DArray<float> shadowMaps, SamplerState samp, uint slice, float2 uv, float receiverDepth, float noise, float2 clampMin, float2 clampMax, float texel, uint sampleCount, float radiusUV, float2 receiverPlaneDZ = float2(0.0, 0.0))
	{
		float shadow = 0.0;
		[branch] if (sampleCount <= 1)
		{
			shadow = PCSS::Tap(shadowMaps, samp, slice, uv, clamp(uv, clampMin, clampMax), receiverDepth, texel, receiverPlaneDZ);
		}
		else
		{
			const float2x2 rotationMatrix = GetShadowRotationMatrix(noise);
			const uint stride = sampleCount >= 8 ? 1 : 2;
			float sum = 0.0;
			[loop] for (uint i = 0; i < 8; i += stride)
			{
				float2 offset = mul(Random::SpiralSampleOffsets8[i], rotationMatrix) * radiusUV;
				sum += PCSS::Tap(shadowMaps, samp, slice, uv, clamp(uv + offset, clampMin, clampMax), receiverDepth, texel, receiverPlaneDZ);
			}
			shadow = sum * (stride == 1 ? 0.125 : 0.25);
		}
		return shadow;
	}

	float SampleLocalShadowPCSS(Texture2DArray<float> maps, SamplerState samp, uint slice, float2 uv, float receiver, float noise,
		float2 lo, float2 hi, float texel, uint sampleCount, float radiusUV, float emitterUV, float aspect, float spotAsymptote, float2 receiverPlaneDZ = float2(0.0, 0.0))
	{
		uint quality = SharedData::lightLimitFixSettings.LocalShadowPCSSQuality;
		float shadow = 1.0;
		[branch] if (quality != 0 && emitterUV > 0.0) {
			float minRadius = clamp(0.45 * radiusUV, 1.5 * texel, 3.0 * texel);
			shadow = PCSS::Filter(maps, samp, slice, uv, receiver, noise, lo, hi, texel, emitterUV, aspect, quality, false, spotAsymptote, receiverPlaneDZ, minRadius);
		} else {
			shadow = SampleLocalShadowPCF(maps, samp, slice, uv, receiver, noise, lo, hi, texel, sampleCount, radiusUV, receiverPlaneDZ);
		}
		return shadow;
	}

	float EmitterRadius(Light light)
	{
		const float scale = GetLTCPointLightRadiusScale();
		return GetPointLightEmitterRadius(light, scale > 0.0 ? scale : 1.0);
	}

	// position is relative to eyePosition; each cached projection is relative to its own Origin.
	float GetLocalShadow(Texture2DArray<float> shadowMaps, SamplerState samp, LocalShadowData data, uint slice, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float texel, uint sampleCount, float radiusUV, float emitterRadius = 0.0, float3 surfaceNormal = float3(0.0, 0.0, 0.0))
	{
		float rawShadow = 1.0;
		float fade = 0.0;

		[branch] if (data.Params.y > 0.0)
		{
			fade = data.Params.w;
			const uint shadowType = (uint)data.Params.x;
			const float3 baseShadowPos = position + (eyePosition - data.Origin.xyz) + towardLight * (skinnedReceiver ? data.Params2.y : 0.0);
			const float4 basePositionLS = mul(data.ShadowProj, float4(baseShadowPos, 1.0));
			const float normalLenSq = dot(surfaceNormal, surfaceNormal);
			const bool hasNormal = normalLenSq > 1e-6;
			const float3 N = hasNormal ? surfaceNormal * rsqrt(max(normalLenSq, 1e-12)) : float3(0.0, 0.0, 0.0);
			const float nDotL = hasNormal ? saturate(dot(N, towardLight)) : 1.0;
			const float sinTheta = sqrt(saturate(1.0 - nDotL * nDotL));

			[branch] if (shadowType == LOCAL_SHADOW_TYPE_SPOT)
			{
				// The vanilla mask only draws the frustum volume: behind the light and outside the cone is dark.
				rawShadow = 0.0;
				[branch] if (basePositionLS.w > 1e-4)
				{
					float4 positionLS = basePositionLS;
					if (hasNormal) {
						float2 projScale = float2(length(data.ShadowProj[0].xyz), length(data.ShadowProj[1].xyz));
						float worldTexel = 2.0 * basePositionLS.w * texel / max(min(projScale.x, projScale.y), 1e-6);
						float normalBias = min(worldTexel * (0.75 + 1.75 * sinTheta), 0.08 * basePositionLS.w);
						positionLS = mul(data.ShadowProj, float4(baseShadowPos + N * normalBias, 1.0));
					}
					[branch] if (positionLS.w > 1e-4)
					{
						float invW = rcp(positionLS.w);
						positionLS.xyz *= invW;
						[branch] if (all(abs(positionLS.xy) < 1.0) && positionLS.z >= 0.0)
						{
							float2 uv = positionLS.xy * 0.5 + 0.5;
							float2 receiverPlaneDZ = 0.0;
							if (hasNormal) {
								float3 gU = (data.ShadowProj[0].xyz - positionLS.x * data.ShadowProj[3].xyz) * (0.5 * invW);
								float3 gV = (data.ShadowProj[1].xyz - positionLS.y * data.ShadowProj[3].xyz) * (0.5 * invW);
								float3 gZ = (data.ShadowProj[2].xyz - positionLS.z * data.ShadowProj[3].xyz) * invW;
								float3 axb = cross(gU, gV);
								float axbLen = length(axb);
								if (axbLen > 1e-12) {
									float signL = dot(towardLight, axb) >= 0.0 ? 1.0 : -1.0;
									float denom = signL * max(signL * dot(N, axb), 0.35 * axbLen);
									receiverPlaneDZ = float2(dot(N, cross(gZ, gV)), dot(N, cross(gU, gZ))) / denom;
								}
							}
							float depthBias = max(data.Params.z * (1.0 + 1.5 * sinTheta), 4.0 / 65535.0);
							float receiverDepth = positionLS.z - depthBias;
							float spotFalloff = saturate(1.0 - pow(length(positionLS.xy), data.Params2.x));
							float3 w = data.ShadowProj[3].xyz;
							float asymptote = dot(data.ShadowProj[2].xyz, w) / max(dot(w, w), 1e-6);
							float emitterUV = 0.5 * emitterRadius * length(data.ShadowProj[0].xyz) * invW;
							rawShadow = SampleLocalShadowPCSS(shadowMaps, samp, slice, uv, receiverDepth, noise, texel, 1.0 - texel, texel, sampleCount, radiusUV, emitterUV, 1.0, asymptote, receiverPlaneDZ) * spotFalloff;
						}
					}
				}
			}
			else
			{
				const bool omni = shadowType == LOCAL_SHADOW_TYPE_OMNI;
				float4 positionLS = basePositionLS;
				if (hasNormal) {
					float baseDist = length(basePositionLS.xyz);
					float worldPerV = (omni ? 4.0 : 2.0) * (baseDist + abs(basePositionLS.z));
					float worldTexel = texel * worldPerV;
					float normalBias = min(worldTexel * (0.75 + 1.75 * sinTheta), 0.08 * baseDist);
					positionLS = mul(data.ShadowProj, float4(baseShadowPos + N * normalBias, 1.0));
				}
				const bool lowerHalf = positionLS.z < -1.0;
				[branch] if (omni || !lowerHalf)
				{
					float dist = max(length(positionLS.xyz), 1e-4);
					float3 dHat = positionLS.xyz / dist;
					float3 lightDirection = normalize(dHat + float3(0.0, 0.0, lowerHalf ? -1.0 : 1.0));
					// Must keep the sign: the lower paraboloid half has a negative axis term, and the
					// flip it produces is what maps that hemisphere. Clamping to a positive epsilon
					// collapses the whole lower half onto one edge texel. Matches vanilla Utility.hlsl.
					float axialTerm = lightDirection.z;
					axialTerm = abs(axialTerm) < 1e-4 ? (axialTerm < 0.0 ? -1e-4 : 1e-4) : axialTerm;
					float2 uv = lightDirection.xy / axialTerm * 0.5 + 0.5;
					float2 clampMin = texel;
					float2 clampMax = 1.0 - texel;
					if (omni) {
						uv.y = lowerHalf ? 1.0 - 0.5 * uv.y : 0.5 * uv.y;
						clampMin.y = lowerHalf ? 0.5 + texel : texel;
						clampMax.y = lowerHalf ? 1.0 - texel : 0.5 - texel;
					}

					float2 receiverPlaneDZ = 0.0;
					if (hasNormal) {
						float s = lowerHalf ? -1.0 : 1.0;
						float a = 1.0 + abs(dHat.z);
						float3 poleDir = dHat + float3(0.0, 0.0, s);
						float3 tU = s * (float3(1.0, 0.0, 0.0) - (dHat.x / a) * poleDir);
						float3 tV = float3(0.0, 1.0, 0.0) - (dHat.y / a) * poleDir;
						float3 nLS = mul((float3x3)data.ShadowProj, N);
						float nLSLenSq = dot(nLS, nLS);
						if (nLSLenSq > 1e-6) {
							nLS *= rsqrt(max(nLSLenSq, 1e-12));
							float nU = dot(nLS, tU);
							float nV = dot(nLS, tV);
							float nL = max(dot(nLS, -dHat), 0.35);
							float worldPerU = 2.0 * (dist + abs(positionLS.z));
							float worldPerV = (omni ? 4.0 : 2.0) * (dist + abs(positionLS.z));
							receiverPlaneDZ = float2(nU * worldPerU, nV * worldPerV) / (nL * max(data.Params.y, 1e-4));
						}
					}

					float depthBias = max(data.Params.z * (1.0 + 1.5 * sinTheta), 4.0 / 65535.0);
					float receiverDepth = saturate(dist / data.Params.y) - depthBias;
					float emitterUV = 0.5 * emitterRadius / max(dist + abs(positionLS.z), 1e-4);
					rawShadow = SampleLocalShadowPCSS(shadowMaps, samp, slice, uv, receiverDepth, noise, clampMin, clampMax, texel, sampleCount, radiusUV, emitterUV, omni ? 0.5 : 1.0, 0.0, receiverPlaneDZ);
				}
			}
		}

		return lerp(1.0, rawShadow, fade);
	}

	float GetLocalShadow(SamplerState samp, Light light, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float3 surfaceNormal = float3(0.0, 0.0, 0.0))
	{
		const uint slice = light.localShadowIndex;
		return GetLocalShadow(LocalShadowMaps, samp, LocalShadows[slice], slice, position, eyePosition, towardLight, skinnedReceiver, noise,
			SharedData::lightLimitFixSettings.LocalShadowTexelSize, SharedData::lightLimitFixSettings.LocalShadowSamples, SharedData::lightLimitFixSettings.LocalShadowFilterRadius, EmitterRadius(light), surfaceNormal);
	}

	// For receivers that skip a caster until it is cached: fades in the whole light, not just its shadow.
	float GetLocalShadowWithLightFade(SamplerState samp, Light light, float3 position, float3 eyePosition, float3 towardLight, bool skinnedReceiver, float noise, float3 surfaceNormal = float3(0.0, 0.0, 0.0))
	{
		const uint slice = light.localShadowIndex;
		LocalShadowData data = LocalShadows[slice];
		const float fadeIn = data.Params.w;
		data.Params.w = 1.0;
		return fadeIn * GetLocalShadow(LocalShadowMaps, samp, data, slice, position, eyePosition, towardLight, skinnedReceiver, noise,
							SharedData::lightLimitFixSettings.LocalShadowTexelSize, SharedData::lightLimitFixSettings.LocalShadowSamples, SharedData::lightLimitFixSettings.LocalShadowFilterRadius, EmitterRadius(light), surfaceNormal);
	}
}
