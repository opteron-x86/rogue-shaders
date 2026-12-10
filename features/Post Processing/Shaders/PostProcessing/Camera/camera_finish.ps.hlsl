#include "PostProcessing/Camera/camera.hlsli"

#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/TransferFunctions.hlsli"

Texture2D<float> DepthTexture : register(t1);

static const float2 DiskKernel[16] = {
	float2(0.176777, 0.000000),
	float2(-0.225772, 0.206826),
	float2(0.034558, -0.393771),
	float2(0.284571, 0.371173),
	float2(-0.522223, -0.092374),
	float2(0.494695, -0.314685),
	float2(-0.165466, 0.615525),
	float2(-0.315561, -0.607594),
	float2(0.684642, 0.250030),
	float2(-0.712256, 0.294009),
	float2(0.343354, -0.733729),
	float2(0.253730, 0.808932),
	float2(-0.764746, -0.443186),
	float2(0.897134, -0.197232),
	float2(-0.547507, 0.778772),
	float2(-0.126487, -0.976090)
};

// Rotation matrices for non-aligned multi-octave silver-halide grain (37 deg and -29 deg).
static const float2x2 GrainRotFine = float2x2(0.7986355, -0.6018150, 0.6018150, 0.7986355);
static const float2x2 GrainRotCoarse = float2x2(0.8746197, 0.4848096, -0.4848096, 0.8746197);

static const float kRCASLimit = 0.25 - (1.0 / 16.0);
static const float kGameUnitToMeters = 0.01428;

float3 DisplayLuminanceWeights(bool isHDR)
{
	return isHDR ? Rec2020_Luminance : float3(0.2126, 0.7152, 0.0722);
}

float DisplayLuminance(float3 color, float3 lumaWeights)
{
	return max(dot(color, lumaWeights), 0.0);
}

// Evaluates linear camera distance directly from native depth so Reverse-Z preserves full far-plane precision without needing b12.
float RawDepthToLinear(float rawDepth)
{
#ifdef REVERSE_Z
	return SharedData::CameraData.w / max(rawDepth * SharedData::CameraData.z + SharedData::CameraData.y, 1e-6);
#else
	return SharedData::CameraData.w / max(-rawDepth * SharedData::CameraData.z + SharedData::CameraData.x, 1e-6);
#endif
}

float PerceptualLumaCompress(float luma)
{
	float s = sqrt(max(luma, 0.0));
	return s / (1.0 + s);
}

float PerceptualLumaExpand(float p)
{
	float clamped = clamp(p, 0.0, 0.9999);
	float s = clamped / (1.0 - clamped);
	return s * s;
}

float3 ApplyLumaRCAS(float3 centerColor, int2 pixelCoord, int2 maxCoord, float3 lumaWeights, float attenuation, float depthWeight)
{
	float effectiveWeight = attenuation * depthWeight;
	[branch] if (effectiveWeight <= 0.0) return centerColor;

	float3 b = InputTexture.Load(int3(clamp(pixelCoord + int2(0, -1), int2(0, 0), maxCoord), 0)).rgb;
	float3 d = InputTexture.Load(int3(clamp(pixelCoord + int2(-1, 0), int2(0, 0), maxCoord), 0)).rgb;
	float3 f = InputTexture.Load(int3(clamp(pixelCoord + int2(1, 0), int2(0, 0), maxCoord), 0)).rgb;
	float3 h = InputTexture.Load(int3(clamp(pixelCoord + int2(0, 1), int2(0, 0), maxCoord), 0)).rgb;

	float eLuma = DisplayLuminance(centerColor, lumaWeights);
	float bL = PerceptualLumaCompress(DisplayLuminance(b, lumaWeights));
	float dL = PerceptualLumaCompress(DisplayLuminance(d, lumaWeights));
	float eL = PerceptualLumaCompress(eLuma);
	float fL = PerceptualLumaCompress(DisplayLuminance(f, lumaWeights));
	float hL = PerceptualLumaCompress(DisplayLuminance(h, lumaWeights));

	// Minimal 5-tap cross neighborhood contrast and noise detection (AMD FidelityFX RCAS).
	float mn4 = min(min(min(bL, dL), fL), hL);
	float mx4 = max(max(max(bL, dL), fL), hL);
	float nz = 0.25 * (bL + dL + fL + hL) - eL;
	float contrastRange = max(max(mx4, eL) - min(mn4, eL), 1e-6);
	nz = saturate(abs(nz) / contrastRange);
	nz = -0.5 * nz + 1.0;

	// Bounded [0, 1) perceptual luma limiters stay HDR-safe without clamping specular highlights.
	float hitMin = min(mn4, eL) / max(4.0 * mx4, 1e-6);
	float hitMax = (1.0 - max(mx4, eL)) / min(4.0 * mn4 - 4.0, -1e-6);
	float lobe = max(-kRCASLimit, min(max(-hitMin, hitMax), 0.0));
	lobe *= effectiveWeight * nz;

	float rcpL = rcp(4.0 * lobe + 1.0);
	float sharpenedL = (lobe * (bL + dL + fL + hL) + eL) * rcpL;
	float newLuma = PerceptualLumaExpand(sharpenedL);

	// Uniform luma-ratio scaling preserves chromaticity and prevents color ringing.
	float lumaScale = (eLuma > 1e-6) ? clamp(newLuma / eLuma, 0.25, 4.0) : 1.0;
	return max(centerColor * lumaScale, 0.0);
}

// PCG-inspired 3D integer hash returning [0, 1) per channel without periodic grid artifacts.
float3 Hash33Uint(uint3 v)
{
	v = v * 1664525u + 1013904223u;
	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	v ^= v >> 16u;
	v.x += v.y * v.z;
	v.y += v.z * v.x;
	v.z += v.x * v.y;
	return float3(v >> 8u) * (1.0 / 16777216.0);
}

// Smooth Hermite-interpolated value noise in [-1, 1] for organic silver-halide grain clusters.
float3 SmoothGrainNoise(float2 coord, uint seed)
{
	float2 cell = floor(coord);
	float2 f = coord - cell;
	float2 u = f * f * (3.0 - 2.0 * f);

	uint2 i0 = asuint(int2(cell));
	uint2 i1 = i0 + uint2(1u, 1u);

	float3 n00 = Hash33Uint(uint3(i0.x, i0.y, seed));
	float3 n10 = Hash33Uint(uint3(i1.x, i0.y, seed));
	float3 n01 = Hash33Uint(uint3(i0.x, i1.y, seed));
	float3 n11 = Hash33Uint(uint3(i1.x, i1.y, seed));

	float3 nx0 = lerp(n00, n10, u.x);
	float3 nx1 = lerp(n01, n11, u.x);
	return lerp(nx0, nx1, u.y) * 2.0 - 1.0;
}

// Evaluates one aspect-corrected layer of sliding gravity raindrops and their vertical streaks.
// Returns (normal.x, normal.y, dropletCoverage, condensationClearMask).
float4 EvaluateSlidingRainLayer(float2 uv, float aspect, float animTime, float2 gridScale, uint seed, float gravityScale, float densityThreshold)
{
	float2 scaled = uv * float2(aspect, 1.0) * gridScale;
	int colId = (int)floor(scaled.x);
	float3 colRand = Hash33Uint(uint3(asuint(colId), seed, 17u));

	// Top-left UV grows downward, so subtracting scroll makes droplets travel down the glass.
	float scrollSpeed = (0.20 + 0.18 * colRand.x) * gravityScale;
	float scrolledY = scaled.y - animTime * scrollSpeed - colRand.y * 7.3;
	int rowId = (int)floor(scrolledY);

	float3 cellRand = Hash33Uint(uint3(asuint(colId), asuint(rowId), seed ^ 0x51F23B1Du));
	if (cellRand.z > densityThreshold)
		return 0.0;

	float2 gv = float2(frac(scaled.x) - 0.5, frac(scrolledY) - 0.5);

	// Smooth bursty glide inside the cell with sinusoidal horizontal meandering.
	float cycle = frac(animTime * (0.14 + 0.10 * cellRand.y) * gravityScale + cellRand.x);
	float dropY = lerp(-0.34, 0.36, cycle + 0.14 * sin(cycle * 6.2831853));
	float wiggle = sin(uv.y * 26.0 + cellRand.x * 6.2831853 + colRand.z * 3.14159265) * 0.09;
	float dropX = clamp((cellRand.x - 0.5) * 0.50 + wiggle, -0.34, 0.34);

	float2 headDelta = (gv - float2(dropX, dropY)) * float2(1.0, 0.68);
	float headDist = length(headDelta);
	float headRadius = lerp(0.11, 0.17, cellRand.y);
	float headMask = smoothstep(headRadius, headRadius * 0.18, headDist);
	float2 headNormal = headDelta * (headMask / max(headRadius, 1e-4)) * 0.85;

	// Vertical wake left above the moving droplet (smaller gv.y is higher up on screen).
	float aboveHead = smoothstep(dropY, dropY - 0.04, gv.y) * smoothstep(dropY - 0.58, dropY - 0.08, gv.y);
	float trailHalfWidth = lerp(0.035, 0.075, saturate((gv.y - (dropY - 0.58)) / 0.58));
	float trailDx = gv.x - dropX;
	float trailMask = smoothstep(trailHalfWidth, trailHalfWidth * 0.15, abs(trailDx)) * aboveHead;
	float microBeads = 0.45 + 0.55 * sin(gv.y * 38.0 + cellRand.y * 12.56637);
	float2 trailNormal = float2(trailDx / max(trailHalfWidth, 1e-4), 0.0) * trailMask * microBeads * 0.35;

	// Smooth fade at cell boundaries prevents popping as droplets cycle.
	float lifeFade = sin(cycle * 3.14159265);
	float coverage = saturate(max(headMask, trailMask * 0.55)) * lifeFade;
	float clearMask = saturate(max(headMask, trailMask * 0.90)) * lifeFade;
	return float4((headNormal + trailNormal) * lifeFade, coverage, clearMask);
}

// Evaluates fine stationary micro-beads condensing and evaporating across the front element.
// Returns (normal.x, normal.y, coverage).
float3 EvaluateStaticBeadLayer(float2 uv, float aspect, float animTime, float scale, uint seed, float densityThreshold)
{
	float2 p = uv * float2(aspect, 1.0) * scale;
	int2 cell = (int2)floor(p);
	float3 rnd = Hash33Uint(uint3(asuint(cell.x), asuint(cell.y), seed));
	if (rnd.z > densityThreshold)
		return 0.0;

	float phase = frac(animTime * (0.06 + 0.05 * rnd.x) + rnd.y);
	float life = smoothstep(0.0, 0.25, phase) * smoothstep(1.0, 0.65, phase);
	float2 center = (rnd.xy - 0.5) * 0.54;
	float2 delta = frac(p) - 0.5 - center;
	float r = lerp(0.08, 0.18, rnd.z) * (0.55 + 0.45 * life);
	float dist = length(delta);
	float mask = smoothstep(r, r * 0.20, dist) * life;
	float2 normal = delta * (mask / max(r, 1e-4)) * 0.65;
	return float3(normal, mask);
}

float3 ApplyLensRaindrops(float3 color, float2 uv, float radius, float3 lumaWeights)
{
	float strength = saturate(CameraRaindrops.x);
	float animTime = CameraRaindrops.y;
	float condensation = saturate(CameraRaindrops.z);
	float pitchSin = clamp(CameraRaindrops.w, -1.0, 1.0);
	float aspect = max(CameraLens.y, 0.1);

	// Looking straight up reduces gravity runoff along the glass so droplets pool gently instead of streaking fast.
	float gravityScale = clamp(sqrt(max(1.0 - pitchSin * pitchSin, 0.08)), 0.28, 1.0);
	float density = lerp(0.32, 0.85, strength);

	float4 layerA = EvaluateSlidingRainLayer(uv, aspect, animTime, float2(7.5, 3.8), 101u, gravityScale, density);
	float4 layerB = EvaluateSlidingRainLayer(uv + float2(0.37, 0.19), aspect, animTime * 1.18, float2(13.0, 6.5), 211u, gravityScale, density * 0.85);
	float3 beads = EvaluateStaticBeadLayer(uv + float2(0.11, 0.43), aspect, animTime, 24.0, 307u, density * 0.90);

	float2 totalNormal = layerA.xy + layerB.xy * 0.72 + beads.xy * 0.55;
	float dropMask = saturate(max(max(layerA.z, layerB.z * 0.85), beads.z * 0.75) * strength);
	float trailClear = saturate(max(layerA.w, layerB.w));

	// Peripheral condensation mist builds softly toward the lens edges and is wiped clear by sliding trails.
	float edgeProfile = 0.22 + 0.78 * radius * radius;
	float mistMask = saturate(condensation * strength * edgeProfile * (1.0 - saturate(trailClear * 1.35)));

	float3 result = color;
	[branch] if (mistMask > 1e-3)
	{
		float2 blurStep = CameraScreen.zw * (2.2 + 2.6 * mistMask);
		float3 mistBlur = 0.25 * (InputTexture.SampleLevel(ColorSampler, saturate(uv + float2(blurStep.x, blurStep.y)), 0).rgb +
									 InputTexture.SampleLevel(ColorSampler, saturate(uv + float2(-blurStep.x, blurStep.y)), 0).rgb +
									 InputTexture.SampleLevel(ColorSampler, saturate(uv + float2(blurStep.x, -blurStep.y)), 0).rgb +
									 InputTexture.SampleLevel(ColorSampler, saturate(uv + float2(-blurStep.x, -blurStep.y)), 0).rgb);
		result = lerp(result, mistBlur, mistMask * 0.34);
	}

	[branch] if (dropMask > 1e-3)
	{
		float2 refractOffset = totalNormal * (0.016 * strength);
		float2 uvCenter = saturate(uv - refractOffset);
		float2 uvR = saturate(uv - refractOffset * 1.07);
		float2 uvB = saturate(uv - refractOffset * 0.93);
		float3 refracted;
		refracted.r = InputTexture.SampleLevel(ColorSampler, uvR, 0).r;
		refracted.g = InputTexture.SampleLevel(ColorSampler, uvCenter, 0).g;
		refracted.b = InputTexture.SampleLevel(ColorSampler, uvB, 0).b;

		// Subtle physically scaled rim glint tied to local refracted luminance (remains dark in pitch black).
		float slope = saturate(length(totalNormal));
		float rimGlint = slope * slope * 0.08 * strength;
		float localLuma = DisplayLuminance(refracted, lumaWeights);
		refracted += refracted * rimGlint + (localLuma * 0.04 * rimGlint).xxx;

		result = lerp(result, refracted, saturate(dropMask * 1.15));
	}

	return max(result, 0.0);
}

float3 ApplySilverHalideGrain(float3 color, float2 pixelPos, uint frameCount, float3 lumaWeights, bool isHDR, float paperWhiteNits)
{
	float baseSize = max(CameraGrain.x, 0.5);
	uint frameSeed = frameCount * 747796405u + 2891336453u;

	// Per-frame phase jitter breaks lattice alignment at integer grain sizes.
	float3 jitterA = Hash33Uint(uint3(frameSeed, 17u, 31u));
	float3 jitterB = Hash33Uint(uint3(frameSeed, 59u, 97u));

	// Three non-harmonic, rotated octaves approximate Gaussian silver-halide emulsion structure:
	// primary crystals (1.0x), fine micro-grain (0.55x), and coarse emulsion clusters / dye clouds (2.15x).
	float2 p0 = pixelPos / baseSize + jitterA.xy;
	float2 p1 = mul(GrainRotFine, pixelPos) / max(baseSize * 0.55, 0.55) + float2(jitterA.z, jitterB.x);
	float2 p2 = mul(GrainRotCoarse, pixelPos) / (baseSize * 2.15) + jitterB.yz;

	float3 octPrimary = SmoothGrainNoise(p0, frameSeed);
	float3 octFine = SmoothGrainNoise(p1, frameSeed ^ 0x9E3779B9u);
	float3 octCoarse = SmoothGrainNoise(p2, frameSeed ^ 0x85EBCA6Bu);

	float lumaGrain = (octPrimary.x * 0.55 + octFine.x * 0.30 + octCoarse.x * 0.15) * 1.85;

	// Dye-cloud chroma variation forms around coarser silver clusters; project out luma to preserve luminance variance.
	float3 dyeRaw = octPrimary * 0.65 + octCoarse * 0.35;
	float3 dyeChroma = (dyeRaw - dot(dyeRaw, lumaWeights).xxx) * 1.85;
	float3 grain = lumaGrain.xxx + dyeChroma * saturate(CameraGrain.y);

	float luminance = DisplayLuminance(color, lumaWeights);
	float perceptual = pow(abs(luminance), 1.0 / 2.2);

	// Smooth D-logE density bell curve: exact 0 at pure black (no lifted floor), peak at mid-grey,
	// and exponential rolloff through paper white and HDR specular highlights.
	float shadowToe = smoothstep(0.0, 0.06, perceptual);
	float sigma = (perceptual < 0.42) ? 0.34 : 0.62;
	float bellArg = (perceptual - 0.42) / sigma;
	float densityResponse = shadowToe * exp(-(bellArg * bellArg));

	// Keep grain amplitude paper-white-relative across HDR display brightness settings.
	float hdrPaperWhiteScale = isHDR ? clamp(sqrt(203.0 / max(paperWhiteNits, 80.0)), 0.75, 1.25) : 1.0;
	float effectiveIntensity = CameraGrain.z * densityResponse * hdrPaperWhiteScale;

	float3 modulated = color * exp2(grain * (effectiveIntensity * 1.15));
	float shadowBase = pow(saturate(luminance), 0.55);
	return max(modulated + grain * (effectiveIntensity * 0.045 * shadowBase), 0.0);
}

float InterleavedGradientNoise(float2 pixelCoord)
{
	return frac(52.9829189 * frac(dot(pixelCoord, float2(0.06711056, 0.00583715))));
}

// Monotone inverse-CDF remap of uniform [0, 1) -> triangular PDF [-1, 1], preserving IGN's blue-noise spatial spectrum.
float TriangularIGN(float2 pixelCoord, uint frameCount)
{
	float frame = (float)(frameCount & 63u);
	float u = InterleavedGradientNoise(pixelCoord + float2(5.588238, 5.588238) * frame);
	float lo = sqrt(max(2.0 * u, 0.0)) - 1.0;
	float hi = 1.0 - sqrt(max(2.0 * (1.0 - u), 0.0));
	return (u < 0.5) ? lo : hi;
}

float3 PQEncodeSafe(float3 linearPaperWhite, float paperWhiteNits)
{
	float3 scaled = max(linearPaperWhite, 0.0) * (paperWhiteNits / 10000.0);
	float3 y_m1 = pow(abs(scaled), Color::pq::M1);
	return pow(abs((Color::pq::C1 + Color::pq::C2 * y_m1) / (1.0 + Color::pq::C3 * y_m1)), Color::pq::M2);
}

float3 PQDecodeSafe(float3 pq, float paperWhiteNits)
{
	float3 clamped = saturate(pq);
	float3 e_m12 = pow(abs(clamped), 1.0 / Color::pq::M2);
	float3 num = max(e_m12 - Color::pq::C1, 0.0);
	float3 den = max(Color::pq::C2 - Color::pq::C3 * e_m12, 1e-6);
	float3 outColor = pow(abs(num / den), 1.0 / Color::pq::M1);
	return outColor * (10000.0 / max(paperWhiteNits, 1.0));
}

float3 ApplyPerceptualDither(float3 linearColor, float2 pixelPos, uint frameCount, float ditherStep, bool isHDR, float paperWhiteNits)
{
	float3 safeColor = max(linearColor, 0.0);
	float noise = TriangularIGN(floor(pixelPos), frameCount) * ditherStep;

	[branch] if (isHDR)
	{
		// HDR10 output quantizes in PQ ST.2084 space (10-bit: 1/1023).
		float3 pq = PQEncodeSafe(safeColor, paperWhiteNits);
		float3 activeMask = step(1e-6, pq) * step(pq, 1.0 - 1e-5);
		float3 ditheredPQ = saturate(pq + noise * activeMask);
		return lerp(safeColor, PQDecodeSafe(ditheredPQ, paperWhiteNits), activeMask);
	}
	else
	{
		// SDR PostProcessing outputs linear Rec.709 which ISHDR encodes via Gamma 2.2 into 8-bit (1/255).
		float3 gamma = TransferFunctions::LinearToGamma22(safeColor);
		float3 activeMask = step(1e-6, gamma);
		float3 ditheredGamma = max(gamma + noise * activeMask, 0.0);
		return lerp(safeColor, TransferFunctions::Gamma22ToLinear(ditheredGamma), activeMask);
	}
}

float4 main(FullscreenTriangleVSOutput input) : SV_Target
{
	float2 uv = input.Position.xy * CameraScreen.zw;
	int2 maxCoord = max(int2(CameraScreen.xy) - int2(1, 1), int2(0, 0));
	int2 pixelCoord = clamp(int2(input.Position.xy), int2(0, 0), maxCoord);

	bool isHDR = CameraSoftness.w > 0.5;
	float paperWhiteNits = max(CameraGrain.w, 1.0);
	float3 lumaWeights = DisplayLuminanceWeights(isHDR);

	float3 sharp = InputTexture.Load(int3(pixelCoord, 0)).rgb;

	// Cache raw scene depth so RCAS depth fade and fused Border share at most one depth fetch.
	bool hasRawDepth = false;
	float cachedRawDepth = 0.0;

	// 1. Standalone Luma-Only RCAS sharpening (before peripheral softness blend, grain, dither, and border).
	[branch] if (CameraSharpen.x > 0.0)
	{
		float depthWeight = 1.0;
		[branch] if (CameraSharpen.y > 0.0)
		{
			cachedRawDepth = DepthTexture.Load(int3(pixelCoord, 0));
			hasRawDepth = true;

			float linearDepth = RawDepthToLinear(cachedRawDepth);
			float depthMeters = linearDepth * kGameUnitToMeters;

			float fadeEndMeters = exp2(lerp(11.0, 5.0, saturate(CameraSharpen.y)));
			float fadeStartMeters = fadeEndMeters * 0.25;
			float distanceFade = 1.0 - smoothstep(fadeStartMeters, fadeEndMeters, depthMeters);
			float skyMask = 1.0 - smoothstep(0.90, 0.98, linearDepth / max(SharedData::CameraData.x, 1.0));
			depthWeight = lerp(1.0, distanceFade * skyMask, saturate(CameraSharpen.y * 10.0));
		}

		sharp = ApplyLumaRCAS(sharp, pixelCoord, maxCoord, lumaWeights, CameraSharpen.x, depthWeight);
	}

	float3 color = sharp;

	// 2. Peripheral lens softness (kept after camera.ps.hlsl so disk taps never re-evaluate distortion/CA).
	float radius = saturate(CameraNormalizedRadius(uv));
	float softnessEdge = pow(radius, max(CameraSoftness.z, 0.001));
	float blurAmount = saturate(CameraSoftness.y * softnessEdge);
	[branch] if (CameraSoftness.x > 0.0 && blurAmount > 0.0)
	{
		float rotation = InterleavedGradientNoise(floor(input.Position.xy)) * 6.28318530718;
		float rotationSin, rotationCos;
		sincos(rotation, rotationSin, rotationCos);

		float pixelRadius = CameraSoftness.x * (CameraScreen.y / 720.0) * softnessEdge;
		float3 blurred = 0.0;
		[unroll] for (uint i = 0; i < 16; ++i)
		{
			float2 kernelUV = DiskKernel[i];
			float2 offset = float2(
				kernelUV.x * rotationCos - kernelUV.y * rotationSin,
				kernelUV.x * rotationSin + kernelUV.y * rotationCos);
			blurred += InputTexture.SampleLevel(ColorSampler, uv + offset * pixelRadius * CameraScreen.zw, 0).rgb;
		}
		color = lerp(sharp, blurred * (1.0 / 16.0), blurAmount);
	}

	// 2b. Procedural exterior lens raindrops, gravity streaks, and peripheral condensation (zero extra pass).
	[branch] if (CameraRaindrops.x > 1e-4)
	{
		color = ApplyLensRaindrops(color, uv, radius, lumaWeights);
	}

	uint animFrame = SharedData::FrameCountAlwaysActive;

	// 3. Multi-octave silver-halide film grain.
	[branch] if (CameraGrain.z > 0.0)
	{
		color = ApplySilverHalideGrain(color, input.Position.xy, animFrame, lumaWeights, isHDR, paperWhiteNits);
	}

	// 4. Perceptual triangular-PDF IGN dithering before quantization (8-bit SDR or 10-bit HDR10).
	[branch] if (CameraSharpen.z > 0.0)
	{
		color = ApplyPerceptualDither(color, input.Position.xy, animFrame, CameraSharpen.z, isHDR, paperWhiteNits);
	}

	color = max(color, 0.0);

	// 5. Fused aspect-ratio / letterbox border (matches standalone border.cs.hlsl).
	[branch] if (CameraSharpen.w > 0.5)
	{
		if (uv.y < CameraBorderScale.x || uv.y > (1.0 - CameraBorderScale.y) ||
			uv.x < CameraBorderScale.z || uv.x > (1.0 - CameraBorderScale.w)) {
			float depthThreshold = CameraBorderColor.w;
			bool applyBorder = depthThreshold <= 0.0;
			[branch] if (!applyBorder)
			{
				if (!hasRawDepth) {
					cachedRawDepth = DepthTexture.Load(int3(pixelCoord, 0));
					hasRawDepth = true;
				}
				float stdDepth = FrameBuffer::ToStandardDepth(cachedRawDepth);
				applyBorder = stdDepth > depthThreshold;
			}
			if (applyBorder)
				color = CameraBorderColor.xyz;
		}
	}

	return float4(color, 1.0);
}
