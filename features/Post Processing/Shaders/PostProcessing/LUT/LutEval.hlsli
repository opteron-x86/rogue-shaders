#ifndef POST_PROCESSING_LUT_EVAL_HLSLI
#define POST_PROCESSING_LUT_EVAL_HLSLI

// Shared external LUT evaluation for both ColorGrading's 64^3 CSLUTGen bake and
// standalone lut.ps.hlsl fallback. Supports 1D (hardware linear) and 3D / 3D-in-2D
// (4-vertex tetrahedral interpolation), per-slot DOMAIN_MIN/DOMAIN_MAX, weighted
// SceneBlend crossfading, Intensity, Pre-DRT (ACEScct HDR-safe), and Post-DRT
// (luminance-preserving HDR chroma extension above upper domain).

// The two common slots keep their original register layout. Extra sources
// skip t17 (shared depth) and are bound only during overlapping transitions.
#ifdef STANDALONE_LUT
#	define EXTERNAL_LUT_CB b1
Texture2D<float4> TexExtLut2DA : register(t1);
Texture3D<float4> TexExtLut3DA : register(t2);
Texture2D<float4> TexExtLut2DB : register(t3);
Texture3D<float4> TexExtLut3DB : register(t4);
#else
#	define EXTERNAL_LUT_CB b2
Texture2D<float4> TexExtLut2DA : register(t2);
Texture3D<float4> TexExtLut3DA : register(t3);
Texture2D<float4> TexExtLut2DB : register(t4);
Texture3D<float4> TexExtLut3DB : register(t5);
#endif

Texture2D<float4> TexOverlap2D[6] : register(t24);
Texture3D<float4> TexOverlap3D[6] : register(t30);

struct ExternalLUTSlot
{
	float3 DomainMin;
	int LutType;
	float3 DomainMax;
	float Weight;
};

// Matches LUT::ExternalLUTCB. The shader sees only valid textures.
cbuffer ExternalLUTCB : register(EXTERNAL_LUT_CB)
{
	ExternalLUTSlot ExtLutSlots[8];
	float ExtLutIntensity;
	int ExtLutPlacement;
	uint ExtLutEnableHDR;
	uint ExtLutCount;
};

#undef EXTERNAL_LUT_CB

namespace ExternalLUT
{
	static const int kTypeNone = -1;
	static const int kType1DLuma = 0;
	static const int kType1DPerChannel = 1;
	static const int kType3DIn2D = 2;
	static const int kType3D = 3;

	static const int kPlacementPostDRT = 0;
	static const int kPlacementPreDRT = 1;

	// Academy S-2016-001 ACEScct transfer (log-encoded scene-linear; safe for negatives and HDR).
	float3 LinearToACEScct(float3 linearColor)
	{
		const float a = 10.5402377416545;
		const float b = 0.0729055341958355;
		const float cutoff = 0.0078125;
		return float3(
			linearColor.x > cutoff ? (log2(max(linearColor.x, cutoff)) + 9.72) / 17.52 : linearColor.x * a + b,
			linearColor.y > cutoff ? (log2(max(linearColor.y, cutoff)) + 9.72) / 17.52 : linearColor.y * a + b,
			linearColor.z > cutoff ? (log2(max(linearColor.z, cutoff)) + 9.72) / 17.52 : linearColor.z * a + b);
	}

	float3 ACEScctToLinear(float3 logColor)
	{
		const float a = 10.5402377416545;
		const float b = 0.0729055341958355;
		const float cutoff2 = 0.155251141552511;
		return float3(
			logColor.x >= cutoff2 ? exp2(logColor.x * 17.52 - 9.72) : (logColor.x - b) / a,
			logColor.y >= cutoff2 ? exp2(logColor.y * 17.52 - 9.72) : (logColor.y - b) / a,
			logColor.z >= cutoff2 ? exp2(logColor.z * 17.52 - 9.72) : (logColor.z - b) / a);
	}

	// Selects the 2 interior vertices and 4 barycentric weights of the tetrahedron containing f in [0,1]^3.
	void SelectTetrahedron(
		int3 baseCoord, int3 nextCoord, float3 f,
		out int3 v1, out int3 v2, out float4 weights)
	{
		if (f.x >= f.y) {
			if (f.y >= f.z) {
				v1 = int3(nextCoord.x, baseCoord.y, baseCoord.z);
				v2 = int3(nextCoord.x, nextCoord.y, baseCoord.z);
				weights = float4(1.0 - f.x, f.x - f.y, f.y - f.z, f.z);
			} else if (f.x >= f.z) {
				v1 = int3(nextCoord.x, baseCoord.y, baseCoord.z);
				v2 = int3(nextCoord.x, baseCoord.y, nextCoord.z);
				weights = float4(1.0 - f.x, f.x - f.z, f.z - f.y, f.y);
			} else {
				v1 = int3(baseCoord.x, baseCoord.y, nextCoord.z);
				v2 = int3(nextCoord.x, baseCoord.y, nextCoord.z);
				weights = float4(1.0 - f.z, f.z - f.x, f.x - f.y, f.y);
			}
		} else {
			if (f.z > f.y) {
				v1 = int3(baseCoord.x, baseCoord.y, nextCoord.z);
				v2 = int3(baseCoord.x, nextCoord.y, nextCoord.z);
				weights = float4(1.0 - f.z, f.z - f.y, f.y - f.x, f.x);
			} else if (f.z > f.x) {
				v1 = int3(baseCoord.x, nextCoord.y, baseCoord.z);
				v2 = int3(baseCoord.x, nextCoord.y, nextCoord.z);
				weights = float4(1.0 - f.y, f.y - f.z, f.z - f.x, f.x);
			} else {
				v1 = int3(baseCoord.x, nextCoord.y, baseCoord.z);
				v2 = int3(nextCoord.x, nextCoord.y, baseCoord.z);
				weights = float4(1.0 - f.y, f.y - f.x, f.x - f.z, f.z);
			}
		}
	}

	float3 SampleTetrahedral(Texture2D<float4> tex2D, Texture3D<float4> tex3D, bool volume, float3 uvw)
	{
		// Keep texture queries and reads inside the matching branch. Each
		// slot binds exactly one texture, either a volume or a strip of tiles.
		uint3 dims = 0;
		[branch] if (volume)
		{
			tex3D.GetDimensions(dims.x, dims.y, dims.z);
		}
		else
		{
			uint width, height;
			tex2D.GetDimensions(width, height);
			dims = uint3(height, height, width / max(1u, height));
		}
		if (any(dims == 0))
			return uvw;

		int3 maxIdx = int3(dims) - 1;
		float3 scaled = saturate(uvw) * float3(maxIdx);
		int3 baseCoord = clamp(int3(floor(scaled)), int3(0, 0, 0), maxIdx);
		int3 nextCoord = min(baseCoord + 1, maxIdx);
		float3 f = saturate(scaled - float3(baseCoord));

		int3 v1 = baseCoord;
		int3 v2 = nextCoord;
		float4 w = float4(1.0, 0.0, 0.0, 0.0);
		SelectTetrahedron(baseCoord, nextCoord, f, v1, v2, w);

		float3 c0, c1, c2, c3;
		[branch] if (volume)
		{
			c0 = tex3D.Load(int4(baseCoord, 0)).rgb;
			c1 = tex3D.Load(int4(v1, 0)).rgb;
			c2 = tex3D.Load(int4(v2, 0)).rgb;
			c3 = tex3D.Load(int4(nextCoord, 0)).rgb;
		}
		else
		{
			int sliceSize = int(dims.x);
			c0 = tex2D.Load(int3(baseCoord.x + sliceSize * baseCoord.z, baseCoord.y, 0)).rgb;
			c1 = tex2D.Load(int3(v1.x + sliceSize * v1.z, v1.y, 0)).rgb;
			c2 = tex2D.Load(int3(v2.x + sliceSize * v2.z, v2.y, 0)).rgb;
			c3 = tex2D.Load(int3(nextCoord.x + sliceSize * nextCoord.z, nextCoord.y, 0)).rgb;
		}
		return c0 * w.x + c1 * w.y + c2 * w.z + c3 * w.w;
	}

	float3 SampleLutCore(
		Texture2D<float4> tex2D, Texture3D<float4> tex3D, SamplerState samp,
		int lutType, float3 domainMin, float3 domainMax, float3 color, float3 lumaWeights)
	{
		float3 denom = max(domainMax - domainMin, 1e-6);
		float3 result = color;
		[branch] if (lutType == kType3D || lutType == kType3DIn2D)
		{
			result = SampleTetrahedral(tex2D, tex3D, lutType == kType3D, (color - domainMin) / denom);
		}
		else
		{
			uint width, height;
			tex2D.GetDimensions(width, height);
			float size = float(max(1u, width));
			[branch] if (lutType == kType1DLuma)
			{
				float luma = dot(max(color, 0.0), lumaWeights);
				float t = saturate((luma - domainMin.x) / denom.x);
				float u = (t * (size - 1.0) + 0.5) / size;
				float targetLuma = tex2D.SampleLevel(samp, float2(u, 0.5), 0).x;
				result = luma > 1e-6 ? color * (targetLuma / luma) : float3(targetLuma, targetLuma, targetLuma);
			}
			else if (lutType == kType1DPerChannel)
			{
				float3 t = saturate((color - domainMin) / denom);
				float3 u = (t * (size - 1.0) + 0.5) / size;
				result.r = tex2D.SampleLevel(samp, float2(u.r, 0.5), 0).r;
				result.g = tex2D.SampleLevel(samp, float2(u.g, 0.5), 0).g;
				result.b = tex2D.SampleLevel(samp, float2(u.b, 0.5), 0).b;
			}
		}
		return result;
	}

	float3 EvalSlot(
		Texture2D<float4> tex2D, Texture3D<float4> tex3D, SamplerState samp,
		ExternalLUTSlot slot, float3 color, float3 lumaWeights, bool preDRT)
	{
		// For display LUTs, project HDR values onto the domain boundary before
		// sampling. This keeps a single tetrahedral lookup per valid slot.
		float scale = 1.0;
		if (!preDRT && ExtLutEnableHDR != 0) {
			float3 ratio = max(color, 0.0) / max(slot.DomainMax, 1e-4);
			scale = max(1.0, max(ratio.r, max(ratio.g, ratio.b)));
		}
		float3 graded = SampleLutCore(tex2D, tex3D, samp, slot.LutType, slot.DomainMin, slot.DomainMax, color / scale, lumaWeights);
		if (preDRT)
			return graded + max(color - slot.DomainMax, 0.0);
		if (scale <= 1.0)
			return graded;

		// Extend the graded chromaticity continuously above paper white.
		float3 extended = max(graded, 0.0) * scale;
		float extLuma = dot(extended, lumaWeights);
		float origLuma = dot(max(color, 0.0), lumaWeights);
		float targetLuma = lerp(extLuma, origLuma, (scale - 1.0) / scale);
		if (extLuma > 1e-5)
			extended *= targetLuma / extLuma;
		return extended;
	}

	float3 Blend(SamplerState samp, float3 color, float3 lumaWeights, bool preDRT)
	{
		float3 result = EvalSlot(TexExtLut2DA, TexExtLut3DA, samp, ExtLutSlots[0], color, lumaWeights, preDRT);
		[branch] if (ExtLutCount > 1)
		{
			float3 b = EvalSlot(TexExtLut2DB, TexExtLut3DB, samp, ExtLutSlots[1], color, lumaWeights, preDRT);
			[branch] if (ExtLutCount == 2)
			{
				result = lerp(result, b, ExtLutSlots[1].Weight);
			}
			else
			{
				// SM5 requires static texture indices. Uniform branches skip every
				// unused texture, and blending happens in the LUT's native space.
				result = result * ExtLutSlots[0].Weight + b * ExtLutSlots[1].Weight;
				[unroll] for (uint i = 0; i < 6; ++i)
				{
					[branch] if (ExtLutCount > i + 2)
					{
						ExternalLUTSlot slot = ExtLutSlots[i + 2];
						result += slot.Weight * EvalSlot(TexOverlap2D[i], TexOverlap3D[i], samp, slot, color, lumaWeights, preDRT);
					}
				}
			}
		}
		return result;
	}

	float3 ApplyPreDRT(SamplerState samp, bool inputIsLinear, float3 color, float3 lumaWeights)
	{
		float3 logColor = inputIsLinear ? LinearToACEScct(color) : color;
		float3 graded = Blend(samp, logColor, lumaWeights, true);
		float3 blended = lerp(logColor, graded, ExtLutIntensity);
		return inputIsLinear ? ACEScctToLinear(blended) : blended;
	}

	float3 ApplyPostDRT(SamplerState samp, float3 color, float3 lumaWeights)
	{
		return lerp(color, Blend(samp, color, lumaWeights, false), ExtLutIntensity);
	}
}

#endif
