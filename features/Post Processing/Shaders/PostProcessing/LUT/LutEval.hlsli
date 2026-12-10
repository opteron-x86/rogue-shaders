#ifndef POST_PROCESSING_LUT_EVAL_HLSLI
#define POST_PROCESSING_LUT_EVAL_HLSLI

// Shared external LUT evaluation for both ColorGrading's 64^3 CSLUTGen bake and
// standalone lut.ps.hlsl fallback. Supports 1D (hardware linear) and 3D / 3D-in-2D
// (4-vertex tetrahedral interpolation), per-slot DOMAIN_MIN/DOMAIN_MAX, dual-LUT
// SceneBlend crossfading, Intensity, Pre-DRT (ACEScct HDR-safe), and Post-DRT
// (luminance-preserving HDR chroma extension above upper domain).

namespace ExternalLUT
{
	static const int kTypeNone = -1;
	static const int kType1DLuma = 0;
	static const int kType1DPerChannel = 1;
	static const int kType3DIn2D = 2;
	static const int kType3D = 3;

	static const int kPlacementPostDRT = 0;
	static const int kPlacementPreDRT = 1;

	struct Params
	{
		float3 DomainMinA;
		int LutTypeA;
		float3 DomainMaxA;
		int LutTypeB;
		float3 DomainMinB;
		float BlendWeight;
		float3 DomainMaxB;
		float Intensity;
		int Placement;
		uint EnableHDR;
		uint Active;
		uint Pad;
	};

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

	float3 Sample3DTetrahedral(Texture3D<float4> tex3D, float3 uvw)
	{
		uint3 dims = uint3(0, 0, 0);
		tex3D.GetDimensions(dims.x, dims.y, dims.z);
		if (dims.x == 0 || dims.y == 0 || dims.z == 0)
			return uvw;

		int3 maxIdx = int3(dims) - int3(1, 1, 1);
		float3 scaled = saturate(uvw) * float3(maxIdx);
		int3 baseCoord = clamp(int3(floor(scaled)), int3(0, 0, 0), maxIdx);
		int3 nextCoord = min(baseCoord + int3(1, 1, 1), maxIdx);
		float3 f = saturate(scaled - float3(baseCoord));

		int3 v1 = baseCoord;
		int3 v2 = nextCoord;
		float4 w = float4(1.0, 0.0, 0.0, 0.0);
		SelectTetrahedron(baseCoord, nextCoord, f, v1, v2, w);

		float3 c0 = tex3D.Load(int4(baseCoord, 0)).rgb;
		float3 c1 = tex3D.Load(int4(v1, 0)).rgb;
		float3 c2 = tex3D.Load(int4(v2, 0)).rgb;
		float3 c3 = tex3D.Load(int4(nextCoord, 0)).rgb;
		return c0 * w.x + c1 * w.y + c2 * w.z + c3 * w.w;
	}

	float3 Sample3DIn2DTetrahedral(Texture2D<float4> tex2D, float3 uvw)
	{
		uint2 texDims = uint2(0, 0);
		tex2D.GetDimensions(texDims.x, texDims.y);
		uint sliceCount = texDims.y > 0 ? (texDims.x / texDims.y) : 0;
		if (texDims.y == 0 || sliceCount == 0)
			return uvw;

		int sliceSize = int(texDims.y);
		int3 maxIdx = int3(sliceSize - 1, sliceSize - 1, int(sliceCount) - 1);
		float3 scaled = saturate(uvw) * float3(maxIdx);
		int3 baseCoord = clamp(int3(floor(scaled)), int3(0, 0, 0), maxIdx);
		int3 nextCoord = min(baseCoord + int3(1, 1, 1), maxIdx);
		float3 f = saturate(scaled - float3(baseCoord));

		int3 v1 = baseCoord;
		int3 v2 = nextCoord;
		float4 w = float4(1.0, 0.0, 0.0, 0.0);
		SelectTetrahedron(baseCoord, nextCoord, f, v1, v2, w);

		float3 c0 = tex2D.Load(int3(baseCoord.x + sliceSize * baseCoord.z, baseCoord.y, 0)).rgb;
		float3 c1 = tex2D.Load(int3(v1.x + sliceSize * v1.z, v1.y, 0)).rgb;
		float3 c2 = tex2D.Load(int3(v2.x + sliceSize * v2.z, v2.y, 0)).rgb;
		float3 c3 = tex2D.Load(int3(nextCoord.x + sliceSize * nextCoord.z, nextCoord.y, 0)).rgb;
		return c0 * w.x + c1 * w.y + c2 * w.z + c3 * w.w;
	}

	float3 SampleLutCore(
		Texture2D<float4> tex2D, Texture3D<float4> tex3D, SamplerState samp,
		int lutType, float3 domainMin, float3 domainMax, float3 color, float3 lumaWeights)
	{
		float3 denom = max(domainMax - domainMin, float3(1e-6, 1e-6, 1e-6));

		[branch] if (lutType == kType1DLuma)
		{
			uint2 dims = uint2(0, 0);
			tex2D.GetDimensions(dims.x, dims.y);
			if (dims.x == 0)
				return color;

			float luma = dot(max(color, float3(0.0, 0.0, 0.0)), lumaWeights);
			float t = saturate((luma - domainMin.x) / denom.x);
			float u = (t * float(dims.x - 1) + 0.5) / float(dims.x);
			float targetLuma = tex2D.SampleLevel(samp, float2(u, 0.5), 0).x;
			return luma > 1e-6 ? color * (targetLuma / luma) : float3(targetLuma, targetLuma, targetLuma);
		}
		else if (lutType == kType1DPerChannel)
		{
			uint2 dims = uint2(0, 0);
			tex2D.GetDimensions(dims.x, dims.y);
			if (dims.x == 0)
				return color;

			float3 t = saturate((color - domainMin) / denom);
			float3 u = (t * float(dims.x - 1) + 0.5) / float(dims.x);
			float r = tex2D.SampleLevel(samp, float2(u.r, 0.5), 0).r;
			float g = tex2D.SampleLevel(samp, float2(u.g, 0.5), 0).g;
			float b = tex2D.SampleLevel(samp, float2(u.b, 0.5), 0).b;
			return float3(r, g, b);
		}
		else if (lutType == kType3DIn2D)
		{
			float3 uvw = saturate((color - domainMin) / denom);
			return Sample3DIn2DTetrahedral(tex2D, uvw);
		}
		else if (lutType == kType3D)
		{
			float3 uvw = saturate((color - domainMin) / denom);
			return Sample3DTetrahedral(tex3D, uvw);
		}
		return color;
	}

	float3 EvalSlotPreDRT(
		Texture2D<float4> tex2D, Texture3D<float4> tex3D, SamplerState samp,
		int lutType, float3 domainMin, float3 domainMax, float3 logColor, float3 lumaWeights)
	{
		float3 graded = SampleLutCore(tex2D, tex3D, samp, lutType, domainMin, domainMax, logColor, lumaWeights);
		// Preserve monotonic HDR highlight headroom above the LUT's declared log domain ceiling.
		float3 excess = max(logColor - domainMax, float3(0.0, 0.0, 0.0));
		return graded + excess;
	}

	float3 EvalSlotPostDRT(
		Texture2D<float4> tex2D, Texture3D<float4> tex3D, SamplerState samp,
		int lutType, float3 domainMin, float3 domainMax, float3 color, bool enableHDR, float3 lumaWeights)
	{
		if (!enableHDR)
			return SampleLutCore(tex2D, tex3D, samp, lutType, domainMin, domainMax, color, lumaWeights);

		// Above paper white (or the LUT's upper domain), project onto the LUT boundary to evaluate
		// graded chromaticity, then extend back with luminance preservation and C0 continuity.
		float3 safeDomainMax = max(domainMax, float3(1e-4, 1e-4, 1e-4));
		float3 positiveColor = max(color, float3(0.0, 0.0, 0.0));
		float3 ratio = positiveColor / safeDomainMax;
		float scale = max(ratio.r, max(ratio.g, ratio.b));
		if (scale <= 1.0)
			return SampleLutCore(tex2D, tex3D, samp, lutType, domainMin, domainMax, color, lumaWeights);

		float3 sdrInput = color / scale;
		float3 sdrGraded = SampleLutCore(tex2D, tex3D, samp, lutType, domainMin, domainMax, sdrInput, lumaWeights);
		float3 extended = max(sdrGraded, float3(0.0, 0.0, 0.0)) * scale;

		float extLuma = dot(extended, lumaWeights);
		float origLuma = dot(positiveColor, lumaWeights);
		float hdrBlend = saturate((scale - 1.0) / max(scale, 1.0));
		float targetLuma = lerp(extLuma, origLuma, hdrBlend);
		if (extLuma > 1e-5)
			extended *= targetLuma / extLuma;
		return extended;
	}

	float3 ApplyPreDRT(
		Texture2D<float4> tex2DA, Texture3D<float4> tex3DA,
		Texture2D<float4> tex2DB, Texture3D<float4> tex3DB,
		SamplerState samp, Params params, bool inputIsLinear, float3 color, float3 lumaWeights)
	{
		if (params.Active == 0 || params.LutTypeA < 0 || params.Intensity <= 1e-5)
			return color;

		float3 logColor = inputIsLinear ? LinearToACEScct(color) : color;
		float3 gradedLog = EvalSlotPreDRT(tex2DA, tex3DA, samp, params.LutTypeA, params.DomainMinA, params.DomainMaxA, logColor, lumaWeights);
		[branch] if (params.LutTypeB >= 0 && params.BlendWeight > 1e-5)
		{
			float3 gradedLogB = EvalSlotPreDRT(tex2DB, tex3DB, samp, params.LutTypeB, params.DomainMinB, params.DomainMaxB, logColor, lumaWeights);
			gradedLog = lerp(gradedLog, gradedLogB, saturate(params.BlendWeight));
		}

		float3 blendedLog = lerp(logColor, gradedLog, saturate(params.Intensity));
		return inputIsLinear ? ACEScctToLinear(blendedLog) : blendedLog;
	}

	float3 ApplyPostDRT(
		Texture2D<float4> tex2DA, Texture3D<float4> tex3DA,
		Texture2D<float4> tex2DB, Texture3D<float4> tex3DB,
		SamplerState samp, Params params, bool enableHDR, float3 color, float3 lumaWeights)
	{
		if (params.Active == 0 || params.LutTypeA < 0 || params.Intensity <= 1e-5)
			return color;

		float3 graded = EvalSlotPostDRT(tex2DA, tex3DA, samp, params.LutTypeA, params.DomainMinA, params.DomainMaxA, color, enableHDR, lumaWeights);
		[branch] if (params.LutTypeB >= 0 && params.BlendWeight > 1e-5)
		{
			float3 gradedB = EvalSlotPostDRT(tex2DB, tex3DB, samp, params.LutTypeB, params.DomainMinB, params.DomainMaxB, color, enableHDR, lumaWeights);
			graded = lerp(graded, gradedB, saturate(params.BlendWeight));
		}

		return lerp(color, graded, saturate(params.Intensity));
	}
}

#endif
