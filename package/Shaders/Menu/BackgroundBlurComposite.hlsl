// Composite pass of the menu background blur (src/Menu/BackgroundBlur.cpp): draws the blurred backdrop behind one
// window, masked to its rounded rect, as plain blur or as frosted glass. PS_Clear cuts the same shape out of the HUD buffer.

#include "Common/TransferFunctions.hlsli"

// Mirrors BackgroundBlur.cpp WindowConstants
cbuffer WindowBuffer : register(b1)
{
	float4 WindowRect;     // x = minX, y = minY, z = maxX, w = maxY (in pixels)
	float4 WindowParams;   // x = cornerRadius, y = screenWidth, z = screenHeight, w = fullscreen (1.0 = skip SDF)
	float4 FadeParams;     // x = fade (0 = hidden, 1 = fully shown), y = glass (1.0 = frosted glass), zw = blurred texture texel size in UV
	float4 GlassTint;      // rgb = tint (display gamma, BT.709 primaries), w = saturation multiplier
	float4 GlassScrim;     // x = tint opacity min, y = tint opacity max, z = luminance pivot, w = opacity added per unit of luminance
	float4 GlassSurface;   // x = grain amplitude, y = edge light, z = top edge light scale, w = light tint (1.0: opacity follows darkness)
	float4 GlassEncoding;  // x = backdrop is linear (1.0) or signed gamma 2.2 (0.0), y = backdrop value of UI white, z = BT.2020 primaries (1.0)
};

SamplerState LinearSampler : register(s0);
Texture2D InputTexture : register(t0);

static const float TWO_PI = 6.28318530718f;
static const int NUM_JITTER_SAMPLES = 4;
static const float CLIP_EPSILON = 0.001f;
// Plain blur: limits the brightest channel to BRIGHT_KNEE (above the knee p / (1 + 4 (p - 0.25)) is exactly 0.25),
// scaling the other channels with it so hue holds and sun or HDR peaks cannot wash out the window's text
static const float BRIGHT_KNEE = 0.25f;
static const float BRIGHT_COMPRESS = 4.0f;
// Glass: highlights roll off smoothly from this level (linear, 1 = UI white) toward UI white
static const float GLASS_HIGHLIGHT_KNEE = 0.75f;
// Glass: the tint, edge light and grain are mixed in gamma 2.2, the encoding ImGui colours and the UI buffer use
static const float GLASS_GAMMA = 2.2f;
// Glass: taps per axis of the grid that averages the backdrop luminance under the window
static const int LUMA_GRID = 4;
static const float3 BT709_LUMINANCE = float3(0.2126f, 0.7152f, 0.0722f);
static const float3 BT2020_LUMINANCE = float3(0.2627f, 0.6780f, 0.0593f);
// Mirrors Color::BT709_2_BT2020 in Common/Color.hlsli, which is not included because it pulls in SharedData
static const float3x3 BT709_TO_BT2020 = {
	0.6274039149f, 0.3292830288f, 0.0433130674f,
	0.0690972880f, 0.9195404053f, 0.0113623152f,
	0.0163914394f, 0.0880133063f, 0.8955952525f
};

struct VS_OUTPUT
{
	float4 Position: SV_POSITION;
	float2 TexCoord: TEXCOORD0;
};

// High quality 2D hash - returns two independent random values in [0,1]
// Uses different prime multipliers to avoid correlation between x and y
float2 Hash22(float2 p)
{
	float3 p3 = frac(float3(p.xyx) * float3(0.1031f, 0.1030f, 0.0973f));
	p3 += dot(p3, p3.yzx + 33.33f);
	return frac((p3.xx + p3.yz) * p3.zy);
}

// Soft sampling with blurred dithering - takes 4 samples with jittered offsets
// and averages them to smooth out the noise while still breaking up blocky pixels
float3 SampleWithSoftening(float2 uv, float2 pixelPos, float2 texelSize)
{
	float2 noise = Hash22(pixelPos);

	// Rotated grid offsets, a quarter texel out, turned by a per-pixel random angle
	static const float2 offsets[NUM_JITTER_SAMPLES] = {
		float2(-0.25f, -0.25f),
		float2(0.25f, -0.25f),
		float2(-0.25f, 0.25f),
		float2(0.25f, 0.25f)
	};

	float angle = noise.x * TWO_PI;
	float s, c;
	sincos(angle, s, c);
	float2x2 rotation = float2x2(c, -s, s, c);

	float3 result = 0.0f;
	[unroll] for (int i = 0; i < NUM_JITTER_SAMPLES; i++)
	{
		float2 jitter = mul(rotation, offsets[i]) * texelSize;
		result += InputTexture.SampleLevel(LinearSampler, uv + jitter, 0.0f).rgb;
	}

	return result / (float)NUM_JITTER_SAMPLES;
}

// Signed distance to a rounded rectangle: negative inside, positive outside
float RoundedRectSDF(float2 pixelPos, float2 rectMin, float2 rectMax, float radius)
{
	float2 rectCenter = (rectMin + rectMax) * 0.5f;
	float2 rectHalfSize = (rectMax - rectMin) * 0.5f;

	// Clamp radius to not exceed half the smallest dimension
	radius = min(radius, min(rectHalfSize.x, rectHalfSize.y));

	float2 p = abs(pixelPos - rectCenter) - rectHalfSize + radius;
	return length(max(p, 0.0f)) + min(max(p.x, p.y), 0.0f) - radius;
}

// Unit outward normal of the nearest edge of the rounded rectangle; it turns smoothly around the corner arcs
float2 RoundedRectNormal(float2 pixelPos, float2 rectMin, float2 rectMax, float radius)
{
	float2 rectCenter = (rectMin + rectMax) * 0.5f;
	float2 rectHalfSize = (rectMax - rectMin) * 0.5f;
	radius = min(radius, min(rectHalfSize.x, rectHalfSize.y));

	float2 offset = pixelPos - rectCenter;
	float2 p = abs(offset) - rectHalfSize + radius;
	float2 normal = (p.x > 0.0f && p.y > 0.0f) ? normalize(p) : (p.x > p.y ? float2(1.0f, 0.0f) : float2(0.0f, 1.0f));
	return normal * (step(0.0f, offset) * 2.0f - 1.0f);
}

// Backdrop texel to linear light where 1 = UI white (the brightness the UI shows white at)
float3 DecodeBackdrop(float3 encoded)
{
	float3 sceneLinear = GlassEncoding.x > 0.5f ? encoded : TransferFunctions::SignedGamma22ToLinear(encoded);
	return sceneLinear / GlassEncoding.y;
}

// Inverse of DecodeBackdrop
float3 EncodeBackdrop(float3 uiLinear)
{
	float3 sceneLinear = uiLinear * GlassEncoding.y;
	return GlassEncoding.x > 0.5f ? sceneLinear : TransferFunctions::LinearToSignedGamma22(sceneLinear);
}

// Rolls the brightest channel off from GLASS_HIGHLIGHT_KNEE toward UI white, keeping hue, so HDR peaks
// (sun, fire) cannot glare through the glass; SDR values only lose a little at the very top
float3 RollOffHighlights(float3 color)
{
	float peak = max(color.r, max(color.g, color.b));
	float excess = max(peak - GLASS_HIGHLIGHT_KNEE, 0.0f);
	float mapped = GLASS_HIGHLIGHT_KNEE + excess / (1.0f + excess / (1.0f - GLASS_HIGHLIGHT_KNEE));
	return peak > GLASS_HIGHLIGHT_KNEE ? color * (mapped / peak) : color;
}

// Mean luminance (linear, 1 = UI white) of the blurred backdrop under the window, from a fixed grid over its
// on-screen rect: one value for the whole window, so the tint opacity is even across it
float WindowBackdropLuminance(float3 weights)
{
	float2 screenSize = WindowParams.yz;
	float2 uvMin = saturate(WindowRect.xy / screenSize);
	float2 uvMax = saturate(WindowRect.zw / screenSize);

	float sum = 0.0f;
	[unroll] for (int y = 0; y < LUMA_GRID; y++)
	{
		[unroll] for (int x = 0; x < LUMA_GRID; x++)
		{
			float2 uv = lerp(uvMin, uvMax, (float2(x, y) + 0.5f) / (float)LUMA_GRID);
			float3 backdrop = RollOffHighlights(DecodeBackdrop(InputTexture.SampleLevel(LinearSampler, uv, 0.0f).rgb));
			sum += dot(max(backdrop, 0.0f), weights);
		}
	}
	return saturate(sum / (float)(LUMA_GRID * LUMA_GRID));
}

// Frosted glass from the blurred backdrop: saturation and luminance in linear light, then the tint (whose
// opacity follows the backdrop luminance so text keeps its contrast), the edge light and grain in gamma 2.2
float3 ApplyGlass(float3 encoded, float2 pixelPos, float sdf)
{
	const bool bt2020 = GlassEncoding.z > 0.5f;
	const float3 weights = bt2020 ? BT2020_LUMINANCE : BT709_LUMINANCE;

	float3 color = RollOffHighlights(DecodeBackdrop(encoded));

	// A dark tint thickens over bright backdrops, a light tint over dark ones
	float luminance = WindowBackdropLuminance(weights);
	float exposure = GlassSurface.w > 0.5f ? 1.0f - luminance : luminance;
	float opacity = clamp(GlassScrim.x + (exposure - GlassScrim.z) * GlassScrim.w, GlassScrim.x, GlassScrim.y);

	color = max(lerp(dot(color, weights).xxx, color, GlassTint.w), 0.0f);

	float3 tint = GlassTint.rgb;
	if (bt2020)
		tint = TransferFunctions::LinearToGamma22(max(mul(BT709_TO_BT2020, TransferFunctions::Gamma22ToLinear(tint)), 0.0f));
	float3 glass = lerp(TransferFunctions::LinearToGamma22(color), tint, opacity);

	// Edge light: the outermost pixel ring inside the rounded rect, brighter where the edge faces up
	float rim = saturate(1.5f + sdf);
	float facingUp = saturate(-RoundedRectNormal(pixelPos, WindowRect.xy, WindowRect.zw, WindowParams.x).y);
	glass = lerp(glass, float3(1.0f, 1.0f, 1.0f), rim * GlassSurface.y * lerp(1.0f, GlassSurface.z, facingUp));

	// Screen-fixed grain hides the banding a dark gradient shows after upsampling
	glass += (Hash22(pixelPos).y - 0.5f) * GlassSurface.x;

	return EncodeBackdrop(TransferFunctions::Gamma22ToLinear(max(glass, 0.0f)));
}

float4 PS_Main(VS_OUTPUT input) :
	SV_TARGET
{
	float2 pixelPos = input.TexCoord * WindowParams.yz;

	// Fullscreen (CS Editor) has no edge, so every pixel counts as deep inside
	float sdf = -1.0e6f;
	float alpha = 1.0f;
	if (WindowParams.w < 0.5f) {
		sdf = RoundedRectSDF(pixelPos, WindowRect.xy, WindowRect.zw, WindowParams.x);

		// 1 pixel anti-aliased edge
		alpha = saturate(-sdf);
		if (alpha <= 0.0f) {
			discard;
		}
	}

	// Jittered taps hide the blocky upsample of the quarter-resolution blur
	float3 color = SampleWithSoftening(input.TexCoord, pixelPos, FadeParams.zw);

	// Uniform per draw, so a real branch: plain-blur windows skip the glass taps
	[branch] if (FadeParams.y > 0.5f)
	{
		color = ApplyGlass(color, pixelPos, sdf);
	}
	else
	{
		float peak = max(color.r, max(color.g, color.b));
		float brightExcess = max(peak - BRIGHT_KNEE, 0.0f);
		color *= rcp(1.0f + brightExcess * BRIGHT_COMPRESS);
	}

	// The blend state mixes over the scene by this alpha: the rounded mask times the menu fade
	return float4(color, alpha * FadeParams.x);
}

// Clear shader entry point - outputs transparent black inside rounded rect
// Used to clear UI buffer (HUD) in the exact same shape as the blur
float4 PS_Clear(VS_OUTPUT input) :
	SV_TARGET
{
	float2 pixelPos = input.TexCoord * float2(WindowParams.y, WindowParams.z);
	float sdf = RoundedRectSDF(pixelPos, WindowRect.xy, WindowRect.zw, WindowParams.x);

	// Discard pixels outside rounded rect to preserve HUD in corners
	clip(-sdf - CLIP_EPSILON);

	return float4(0.0f, 0.0f, 0.0f, 0.0f);
}
