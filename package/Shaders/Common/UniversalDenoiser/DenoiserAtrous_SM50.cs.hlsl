// Universal Denoiser (SVGF++) À-trous Edge-Stopping Wavelet Filter — DX11 SM 5.0.
//
// Executes one pass of a 3x3 B3-spline À-trous wavelet filter at stride StepSize (1, 2, 4, 8, 16)
// with slope-adaptive depth stopping, normal cosine stopping, 3x3-filtered luminance variance stopping,
// and roughness-aware glossy specular lobe weighting. Supports StepSize == 0 passthrough mode and
// enforces physical L1 SH realizability on the final iteration.
//
// Copyright (c) Community Shaders / Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#include "Common/UniversalDenoiser/DenoiserCommon.hlsli"

Texture2D<float4> InDiffuseYSh : register(t0);
Texture2D<float2> InDiffuseCoCg : register(t1);
Texture2D<float> InAO : register(t2);
Texture2D<float4> InSpecular : register(t3);
Texture2D<float4> InGeoDepthNormal : register(t4);  // (linDepth, octN.x, octN.y, roughness)
Texture2D<float2> InVariance : register(t5);        // (diffVariance, specVariance)

RWTexture2D<float4> OutDiffuseYSh : register(u0);
RWTexture2D<float2> OutDiffuseCoCg : register(u1);
RWTexture2D<float> OutAO : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<float2> OutVariance : register(u4);

static const float kAtrousKernel3[3] = { 0.25, 0.5, 0.25 };

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 px = dtid.xy;
	if (px.x >= Width || px.y >= Height) {
		return;
	}

	const int2 ipx = int2(px);
	const int2 maxCoord = int2(int(Width) - 1, int(Height) - 1);

	const float4 centerGeo = InGeoDepthNormal.Load(int3(ipx, 0));
	const float centerLinZ = centerGeo.x;

	const bool hasDiffY = (ChannelFlags & kDenoiserFlagDiffuseYSh) != 0u;
	const bool hasDiffCoCg = (ChannelFlags & kDenoiserFlagDiffuseCoCg) != 0u;
	const bool hasAO = (ChannelFlags & kDenoiserFlagAO) != 0u;
	const bool hasSpec = (ChannelFlags & kDenoiserFlagSpecular) != 0u;

	if (!DenoiserIsFinite(centerLinZ) || centerLinZ <= 0.0) {
		if (hasDiffY) {
			OutDiffuseYSh[px] = float4(0.0, 0.0, 0.0, 0.0);
		}
		if (hasDiffCoCg) {
			OutDiffuseCoCg[px] = float2(0.0, 0.0);
		}
		if (hasAO) {
			OutAO[px] = 0.0;
		}
		if (hasSpec) {
			OutSpecular[px] = float4(0.0, 0.0, 0.0, 0.0);
		}
		OutVariance[px] = float2(0.0, 0.0);
		return;
	}

	float4 centerY = hasDiffY ? DenoiserSanitize4(InDiffuseYSh.Load(int3(ipx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
	float2 centerCoCg = hasDiffCoCg ? DenoiserSanitize2(InDiffuseCoCg.Load(int3(ipx, 0)).xy) : float2(0.0, 0.0);
	float centerAO = hasAO ? saturate(DenoiserSanitize(InAO.Load(int3(ipx, 0)).x)) : 0.0;
	float4 centerSpec = hasSpec ? DenoiserSanitize4(InSpecular.Load(int3(ipx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
	float2 centerVar = max(DenoiserSanitize2(InVariance.Load(int3(ipx, 0)).xy), 0.0);

	// StepSize == 0: temporal-only passthrough with final sanitization & L1 SH realizability.
	if (StepSize == 0u) {
		if (WriteFinalOutput != 0u && hasDiffY) {
			DenoiserEnforceL1SHRealizability(centerY, centerCoCg);
		}
		if (hasDiffY) {
			OutDiffuseYSh[px] = DenoiserSanitize4(float4(max(centerY.x, 0.0), centerY.yzw));
		}
		if (hasDiffCoCg) {
			OutDiffuseCoCg[px] = DenoiserSanitize2(centerCoCg);
		}
		if (hasAO) {
			OutAO[px] = saturate(DenoiserSanitize(centerAO));
		}
		if (hasSpec) {
			OutSpecular[px] = DenoiserSanitize4(float4(max(centerSpec.rgb, 0.0), saturate(centerSpec.a)));
		}
		OutVariance[px] = centerVar;
		return;
	}

	const float3 centerNormal = DenoiserOctDecode(centerGeo.yz);
	const float centerRoughness = clamp(DenoiserSanitize(centerGeo.w), 0.04, 1.0);
	const float centerDiffLuma = max(centerY.x, 0.0);
	const float centerSpecLuma = hasSpec ? DenoiserRGBToLuma(centerSpec.rgb) : 0.0;

	// One-sided minimum depth gradient preserves thin foliage & sharp depth silhouettes.
	const float zL = InGeoDepthNormal.Load(int3(clamp(ipx + int2(-1, 0), int2(0, 0), maxCoord), 0)).x;
	const float zR = InGeoDepthNormal.Load(int3(clamp(ipx + int2(1, 0), int2(0, 0), maxCoord), 0)).x;
	const float zU = InGeoDepthNormal.Load(int3(clamp(ipx + int2(0, -1), int2(0, 0), maxCoord), 0)).x;
	const float zD = InGeoDepthNormal.Load(int3(clamp(ipx + int2(0, 1), int2(0, 0), maxCoord), 0)).x;
	const float dzX = min((zL > 0.0) ? abs(centerLinZ - zL) : 1e6, (zR > 0.0) ? abs(zR - centerLinZ) : 1e6);
	const float dzY = min((zU > 0.0) ? abs(centerLinZ - zU) : 1e6, (zD > 0.0) ? abs(zD - centerLinZ) : 1e6);
	const float depthGrad = min(max((dzX < 1e5) ? dzX : 0.0, (dzY < 1e5) ? dzY : 0.0), centerLinZ * 0.25);

	// 3x3 Gaussian variance pre-filter (SVGF) stabilizes the luminance stopping sigma.
	float2 filteredVar = float2(0.0, 0.0);
	float varWSum = 0.0;
	[unroll] for (int vy = -1; vy <= 1; ++vy)
	{
		[unroll] for (int vx = -1; vx <= 1; ++vx)
		{
			const int2 vPx = clamp(ipx + int2(vx, vy), int2(0, 0), maxCoord);
			const float kw = kAtrousKernel3[vx + 1] * kAtrousKernel3[vy + 1];
			filteredVar += max(DenoiserSanitize2(InVariance.Load(int3(vPx, 0)).xy), 0.0) * kw;
			varWSum += kw;
		}
	}
	filteredVar *= rcp(max(varWSum, 1e-5));

	const float sigmaLDiff = max(PhiLuminance * sqrt(max(filteredVar.x, 0.0)) + 1e-4, 1e-4);
	const float sigmaLSpec = max(PhiLuminance * sqrt(max(filteredVar.y, 0.0)) + 1e-4, 1e-4);
	const float stepF = float(StepSize);
	const int stepI = int(StepSize);

	float4 sumY = centerY * 0.25;
	float2 sumCoCg = centerCoCg * 0.25;
	float sumAO = centerAO * 0.25;
	float sumDiffVar = centerVar.x * (0.25 * 0.25);
	float sumDiffW = 0.25;

	float4 sumSpec = centerSpec * 0.25;
	float sumSpecVar = centerVar.y * (0.25 * 0.25);
	float sumSpecW = 0.25;

	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			if (ox == 0 && oy == 0) {
				continue;
			}

			const int2 tapPx = ipx + int2(ox * stepI, oy * stepI);
			if (tapPx.x < 0 || tapPx.y < 0 || tapPx.x > maxCoord.x || tapPx.y > maxCoord.y) {
				continue;
			}

			const float4 tapGeo = InGeoDepthNormal.Load(int3(tapPx, 0));
			const float tapLinZ = tapGeo.x;
			if (!DenoiserIsFinite(tapLinZ) || tapLinZ <= 0.0) {
				continue;
			}

			const float wDepth = DenoiserDepthWeight(centerLinZ, tapLinZ, depthGrad, stepF, PhiDepth);
			if (wDepth <= 1e-4) {
				continue;
			}

			const float3 tapNormal = DenoiserOctDecode(tapGeo.yz);
			const float tapRoughness = clamp(DenoiserSanitize(tapGeo.w), 0.04, 1.0);
			const float kw = kAtrousKernel3[ox + 1] * kAtrousKernel3[oy + 1];
			const float2 tapVar = max(DenoiserSanitize2(InVariance.Load(int3(tapPx, 0)).xy), 0.0);

			if (hasDiffY || hasDiffCoCg || hasAO) {
				const float wNormal = DenoiserNormalWeight(centerNormal, tapNormal, PhiNormal);
				if (wNormal > 1e-4) {
					const float4 tapY = hasDiffY ? DenoiserSanitize4(InDiffuseYSh.Load(int3(tapPx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
					const float lumaDiff = abs(centerDiffLuma - max(tapY.x, 0.0));
					const float wLuma = exp(-lumaDiff / sigmaLDiff);
					const float wDiff = kw * wDepth * wNormal * wLuma;

					if (wDiff > 1e-5) {
						if (hasDiffY) {
							sumY += tapY * wDiff;
						}
						if (hasDiffCoCg) {
							sumCoCg += DenoiserSanitize2(InDiffuseCoCg.Load(int3(tapPx, 0)).xy) * wDiff;
						}
						if (hasAO) {
							sumAO += saturate(DenoiserSanitize(InAO.Load(int3(tapPx, 0)).x)) * wDiff;
						}
						sumDiffVar += (wDiff * wDiff) * tapVar.x;
						sumDiffW += wDiff;
					}
				}
			}

			if (hasSpec) {
				const float wSpecLobe = DenoiserSpecularLobeWeight(
					centerNormal,
					tapNormal,
					centerRoughness,
					tapRoughness,
					stepF,
					PhiNormal,
					RoughnessLobeWeight);
				if (wSpecLobe > 1e-4) {
					const float4 tapSpec = DenoiserSanitize4(InSpecular.Load(int3(tapPx, 0)));
					const float specDiff = abs(centerSpecLuma - DenoiserRGBToLuma(tapSpec.rgb));
					const float wSpecLuma = exp(-specDiff / sigmaLSpec);
					const float wSpec = kw * wDepth * wSpecLobe * wSpecLuma;

					if (wSpec > 1e-5) {
						sumSpec += tapSpec * wSpec;
						sumSpecVar += (wSpec * wSpec) * tapVar.y;
						sumSpecW += wSpec;
					}
				}
			}
		}
	}

	const float invDiffW = rcp(max(sumDiffW, 1e-5));
	float4 outY = sumY * invDiffW;
	float2 outCoCg = sumCoCg * invDiffW;
	float outAO = sumAO * invDiffW;
	const float outDiffVar = sumDiffVar * (invDiffW * invDiffW);

	const float invSpecW = rcp(max(sumSpecW, 1e-5));
	float4 outSpec = sumSpec * invSpecW;
	const float outSpecVar = sumSpecVar * (invSpecW * invSpecW);

	if (WriteFinalOutput != 0u && hasDiffY) {
		DenoiserEnforceL1SHRealizability(outY, outCoCg);
	}

	if (hasDiffY) {
		OutDiffuseYSh[px] = DenoiserSanitize4(float4(max(outY.x, 0.0), outY.yzw));
	}
	if (hasDiffCoCg) {
		OutDiffuseCoCg[px] = DenoiserSanitize2(outCoCg);
	}
	if (hasAO) {
		OutAO[px] = saturate(DenoiserSanitize(outAO));
	}
	if (hasSpec) {
		OutSpecular[px] = DenoiserSanitize4(float4(max(outSpec.rgb, 0.0), saturate(outSpec.a)));
	}
	OutVariance[px] = DenoiserSanitize2(float2(max(outDiffVar, 0.0), max(outSpecVar, 0.0)));
}
