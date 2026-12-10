// Lens Flare — FFT Ghost Convolution Pipeline
// Community Shaders / Post Processing
//
// Self-contained FFT pipeline for convolving lens flare ghosts with bokeh shapes.
// Uses LensFlareConstants CB layout (shared with lensflare.cs.hlsl).
//
// Shaders:
//   CS_FFT           — Cooley-Tukey radix-2 FFT (row/col, forward/inverse via defines)
//   CS_Multiply      — Frequency-domain complex multiply (scene × bokeh kernel)
//   CSBokehPrepare   — Sample bokeh texture → zero-padded N×N RG32F with FFT-shift
//   CSFFTThreshold   — Convert half-res threshold to N×N RG32F for FFT input
//   CSFFTGhostCompose — IFFT result → multi-scale ghost sampling + halo + tint

#include "PostProcessing/common.hlsli"

static const float PI = 3.14159265358979323846;
static const float EPSILON = 1e-6;
static const int NUM_GHOSTS = 8;

// ============================================================
// Resources
// ============================================================

Texture2D<float4> InputTexture : register(t0);  // Context-dependent (bokeh texture, threshold, FFT result)
Texture2D<float4> FlareTexture : register(t1);  // Secondary input (threshold texture for compose)
Texture2D<float> TexVolTr : register(t2);       // PhysicalSky volumetric cloud transmittance
Texture2D<float4> TexTrLut : register(t3);      // PhysicalSky atmospheric transmittance LUT
Texture2D<float> TexDepth : register(t4);       // Scene depth for sky occlusion
SamplerState BokehSampler : register(s0);
SamplerState BorderSampler : register(s1);

// Complex textures (RG32F: R=real, G=imaginary)
Texture2D<float2> TexComplexA : register(t0);  // FFT input A (for multiply: scene FFT)
Texture2D<float2> TexComplexB : register(t1);  // FFT input B (for multiply: bokeh FFT)

RWTexture2D<float2> RWTexComplex : register(u0);  // Complex output (RG32F)
RWTexture2D<float4> RWTexColor : register(u0);    // Color output (RGBA16F, for compose)

// ============================================================
// Constant Buffer — matches LensFlareConstants in LensFlare.h
// ============================================================

cbuffer LensFlareConstants : register(b1)
{
	float OutputWidth;
	float OutputHeight;
	float InputWidth;
	float InputHeight;

	float ThresholdLevel;
	float ThresholdRange;
	float GhostStrength;
	float GhostChromaShift;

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

	float4 GhostColors[NUM_GHOSTS];
	float4 GhostScalesPacked[2];
	float4 GhostKernelScalesPacked[2];
}

float GetGhostScale(int i)
{
	return GhostScalesPacked[i / 4][i % 4];
}

float GetGhostKernelScale(int i)
{
	return GhostKernelScalesPacked[i / 4][i % 4];
}

// Convert screen UV to FFT UV (aspect-corrected + zero-padding)
float2 ScreenToFFT(float2 screenUV)
{
	float2 fftUV = screenUV;
	if (AspectRatio > 1.0)
		fftUV.y = (screenUV.y - 0.5) / AspectRatio + 0.5;
	else if (AspectRatio < 1.0)
		fftUV.x = (screenUV.x - 0.5) * AspectRatio + 0.5;
	// Apply zero-padding: scene occupies center PadScale fraction
	fftUV = (fftUV - 0.5) * PadScale + 0.5;
	return fftUV;
}

// ============================================================
// CS_FFT — Cooley-Tukey radix-2 FFT (row/column pass)
// Compiled with defines: ROW_PASS/COL_PASS + FORWARD/INVERSE
// Dispatch: (N, 1, 1) where N = FFTResolution
// ============================================================

#ifndef FFT_SIZE
#	define FFT_SIZE 1024
#endif

groupshared float2 gs_buffer[FFT_SIZE];
groupshared float2 gs_twiddle[FFT_SIZE / 2];
#if defined(ROW_PASS) && defined(FORWARD)
groupshared uint gs_nonzero;
#endif

float2 ComplexMul(float2 a, float2 b)
{
	return float2(a.x * b.x - a.y * b.y, a.x * b.y + a.y * b.x);
}

float2 Twiddle(uint k, uint N)
{
#ifdef INVERSE
	float angle = 2.0 * PI * float(k) / float(N);
#else
	float angle = -2.0 * PI * float(k) / float(N);
#endif
	float s, c;
	sincos(angle, s, c);
	return float2(c, s);
}

[numthreads(FFT_SIZE / 2, 1, 1)] void CS_FFT(uint3 groupId : SV_GroupID, uint threadIdx : SV_GroupThreadID) {
	const uint N = FFT_SIZE;
	uint bits = firstbithigh(N);

#if defined(ROW_PASS) && defined(FORWARD)
	if (threadIdx == 0)
		gs_nonzero = 0;
	GroupMemoryBarrierWithGroupSync();
	uint nonzero = 0;
#endif
	[unroll] for (uint i = 0; i < 2; ++i)
	{
		uint index = threadIdx + i * (FFT_SIZE / 2);
#ifdef ROW_PASS
		uint2 pos = uint2(index, groupId.x);
#else
		uint2 pos = uint2(groupId.x, index);
#endif
		uint rev = reversebits(index) >> (32 - bits);
		float2 value = TexComplexA[pos];
#if defined(ROW_PASS) && defined(FORWARD)
		nonzero |= asuint(value.x) | asuint(value.y);
#endif
		gs_buffer[rev] = value;
	}
#if defined(ROW_PASS) && defined(FORWARD)
	if (nonzero != 0)
		InterlockedOr(gs_nonzero, 1u);
#endif
	gs_twiddle[threadIdx] = Twiddle(threadIdx, N);
	GroupMemoryBarrierWithGroupSync();

#if defined(ROW_PASS) && defined(FORWARD)
	// An all-zero row transforms to zero. Sync after reading the flag so the early-out stays
	// uniform for the barriers below.
	const bool emptyRow = gs_nonzero == 0;
	GroupMemoryBarrierWithGroupSync();
	[branch] if (emptyRow)
	{
		RWTexComplex[uint2(threadIdx, groupId.x)] = 0.0f.xx;
		RWTexComplex[uint2(threadIdx + FFT_SIZE / 2, groupId.x)] = 0.0f.xx;
		return;
	}
#endif

	[unroll] for (uint stage = 1; stage < N; stage <<= 1)
	{
		uint butterflyIdx = threadIdx % stage;
		uint topIdx = (threadIdx / stage) * (stage << 1) + butterflyIdx;
		uint botIdx = topIdx + stage;
		float2 tw = gs_twiddle[butterflyIdx * (N / (stage << 1))];
		float2 top = gs_buffer[topIdx];
		float2 bot = ComplexMul(tw, gs_buffer[botIdx]);
		gs_buffer[topIdx] = top + bot;
		gs_buffer[botIdx] = top - bot;
		GroupMemoryBarrierWithGroupSync();
	}

	[unroll] for (uint i = 0; i < 2; ++i)
	{
		uint index = threadIdx + i * (FFT_SIZE / 2);
		float2 result = gs_buffer[index];
#ifdef INVERSE
		result /= float(N);
#endif
#ifdef ROW_PASS
		uint2 pos = uint2(index, groupId.x);
#else
		uint2 pos = uint2(groupId.x, index);
#endif
		RWTexComplex[pos] = result;
	}
}

	// ============================================================
	// CS_Multiply — Frequency-domain complex multiplication
	// scene_FFT × bokeh_FFT, normalized by DC component
	// Dispatch: ((N+7)/8, (N+7)/8, 1)
	// ============================================================

	[numthreads(8, 8, 1)] void CS_Multiply(uint2 tid : SV_DispatchThreadID)
{
	if (tid.x >= FFTResolution || tid.y >= FFTResolution)
		return;

	float2 scene = TexComplexA[tid];
	float2 psf = TexComplexB[tid];

	// Normalize by DC component to preserve brightness
	float psfDC = max(TexComplexB[uint2(0, 0)].x, 1e-6);

	float2 result;
	result.x = scene.x * psf.x - scene.y * psf.y;
	result.y = scene.x * psf.y + scene.y * psf.x;
	result /= psfDC;

	RWTexComplex[tid] = result;
}

// ============================================================
// CSBokehPrepare — Generate procedural aperture shape into N×N RG32F
// Creates an N-polygon aperture (like Physical Glare) with soft edges,
// zero-pads, and FFT-shifts (center-to-corner).
// u0 = RG32F output (real = aperture transmittance, imag = 0)
// Dispatch: ((N+7)/8, (N+7)/8, 1)
// ============================================================

[numthreads(8, 8, 1)] void CSBokehPrepare(uint2 tid : SV_DispatchThreadID) {
	uint N = FFTResolution;
	if (tid.x >= N || tid.y >= N)
		return;

	// Kernel radius based on KernelScale (fraction of N)
	float kernelRadius = float(N) * KernelScale * 0.5;
	float centerX = float(N) * 0.5;
	float centerY = float(N) * 0.5;

	float dx = (float)tid.x - centerX;
	float dy = (float)tid.y - centerY;

	// Aperture size scales the polygon relative to the kernel radius
	float apertureRadius = kernelRadius * ApertureSize * 2.0;  // ApertureSize = 1/FStop
	float edgeW = 1.5;                                         // smoothstep half-width in pixels for AA

	float2 result = float2(0, 0);

	// Map camera-space kernel offset through the horizontal anamorphic squeeze (area-preserving)
	// before applying iris blade rotation in isotropic aperture space.
	float squeeze = clamp(AnamorphicSqueeze, 0.25f, 1.0f);
	float sqrtSqueeze = sqrt(squeeze);
	float2 pos = float2(dx * sqrtSqueeze, dy / sqrtSqueeze);
	if (abs(ApertureRotation) > EPSILON) {
		float sr, cr;
		sincos(-ApertureRotation, sr, cr);
		pos = float2(pos.x * cr - pos.y * sr, pos.x * sr + pos.y * cr);
	}

	float dist = length(pos);

	if (ApertureBlades <= 2) {
		// Circle fallback
		result.x = 1.0 - smoothstep(apertureRadius - edgeW, apertureRadius + edgeW, dist);
	} else {
		// N-polygon aperture
		float sectorAngle = 2.0 * PI / float(ApertureBlades);
		float rawAngle = atan2(pos.y, pos.x);
		float localAngle = frac(rawAngle / sectorAngle) * sectorAngle - sectorAngle * 0.5;
		float apothem = apertureRadius * cos(sectorAngle * 0.5);
		float projDist = dist * cos(localAngle);
		result.x = 1.0 - smoothstep(apothem - edgeW, apothem + edgeW, projDist);
	}

	// FFT-shift: swap quadrants so DC is at corner (0,0)
	uint sx = (tid.x + N / 2) % N;
	uint sy = (tid.y + N / 2) % N;

	RWTexComplex[uint2(sx, sy)] = result;
}

	// ============================================================
	// CSFFTThreshold — Convert half-res threshold → N×N RG32F
	// Centers the threshold image in the FFT buffer with zero padding
	// t0 = threshold texture (RGBA float), s0 = sampler
	// u0 = RG32F output (real = luminance, imag = 0)
	// Dispatch: ((N+7)/8, (N+7)/8, 1)
	// ============================================================

	[numthreads(8, 8, 1)] void CSFFTThreshold(uint2 tid : SV_DispatchThreadID)
{
	uint N = FFTResolution;
	if (tid.x >= N || tid.y >= N)
		return;

	// Map FFT pixel to threshold texture UV with aspect correction and zero-padding
	float2 uv = (float2(tid.xy) + 0.5) / float(N);

	// Undo zero-padding: scene occupies center PadScale fraction
	float2 sceneUV = (uv - 0.5) / max(PadScale, 0.01) + 0.5;

	// Preserve scene proportions in square FFT buffer
	if (AspectRatio > 1.0)
		sceneUV.y = (sceneUV.y - 0.5) * AspectRatio + 0.5;
	else if (AspectRatio < 1.0)
		sceneUV.x = (sceneUV.x - 0.5) / AspectRatio + 0.5;

	// Outside scene bounds → zero padding
	if (any(sceneUV < 0.0) || any(sceneUV > 1.0)) {
		RWTexComplex[tid] = float2(0, 0);
		return;
	}

	float3 color = InputTexture.SampleLevel(BokehSampler, sceneUV, 0).rgb;
	float luminance = dot(color, float3(0.333, 0.333, 0.333));

	RWTexComplex[tid] = float2(luminance, 0);
}

// ============================================================
// CSFFTGhostCompose — Compose FFT convolution result into ghost+halo
// Takes IFFT result (RG32F luminance) and applies multi-scale ghost
// sampling with chromatic aberration and tinting, plus halo.
// t0 = FFT convolution result (RG32F: .x = spatial luminance)
// t1 = threshold texture (for halo computation)
// u0 = output ghost+halo texture (RGBA16F, half-res)
// Dispatch: ((halfW+7)/8, (halfH+7)/8, 1)
// ============================================================

// Fisheye UV distortion (same as main shader)
float2 FisheyeUV(float2 uv, float compression, float zoom)
{
	float2 negPosUV = 2.0f * uv - 1.0f;
	float scale = compression * atan(rcp(compression));
	float radius = length(negPosUV);
	float radiusDist = radius * scale;
	float radiusDir = compression * tan(radiusDist / compression) * zoom;
	return (negPosUV * (radiusDir / max(radius, EPSILON)) + 1.0f) * 0.5f;
}

float DiscMask(float2 screenPos)
{
	return saturate(1.0f - dot(screenPos, screenPos));
}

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

[numthreads(8, 8, 1)] void CSFFTGhostCompose(uint2 tid : SV_DispatchThreadID) {
	uint outW = (uint)OutputWidth;
	uint outH = (uint)OutputHeight;
	if (tid.x >= outW || tid.y >= outH)
		return;

	float2 uv = (float2(tid.xy) + 0.5) / float2(OutputWidth, OutputHeight);
	float3 color = float3(0, 0, 0);
	float2 radiantVector = uv - 0.5;
	float squeeze = clamp(AnamorphicSqueeze, 0.25f, 1.0f);
	float3 analyticSunRadiance = EvaluateAnalyticSunRadiance(BokehSampler);
	bool hasAnalyticSun = any(analyticSunRadiance > 1e-6f);

	// --- Ghost generation using FFT-convolved bokeh result ---
	[branch] if (GhostStrength > EPSILON)
	{
		for (int i = 0; i < NUM_GHOSTS; i++) {
			// Skip ghosts not in current pass mask
			if (!(ActiveGhostMask & (1u << (uint)i)))
				continue;

			float4 ghostColor = GhostColors[i];
			float ghostScale = GetGhostScale(i);

			if (abs(ghostColor.a * ghostScale) < 0.00001)
				continue;

			float2 ghostVector = radiantVector * ghostScale;

			// Local mask (anamorphic-aware so horizontal streaks stay unclipped)
			float distanceMask = 1.0 - length(float2(ghostVector.x * squeeze, ghostVector.y));
			float weight;
			if (GLocalMask) {
				float mask1 = smoothstep(0.5, 0.9, distanceMask);
				float mask2 = smoothstep(0.75, 1.0, distanceMask) * 0.95 + 0.05;
				weight = mask1 * mask2;
			} else {
				weight = saturate(distanceMask);
			}

			if (weight > 0.0) {
				// Ghost UV in screen space
				float2 ghostUV = ghostVector + 0.5;

				// Chromatic aberration in screen space
				float chromaOffset = GhostChromaShift * 8.0;
				float2 dir = normalize(ghostVector + 0.0001);
				float2 pixelOffset = dir * chromaOffset / float2(OutputWidth, OutputHeight);
				float2 uvR = ghostUV + pixelOffset;
				float2 uvG = ghostUV;
				float2 uvB = ghostUV - pixelOffset;

				// Convert to FFT space (aspect + pad corrected) and sample IFFT result
				float3 ghostSample;
				[branch] if (GhostChromaShift == 0.0)
				{
					ghostSample = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvG), 0).xxx;
				}
				else
				{
					ghostSample.r = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvR), 0).x;
					ghostSample.g = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvG), 0).x;
					ghostSample.b = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvB), 0).x;
				}

				color += ghostSample * ghostColor.rgb * ghostColor.a * weight;
			}

			if (hasAnalyticSun) {
				color += EvaluateAnalyticSunGhost(ghostVector, ghostScale, squeeze, analyticSunRadiance) * ghostColor.rgb * ghostColor.a;
			}
		}

		// Screen border mask
		float2 screenPos = uv * 2.0 - 1.0;
		float screenBorderMask = DiscMask(screenPos * 0.9);
		color *= screenBorderMask * GhostStrength;
	}

	// --- Halo (samples from IFFT result for bokeh-shaped halo, with anamorphic stretch) ---
	if (HaloStrength > EPSILON) {
		float2 anamCentered = float2(radiantVector.x * squeeze, radiantVector.y);
		float2 anamUV = anamCentered + 0.5;
		float2 fishUV = FisheyeUV(anamUV, HaloCompression, 1.0);
		float anamLen = length(anamCentered);
		float2 haloVector = (anamLen > EPSILON ? (-anamCentered / anamLen) : float2(0.0, 0.0)) * HaloWidth;
		float haloMask = saturate(anamLen * 2.0);
		haloMask = smoothstep(HaloRadius, 1.0, haloMask);

		float2 screenPos = uv * 2.0 - 1.0;
		float screenBorderMask = DiscMask(screenPos) * DiscMask(screenPos * 0.8);
		screenBorderMask = screenBorderMask * 0.95 + 0.05;

		float2 uvR = (fishUV - 0.5) * (1.0 + HaloChromaShift) + 0.5 + haloVector;
		float2 uvG = fishUV + haloVector;
		float2 uvB = (fishUV - 0.5) * (1.0 - HaloChromaShift) + 0.5 + haloVector;

		// Sample halo from IFFT result (aspect + pad corrected) for bokeh-shaped halo
		float3 haloColor;
		haloColor.r = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvR), 0).x;
		haloColor.g = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvG), 0).x;
		haloColor.b = InputTexture.SampleLevel(BokehSampler, ScreenToFFT(uvB), 0).x;

		if (hasAnalyticSun) {
			haloColor += EvaluateAnalyticSunHalo(uvR, uvG, uvB, squeeze, analyticSunRadiance);
		}

		color += haloColor * screenBorderMask * haloMask * HaloStrength;
	}

	// Additive write (supports multi-pass for Ultra mode)
#if defined(FIRST_GROUP)
	RWTexColor[tid] = float4(color, 0.0);
#else
	RWTexColor[tid] = RWTexColor[tid] + float4(color, 0.0);
#endif
}
