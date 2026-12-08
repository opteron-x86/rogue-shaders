// Universal Denoiser (SVGF++) Temporal Reprojection, Moment Accumulation & Variance Estimation — DX12 SM 6.6.
//
// Compiled at runtime via DX12ShaderCache (dxcompiler.dll, cs_6_6, -O3) when DX12Bridge is active.
// 100% self-contained (zero FXC-only cbuffer-in-namespace includes) with bit-exact mathematical parity
// against DX11 DenoiserTemporal_SM50.cs.hlsl plus SM 6.6 wave-intrinsic optimizations:
//   - WaveActiveAllTrue / WaveActiveSum wave-uniform out-of-bounds and sky-tile early exits
//   - Wave-uniform reprojection culling via WaveActiveSum
//   - Plain R32_FLOAT shared depth decoding and IEEE-754 exponent-mask finite sanitization
//
// Copyright (c) Community Shaders / Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

static const uint kDenoiserFlagDiffuseYSh = 1u << 0u;
static const uint kDenoiserFlagDiffuseCoCg = 1u << 1u;
static const uint kDenoiserFlagAO = 1u << 2u;
static const uint kDenoiserFlagSpecular = 1u << 3u;
static const uint kDenoiserFlagHasMotionVectors = 1u << 4u;

static const float kDenoiserSkyDepthEpsilon = 1e-6;
static const float kDenoiserMaxRadianceLuma = 64.0;

// Mirrors UniversalDenoiserCB in src/DX12/UniversalDenoiser.h (96 bytes, 16-byte aligned).
cbuffer UniversalDenoiserCB : register(b0)
{
	uint Width;
	uint Height;
	uint FrameIndex;
	uint StepSize;

	float RcpWidth;
	float RcpHeight;
	float TemporalAlpha;
	float PhiDepth;

	float PhiNormal;
	float PhiLuminance;
	float HistoryMaxLength;
	float RoughnessLobeWeight;

	float CameraFar;
	float CameraNear;
	float CameraRange;
	float CameraFarNear;

	uint ReverseZ;
	uint ResetHistory;
	uint IterationIndex;
	uint IterationCount;

	uint ChannelFlags;
	uint WriteFinalOutput;
	uint HistoryWritePass;
	uint Pad0;
};

Texture2D<float4> NoisyDiffuseYSh : register(t0);
Texture2D<float2> NoisyDiffuseCoCg : register(t1);
Texture2D<float> NoisyAO : register(t2);
Texture2D<float4> NoisySpecular : register(t3);
Texture2D<float> DepthTexture : register(t4);
Texture2D<float4> NormalRoughnessTexture : register(t5);
Texture2D<float2> MotionVectorTexture : register(t6);

Texture2D<float4> PrevDiffuseYSh : register(t7);
Texture2D<float2> PrevDiffuseCoCg : register(t8);
Texture2D<float> PrevAO : register(t9);
Texture2D<float4> PrevSpecular : register(t10);
Texture2D<float4> PrevMomentsHistory : register(t11);  // (diffM1, diffM2, specM1, historyLen)
Texture2D<float4> PrevGeoDepthNormal : register(t12);  // (linDepth, octN.x, octN.y, roughness)

RWTexture2D<float4> OutDiffuseYSh : register(u0);
RWTexture2D<float2> OutDiffuseCoCg : register(u1);
RWTexture2D<float> OutAO : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<float4> OutMomentsHistory : register(u4);
RWTexture2D<float2> OutVariance : register(u5);  // (diffVariance, specVariance)
RWTexture2D<float4> OutGeoDepthNormal : register(u6);

bool DenoiserIsFinite(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float DenoiserSanitize(float v)
{
	return DenoiserIsFinite(v) ? v : 0.0;
}

float2 DenoiserSanitize2(float2 v)
{
	return float2(DenoiserSanitize(v.x), DenoiserSanitize(v.y));
}

float3 DenoiserSanitize3(float3 v)
{
	return float3(DenoiserSanitize(v.x), DenoiserSanitize(v.y), DenoiserSanitize(v.z));
}

float4 DenoiserSanitize4(float4 v)
{
	return float4(DenoiserSanitize(v.x), DenoiserSanitize(v.y), DenoiserSanitize(v.z), DenoiserSanitize(v.w));
}

float3 DenoiserSafeNormalize(float3 v, float3 fallback)
{
	float lenSq = dot(v, v);
	return (lenSq > 1e-12 && DenoiserIsFinite(lenSq)) ? (v * rsqrt(lenSq)) : fallback;
}

float DenoiserRGBToLuma(float3 rgb)
{
	return dot(max(rgb, 0.0), float3(0.2126, 0.7152, 0.0722));
}

float3 DenoiserSoftClampRGB(float3 rgb)
{
	rgb = max(DenoiserSanitize3(rgb), 0.0);
	float lum = DenoiserRGBToLuma(rgb);
	if (lum > kDenoiserMaxRadianceLuma) {
		float compressed = kDenoiserMaxRadianceLuma * (1.0 + log2(lum / kDenoiserMaxRadianceLuma) * 0.25);
		rgb *= compressed / max(lum, 1e-5);
	}
	return rgb;
}

float3 DenoiserDecodeGBufferNormal(float2 f)
{
	f = f * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return -DenoiserSafeNormalize(n, float3(0.0, 0.0, 1.0));
}

float2 DenoiserOctEncode(float3 n)
{
	float invL1 = rcp(max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6));
	n *= invL1;
	if (n.z < 0.0) {
		float2 signNotZero = float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
		n.xy = (1.0 - abs(n.yx)) * signNotZero;
	}
	return n.xy * 0.5 + 0.5;
}

float3 DenoiserOctDecode(float2 uv)
{
	float2 f = uv * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return DenoiserSafeNormalize(n, float3(0.0, 0.0, 1.0));
}

float DenoiserDecodeLinearDepth(float rawDepth, out bool isSky)
{
	if (!DenoiserIsFinite(rawDepth)) {
		isSky = true;
		return 0.0;
	}

	if (rawDepth > 1.0) {
		float farCutoff = max(CameraFar * 0.995, 1000.0);
		isSky = (rawDepth >= farCutoff);
		return isSky ? 0.0 : rawDepth;
	}

	if (ReverseZ != 0u) {
		isSky = (rawDepth <= kDenoiserSkyDepthEpsilon);
		if (isSky) {
			return 0.0;
		}
		float denom = max(rawDepth * CameraRange + CameraNear, 1e-6);
		return CameraFarNear / denom;
	} else {
		isSky = (rawDepth >= 1.0 - kDenoiserSkyDepthEpsilon) || (rawDepth < 0.0);
		if (isSky) {
			return 0.0;
		}
		float denom = max(-rawDepth * CameraRange + CameraFar, 1e-6);
		return CameraFarNear / denom;
	}
}

float DenoiserDecodeRoughness(float glossiness)
{
	return clamp(1.0 - DenoiserSanitize(glossiness), 0.04, 1.0);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 px = dtid.xy;
	const bool inBounds = (px.x < Width && px.y < Height);
	if (WaveActiveAllTrue(!inBounds)) {
		return;
	}

	const int2 ipx = int2(px);
	const int2 maxCoord = int2(max(int(Width) - 1, 0), max(int(Height) - 1, 0));

	bool isSky = true;
	float centerLinZ = 0.0;
	if (inBounds) {
		centerLinZ = DenoiserDecodeLinearDepth(DepthTexture.Load(int3(ipx, 0)).x, isSky);
	}

	const bool laneActive = inBounds && !isSky;

	// Wave-uniform empty/sky-tile skip via WaveActiveSum: bypasses all G-Buffer & history loads.
	const uint activeLaneCount = WaveActiveSum(laneActive ? 1u : 0u);
	if (activeLaneCount == 0u) {
		if (inBounds) {
			OutDiffuseYSh[px] = float4(0.0, 0.0, 0.0, 0.0);
			OutDiffuseCoCg[px] = float2(0.0, 0.0);
			OutAO[px] = 0.0;
			OutSpecular[px] = float4(0.0, 0.0, 0.0, 0.0);
			OutMomentsHistory[px] = float4(0.0, 0.0, 0.0, 0.0);
			OutVariance[px] = float2(0.0, 0.0);
			OutGeoDepthNormal[px] = float4(0.0, 0.5, 0.5, 1.0);
		}
		return;
	}

	const bool hasDiffY = (ChannelFlags & kDenoiserFlagDiffuseYSh) != 0u;
	const bool hasDiffCoCg = (ChannelFlags & kDenoiserFlagDiffuseCoCg) != 0u;
	const bool hasAO = (ChannelFlags & kDenoiserFlagAO) != 0u;
	const bool hasSpec = (ChannelFlags & kDenoiserFlagSpecular) != 0u;
	const bool hasMV = (ChannelFlags & kDenoiserFlagHasMotionVectors) != 0u;

	float3 centerNormal = float3(0.0, 0.0, 1.0);
	float centerRoughness = 1.0;
	float2 centerOctN = float2(0.5, 0.5);

	float4 currY = float4(0.0, 0.0, 0.0, 0.0);
	float2 currCoCg = float2(0.0, 0.0);
	float currAO = 0.0;
	float4 currSpec = float4(0.0, 0.0, 0.0, 0.0);
	float depthGrad = 0.0;

	float spatDiffVar = 0.0;
	float spatDiffStd = 0.0;
	float spatSpecVar = 0.0;
	float4 diffYMin = float4(0.0, 0.0, 0.0, 0.0);
	float4 diffYMax = float4(0.0, 0.0, 0.0, 0.0);
	float2 coCgMin = float2(0.0, 0.0);
	float2 coCgMax = float2(0.0, 0.0);
	float aoMin = 0.0;
	float aoMax = 0.0;
	float4 specMin = float4(0.0, 0.0, 0.0, 0.0);
	float4 specMax = float4(0.0, 0.0, 0.0, 0.0);

	if (laneActive) {
		const float3 normalRough = NormalRoughnessTexture.Load(int3(ipx, 0)).xyz;
		centerNormal = DenoiserDecodeGBufferNormal(normalRough.xy);
		centerRoughness = DenoiserDecodeRoughness(normalRough.z);
		centerOctN = DenoiserOctEncode(centerNormal);

		currY = hasDiffY ? DenoiserSanitize4(NoisyDiffuseYSh.Load(int3(ipx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
		currY.x = max(currY.x, 0.0);
		if (currY.x > kDenoiserMaxRadianceLuma) {
			float comp = kDenoiserMaxRadianceLuma * (1.0 + log2(currY.x / kDenoiserMaxRadianceLuma) * 0.25);
			currY *= comp / max(currY.x, 1e-5);
		}
		currCoCg = hasDiffCoCg ? DenoiserSanitize2(NoisyDiffuseCoCg.Load(int3(ipx, 0)).xy) : float2(0.0, 0.0);
		currAO = hasAO ? saturate(DenoiserSanitize(NoisyAO.Load(int3(ipx, 0)).x)) : 0.0;
		currSpec = hasSpec ? DenoiserSanitize4(NoisySpecular.Load(int3(ipx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
		currSpec = float4(DenoiserSoftClampRGB(currSpec.rgb), saturate(currSpec.a));

		bool skyL = false;
		bool skyR = false;
		bool skyU = false;
		bool skyD = false;
		const float zL = DenoiserDecodeLinearDepth(DepthTexture.Load(int3(clamp(ipx + int2(-1, 0), int2(0, 0), maxCoord), 0)).x, skyL);
		const float zR = DenoiserDecodeLinearDepth(DepthTexture.Load(int3(clamp(ipx + int2(1, 0), int2(0, 0), maxCoord), 0)).x, skyR);
		const float zU = DenoiserDecodeLinearDepth(DepthTexture.Load(int3(clamp(ipx + int2(0, -1), int2(0, 0), maxCoord), 0)).x, skyU);
		const float zD = DenoiserDecodeLinearDepth(DepthTexture.Load(int3(clamp(ipx + int2(0, 1), int2(0, 0), maxCoord), 0)).x, skyD);
		const float dzX = min(skyL ? 1e6 : abs(centerLinZ - zL), skyR ? 1e6 : abs(zR - centerLinZ));
		const float dzY = min(skyU ? 1e6 : abs(centerLinZ - zU), skyD ? 1e6 : abs(zD - centerLinZ));
		depthGrad = min(max((dzX < 1e5) ? dzX : 0.0, (dzY < 1e5) ? dzY : 0.0), centerLinZ * 0.25);

		float spatWSum = 0.0;
		float spatDiffM1 = 0.0;
		float spatDiffM2 = 0.0;
		diffYMin = currY;
		diffYMax = currY;
		coCgMin = currCoCg;
		coCgMax = currCoCg;
		aoMin = currAO;
		aoMax = currAO;

		float spatSpecWSum = 0.0;
		float spatSpecM1 = 0.0;
		float spatSpecM2 = 0.0;
		specMin = currSpec;
		specMax = currSpec;

		[unroll] for (int oy = -1; oy <= 1; ++oy)
		{
			[unroll] for (int ox = -1; ox <= 1; ++ox)
			{
				const int2 tapPx = clamp(ipx + int2(ox, oy), int2(0, 0), maxCoord);
				const bool isCenter = (ox == 0 && oy == 0);
				float tapW = 1.0;
				float tapRough = centerRoughness;

				if (!isCenter) {
					bool tapSky = false;
					const float tapLinZ = DenoiserDecodeLinearDepth(DepthTexture.Load(int3(tapPx, 0)).x, tapSky);
					if (tapSky) {
						continue;
					}
					const float3 tapNR = NormalRoughnessTexture.Load(int3(tapPx, 0)).xyz;
					const float3 tapNormal = DenoiserDecodeGBufferNormal(tapNR.xy);
					tapRough = DenoiserDecodeRoughness(tapNR.z);

					const float zTol = max(centerLinZ * 0.06, depthGrad * 3.0 + 1.0);
					const float wZ = exp(-abs(centerLinZ - tapLinZ) / zTol);
					const float ndot = saturate(dot(centerNormal, tapNormal));
					const float wN = (ndot > 0.5) ? (ndot * ndot) : 0.0;
					tapW = wZ * wN;
					if (tapW <= 0.05) {
						continue;
					}
				}

				const float4 tapY = isCenter ? currY : (hasDiffY ? DenoiserSanitize4(NoisyDiffuseYSh.Load(int3(tapPx, 0))) : float4(0.0, 0.0, 0.0, 0.0));
				const float tapLuma = max(tapY.x, 0.0);
				const float2 tapCoCg = isCenter ? currCoCg : (hasDiffCoCg ? DenoiserSanitize2(NoisyDiffuseCoCg.Load(int3(tapPx, 0)).xy) : float2(0.0, 0.0));
				const float tapAO = isCenter ? currAO : (hasAO ? saturate(DenoiserSanitize(NoisyAO.Load(int3(tapPx, 0)).x)) : 0.0);

				spatWSum += tapW;
				spatDiffM1 += tapLuma * tapW;
				spatDiffM2 += (tapLuma * tapLuma) * tapW;
				diffYMin = min(diffYMin, tapY);
				diffYMax = max(diffYMax, tapY);
				coCgMin = min(coCgMin, tapCoCg);
				coCgMax = max(coCgMax, tapCoCg);
				aoMin = min(aoMin, tapAO);
				aoMax = max(aoMax, tapAO);

				if (hasSpec) {
					const float roughW = isCenter ? 1.0 : exp(-abs(centerRoughness - tapRough) * 6.0);
					const float sw = tapW * roughW;
					if (sw > 0.05) {
						const float4 rawTapSpec = isCenter ? currSpec : NoisySpecular.Load(int3(tapPx, 0));
						const float4 tapSpec = isCenter ? currSpec : float4(DenoiserSoftClampRGB(rawTapSpec.rgb), saturate(DenoiserSanitize(rawTapSpec.a)));
						const float specLuma = DenoiserRGBToLuma(tapSpec.rgb);
						spatSpecWSum += sw;
						spatSpecM1 += specLuma * sw;
						spatSpecM2 += (specLuma * specLuma) * sw;
						specMin = min(specMin, tapSpec);
						specMax = max(specMax, tapSpec);
					}
				}
			}
		}

		const float invSpatW = rcp(max(spatWSum, 1e-5));
		const float spatDiffMean = spatDiffM1 * invSpatW;
		spatDiffVar = max(spatDiffM2 * invSpatW - spatDiffMean * spatDiffMean, 0.0);
		spatDiffStd = sqrt(spatDiffVar);

		const float invSpatSpecW = rcp(max(spatSpecWSum, 1e-5));
		const float spatSpecMean = spatSpecM1 * invSpatSpecW;
		spatSpecVar = hasSpec ? max(spatSpecM2 * invSpatSpecW - spatSpecMean * spatSpecMean, 0.0) : 0.0;
	}

	const float currDiffLuma = max(currY.x, 0.0);
	const float currSpecLuma = hasSpec ? DenoiserRGBToLuma(currSpec.rgb) : 0.0;

	float4 outY = currY;
	float2 outCoCg = currCoCg;
	float outAO = currAO;
	float4 outSpec = currSpec;
	float outDiffM1 = currDiffLuma;
	float outDiffM2 = currDiffLuma * currDiffLuma;
	float outSpecM1 = currSpecLuma;
	float historyLen = 1.0;

	// Compute motion-reprojected UV in wave-uniform flow so WaveActiveSum can skip
	// history fetches across the entire wave when off-screen or reset.
	float2 mv = float2(0.0, 0.0);
	float2 prevUV = float2(-1.0, -1.0);
	bool laneCanReproject = false;
	if (laneActive && ResetHistory == 0u && hasMV && TemporalAlpha < 0.999) {
		const float2 currUV = (float2(px) + 0.5) * float2(RcpWidth, RcpHeight);
		mv = DenoiserSanitize2(MotionVectorTexture.Load(int3(ipx, 0)).xy);
		prevUV = currUV + mv;
		laneCanReproject = all(prevUV >= 0.0) && all(prevUV < 1.0);
	}

	const uint waveReprojectCount = WaveActiveSum(laneCanReproject ? 1u : 0u);
	if (waveReprojectCount > 0u && laneCanReproject) {
		const float2 prevPxF = prevUV * float2(float(Width), float(Height)) - 0.5;
		const int2 prevBase = int2(floor(prevPxF));
		const float2 fracPx = saturate(prevPxF - float2(prevBase));

		const float bilinW[4] = {
			(1.0 - fracPx.x) * (1.0 - fracPx.y),
			fracPx.x * (1.0 - fracPx.y),
			(1.0 - fracPx.x) * fracPx.y,
			fracPx.x * fracPx.y
		};
		const int2 offsets[4] = {
			int2(0, 0),
			int2(1, 0),
			int2(0, 1),
			int2(1, 1)
		};

		const float disoccDepthTol = max(centerLinZ * 0.05, depthGrad * 3.0 + 1.5);

		float4 prevYSum = float4(0.0, 0.0, 0.0, 0.0);
		float2 prevCoCgSum = float2(0.0, 0.0);
		float prevAOSum = 0.0;
		float4 prevMomSum = float4(0.0, 0.0, 0.0, 0.0);
		float diffHistW = 0.0;

		float4 prevSpecSum = float4(0.0, 0.0, 0.0, 0.0);
		float specHistW = 0.0;

		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const int2 tapPx = clamp(prevBase + offsets[k], int2(0, 0), maxCoord);
			const float4 prevGeo = PrevGeoDepthNormal.Load(int3(tapPx, 0));
			const float prevLinZ = prevGeo.x;
			if (!DenoiserIsFinite(prevLinZ) || prevLinZ <= 0.0) {
				continue;
			}

			const float zDiff = abs(centerLinZ - prevLinZ);
			if (zDiff > disoccDepthTol * 2.0) {
				continue;
			}
			const float zAccept = 1.0 - smoothstep(disoccDepthTol * 0.5, disoccDepthTol * 2.0, zDiff);

			const float3 prevNormal = DenoiserOctDecode(prevGeo.yz);
			const float ndot = dot(centerNormal, prevNormal);
			if (ndot < 0.80) {
				continue;
			}
			const float nAccept = smoothstep(0.80, 0.96, ndot);

			const float hw = bilinW[k] * zAccept * nAccept;
			if (hw > 1e-4) {
				if (hasDiffY) {
					prevYSum += DenoiserSanitize4(PrevDiffuseYSh.Load(int3(tapPx, 0))) * hw;
				}
				if (hasDiffCoCg) {
					prevCoCgSum += DenoiserSanitize2(PrevDiffuseCoCg.Load(int3(tapPx, 0)).xy) * hw;
				}
				if (hasAO) {
					prevAOSum += saturate(DenoiserSanitize(PrevAO.Load(int3(tapPx, 0)).x)) * hw;
				}
				prevMomSum += DenoiserSanitize4(PrevMomentsHistory.Load(int3(tapPx, 0))) * hw;
				diffHistW += hw;

				if (hasSpec) {
					const float prevRough = clamp(DenoiserSanitize(prevGeo.w), 0.04, 1.0);
					const float rAccept = exp(-abs(centerRoughness - prevRough) * 8.0);
					const float shw = hw * rAccept;
					if (shw > 1e-4) {
						prevSpecSum += DenoiserSanitize4(PrevSpecular.Load(int3(tapPx, 0))) * shw;
						specHistW += shw;
					}
				}
			}
		}

		if (diffHistW > 1e-3) {
			const float invDiffW = rcp(diffHistW);
			float4 prevY = prevYSum * invDiffW;
			float2 prevCoCg = prevCoCgSum * invDiffW;
			float prevAO = prevAOSum * invDiffW;
			float4 prevMom = prevMomSum * invDiffW;

			const float prevHistLen = clamp(prevMom.w, 0.0, HistoryMaxLength);
			const float motionPx = length(mv * float2(float(Width), float(Height)));
			const float stillness = saturate(1.0 - motionPx * 0.25);

			const float clampPad = max(spatDiffStd * lerp(2.0, 4.0, stillness), 0.05);
			prevY = clamp(prevY, min(diffYMin, currY) - clampPad, max(diffYMax, currY) + clampPad);
			prevY.x = max(prevY.x, 0.0);
			prevCoCg = clamp(prevCoCg, min(coCgMin, currCoCg) - clampPad, max(coCgMax, currCoCg) + clampPad);
			prevAO = saturate(clamp(prevAO, min(aoMin, currAO) - 0.15, max(aoMax, currAO) + 0.15));

			const float histConfidence = saturate(diffHistW);
			historyLen = min(prevHistLen * histConfidence + 1.0, max(HistoryMaxLength, 1.0));

			const float alphaDiff = clamp(max(TemporalAlpha, rcp(max(historyLen, 1.0))), 0.02, 1.0);
			const float alphaMom = clamp(max(max(TemporalAlpha, 0.20), rcp(max(historyLen, 1.0))), 0.05, 1.0);

			outY = lerp(prevY, currY, alphaDiff);
			outCoCg = lerp(prevCoCg, currCoCg, alphaDiff);
			outAO = lerp(prevAO, currAO, alphaDiff);
			outDiffM1 = lerp(max(prevMom.x, 0.0), currDiffLuma, alphaMom);
			outDiffM2 = lerp(max(prevMom.y, 0.0), currDiffLuma * currDiffLuma, alphaMom);

			if (hasSpec && specHistW > 1e-3) {
				float4 prevSpec = prevSpecSum * rcp(specHistW);
				const float specPad = max(sqrt(spatSpecVar) * lerp(1.5, 3.0, stillness), 0.04);
				prevSpec = clamp(prevSpec, max(min(specMin, currSpec) - specPad, 0.0), max(specMax, currSpec) + specPad);

				const float minSpecAlpha = lerp(min(TemporalAlpha * 2.5, 0.35), TemporalAlpha, centerRoughness);
				const float alphaSpec = clamp(max(minSpecAlpha, rcp(max(historyLen, 1.0))), 0.02, 1.0);
				outSpec = lerp(prevSpec, currSpec, alphaSpec);
				outSpecM1 = lerp(max(prevMom.z, 0.0), currSpecLuma, alphaMom);
			}
		}
	}

	if (!inBounds) {
		return;
	}

	if (!laneActive) {
		OutDiffuseYSh[px] = float4(0.0, 0.0, 0.0, 0.0);
		OutDiffuseCoCg[px] = float2(0.0, 0.0);
		OutAO[px] = 0.0;
		OutSpecular[px] = float4(0.0, 0.0, 0.0, 0.0);
		OutMomentsHistory[px] = float4(0.0, 0.0, 0.0, 0.0);
		OutVariance[px] = float2(0.0, 0.0);
		OutGeoDepthNormal[px] = float4(0.0, 0.5, 0.5, 1.0);
		return;
	}

	const float tempDiffVar = max(outDiffM2 - outDiffM1 * outDiffM1, 0.0);
	const float histRamp = saturate((historyLen - 1.0) / 3.0);
	const float finalDiffVar = lerp(max(spatDiffVar, 0.02), tempDiffVar, histRamp);

	const float specDelta = currSpecLuma - outSpecM1;
	const float tempSpecVar = specDelta * specDelta;
	const float finalSpecVar = hasSpec ? lerp(max(spatSpecVar, 0.02), max(tempSpecVar, spatSpecVar * 0.5), histRamp) : 0.0;

	OutDiffuseYSh[px] = DenoiserSanitize4(float4(max(outY.x, 0.0), outY.yzw));
	OutDiffuseCoCg[px] = DenoiserSanitize2(outCoCg);
	OutAO[px] = saturate(DenoiserSanitize(outAO));
	OutSpecular[px] = DenoiserSanitize4(float4(max(outSpec.rgb, 0.0), saturate(outSpec.a)));
	OutMomentsHistory[px] = DenoiserSanitize4(float4(max(outDiffM1, 0.0), max(outDiffM2, 0.0), max(outSpecM1, 0.0), historyLen));
	OutVariance[px] = DenoiserSanitize2(float2(max(finalDiffVar, 0.0), max(finalSpecVar, 0.0)));
	OutGeoDepthNormal[px] = float4(centerLinZ, centerOctN.x, centerOctN.y, centerRoughness);
}
