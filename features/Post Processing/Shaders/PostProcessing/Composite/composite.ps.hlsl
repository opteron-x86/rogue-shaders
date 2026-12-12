#include "Common/PreExposure.hlsli"
/// Bloom/Flare/Glare/Exposure Composite pass
/// Combines bloom, lens flare, physical glare, and auto exposure results with the main color texture.
/// Formula: SceneColor * GlobalExposure * LocalExposure + Bloom * GlobalExposure
/// Scene and Bloom paths are kept separate so LocalExposure is applied on scene only.
/// Purkinje effect is applied after compositing on the final perceived image.
/// Uses #ifdef HAS_BLOOM / HAS_LENS_FLARE / HAS_GLARE / HAS_EXPOSURE / HAS_LOCAL_EXPOSURE to control behavior.

#include "PostProcessing/fullscreen.hlsli"

#include "Common/Color.hlsli"

#ifdef COMPOSITE_APPLY_LUT
#	include "PostProcessing/ColorGrading/Apply.hlsli"
#elif defined(COMPOSITE_CONVERT_OUTPUT)
#	include "PostProcessing/ConvertColor.hlsli"
cbuffer CopyConstants : register(b0)
{
	uint InputGamut;
	uint OutputGamut;
	float OutputGamma;
	float OutputScale;
};
#endif

Texture2D<float4> TexColor : register(t0);
#ifdef HAS_PHYSICAL_LENS
Texture2DArray<float> TexPhysicalFlare : register(t8);
Texture2DArray<float4> TexPhysicalLens : register(t9);
#	include "PostProcessing/PhysicalLensImaging/diffraction_composite.hlsli"
#	include "PostProcessing/PhysicalLensImaging/mapping.hlsli"
#endif

#ifdef HAS_BLOOM
Texture2D<float4> TexBloom : register(t1);
// t17 is reserved by SharedData::DepthTexture; dirt and halation sit on t16 and t18.
Texture2D<float4> TexBloomDirt : register(t16);
Texture2D<float4> TexHalation : register(t18);
#endif

#ifdef HAS_LENS_FLARE
Texture2D<float4> TexFlare : register(t2);
#endif

#ifdef HAS_GLARE
Texture2D<float4> TexGlare : register(t3);
#endif

#ifdef HAS_EXPOSURE
StructuredBuffer<float> TexAdaptation : register(t4);
#endif

#ifdef HAS_LOCAL_EXPOSURE
Texture2D<float> TexLocalExposureLog : register(t5);
Texture3D<float2> TexLuminanceGrid : register(t6);
Texture2D<float> TexBlurredLuminance : register(t7);

cbuffer LocalExposureCB : register(b2)
{
	float ManualExposure : packoffset(c0.x);
	float Strength : packoffset(c0.y);
	float HighlightContrast : packoffset(c0.z);
	float ShadowContrast : packoffset(c0.w);
	float DetailStrength : packoffset(c1.x);
	float BaseBlend : packoffset(c1.y);
	float MiddleGreyBias : packoffset(c1.w);
	float HighlightThreshold : packoffset(c2.x);
	float ShadowThreshold : packoffset(c2.y);
	float HighlightThresholdStrength : packoffset(c2.z);
	float ShadowThresholdStrength : packoffset(c2.w);
	uint InputWidth : packoffset(c3.x);
	uint InputHeight : packoffset(c3.y);
	float LogLuminanceMin : packoffset(c4.x);
	float LogLuminanceMax : packoffset(c4.y);
	float Clarity : packoffset(c4.z);
	float EdgeProtection : packoffset(c4.w);
};

struct LocalExposureBase
{
	float bilateralBase;
	float broadBase;
	float blendedBase;
};

float RemapBaseContrast(float centeredBase)
{
	bool isHighlight = centeredBase >= 0.0;
	float magnitude = abs(centeredBase);
	float contrast = isHighlight ? HighlightContrast : ShadowContrast;
	float threshold = isHighlight ? HighlightThreshold : ShadowThreshold;
	float thresholdStrength = isHighlight ? HighlightThresholdStrength : ShadowThresholdStrength;

	// Preserve tones near middle grey, then release smoothly into the selected
	// base contrast. At full threshold strength the protected shoulder persists.
	float transitionWidth = rcp(max(1.0 - thresholdStrength, 1e-3));
	float release = smoothstep(threshold, threshold + transitionWidth, magnitude);
	float protectedOffset = min(magnitude, threshold) * (1.0 - release);
	float remappedMagnitude = magnitude * contrast + protectedOffset * (1.0 - contrast);

	if (isHighlight && magnitude > threshold)
		remappedMagnitude = max(remappedMagnitude, threshold);

	return isHighlight ? remappedMagnitude : -remappedMagnitude;
}

float ComputeLocalExposure(float3 sceneColor, LocalExposureBase base, float globalExposure, float exposedMiddleGrey)
{
	float logGlobalExposure = log2(max(globalExposure, FLT_MIN));
	float exposedBase = base.blendedBase + logGlobalExposure;
	float middleGrey = log2(exposedMiddleGrey) + MiddleGreyBias;
	float centeredBase = exposedBase - middleGrey;
	float logAdjustment = (RemapBaseContrast(centeredBase) - centeredBase) * Strength;

	const bool needsDetail = DetailStrength != 1.0;
	const bool needsClarity = abs(Clarity) > 1e-4;
	[branch] if (needsDetail || needsClarity)
	{
		float sceneLuminance = Color::RGBToLuminance(max(sceneColor, 0.0));
		float sceneLogLuminance = clamp(log2(max(sceneLuminance, exp2(LogLuminanceMin))), LogLuminanceMin, LogLuminanceMax);

		if (needsDetail)
			logAdjustment += (sceneLogLuminance - base.blendedBase) * (DetailStrength - 1.0) * Strength;

		if (needsClarity) {
			// Edge-aware local detail (bilateral grid isolates high-contrast edges) plus
			// redescending edge-guarded regional structure (bilateral vs. broad base),
			// tapered smoothly toward midtones around middle grey.
			float bilateralDetail = sceneLogLuminance - base.bilateralBase;
			float guardedDetail = bilateralDetail * rcp(1.0 + abs(bilateralDetail) * 0.5);

			float baseDiff = base.bilateralBase - base.broadBase;
			float guardedMidScale = baseDiff * exp2(-0.5 * baseDiff * baseDiff);

			float evFromMid = (base.bilateralBase + logGlobalExposure) - middleGrey;
			float midtoneWeight = exp2(-0.18 * evFromMid * evFromMid);

			float claritySignal = guardedDetail * 0.65 + guardedMidScale * 0.55;
			logAdjustment += claritySignal * Clarity * midtoneWeight;
		}
	}

	return exp2(clamp(logAdjustment, -8.0, 8.0));
}
#endif

#ifdef HAS_EXPOSURE
#	include "Common/Random.hlsli"
#	include "PostProcessing/HistogramAutoExposure/common.hlsli"

// ==================== Purkinje & Scotopic Night Vision ====================
// https://www.ncbi.nlm.nih.gov/pmc/articles/PMC2630540/pdf/nihms80286.pdf
// Simulates local mesopic/scotopic human night vision (Purkinje blue shift,
// deep-scotopic rod-cone desaturation, and low-light photon/neural grain).
// Applied AFTER compositing, on the final perceived (exposed) image.

static const float4x3 RGB2LMSR_MATRIX = float4x3(
											0.31670331, 0.70299344, 0.08120592,
											0.10129085, 0.72118661, 0.12041039,
											0.01451538, 0.05643031, 0.53416779,
											0.01724063, 0.60147464, 0.40056206) *
                                        24.303;

static const float3x3 LMS2RGB_MATRIX = float3x3(
										   4.57829597, -4.48749114, 0.31554848,
										   -0.63342362, 2.03236026, -0.36183302,
										   -0.05749394, -0.09275939, 1.90172089) /
                                       24.303;

float4 RGB2LMSR(float3 c)
{
	return mul(RGB2LMSR_MATRIX, c);
}

float3 LMS2RGB(float3 c)
{
	return mul(LMS2RGB_MATRIX, c);
}

static const float3 m = float3(0.63721, 0.39242, 1.6064);
static const float K = 45.0;
static const float S = 10.0;
static const float k3 = 0.6;
static const float k5 = 0.2;
static const float k6 = 0.29;
static const float rw = 0.139;
static const float p = 0.6189;
static const float logExposure = 380.0f;
static const float K_S = K / S;

float3 PurkinjeShift(float3 c, float nightAdaptation)
{
	if (nightAdaptation < 1e-5)
		return c;

	float4 lmsr = RGB2LMSR(max(c, 0.0) * logExposure);

	float3 lmsr_w_terms = float3(k5, k5, k6) * lmsr.w;
	float3 denominator = max(1.0 + (.33 / m) * (lmsr.xyz + lmsr_w_terms), 1e-4);
	float3 g = rsqrt(denominator);

	float g_x_over_m_x = g.x / m.x;
	float g_y_over_m_y = g.y / m.y;
	float g_z_over_m_z = g.z / m.z;
	float k5_lmsr_w = k5 * lmsr.w;

	float rc_gr = K_S * ((1.0 + rw * k3) * g_y_over_m_y - (k3 + rw) * g_x_over_m_x) * k5_lmsr_w;
	float rc_by = K_S * (k6 * g_z_over_m_z - k3 * (p * k5 * g_x_over_m_x + (1.0 - p) * k5 * g_y_over_m_y)) * lmsr.w;
	float rc_lm = K * (p * g_x_over_m_x + (1.0 - p) * g_y_over_m_y) * k5_lmsr_w;

	float half_rc_gr = 0.5 * rc_gr;
	float3 lms_gain = float3(-half_rc_gr + 0.5 * rc_lm, half_rc_gr + 0.5 * rc_lm, rc_by + rc_lm) * nightAdaptation;

	return LMS2RGB(lmsr.rgb + lms_gain) / logExposure;
}

float3 ApplyScotopicGrain(float3 color, float scotopicWeight, uint2 pixelCoord)
{
	if (ScotopicGrainStrength <= 1e-5 || scotopicWeight <= 1e-4)
		return color;

	uint3 hash = Random::pcg3d(uint3(pixelCoord, AutoExposureFrameCount));
	// Zero-mean symmetric triangular PDF in (-1, 1) approximates Gaussian photon/neural noise without luminance bias.
	float u0 = float(hash.x & 0x00FFFFFFu) * (1.0 / 16777216.0);
	float u1 = float(hash.y & 0x00FFFFFFu) * (1.0 / 16777216.0);
	float noise = u0 - u1;

	// Photon shot-noise amplitude scales as sqrt(L), giving perceptually uniform grain
	// across dark shadows while leaving pure black unlifted and suppressing highlights.
	float luma = max(Color::RGBToLuminance(max(color, 0.0)), 0.0);
	float shotScale = sqrt(luma) * rcp(1.0 + 4.0 * luma);
	float delta = noise * (ScotopicGrainStrength * 1.5 * scotopicWeight * shotScale);
	return max(color + delta.xxx, min(color, 0.0));
}
#endif  // HAS_EXPOSURE

// The final upsample/mix/resolve run here to avoid full-resolution intermediates.
SamplerState LinearSampler : register(s0);
SamplerState BloomSampler : register(s1);
cbuffer CompositeCB : register(b3)
{
	float2 OutputSize : packoffset(c0.x);
	float2 FlareSize : packoffset(c0.z);
	float3 FlareTint : packoffset(c1.x);
	float FlareIntensity : packoffset(c1.w);
	float BloomRadius : packoffset(c2.x);
	float BloomIntensity : packoffset(c2.y);
#ifdef HAS_PHYSICAL_LENS
	float HasPhysicalFlare : packoffset(c2.z);
	float HasPhysicalLens : packoffset(c2.w);
#else
	float2 PhysicalLensPadding : packoffset(c2.z);
#endif
	float3 BloomTint : packoffset(c3.x);
	float BloomSaturation : packoffset(c3.w);
	float BloomAnamorphicScaleX : packoffset(c4.x);
	float BloomDirtIntensity : packoffset(c4.y);
	float HasHalation : packoffset(c4.z);
	float CompositePadding : packoffset(c4.w);
};

#ifdef HAS_BLOOM
// Variance-matched 5x3 binomial tent weights (s = r / sqrt(2)) avoid 3-blob horizontal ghosting under anamorphic stretch.
static const float kBloomAnamorphicWeightsX[5] = { 0.0625, 0.25, 0.375, 0.25, 0.0625 };
static const float kBloomAnamorphicWeightsY[3] = { 0.25, 0.5, 0.25 };

float3 UpsampleBloom(float2 uv, float2 pixelSize)
{
	float2 baseRadius = pixelSize * BloomRadius;
	float3 result = 0;
	[branch] if (BloomAnamorphicScaleX <= 1.001)
	{
		[unroll] for (int x = -1; x <= 1; ++x)
			[unroll] for (int y = -1; y <= 1; ++y)
				result += (1 << (!x + !y)) * 0.0625 * TexBloom.SampleLevel(BloomSampler, uv + float2(x, y) * baseRadius, 0).rgb;
	}
	else
	{
		float2 stepXY = float2(baseRadius.x * BloomAnamorphicScaleX * 0.70710678, baseRadius.y);
		[unroll] for (int x = -2; x <= 2; ++x)
			[unroll] for (int y = -1; y <= 1; ++y)
				result += (kBloomAnamorphicWeightsX[x + 2] * kBloomAnamorphicWeightsY[y + 1]) * TexBloom.SampleLevel(BloomSampler, uv + float2(x, y) * stepXY, 0).rgb;
	}
	return result;
}

float3 SampleBloom(float2 bloomUV, float2 screenUV, float2 pixelSize, float2 screenDdx, float2 screenDdy)
{
	float3 bloom = 0;
	[branch] if (BloomIntensity > 0.0)
	{
		bloom = UpsampleBloom(bloomUV, pixelSize);

		// Linear HDR saturation and tint (no upper clamp > 1.0).
		if (abs(BloomSaturation - 1.0) > 1e-4) {
			float luma = Color::RGBToLuminance(bloom);
			bloom = max(lerp(luma.xxx, bloom, BloomSaturation), 0.0);
		}
		bloom *= BloomTint * BloomIntensity;

		// Screen-space lens dirt mask (zero texture fetches when unloaded or DirtIntensity <= 0).
		[branch] if (BloomDirtIntensity > 0.0)
		{
			float3 dirt = TexBloomDirt.SampleGrad(LinearSampler, screenUV, screenDdx, screenDdy).rgb;
			bloom *= 1.0 + max(dirt, 0.0) * BloomDirtIntensity;
		}
	}

	// Physical film halation (pre-exposed linear HDR from CODBloom mips 1-3, independent of bloom tint/dirt).
	[branch] if (HasHalation > 0.0)
	{
		bloom += max(TexHalation.SampleLevel(BloomSampler, bloomUV, 0).rgb, 0.0);
	}

	return bloom;
}
#endif

float3 SampleBicubicCatmullRom(Texture2D<float4> tex, SamplerState samp, float2 uv, float2 texSize)
{
	float2 samplePos = uv * texSize;
	float2 tc = floor(samplePos - 0.5) + 0.5;
	float2 f = samplePos - tc;
	float2 f2 = f * f;
	float2 f3 = f2 * f;

	// Catmull-Rom weights
	float2 w0 = f2 - 0.5 * (f3 + f);
	float2 w1 = 1.5 * f3 - 2.5 * f2 + 1.0;
	float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;
	float2 w3 = 0.5 * (f3 - f2);

	// Collapse the center weights; retain the existing five-tap approximation.
	float2 w12 = w1 + w2;
	float2 tc0 = (tc - 1.0) / texSize;
	float2 tc12 = (tc + w2 / w12) / texSize;
	float2 tc3 = (tc + 2.0) / texSize;

	float3 result =
		tex.SampleLevel(samp, float2(tc12.x, tc0.y), 0).rgb * (w12.x * w0.y) +
		tex.SampleLevel(samp, float2(tc0.x, tc12.y), 0).rgb * (w0.x * w12.y) +
		tex.SampleLevel(samp, float2(tc12.x, tc12.y), 0).rgb * (w12.x * w12.y) +
		tex.SampleLevel(samp, float2(tc3.x, tc12.y), 0).rgb * (w3.x * w12.y) +
		tex.SampleLevel(samp, float2(tc12.x, tc3.y), 0).rgb * (w12.x * w3.y);

	// The 4 corner taps have very small weights, skip for performance
	return max(result, 0.0);
}

#ifdef HAS_PHYSICAL_LENS
#	include "PostProcessing/PhysicalLensFlare/reconstruction.hlsli"
float3 SamplePhysicalFlare(float2 uv, float2 texSize)
{
	// Include the filter halo, including partial tiles at odd render sizes.
	int2 first = clamp(int2(floor((uv * texSize - 2) / 8)), 0, int2(ceil(texSize / 8)) - 1);
	int2 last = clamp(int2(floor((uv * texSize + 2) / 8)), 0, int2(ceil(texSize / 8)) - 1);
	uint width = (uint(texSize.x) + 7) / 8;
	uint occupied = TexWaveTiles[first.y * width + first.x] | TexWaveTiles[first.y * width + last.x] |
	                TexWaveTiles[last.y * width + first.x] | TexWaveTiles[last.y * width + last.x];
	float3 result = 0;
	[branch] if ((occupied & (1u << 17)) != 0) result = max(SamplePhysicalMip(TexPhysicalFlare, LinearSampler, uv, texSize, 0), 0);
	return result;
}
#endif

#ifdef HAS_LENS_FLARE
float3 SampleFlare(uint2 tid)
{
	float2 uv = (float2(tid) + 0.5) / OutputSize;
	float3 flares = SampleBicubicCatmullRom(TexFlare, LinearSampler, uv, FlareSize);
	float gradientT = saturate(distance(uv, 0.5) * 2.0);
	float3 gradient = lerp(1.0, FlareTint, gradientT);
	// Preserve the former RGBA16F mix output.
	return f16tof32(f32tof16(flares * gradient * FlareIntensity));
}
#endif

#ifdef HAS_LOCAL_EXPOSURE
LocalExposureBase ResolveBaseLuminance(float2 uv, float3 sceneColor)
{
	// LocalExposure runs at render resolution (pre-upscale) while Composite runs at
	// display resolution, so sample all analysis textures in normalized screen UV space.
	uv = saturate(uv);
	float logLuminance = TexLocalExposureLog.SampleLevel(LinearSampler, uv, 0);
	// A render-resolution sample can straddle a window frame or be displaced
	// by reconstruction. Guide the grid with the actual visible pixel so the
	// local adjustment tracks silhouettes without accumulating temporal history.
	[branch] if (EdgeProtection > 0.0)
	{
		float sceneLuminance = Color::RGBToLuminance(max(sceneColor, 0.0));
		float visibleLog = clamp(log2(max(sceneLuminance, exp2(LogLuminanceMin))), LogLuminanceMin, LogLuminanceMax);
		logLuminance = lerp(logLuminance, visibleLog, EdgeProtection);
	}
	float normalizedLog = saturate((logLuminance - LogLuminanceMin) / (LogLuminanceMax - LogLuminanceMin));

	uint gridWidth, gridHeight, gridDepth;
	TexLuminanceGrid.GetDimensions(gridWidth, gridHeight, gridDepth);
	float3 gridUV;
	gridUV.xy = (uv * float2(InputWidth, InputHeight)) / (64.0 * float2(gridWidth, gridHeight));
	gridUV.z = (normalizedLog * (gridDepth - 1) + 0.5) / gridDepth;

	float2 gridMoments = TexLuminanceGrid.SampleLevel(LinearSampler, gridUV, 0);
	float broadBase = TexBlurredLuminance.SampleLevel(LinearSampler, uv, 0);
	float bilateralBase = broadBase;
	if (gridMoments.y >= 0.001)
		bilateralBase = lerp(LogLuminanceMin, LogLuminanceMax, gridMoments.x / gridMoments.y);

	float softBase = broadBase;
	[branch] if (EdgeProtection > 0.0)
	{
		// When a reconstructed edge has no reliable neighbors in its luminance
		// slice, fall back to that pixel instead of the opposite side of the edge.
		float confidence = smoothstep(0.001, 0.25, gridMoments.y);
		bilateralBase = lerp(bilateralBase, logLuminance, EdgeProtection * (1.0 - confidence));

		// Limit broad blur spill to one stop at full protection. The slope at
		// zero is one, retaining the smooth base on low-contrast textures.
		float drift = broadBase - bilateralBase;
		float guarded = bilateralBase + drift * rsqrt(1.0 + drift * drift);
		softBase = lerp(broadBase, guarded, EdgeProtection);
	}

	LocalExposureBase result;
	result.bilateralBase = bilateralBase;
	result.broadBase = broadBase;
	// Preserve the former R16F base-luminance store.
	result.blendedBase = f16tof32(f32tof16(lerp(bilateralBase, softBase, BaseBlend)));
	return result;
}

#endif

float4 PSComposite(FullscreenTriangleVSOutput input) :
	SV_Target
{
	uint2 tid = uint2(input.Position.xy);

#ifdef HAS_PHYSICAL_LENS
	float2 sceneUV = input.TexCoord;
	float3 sceneColor;
	[branch] if (DiffractionEnabled > 0)
		sceneColor = SamplePhysicalLensWave(TexColor, TexPhysicalLens, LinearSampler, input.TexCoord, sceneUV);
	else if (HasPhysicalLens > 0)
		sceneColor = SamplePhysicalLensImage(TexColor, TexPhysicalLens, LinearSampler, input.TexCoord, sceneUV);
	else sceneColor = TexColor[tid].rgb;
#else
	float3 sceneColor = TexColor[tid].rgb;
#endif
	sceneColor = PreExposure::Decode(sceneColor);

	// Accumulate bloom/flare/glare contributions (separate from scene)
	float3 bloomContrib = 0;

#ifdef HAS_BLOOM
	float2 bloomDdx = ddx(input.TexCoord);
	float2 bloomDdy = ddy(input.TexCoord);
	float2 bloomPixelSize = abs(bloomDdx) + abs(bloomDdy);
#	ifdef HAS_PHYSICAL_LENS
	bloomContrib += SampleBloom(sceneUV, input.TexCoord, bloomPixelSize, bloomDdx, bloomDdy);
#	else
	bloomContrib += SampleBloom(input.TexCoord, input.TexCoord, bloomPixelSize, bloomDdx, bloomDdy);
#	endif
#endif

#ifdef HAS_LENS_FLARE
	bloomContrib += SampleFlare(tid);
#endif

#ifdef HAS_GLARE
	bloomContrib += TexGlare[tid].rgb;
#endif

#ifdef HAS_PHYSICAL_LENS
	[branch] if (HasPhysicalFlare > 0)
	{
		uint w, h, layers;
		TexPhysicalFlare.GetDimensions(w, h, layers);
		bloomContrib += SamplePhysicalFlare(input.TexCoord, float2(w, h));
	}
#endif
	bloomContrib = PreExposure::Decode(bloomContrib);

#ifdef HAS_EXPOSURE
	// Compute global exposure value
	float avgLuma = TexAdaptation[0];
	float globalExposure = ExposureTarget * ExposureCompensation / clamp(avgLuma, AdaptationRange.x, AdaptationRange.y);

	// Formula: SceneColor * GlobalExposure * LocalExposure + Bloom * GlobalExposure
	// LocalExposure multiplier derived from the base luminance pass (1.0 if not enabled)
#	ifdef HAS_LOCAL_EXPOSURE
#		ifdef HAS_PHYSICAL_LENS
	LocalExposureBase baseLuminance = ResolveBaseLuminance(sceneUV, sceneColor);
#		else
	LocalExposureBase baseLuminance = ResolveBaseLuminance(input.TexCoord, sceneColor);
#		endif
	float localExposure = ComputeLocalExposure(sceneColor, baseLuminance, globalExposure, ExposureTarget * ExposureCompensation);
#	else
	float localExposure = 1.0;
#	endif

	float3 result = sceneColor * globalExposure * localExposure + bloomContrib * globalExposure;

	// Local mesopic/scotopic night vision (Purkinje shift, rod desaturation, and low-light grain):
	// Applied on the final perceived (exposed + composited) image.
	[branch] if (PurkinjeStrength > 1e-3)
	{
		float avgEV100 = log2(max(avgLuma, 1e-6)) + 3.0;
		// Smooth dark-adaptation gate driven by global adapted scene luminance.
		// Full adaptation once avgEV100 enters the Purkinje range (<= PurkinjeStartEV),
		// fading out over 1.5 stops above PurkinjeStartEV so bright sunlit rooms/exteriors
		// never get false blue shadows. Preserves exact legacy behavior when PurkinjeLocalWeight == 0.
		float darkAdaptation = 1.0 - smoothstep(PurkinjeStartEV, PurkinjeStartEV + 1.5, avgEV100);
		if (darkAdaptation > 1e-4) {
			float evSpan = max(PurkinjeStartEV - PurkinjeMaxEV, 1e-4);
			float localWeight = saturate(PurkinjeLocalWeight);
			float effectiveEV100 = avgEV100;
			if (localWeight > 1e-4) {
				// Back-divide exposed linear color by globalExposure to recover pre-exposed
				// scene luminance in the exact same EV100 calibration as avgEV100.
				float localLuma = max(Color::RGBToLuminance(max(result, 0.0)), 0.0) / max(globalExposure, 1e-6);
				float localEV100 = log2(max(localLuma, 1e-6)) + 3.0;
				effectiveEV100 = lerp(avgEV100, localEV100, localWeight);
			}

			float scotopicFactor = (1.0 - saturate((effectiveEV100 - PurkinjeMaxEV) / evSpan)) * darkAdaptation;
			if (scotopicFactor > 1e-4) {
				// Smooth envelope prevents a single-frame pop when presets blend PurkinjeStrength across 1e-3.
				float strengthEnvelope = smoothstep(0.0, 0.15, PurkinjeStrength);
				float deepScotopic = scotopicFactor * scotopicFactor * strengthEnvelope;

				// Smooth physiological rod-cone chromatic attenuation in deep scotopic luminance.
				float desatAmount = saturate(ScotopicDesaturation) * deepScotopic;
				if (desatAmount > 1e-4) {
					float luma = Color::RGBToLuminance(max(result, 0.0));
					result = lerp(result, luma.xxx, desatAmount);
				}

				float purkinjeMix = PurkinjeStrength * scotopicFactor;
				if (purkinjeMix > 1e-3)
					result = PurkinjeShift(result, purkinjeMix);

				result = ApplyScotopicGrain(result, deepScotopic, tid);
			}
		}
	}
#else
	// No global exposure
#	ifdef HAS_LOCAL_EXPOSURE
#		ifdef HAS_PHYSICAL_LENS
	LocalExposureBase baseLuminance = ResolveBaseLuminance(sceneUV, sceneColor);
#		else
	LocalExposureBase baseLuminance = ResolveBaseLuminance(input.TexCoord, sceneColor);
#		endif
	float localExposure = ComputeLocalExposure(sceneColor, baseLuminance, ManualExposure, 0.18);
	float3 result = (sceneColor * localExposure + bloomContrib) * ManualExposure;
#	else
	// No exposure at all: simple additive composite
	float3 result = sceneColor + bloomContrib;
#	endif
#endif

#ifdef COMPOSITE_APPLY_LUT
	return ApplyGradeOutput(ApplyLUT(ApplyGameCinematic(result)));
#elif defined(COMPOSITE_CONVERT_OUTPUT)
	return ConvertColor(float4(result, 1), InputGamut, OutputGamut, OutputGamma, OutputScale);
#else
	return float4(result, 1);
#endif
}
