#ifndef COMMON_PCSS_HLSLI
#define COMMON_PCSS_HLSLI

namespace PCSS
{
	// Point sources project an emitter at the blocker distance. The sun is
	// effectively at infinity, so only the world-space separation matters.
	float Penumbra(float receiver, float blocker, float projectedRadius, float texel, bool directional, float minRadius = 0.0f)
	{
		float separation = max(receiver - blocker, 0.0f);
		float ratio = directional ? separation : separation / max(blocker, 1e-5f);
		float lo = clamp(max(minRadius, 1.5f * texel), 1.5f * texel, 12.0f * texel);
		return clamp(ratio * projectedRadius, lo, 12.0f * texel);
	}

#ifndef __cplusplus
	// sqrt(i + 0.5) * (cos, sin)(i * golden angle). Normalize by sqrt(N)
	// for any prefix, with a single IGN rotation per shadow lookup.
	static const float2 Vogel[16] = {
		float2(0.7071068, 0.0000000),
		float2(-0.9030888, 0.8273033),
		float2(0.1382322, -1.5750847),
		float2(1.1382849, 1.4846911),
		float2(-2.0888927, -0.3694957),
		float2(1.9787816, -1.2587389),
		float2(-0.6618637, 2.4621000),
		float2(-1.2622459, -2.4303776),
		float2(2.7385686, 1.0001209),
		float2(-2.8490243, 1.1760358),
		float2(1.3734180, -2.9349145),
		float2(1.0149210, 3.2357280),
		float2(-3.0589836, -1.7727435),
		float2(3.5885359, -0.7889296),
		float2(-2.1900276, 3.1150889),
		float2(-0.5059471, -3.9043588),
	};

	// Bilinear comparison with the ordinary sampler available to lighting shaders.
	// Per-texel uphill receiver-plane bias prevents curved-surface acne without leaking downhill.
	float Tap(Texture2DArray<float> maps, SamplerState samp, uint slice, float2 centerUV, float2 uv, float receiver, float texel, float2 receiverPlaneDZ)
	{
		float2 position = uv / texel - 0.5;
		float2 base = floor(position);
		float2 weight = position - base;
		float4 depths = maps.GatherRed(samp, float3((base + 1.0) * texel, slice));
		float2 d0 = (base + 0.5) * texel - centerUV;
		float baseDelta = dot(d0, receiverPlaneDZ);
		float du = receiverPlaneDZ.x * texel;
		float dv = receiverPlaneDZ.y * texel;
		float4 cmp = receiver + min(float4(baseDelta + dv, baseDelta + du + dv, baseDelta + du, baseDelta), 0.0);
		float4 lit = float4(depths >= cmp);
		return lerp(lerp(lit.w, lit.z, weight.x), lerp(lit.x, lit.y, weight.x), weight.y);
	}

	float Tap(Texture2DArray<float> maps, SamplerState samp, uint slice, float2 uv, float receiver, float texel)
	{
		return Tap(maps, samp, slice, uv, uv, receiver, texel, 0.0);
	}

	float Filter(Texture2DArray<float> maps, SamplerState samp, uint slice, float2 uv, float receiver, float noise,
		float2 lo, float2 hi, float texel, float projectedRadius, float aspect, uint quality, bool directional, float spotAsymptote,
		float2 receiverPlaneDZ = float2(0.0, 0.0), float minRadius = 0.0)
	{
		const uint searchCount = quality == 2 ? 12u : 8u;
		const uint filterCount = quality == 2 ? 16u : 8u;
		const float minFilterRadius = clamp(max(minRadius, 1.5 * texel), 1.5 * texel, 12.0 * texel);
		float s, c;
		sincos(noise * 6.28318530718, s, c);
		const float2x2 rotate = float2x2(c, s, -s, c);
		const float2 disk = float2(1.0, aspect);
		const float search = clamp(projectedRadius * (directional ? saturate(receiver) : 1.0), 2.0 * texel, 12.0 * texel);
		const float2 searchRadius = max(search * disk, minFilterRadius);
		const float invTexel = rcp(texel);
		const float slopeTol = 0.5 * texel * (abs(receiverPlaneDZ.x) + abs(receiverPlaneDZ.y));
		float sum = 0.0;
		uint blockerCount = 0;
		[loop] for (uint i = 0; i < searchCount; ++i) {
			float2 offset = mul(Vogel[i], rotate) * searchRadius * rsqrt(float(searchCount));
			// Include the center so a narrow contact cannot fall between search taps.
			float2 coord = clamp(uv + (i == 0 ? 0.0 : offset), lo, hi);
			int2 texelCoord = int2(coord * invTexel);
			float2 centerOffset = (float2(texelCoord) + 0.5) * texel - uv;
			float z = maps.Load(int4(texelCoord, slice, 0));
			float searchReceiver = receiver + min(dot(centerOffset, receiverPlaneDZ), 0.0) - slopeTol;
			if (z < searchReceiver) {
				// Perspective depth z = A + B / distance. Normalize spot distances
				// to the receiver before averaging. Paraboloid depth is linear.
				sum += spotAsymptote > 0.0 ? (spotAsymptote - receiver) / max(spotAsymptote - z, 1e-6) : z;
				++blockerCount;
			}
		}
		float visibility = 1.0;
		[branch] if (blockerCount != 0) {
			float avgBlockerDepth = sum / float(blockerCount);
			float radius = Penumbra(spotAsymptote > 0.0 ? 1.0 : receiver, avgBlockerDepth, projectedRadius, texel, directional, minFilterRadius);
			float2 filterRadius = max(radius * disk, minFilterRadius);
			visibility = 0.0;
			[branch] if (blockerCount != searchCount || any(filterRadius > 0.5 * searchRadius)) {
				[loop] for (uint j = 0; j < filterCount; ++j) {
					float2 offset = mul(Vogel[j], rotate) * filterRadius * rsqrt(float(filterCount));
					visibility += Tap(maps, samp, slice, uv, clamp(uv + offset, lo, hi), receiver, texel, receiverPlaneDZ);
				}
				visibility /= float(filterCount);
			}
		}
		return visibility;
	}
#endif
}
#endif
