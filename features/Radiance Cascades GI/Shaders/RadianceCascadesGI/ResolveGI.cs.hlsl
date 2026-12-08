// Final Single-Frame Resolve Pass (DX11 SM 5.0).
//
// Integrates Cascade 0's merged direction-first octahedral probes into DeferredCompositeCS's
// unified t10-t13 GI contract using depth- and normal-aware bilateral probe weights with
// foliage-safe disocclusion fallback (never pulling sky/background probes onto thin leaves):
//   u0 (t10): Directional Ambient Occlusion (R8_UNORM, 0 = unoccluded, 1 = occluded)
//   u1 (t11): L1 Spherical Harmonics indirect luminance Y (R16G16B16A16_FLOAT)
//   u2 (t12): Indirect chrominance CoCg (R16G16_FLOAT)
//   u3 (t13): High-frequency glossy specular excess rgb + specular occlusion excess a (R16G16B16A16_FLOAT)
//   u4:       Linear depth history for motion-reprojected temporal stabilization (R16_FLOAT)

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> Cascade0Merged : register(t0);
Texture2D<float4> Cascade0ProbeDepth : register(t1);  // x = Standard-Z depth, yzw = view-space normal
Texture2D<float> DepthTexture : register(t2);
Texture2D<unorm float3> NormalRoughnessTexture : register(t3);

RWTexture2D<unorm float> OutAo : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<float> OutCurrentDepth : register(u4);

float EvaluateProbeMatchWeight(
	float pixelLinZ,
	float3 pixelNormalVS,
	float4 probeMeta,
	float normalExp)
{
	const float pStdZ = probeMeta.x;
	if (pStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
		return 0.0;

	const float pLinZ = RadianceCascades::StandardDepthToLinear(pStdZ);
	const float relDiff = abs(pixelLinZ - pLinZ) / max(pixelLinZ, 1.0);
	const float depthGate = 1.0 - smoothstep(0.18, 0.35, relDiff);
	if (depthGate <= 1e-4)
		return 0.0;

	const float depthW = exp(-relDiff * BilateralDepthSigma) * depthGate;
	const float3 pNormalVS = RadianceCascades::SafeNormalize(probeMeta.yzw, float3(0.0, 0.0, -1.0));
	const float ndot = dot(pixelNormalVS, pNormalVS);
	if (ndot <= -0.10)
		return 0.0;

	const float normalW = lerp(0.08, 1.0, (ndot > 0.0) ? pow(max(saturate(ndot), 1e-5), normalExp) : 0.0);
	return depthW * normalW;
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 activeDim = uint2(FrameDim);
	if (any(dtid >= activeDim))
		return;

	const float stdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(dtid, 0)).x);
	if (stdDepth >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		OutCurrentDepth[dtid] = 0.0;
		return;
	}

	const float linZ = RadianceCascades::StandardDepthToLinear(stdDepth);
	OutCurrentDepth[dtid] = min(linZ, 65000.0);

	if (linZ < RadianceCascades::kFirstPersonZ || linZ >= DepthFadeEnd) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}

	const float2 viewportUV = (float2(dtid) + 0.5) * RcpFrameDim;
	const float3 normalGloss = NormalRoughnessTexture.Load(int3(dtid, 0)).xyz;
	const float3 normalVS = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(normalGloss.xy), float3(0.0, 0.0, -1.0));
	const float3 normalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float roughness = clamp(1.0 - normalGloss.z, 0.04, 1.0);

	const float3 worldPos = RadianceCascades::ReconstructWorldPosUnjittered(viewportUV, stdDepth);
	const float3 viewDirWS = RadianceCascades::SafeNormalize(-worldPos, float3(0.0, 0.0, 1.0));
	const float3 reflectDirWS = reflect(-viewDirWS, normalWS);

	// Depth- and normal-aware 2x2 Cascade 0 probe gather aligned exactly to ComputeProbePixel centers.
	const uint probeSpacingU = max(BaseProbeSpacing, 1u);
	const float2 probeF = (float2(dtid) - float(probeSpacingU >> 1u)) / float(probeSpacingU);
	const int2 baseProbe = int2(floor(probeF));
	const float2 fracProbe = saturate(probeF - float2(baseProbe));
	const int2 maxProbe = max(int2(ProbeGridDim) - 1, int2(0, 0));

	const float bilinearW[4] = {
		(1.0 - fracProbe.x) * (1.0 - fracProbe.y),
		fracProbe.x * (1.0 - fracProbe.y),
		(1.0 - fracProbe.x) * fracProbe.y,
		fracProbe.x * fracProbe.y
	};
	const int2 offsets[4] = {
		int2(0, 0),
		int2(1, 0),
		int2(0, 1),
		int2(1, 1)
	};

	const float normalExp = clamp(BilateralNormalPower * 0.25, 1.0, 8.0);

	uint2 probeCoords[4];
	float probeWeights[4];
	float weightSum = 0.0;
	float maxMatchW = 0.0;

	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		int2 pc = clamp(baseProbe + offsets[k], int2(0, 0), maxProbe);
		probeCoords[k] = uint2(pc);

		float4 pMeta = Cascade0ProbeDepth.Load(int3(pc, 0));
		float matchW = EvaluateProbeMatchWeight(linZ, normalVS, pMeta, normalExp);
		maxMatchW = max(maxMatchW, matchW);

		probeWeights[k] = bilinearW[k] * matchW;
		weightSum += probeWeights[k];
	}

	float probeConfidence = 1.0;

	// Disocclusion fallback for thin swaying foliage / silhouette pixels whose 4 immediate probes all
	// landed on sky or background terrain: search the surrounding 4x4 Cascade 0 ring for a depth- and
	// normal-matched probe, or fall back gracefully to neutral AO instead of contaminating from background.
	[branch] if (weightSum <= 1e-4)
	{
		uint2 bestCoord = probeCoords[0];
		float bestScore = 0.0;
		float bestMatch = 0.0;

		[unroll] for (int oy = -1; oy <= 2; ++oy)
		{
			[unroll] for (int ox = -1; ox <= 2; ++ox)
			{
				if (ox >= 0 && ox <= 1 && oy >= 0 && oy <= 1)
					continue;

				int2 nc = clamp(baseProbe + int2(ox, oy), int2(0, 0), maxProbe);
				float4 nMeta = Cascade0ProbeDepth.Load(int3(nc, 0));
				float matchW = EvaluateProbeMatchWeight(linZ, normalVS, nMeta, normalExp);
				if (matchW > 1e-4) {
					float2 d = float2(ox, oy) - fracProbe;
					float score = matchW * rcp(1.0 + 0.5 * dot(d, d));
					if (score > bestScore) {
						bestScore = score;
						bestMatch = matchW;
						bestCoord = uint2(nc);
					}
				}
			}
		}

		if (bestMatch <= 1e-4) {
			OutAo[dtid] = 0.0;
			OutIlY[dtid] = 0.0;
			OutIlCoCg[dtid] = 0.0;
			OutSpecular[dtid] = 0.0;
			return;
		}

		probeCoords[0] = bestCoord;
		probeWeights[0] = 1.0;
		probeWeights[1] = 0.0;
		probeWeights[2] = 0.0;
		probeWeights[3] = 0.0;
		probeConfidence = saturate(bestMatch * 5.0);
	}
	else
	{
		const float invWeightSum = rcp(max(weightSum, 1e-5));
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			probeWeights[k] *= invWeightSum;
		}
		probeConfidence = saturate(maxMatchW * 6.0);
	}

	// Integrate Cascade 0 angular probes into L1 SH Y, CoCg, Directional AO, and Glossy Specular.
	const uint angRes = max(AngularRes, 2u);
	const float invAngRes = rcp(float(angRes));
	// Exact Lambertian normalization: (4*PI / N) / PI = 4 / N so uniform unit hemisphere yields 1.0 in SampleSSGI.
	const float dOmegaOverPi = 4.0 * invAngRes * invAngRes;

	const float specAlpha = roughness * roughness;
	const float specExp = clamp(2.0 / max(specAlpha * specAlpha, 1e-3) - 2.0, 2.0, 64.0);

	sh2 shY = SphericalHarmonics::Zero();
	float2 coCgSum = 0.0;
	float aoVisSum = 0.0;
	float aoWeightSum = 0.0;
	float3 specRadSum = 0.0;
	float specOccSum = 0.0;
	float specWeightSum = 0.0;

	[loop] for (uint dy = 0u; dy < angRes; ++dy)
	{
		[loop] for (uint dx = 0u; dx < angRes; ++dx)
		{
			const float2 octUV = (float2(dx, dy) + 0.5) * invAngRes;
			const float3 dirWS = RadianceCascades::OctDecode(octUV);

			const float ndotlRaw = dot(normalWS, dirWS);
			const float hemiMask = smoothstep(-0.15, 0.05, ndotlRaw);
			if (hemiMask <= 1e-4)
				continue;

			const uint2 tileOrigin = uint2(dx, dy) * ProbeGridDim;
			float4 sampleRT = 0.0;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				if (probeWeights[k] > 1e-5) {
					sampleRT += Cascade0Merged.Load(int3(tileOrigin + probeCoords[k], 0)) * probeWeights[k];
				}
			}

			const float3 rad = max(sampleRT.rgb, 0.0) * hemiMask;
			const float trans = saturate(sampleRT.a);
			const float ndotl = saturate(ndotlRaw);

			const float3 yCoCg = Color::RGBToYCoCg(rad);
			shY += SphericalHarmonics::Evaluate(dirWS) * (yCoCg.x * dOmegaOverPi);
			coCgSum += yCoCg.yz * (ndotl * dOmegaOverPi * GISaturation);

			aoVisSum += trans * ndotl;
			aoWeightSum += ndotl;

			if (EnableSpecularGI != 0u) {
				float rdotl = saturate(dot(reflectDirWS, dirWS));
				float specW = pow(max(rdotl, 1e-5), specExp) * ndotl;
				specRadSum += rad * specW;
				specOccSum += (1.0 - trans) * specW;
				specWeightSum += specW;
			}
		}
	}

	RadianceCascades::EnforceL1SHRealizability(shY, coCgSum, normalWS);

	const float rawOcclusion = 1.0 - saturate(aoVisSum / max(aoWeightSum, 1e-4));
	const float depthFade = (1.0 - RadianceCascades::GetDepthFade(linZ)) * probeConfidence;

	float resolvedAo = RadianceCascades::ApplyAOPower(rawOcclusion * depthFade);
	float4 resolvedY = shY * depthFade;
	float2 resolvedCoCg = coCgSum * depthFade;

	// High-frequency glossy specular excess over the low-frequency L1 SH lobe already evaluated in SampleSSGISpecular.
	float4 resolvedSpec = 0.0;
	if (EnableSpecularGI != 0u && specWeightSum > 1e-5) {
		const float glossyFactor = smoothstep(0.75, 0.15, roughness);
		if (glossyFactor > 1e-3) {
			const float3 dirSpecRad = specRadSum / specWeightSum;
			const sh2 specLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, viewDirWS, roughness);
			const float shSpecY = SphericalHarmonics::FuncProductIntegral(shY, specLobe);
			const float3 shSpecRGB = max(0.0, Color::YCoCgToRGB(float3(shSpecY, coCgSum * Math::INV_PI)));

			const float3 specExcess = max(dirSpecRad - shSpecRGB, 0.0) * (SpecularStrength * glossyFactor * depthFade);
			const float dirSpecOcc = specOccSum / specWeightSum;
			const float occExcess = saturate(dirSpecOcc - rawOcclusion) * (0.5 * glossyFactor * depthFade);
			resolvedSpec = float4(RadianceCascades::CompressRadiance(specExcess), occExcess);
		}
	}

	OutAo[dtid] = saturate(RadianceCascades::SanitizeFloat(resolvedAo));
	OutIlY[dtid] = RadianceCascades::SanitizeFloat4(resolvedY);
	OutIlCoCg[dtid] = RadianceCascades::SanitizeFloat2(resolvedCoCg);
	OutSpecular[dtid] = RadianceCascades::SanitizeFloat4(max(resolvedSpec, 0.0));
}
