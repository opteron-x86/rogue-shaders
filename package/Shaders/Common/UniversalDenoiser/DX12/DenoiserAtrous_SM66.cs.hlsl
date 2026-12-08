// Universal Denoiser (SVGF++) À-trous Edge-Stopping Wavelet Filter — DX12 SM 6.6.
//
// Compiled at runtime via DX12ShaderCache (dxcompiler.dll, cs_6_6, -O3) when DX12Bridge is active.
// 100% self-contained (zero FXC-only cbuffer-in-namespace includes) with bit-exact mathematical parity
// against DX11 DenoiserAtrous_SM50.cs.hlsl plus SM 6.6 wave-intrinsic optimizations:
//   - WaveActiveAllTrue / WaveActiveSum wave-uniform out-of-bounds and sky-tile early exits
//   - Per-tap WaveActiveSum culling to skip radiance/variance loads across sky/edge boundaries
//   - Slope-adaptive depth stopping, normal cosine stopping, 3x3-filtered luminance variance,
//     and roughness-aware glossy specular lobe weighting
//
// Copyright (c) Community Shaders / Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

static const uint kDenoiserFlagDiffuseYSh = 1u << 0u;
static const uint kDenoiserFlagDiffuseCoCg = 1u << 1u;
static const uint kDenoiserFlagAO = 1u << 2u;
static const uint kDenoiserFlagSpecular = 1u << 3u;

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

float3 DenoiserOctDecode(float2 uv)
{
	float2 f = uv * 2.0 - 1.0;
	float3 n = float3(f.x, f.y, 1.0 - abs(f.x) - abs(f.y));
	float t = saturate(-n.z);
	n.x += (n.x >= 0.0) ? -t : t;
	n.y += (n.y >= 0.0) ? -t : t;
	return DenoiserSafeNormalize(n, float3(0.0, 0.0, 1.0));
}

void DenoiserEnforceL1SHRealizability(inout float4 shY, inout float2 coCg)
{
	shY.x = max(DenoiserSanitize(shY.x), 0.0);
	if (shY.x <= 1e-6) {
		shY = float4(0.0, 0.0, 0.0, 0.0);
		coCg = float2(0.0, 0.0);
		return;
	}
	shY.yzw = DenoiserSanitize3(shY.yzw);
	coCg = DenoiserSanitize2(coCg);

	float l1Norm = length(shY.yzw);
	float maxL1 = shY.x * 1.7320508;
	if (l1Norm > maxL1 && l1Norm > 1e-6) {
		shY.yzw *= (maxL1 / l1Norm);
	}
}

float DenoiserDepthWeight(float centerLinZ, float tapLinZ, float depthGrad, float stepSize, float phiDepth)
{
	if (tapLinZ <= 0.0) {
		return 0.0;
	}
	float zDiff = abs(centerLinZ - tapLinZ);
	float hardLimit = max(centerLinZ * 0.20, depthGrad * stepSize * 4.0 + 2.0);
	if (zDiff > hardLimit) {
		return 0.0;
	}
	float sigmaZ = max(phiDepth * (depthGrad * stepSize + centerLinZ * 0.008 + 0.05), 1e-4);
	return exp(-zDiff / sigmaZ);
}

float DenoiserNormalWeight(float3 centerNormal, float3 tapNormal, float phiNormal)
{
	float ndot = saturate(dot(centerNormal, tapNormal));
	return (ndot > 1e-4) ? pow(max(ndot, 1e-4), max(phiNormal, 1.0)) : 0.0;
}

float DenoiserSpecularLobeWeight(
	float3 centerNormal,
	float3 tapNormal,
	float centerRoughness,
	float tapRoughness,
	float stepSize,
	float phiNormal,
	float roughnessLobeWeight)
{
	float ndot = saturate(dot(centerNormal, tapNormal));
	if (ndot <= 1e-4) {
		return 0.0;
	}
	float r2 = centerRoughness * centerRoughness;
	float specNormalPower = min(max(phiNormal, 1.0) * lerp(8.0, 1.0, r2), 1024.0);
	float wNormal = pow(max(ndot, 1e-4), specNormalPower);

	float roughSigma = max(0.05 + 0.15 * centerRoughness, 1e-3);
	float wRough = exp(-abs(centerRoughness - tapRoughness) / roughSigma * max(roughnessLobeWeight, 0.25));

	float lobeStepTighten = (stepSize > 1.5) ? saturate(r2 * 5.0 + 0.10) : 1.0;
	return wNormal * wRough * lobeStepTighten;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 px = dtid.xy;
	const bool inBounds = (px.x < Width && px.y < Height);
	if (WaveActiveAllTrue(!inBounds)) {
		return;
	}

	const int2 ipx = int2(px);
	const int2 maxCoord = int2(max(int(Width) - 1, 0), max(int(Height) - 1, 0));

	const bool hasDiffY = (ChannelFlags & kDenoiserFlagDiffuseYSh) != 0u;
	const bool hasDiffCoCg = (ChannelFlags & kDenoiserFlagDiffuseCoCg) != 0u;
	const bool hasAO = (ChannelFlags & kDenoiserFlagAO) != 0u;
	const bool hasSpec = (ChannelFlags & kDenoiserFlagSpecular) != 0u;

	const float4 centerGeo = inBounds ? InGeoDepthNormal.Load(int3(ipx, 0)) : float4(0.0, 0.5, 0.5, 1.0);
	const float centerLinZ = centerGeo.x;
	const bool laneActive = inBounds && DenoiserIsFinite(centerLinZ) && (centerLinZ > 0.0);

	// Wave-uniform empty/sky-tile skip via WaveActiveSum.
	const uint activeLaneCount = WaveActiveSum(laneActive ? 1u : 0u);
	if (activeLaneCount == 0u) {
		if (inBounds) {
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
		}
		return;
	}

	float4 centerY = float4(0.0, 0.0, 0.0, 0.0);
	float2 centerCoCg = float2(0.0, 0.0);
	float centerAO = 0.0;
	float4 centerSpec = float4(0.0, 0.0, 0.0, 0.0);
	float2 centerVar = float2(0.0, 0.0);

	if (laneActive) {
		centerY = hasDiffY ? DenoiserSanitize4(InDiffuseYSh.Load(int3(ipx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
		centerCoCg = hasDiffCoCg ? DenoiserSanitize2(InDiffuseCoCg.Load(int3(ipx, 0)).xy) : float2(0.0, 0.0);
		centerAO = hasAO ? saturate(DenoiserSanitize(InAO.Load(int3(ipx, 0)).x)) : 0.0;
		centerSpec = hasSpec ? DenoiserSanitize4(InSpecular.Load(int3(ipx, 0))) : float4(0.0, 0.0, 0.0, 0.0);
		centerVar = max(DenoiserSanitize2(InVariance.Load(int3(ipx, 0)).xy), 0.0);
	}

	// StepSize == 0 is wave-uniform across the entire dispatch.
	if (StepSize == 0u) {
		if (inBounds) {
			if (laneActive && WriteFinalOutput != 0u && hasDiffY) {
				DenoiserEnforceL1SHRealizability(centerY, centerCoCg);
			}
			if (hasDiffY) {
				OutDiffuseYSh[px] = laneActive ? DenoiserSanitize4(float4(max(centerY.x, 0.0), centerY.yzw)) : float4(0.0, 0.0, 0.0, 0.0);
			}
			if (hasDiffCoCg) {
				OutDiffuseCoCg[px] = laneActive ? DenoiserSanitize2(centerCoCg) : float2(0.0, 0.0);
			}
			if (hasAO) {
				OutAO[px] = laneActive ? saturate(DenoiserSanitize(centerAO)) : 0.0;
			}
			if (hasSpec) {
				OutSpecular[px] = laneActive ? DenoiserSanitize4(float4(max(centerSpec.rgb, 0.0), saturate(centerSpec.a))) : float4(0.0, 0.0, 0.0, 0.0);
			}
			OutVariance[px] = laneActive ? centerVar : float2(0.0, 0.0);
		}
		return;
	}

	float3 centerNormal = float3(0.0, 0.0, 1.0);
	float centerRoughness = 1.0;
	float centerDiffLuma = 0.0;
	float centerSpecLuma = 0.0;
	float depthGrad = 0.0;
	float sigmaLDiff = 1e-4;
	float sigmaLSpec = 1e-4;

	if (laneActive) {
		centerNormal = DenoiserOctDecode(centerGeo.yz);
		centerRoughness = clamp(DenoiserSanitize(centerGeo.w), 0.04, 1.0);
		centerDiffLuma = max(centerY.x, 0.0);
		centerSpecLuma = hasSpec ? DenoiserRGBToLuma(centerSpec.rgb) : 0.0;

		const float zL = InGeoDepthNormal.Load(int3(clamp(ipx + int2(-1, 0), int2(0, 0), maxCoord), 0)).x;
		const float zR = InGeoDepthNormal.Load(int3(clamp(ipx + int2(1, 0), int2(0, 0), maxCoord), 0)).x;
		const float zU = InGeoDepthNormal.Load(int3(clamp(ipx + int2(0, -1), int2(0, 0), maxCoord), 0)).x;
		const float zD = InGeoDepthNormal.Load(int3(clamp(ipx + int2(0, 1), int2(0, 0), maxCoord), 0)).x;
		const float dzX = min((zL > 0.0) ? abs(centerLinZ - zL) : 1e6, (zR > 0.0) ? abs(zR - centerLinZ) : 1e6);
		const float dzY = min((zU > 0.0) ? abs(centerLinZ - zU) : 1e6, (zD > 0.0) ? abs(zD - centerLinZ) : 1e6);
		depthGrad = min(max((dzX < 1e5) ? dzX : 0.0, (dzY < 1e5) ? dzY : 0.0), centerLinZ * 0.25);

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

		sigmaLDiff = max(PhiLuminance * sqrt(max(filteredVar.x, 0.0)) + 1e-4, 1e-4);
		sigmaLSpec = max(PhiLuminance * sqrt(max(filteredVar.y, 0.0)) + 1e-4, 1e-4);
	}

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

	// Wave-uniform À-trous loop: WaveActiveSum skips radiance/variance fetches whenever
	// an entire wave's tap lands out-of-bounds, on sky, or behind a sharp depth edge.
	[unroll] for (int oy = -1; oy <= 1; ++oy)
	{
		[unroll] for (int ox = -1; ox <= 1; ++ox)
		{
			if (ox == 0 && oy == 0) {
				continue;
			}

			const int2 tapPx = ipx + int2(ox * stepI, oy * stepI);
			const bool tapInBounds = laneActive &&
			                         (tapPx.x >= 0 && tapPx.y >= 0 && tapPx.x <= maxCoord.x && tapPx.y <= maxCoord.y);

			float4 tapGeo = float4(0.0, 0.5, 0.5, 1.0);
			float wDepth = 0.0;
			if (tapInBounds) {
				tapGeo = InGeoDepthNormal.Load(int3(tapPx, 0));
				const float tapLinZ = tapGeo.x;
				if (DenoiserIsFinite(tapLinZ) && tapLinZ > 0.0) {
					wDepth = DenoiserDepthWeight(centerLinZ, tapLinZ, depthGrad, stepF, PhiDepth);
				}
			}

			const bool tapValid = tapInBounds && (wDepth > 1e-4);
			if (WaveActiveSum(tapValid ? 1u : 0u) == 0u) {
				continue;
			}

			if (tapValid) {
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
	}

	if (!inBounds) {
		return;
	}

	if (!laneActive) {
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
