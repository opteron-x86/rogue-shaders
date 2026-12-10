/// Real-time grading scopes for the Color Grading Debug section.
///
/// CSScopeAccumulate scatters a sub-sampled grid of the graded output into R32_UINT density bins:
/// a luma waveform, an RGB parade and an Oklab a/b vectorscope. CSScopeResolve turns those counts
/// into display-ready RGBA8 images with graticules, and CSFalseColor writes a down-sampled exposure
/// false-colour preview. All images store sRGB-encoded values because ImGui draws them unconverted.
///
/// The graded output is display-linear: linear Rec.709 with 1.0 = SDR white, or linear Rec.2020 with
/// 1.0 = HDR paper white when HDR Display is active. Signal levels therefore read as sRGB code values
/// in SDR and as PQ code values normalised to the display peak in HDR.

#include "Common/Color.hlsli"
#include "PostProcessing/common.hlsli"

#define SCOPE_WIDTH 256
#define SCOPE_HEIGHT 128
#define VECTORSCOPE_SIZE 256
// Oklab a/b radius mapped to the vectorscope edge; sRGB primaries reach roughly 0.32.
#define VECTORSCOPE_RANGE 0.4

cbuffer ScopeCB : register(b1)
{
	uint2 SourceSize;      // graded output size, pixels
	uint2 SampleGrid;      // accumulate dispatch grid (sub-sampled source)
	uint2 FalseColorSize;  // false-colour preview size
	uint EnableHDR;        // output is HDR (Rec.2020, 1.0 = paper white)
	uint ScopePad0;
	float PaperWhiteNits;  // HDR paper white
	float PeakNits;        // HDR display peak
	float Brightness;      // density gain for the scope images
	float SkinHueCenter;   // skin-tone qualifier hue, radians (Oklab)
	float SkinHueWidth;    // skin-tone qualifier half-width, radians
	float3 ScopePad1;
};

Texture2D<float4> TexSource : register(t0);

RWTexture2D<uint> WaveformAccum : register(u0);  // SCOPE_WIDTH x (SCOPE_HEIGHT * 4): luma, R, G, B
RWTexture2D<uint> VectorAccum : register(u1);    // VECTORSCOPE_SIZE x VECTORSCOPE_SIZE
RWTexture2D<unorm float4> WaveformOut : register(u2);
RWTexture2D<unorm float4> ParadeOut : register(u3);
RWTexture2D<unorm float4> VectorscopeOut : register(u4);
RWTexture2D<unorm float4> FalseColorOut : register(u5);

float3 OutputLumaWeights()
{
	return EnableHDR ? float3(0.2627, 0.6780, 0.0593) : float3(0.2126, 0.7152, 0.0722);
}

float SrgbEncode(float x)
{
	x = saturate(x);
	return x <= 0.0031308 ? 12.92 * x : 1.055 * pow(abs(x), 1.0 / 2.4) - 0.055;
}

float3 SrgbEncode(float3 c)
{
	return float3(SrgbEncode(c.r), SrgbEncode(c.g), SrgbEncode(c.b));
}

/// SMPTE ST 2084 inverse EOTF of absolute luminance, 0..1.
float PqEncode(float nits)
{
	const float m1 = 2610.0 / 16384.0;
	const float m2 = 128.0 * (2523.0 / 4096.0);
	const float c1 = 3424.0 / 4096.0;
	const float c2 = 32.0 * (2413.0 / 4096.0);
	const float c3 = 32.0 * (2392.0 / 4096.0);
	const float p = pow(abs(saturate(nits / 10000.0)), m1);
	return pow(abs((c1 + c2 * p) / (1.0 + c3 * p)), m2);
}

/// Scope signal level of a display-linear value: sRGB code value in SDR, PQ normalised to the peak in HDR.
float EncodeSignal(float linearValue)
{
	[branch] if (EnableHDR)
	{
		const float peak = max(PeakNits, 1.0);
		return saturate(PqEncode(max(linearValue, 0.0) * PaperWhiteNits) / PqEncode(peak));
	}
	return SrgbEncode(linearValue);
}

uint SignalRow(float linearValue)
{
	const float level = EncodeSignal(linearValue);
	return (uint)clamp((1.0 - level) * (SCOPE_HEIGHT - 1) + 0.5, 0.0, SCOPE_HEIGHT - 1.0);
}

[numthreads(8, 8, 1)] void CSScopeAccumulate(uint3 dispatchID : SV_DispatchThreadID) {
	if (any(dispatchID.xy >= SampleGrid))
		return;

	const uint2 pixel = min(uint2((float2(dispatchID.xy) + 0.5) * float2(SourceSize) / float2(SampleGrid)), SourceSize - 1);
	const float3 color = TexSource[pixel].rgb;
	if (any(isnan(color)) || any(isinf(color)))
		return;

	const uint column = min(dispatchID.x * SCOPE_WIDTH / SampleGrid.x, SCOPE_WIDTH - 1u);
	uint ignored;
	InterlockedAdd(WaveformAccum[uint2(column, SignalRow(dot(color, OutputLumaWeights())))], 1u, ignored);
	InterlockedAdd(WaveformAccum[uint2(column, SCOPE_HEIGHT + SignalRow(color.r))], 1u, ignored);
	InterlockedAdd(WaveformAccum[uint2(column, SCOPE_HEIGHT * 2 + SignalRow(color.g))], 1u, ignored);
	InterlockedAdd(WaveformAccum[uint2(column, SCOPE_HEIGHT * 3 + SignalRow(color.b))], 1u, ignored);

	// Chroma relative to paper white, so HDR highlights land where their SDR counterparts would.
	const float3 oklab = RgbToOklab(EnableHDR ? Color::BT2020ToBT709(color) : color);
	const float2 ab = oklab.yz / max(oklab.x, 1.0) / VECTORSCOPE_RANGE;
	const float halfSize = VECTORSCOPE_SIZE * 0.5;
	const int2 bin = int2(floor(halfSize + ab.x * halfSize), floor(halfSize - ab.y * halfSize));
	if (all(bin >= 0) && all(bin < VECTORSCOPE_SIZE))
		InterlockedAdd(VectorAccum[uint2(bin)], 1u, ignored);
}

/// Log-scaled density so a single stray sample stays visible next to a saturated trace.
float Density(uint count, float normalization)
{
	return saturate(log2(1.0 + count) / log2(1.0 + max(normalization, 1.0)));
}

/// 1 on a one-pixel-wide horizontal graticule line at the given signal level.
float GraticuleLine(uint row, float level)
{
	const float lineRow = (1.0 - saturate(level)) * (SCOPE_HEIGHT - 1);
	return 1.0 - saturate(abs((float)row - lineRow) - 0.5);
}

/// Waveform background with graticules: 0/25/50/75/100% code value, middle grey and (HDR) paper white / 1000 nits.
float3 WaveformBackground(uint row)
{
	float3 background = float3(0.035, 0.035, 0.04);
	float graticule = 0.0;
	[unroll] for (uint i = 0; i <= 4; ++i)
		graticule = max(graticule, GraticuleLine(row, i * 0.25));
	background = lerp(background, float3(0.16, 0.16, 0.18), graticule);
	background = lerp(background, float3(0.15, 0.4, 0.18), GraticuleLine(row, EncodeSignal(0.18)));
	[branch] if (EnableHDR)
	{
		background = lerp(background, float3(0.55, 0.42, 0.12), GraticuleLine(row, EncodeSignal(1.0)));
		if (PeakNits > 1000.0)
			background = lerp(background, float3(0.35, 0.2, 0.2), GraticuleLine(row, EncodeSignal(1000.0 / max(PaperWhiteNits, 1.0))));
	}
	return background;
}

float3 HueColor(float2 ab)
{
	// Oklab at a fixed lightness, gamut-clipped, as the vectorscope tint for that a/b bin.
	return SrgbEncode(saturate(OklabToRgb(float3(0.75, ab))));
}

/// Distance in pixels from p to the ray starting at the origin with direction dir, or a large value behind it.
float RayDistance(float2 p, float2 dir)
{
	const float along = dot(p, dir);
	return along < 0.0 ? 1e6 : length(p - dir * along);
}

[numthreads(8, 8, 1)] void CSScopeResolve(uint3 dispatchID : SV_DispatchThreadID) {
	const uint2 id = dispatchID.xy;
	const float gain = max(Brightness, 0.05);

	// Waveform + RGB parade (SCOPE_WIDTH x SCOPE_HEIGHT each; parade panels side by side).
	if (id.x < SCOPE_WIDTH && id.y < SCOPE_HEIGHT) {
		const float samplesPerColumn = (float)SampleGrid.x * SampleGrid.y / SCOPE_WIDTH;
		const float normalization = samplesPerColumn * 0.08 / gain;
		const float3 background = WaveformBackground(id.y);

		const float luma = Density(WaveformAccum[id], normalization);
		WaveformOut[id] = float4(lerp(background, float3(0.75, 1.0, 0.8), luma), 1.0);

		static const float3 paradeTint[3] = { float3(1.0, 0.25, 0.2), float3(0.3, 1.0, 0.35), float3(0.3, 0.5, 1.0) };
		[unroll] for (uint channel = 0; channel < 3; ++channel)
		{
			const float d = Density(WaveformAccum[uint2(id.x, id.y + SCOPE_HEIGHT * (channel + 1))], normalization);
			float3 c = lerp(background, paradeTint[channel], d);
			// Panel separator.
			if (channel > 0 && id.x == 0)
				c = float3(0.3, 0.3, 0.32);
			ParadeOut[uint2(id.x + SCOPE_WIDTH * channel, id.y)] = float4(c, 1.0);
		}
	}

	// Vectorscope with chroma rings, crosshair and the skin-tone line.
	if (id.x < VECTORSCOPE_SIZE && id.y < VECTORSCOPE_SIZE) {
		const float halfSize = VECTORSCOPE_SIZE * 0.5;
		const float2 p = float2((float)id.x + 0.5 - halfSize, halfSize - ((float)id.y + 0.5));
		const float radius = length(p);
		const float2 ab = p / halfSize * VECTORSCOPE_RANGE;

		const float inside = radius <= halfSize ? 1.0 : 0.0;
		float3 c = lerp(float3(0.02, 0.02, 0.022), float3(0.04, 0.04, 0.045), inside);
		[unroll] for (uint ring = 1; ring <= 4; ++ring)
		{
			const float ringRadius = halfSize * (ring * 0.1) / VECTORSCOPE_RANGE;
			c = lerp(c, float3(0.15, 0.15, 0.17), 1.0 - saturate(abs(radius - ringRadius) - 0.5));
		}
		c = lerp(c, float3(0.15, 0.15, 0.17), (1.0 - saturate(abs(p.x) - 0.5)) * inside);
		c = lerp(c, float3(0.15, 0.15, 0.17), (1.0 - saturate(abs(p.y) - 0.5)) * inside);

		float2 skinDir;
		sincos(SkinHueCenter, skinDir.y, skinDir.x);
		float2 skinEdgeA, skinEdgeB;
		sincos(SkinHueCenter - SkinHueWidth, skinEdgeA.y, skinEdgeA.x);
		sincos(SkinHueCenter + SkinHueWidth, skinEdgeB.y, skinEdgeB.x);
		const float edgeDash = frac(radius / 6.0) < 0.5 ? 1.0 : 0.0;
		const float edge = max(1.0 - saturate(RayDistance(p, skinEdgeA) - 0.5), 1.0 - saturate(RayDistance(p, skinEdgeB) - 0.5)) * edgeDash;
		c = lerp(c, float3(0.35, 0.25, 0.18), edge * inside);
		c = lerp(c, float3(0.95, 0.62, 0.42), (1.0 - saturate(RayDistance(p, skinDir) - 0.6)) * inside);

		const float totalSamples = (float)SampleGrid.x * SampleGrid.y;
		const float d = Density(VectorAccum[id], totalSamples * 0.002 / gain);
		c = lerp(c, lerp(HueColor(ab), float3(1.0, 1.0, 1.0), 0.3), d);
		VectorscopeOut[id] = float4(c, 1.0);
	}
}

	[numthreads(8, 8, 1)] void CSFalseColor(uint3 dispatchID : SV_DispatchThreadID)
{
	if (any(dispatchID.xy >= FalseColorSize))
		return;

	const uint2 pixel = min(uint2((float2(dispatchID.xy) + 0.5) * float2(SourceSize) / float2(FalseColorSize)), SourceSize - 1);
	const float3 color = TexSource[pixel].rgb;
	// Relative luminance: 1.0 = SDR white or HDR paper white.
	const float y = max(dot(color, OutputLumaWeights()), 0.0);
	const float stopsFromGrey = log2(max(y, 1e-6) / 0.18);
	const float3 grey = (EncodeSignal(y) * 0.75).xxx;

	float3 c = grey;
	if (y < 0.002)
		c = float3(0.45, 0.1, 0.6);  // crushed blacks
	else if (y < 0.012)
		c = float3(0.1, 0.25, 0.85);  // deep shadows
	else if (abs(stopsFromGrey) < 1.0 / 3.0)
		c = float3(0.15, 0.75, 0.2);  // middle grey +-1/3 stop
	else if (!EnableHDR) {
		if (y >= 0.995)
			c = float3(0.95, 0.1, 0.1);  // SDR white clip
		else if (y >= 0.9)
			c = float3(1.0, 0.85, 0.15);  // near SDR white
	} else {
		const float nits = y * PaperWhiteNits;
		const float peak = max(PeakNits, PaperWhiteNits);
		if (nits >= peak * 0.98)
			c = float3(0.95, 0.1, 0.1);  // display peak clip
		else if (abs(log2(y)) < 1.0 / 6.0)
			c = float3(0.95, 0.6, 0.8);  // paper white +-1/6 stop
		else if (y > 1.0) {
			const float t = saturate(log2(y) / max(log2(peak / max(PaperWhiteNits, 1.0)), 1e-3));
			c = lerp(float3(1.0, 0.9, 0.2), float3(1.0, 0.45, 0.1), t);  // HDR highlights
		}
	}
	FalseColorOut[dispatchID.xy] = float4(c, 1.0);
}
