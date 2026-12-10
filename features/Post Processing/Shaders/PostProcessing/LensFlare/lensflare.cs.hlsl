#include "PostProcessing/common.hlsli"

static const float PI = 3.14159265359;
static const float EPSILON = 1e-6;
static const int NUM_GHOSTS = 8;

// Resources
Texture2D<float4> InputTexture : register(t0);
Texture2D<float> TexVolTr : register(t2);
Texture2D<float4> TexTrLut : register(t3);
Texture2D<float> TexDepth : register(t4);
SamplerState ColorSampler : register(s0);
SamplerState BorderSampler : register(s1);
RWTexture2D<float4> OutputTexture : register(u0);

cbuffer LensFlareConstants : register(b1)
{
	// Per-pass dimensions (updated before each dispatch)
	float OutputWidth;
	float OutputHeight;
	float InputWidth;
	float InputHeight;

	// Threshold
	float ThresholdLevel;
	float ThresholdRange;
	float GhostStrength;
	float GhostChromaShift;

	// Halo
	float HaloStrength;
	float HaloRadius;
	float HaloWidth;
	float HaloCompression;

	float HaloChromaShift;
	float Intensity;
	uint FFTResolution;
	int GLocalMask;

	float3 Tint;
	float KernelScale;

	float AspectRatio;
	int ApertureBlades;
	float ApertureRotation;
	float PadScale;

	uint ActiveGhostMask;
	float ApertureSize;
	float AnamorphicSqueeze;
	uint SunFlags;

	float2 SunUV;
	float2 SunTrLutUV;

	float3 SunColor;
	float SunCoupling;

	float2 SunDynResScale;
	float SunOffscreenFade;
	float _pad1;

	// Ghost data
	float4 GhostColors[NUM_GHOSTS];
	float4 GhostScalesPacked[2];  // 8 scales packed into 2 float4s
	float4 GhostKernelScalesPacked[2];
}

// ============================================================
// Utilities
// ============================================================

float GetGhostScale(uint i)
{
	return GhostScalesPacked[i / 4u][i % 4u];
}

// Fisheye UV distortion (based on Shadertoy by Crucifer)
float2 FisheyeUV(float2 uv, float compression, float zoom)
{
	float2 negPosUV = 2.0f * uv - 1.0f;
	float scale = compression * atan(rcp(compression));
	float radiusDist = length(negPosUV) * scale;
	float radiusDir = compression * tan(radiusDist / compression) * zoom;
	float phi = atan2(negPosUV.y, negPosUV.x);
	float2 newUV = float2(radiusDir * cos(phi) + 1.0f, radiusDir * sin(phi) + 1.0f) * 0.5f;
	return newUV;
}

// Screen-space disc mask (vignette)
float DiscMask(float2 screenPos)
{
	return saturate(1.0f - dot(screenPos, screenPos));
}

// Evaluates PhysicalSky atmospheric transmittance, volumetric cloud occlusion, and depth sky
// visibility at the projected sun position (with clamped border continuity in the offscreen margin).
float3 EvaluateAnalyticSunRadiance(SamplerState linearSampler)
{
	if ((SunFlags & 1u) == 0u || SunCoupling <= EPSILON)
		return 0.0f;

	float3 radiance = SunColor * SunCoupling;

	[branch] if ((SunFlags & 2u) != 0u)
	{
		radiance *= max(TexTrLut.SampleLevel(linearSampler, SunTrLutUV, 0).rgb, 0.0f);
	}

	float2 clampedSunUV = clamp(SunUV, 0.005f, 0.995f);

	[branch] if ((SunFlags & 4u) != 0u)
	{
		float2 volOff = float2(0.012f, 0.012f * AspectRatio);
		float cloudTr = TexVolTr.SampleLevel(linearSampler, clampedSunUV * SunDynResScale, 0).r * 0.4f;
		cloudTr += TexVolTr.SampleLevel(linearSampler, clamp(clampedSunUV + float2(volOff.x, 0.0f), 0.002f, 0.998f) * SunDynResScale, 0).r * 0.15f;
		cloudTr += TexVolTr.SampleLevel(linearSampler, clamp(clampedSunUV - float2(volOff.x, 0.0f), 0.002f, 0.998f) * SunDynResScale, 0).r * 0.15f;
		cloudTr += TexVolTr.SampleLevel(linearSampler, clamp(clampedSunUV + float2(0.0f, volOff.y), 0.002f, 0.998f) * SunDynResScale, 0).r * 0.15f;
		cloudTr += TexVolTr.SampleLevel(linearSampler, clamp(clampedSunUV - float2(0.0f, volOff.y), 0.002f, 0.998f) * SunDynResScale, 0).r * 0.15f;
		radiance *= saturate(cloudTr);
	}

	[branch] if ((SunFlags & 8u) != 0u)
	{
		uint depthW = 0u;
		uint depthH = 0u;
		TexDepth.GetDimensions(depthW, depthH);
		if (depthW > 0u && depthH > 0u) {
			bool isReverseZ = (SunFlags & 16u) != 0u;
			float2 depthOff = float2(0.007f, 0.007f * AspectRatio);
			float2 taps[5] = {
				clampedSunUV,
				clamp(clampedSunUV + float2(depthOff.x, 0.0f), 0.002f, 0.998f),
				clamp(clampedSunUV - float2(depthOff.x, 0.0f), 0.002f, 0.998f),
				clamp(clampedSunUV + float2(0.0f, depthOff.y), 0.002f, 0.998f),
				clamp(clampedSunUV - float2(0.0f, depthOff.y), 0.002f, 0.998f)
			};
			int2 maxPx = int2(depthW - 1u, depthH - 1u);
			float skyVis = 0.0f;
			[unroll] for (uint k = 0u; k < 5u; ++k)
			{
				int2 px = clamp(int2(taps[k] * float2(depthW, depthH)), int2(0, 0), maxPx);
				float d = TexDepth.Load(int3(px, 0));
				skyVis += isReverseZ ? (d < 1e-4f ? 0.2f : 0.0f) : (d > (1.0f - 1e-4f) ? 0.2f : 0.0f);
			}
			radiance *= skyVis;
		}
	}

	float baseEnergy = PreExposure::Encode(max(ThresholdLevel * 1.25f, 0.25f));
	return radiance * baseEnergy;
}

float3 EvaluateAnalyticSunGhost(float2 ghostVector, float ghostScale, float squeeze, float3 sunRadiance)
{
	float2 sunOffset = SunUV - 0.5f;
	float2 delta = ghostVector - sunOffset;
	float2 anamScale = float2(AspectRatio * squeeze, 1.0f);
	float2 anamDelta = delta * anamScale;

	float ghostSize = clamp(0.032f * max(abs(ghostScale), 0.35f), 0.022f, 0.22f);
	float invSigma2 = rcp(max(ghostSize * ghostSize, 1e-5f));

	float2 chromaDir = normalize(ghostVector + float2(1e-5f, 0.0f));
	float2 chromaVec = chromaDir * anamScale * (GhostChromaShift * 0.45f);
	float2 dR = anamDelta + chromaVec;
	float2 dG = anamDelta;
	float2 dB = anamDelta - chromaVec;

	float3 disc = float3(
		exp(-dot(dR, dR) * invSigma2),
		exp(-dot(dG, dG) * invSigma2),
		exp(-dot(dB, dB) * invSigma2));

	float sunWeight = saturate(1.0f - length(float2(ghostVector.x * squeeze, ghostVector.y)) * 0.72f);
	return sunRadiance * disc * sunWeight;
}

float3 EvaluateAnalyticSunHalo(float2 uvR, float2 uvG, float2 uvB, float squeeze, float3 sunRadiance)
{
	float2 anamScale = float2(AspectRatio * squeeze, 1.0f);
	float2 dR = (uvR - SunUV) * anamScale;
	float2 dG = (uvG - SunUV) * anamScale;
	float2 dB = (uvB - SunUV) * anamScale;
	float invSigma2 = rcp(0.0085f);
	float3 halo = float3(
		exp(-dot(dR, dR) * invSigma2),
		exp(-dot(dG, dG) * invSigma2),
		exp(-dot(dB, dB) * invSigma2));
	return sunRadiance * halo * 0.65f;
}

// ============================================================
// Pass 1: CSThreshold — 13-tap CoD-style downsample + threshold
// Input: full-res scene (t0), Output: half-res thresholded buffer (u0)
// ============================================================
[numthreads(8, 8, 1)] void CSThreshold(uint3 DTid : SV_DispatchThreadID) {
	if (DTid.x >= (uint)OutputWidth || DTid.y >= (uint)OutputHeight)
		return;

	// UV maps output pixel to normalized [0,1] — bilinear sampling downscales from full-res input
	float2 uv = (DTid.xy + 0.5f) / float2(OutputWidth, OutputHeight);
	// Pixel size in input (full-res) space for sampling offsets
	float2 pixelSize = 1.0f / float2(InputWidth, InputHeight);

	float3 color = 0;

	// 4 center samples (weight 0.5)
	color += InputTexture.SampleLevel(ColorSampler, uv + pixelSize * float2(-1.0f, 1.0f), 0).rgb;
	color += InputTexture.SampleLevel(ColorSampler, uv + pixelSize * float2(1.0f, 1.0f), 0).rgb;
	color += InputTexture.SampleLevel(ColorSampler, uv + pixelSize * float2(-1.0f, -1.0f), 0).rgb;
	color += InputTexture.SampleLevel(ColorSampler, uv + pixelSize * float2(1.0f, -1.0f), 0).rgb;
	float3 result = (color / 4.0f) * 0.5f;

	// 9 outer samples (weight 0.5)
	color = 0;
	[unroll] for (int x = -1; x <= 1; x++)
	{
		[unroll] for (int y = -1; y <= 1; y++)
		{
			color += InputTexture.SampleLevel(ColorSampler, uv + pixelSize * float2(x, y) * 2.0f, 0).rgb;
		}
	}
	result += (color / 9.0f) * 0.5f;

	// Smooth threshold (level + range)
	float luminance = dot(result, float3(0.333f, 0.333f, 0.333f));
	float thresholdScale = saturate((luminance - PreExposure::Encode(ThresholdLevel)) / PreExposure::Encode(max(ThresholdRange, 0.001f)));
	result *= thresholdScale;

	OutputTexture[DTid.xy] = float4(result, 1.0f);
}

	// ============================================================
	// Pass 2: CSGhostHalo — ghosts + fisheye halo from threshold buffer
	// Input: half-res threshold (t0), Output: half-res ghost+halo (u0)
	// ============================================================
	[numthreads(8, 8, 1)] void CSGhostHalo(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= (uint)OutputWidth || DTid.y >= (uint)OutputHeight)
		return;

	float2 uv = (DTid.xy + 0.5f) / float2(OutputWidth, OutputHeight);
	float3 color = 0;
	float2 radiantVector = uv - 0.5f;
	float squeeze = clamp(AnamorphicSqueeze, 0.25f, 1.0f);
	float3 analyticSunRadiance = EvaluateAnalyticSunRadiance(ColorSampler);
	bool hasAnalyticSun = any(analyticSunRadiance > 1e-6f);

	// --- Ghosts ---
	[branch] if (GhostStrength > EPSILON)
	{
		// Chromatic aberration on input for ghosts
		for (uint i = 0; i < (uint)NUM_GHOSTS; i++) {
			float4 ghostColor = GhostColors[i];
			float ghostScale = GetGhostScale(i);

			if (abs(ghostColor.a * ghostScale) < 0.00001f)
				continue;

			float2 ghostVector = radiantVector * ghostScale;

			// Local mask (anamorphic-aware so horizontal streaks stay unclipped)
			float distanceMask = 1.0f - length(float2(ghostVector.x * squeeze, ghostVector.y));
			float weight;
			if (GLocalMask) {
				float mask1 = smoothstep(0.5f, 0.9f, distanceMask);
				float mask2 = smoothstep(0.75f, 1.0f, distanceMask) * 0.95f + 0.05f;
				weight = mask1 * mask2;
			} else {
				weight = saturate(distanceMask);
			}

			if (weight > 0.0f) {
				float2 sampleUV = ghostVector + 0.5f;
				float4 s;
				[branch] if (squeeze < 0.999f)
				{
					// Energy-preserving 5-tap horizontal anamorphic stretch in Fast mode.
					float streakHalf = (1.0f - squeeze) * 0.035f;
					s = SampleCA(InputTexture, BorderSampler, sampleUV, 8.0f * GhostChromaShift, 0) * 0.32f;
					s += SampleCA(InputTexture, BorderSampler, sampleUV + float2(streakHalf * 0.5f, 0.0f), 8.0f * GhostChromaShift, 0) * 0.22f;
					s += SampleCA(InputTexture, BorderSampler, sampleUV - float2(streakHalf * 0.5f, 0.0f), 8.0f * GhostChromaShift, 0) * 0.22f;
					s += SampleCA(InputTexture, BorderSampler, sampleUV + float2(streakHalf, 0.0f), 8.0f * GhostChromaShift, 0) * 0.12f;
					s += SampleCA(InputTexture, BorderSampler, sampleUV - float2(streakHalf, 0.0f), 8.0f * GhostChromaShift, 0) * 0.12f;
				}
				else
				{
					s = SampleCA(InputTexture, BorderSampler, sampleUV, 8.0f * GhostChromaShift, 0);
				}
				color += s.rgb * ghostColor.rgb * ghostColor.a * weight;
			}

			if (hasAnalyticSun) {
				color += EvaluateAnalyticSunGhost(ghostVector, ghostScale, squeeze, analyticSunRadiance) * ghostColor.rgb * ghostColor.a;
			}
		}

		// Screen border mask
		float2 screenPos = uv * 2.0f - 1.0f;
		float screenBorderMask = DiscMask(screenPos * 0.9f);
		color *= screenBorderMask * GhostStrength;
	}

	// --- Halo with fisheye distortion and anamorphic horizontal stretch ---
	if (HaloStrength > EPSILON) {
		float2 anamCentered = float2(radiantVector.x * squeeze, radiantVector.y);
		float2 anamUV = anamCentered + 0.5f;
		float2 fishUV = FisheyeUV(anamUV, HaloCompression, 1.0f);
		float anamLen = length(anamCentered);
		float2 haloVector = (anamLen > EPSILON ? (-anamCentered / anamLen) : float2(0.0f, 0.0f)) * HaloWidth;

		// Halo mask
		float haloMask = saturate(anamLen * 2.0f);
		haloMask = smoothstep(HaloRadius, 1.0f, haloMask);

		// Screen border mask
		float2 screenPos = uv * 2.0f - 1.0f;
		float screenBorderMask = DiscMask(screenPos) * DiscMask(screenPos * 0.8f);
		screenBorderMask = screenBorderMask * 0.95f + 0.05f;

		// Chromatic aberration sampling on fisheye-distorted UVs
		float2 uvR = (fishUV - 0.5f) * (1.0f + HaloChromaShift) + 0.5f + haloVector;
		float2 uvG = fishUV + haloVector;
		float2 uvB = (fishUV - 0.5f) * (1.0f - HaloChromaShift) + 0.5f + haloVector;

		float3 haloColor;
		haloColor.r = InputTexture.SampleLevel(BorderSampler, uvR, 0).r;
		haloColor.g = InputTexture.SampleLevel(BorderSampler, uvG, 0).g;
		haloColor.b = InputTexture.SampleLevel(BorderSampler, uvB, 0).b;

		if (hasAnalyticSun) {
			haloColor += EvaluateAnalyticSunHalo(uvR, uvG, uvB, squeeze, analyticSunRadiance);
		}

		color += haloColor * screenBorderMask * haloMask * HaloStrength;
	}

	OutputTexture[DTid.xy] = float4(color, 1.0f);
}

// ============================================================
// Pass 3a: Kawase blur downsample — half res → quarter res
// Proper UV-based sampling between actual different-resolution textures
// ============================================================
[numthreads(8, 8, 1)] void CSFlareDown(uint3 DTid : SV_DispatchThreadID) {
	if (DTid.x >= (uint)OutputWidth || DTid.y >= (uint)OutputHeight)
		return;

	float2 uv = (DTid.xy + 0.5f) / float2(OutputWidth, OutputHeight);
	float2 halfPixel = 0.5f / float2(InputWidth, InputHeight);

	// 5-tap Kawase downsample: center (weight 4) + 4 diagonals
	float4 color = InputTexture.SampleLevel(ColorSampler, uv, 0) * 4.0f;
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(-halfPixel.x, halfPixel.y), 0);
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(halfPixel.x, halfPixel.y), 0);
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(halfPixel.x, -halfPixel.y), 0);
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(-halfPixel.x, -halfPixel.y), 0);

	OutputTexture[DTid.xy] = color * 0.125f;
}

	// ============================================================
	// Pass 3b: Kawase blur upsample — quarter res → half res
	// ============================================================
	[numthreads(8, 8, 1)] void CSFlareUp(uint3 DTid : SV_DispatchThreadID)
{
	if (DTid.x >= (uint)OutputWidth || DTid.y >= (uint)OutputHeight)
		return;

	float2 uv = (DTid.xy + 0.5f) / float2(OutputWidth, OutputHeight);
	float2 halfPixel = 0.5f / float2(InputWidth, InputHeight);

	// 12-tap Kawase upsample: 4 diagonals (weight 1) + 4 axis (weight 2)
	float4 color = 0;
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(-halfPixel.x, halfPixel.y), 0);
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(halfPixel.x, halfPixel.y), 0);
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(halfPixel.x, -halfPixel.y), 0);
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(-halfPixel.x, -halfPixel.y), 0);

	color += InputTexture.SampleLevel(ColorSampler, uv + float2(-halfPixel.x, 0), 0) * 2.0f;
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(halfPixel.x, 0), 0) * 2.0f;
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(0, halfPixel.y), 0) * 2.0f;
	color += InputTexture.SampleLevel(ColorSampler, uv + float2(0, -halfPixel.y), 0) * 2.0f;

	OutputTexture[DTid.xy] = color / 12.0f;
}
