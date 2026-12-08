// Final Resolve Pass (DX11 SM 5.0).
//
// Integrates Cascade 0's merged direction-first octahedral probes into DeferredCompositeCS's
// unified t10-t13 GI contract:
//   u0 (t10): Directional Ambient Occlusion (R8_UNORM, 0 = unoccluded, 1 = occluded)
//   u1 (t11): L1 Spherical Harmonics indirect luminance Y (R16G16B16A16_FLOAT)
//   u2 (t12): Indirect chrominance CoCg (R16G16_FLOAT)
//   u3 (t13): High-frequency glossy specular excess rgb + specular occlusion excess a (R16G16B16A16_FLOAT)
//   u4:       Linear depth history for optional low-weight temporal stabilization (R16_FLOAT)

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> Cascade0Merged : register(t0);
Texture2D<float> Cascade0ProbeDepth : register(t1);
Texture2D<float> DepthTexture : register(t2);
Texture2D<unorm float3> NormalRoughnessTexture : register(t3);
Texture2D<float2> MotionVectorTexture : register(t4);
Texture2D<unorm float> PrevAoTexture : register(t5);
Texture2D<float4> PrevIlYTexture : register(t6);
Texture2D<float2> PrevIlCoCgTexture : register(t7);
Texture2D<float4> PrevSpecularTexture : register(t8);
Texture2D<float> PrevDepthTexture : register(t9);

RWTexture2D<unorm float> OutAo : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<float> OutCurrentDepth : register(u4);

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
	OutCurrentDepth[dtid] = linZ;

	if (linZ < RadianceCascades::kFirstPersonZ || linZ >= DepthFadeEnd) {
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		OutSpecular[dtid] = 0.0;
		return;
	}

	const float2 viewportUV = (float2(dtid) + 0.5) * RcpFrameDim;
	const float3 normalGloss = NormalRoughnessTexture.Load(int3(dtid, 0)).xyz;
	const float3 normalVS = GBuffer::DecodeNormal(normalGloss.xy);
	const float3 normalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float roughness = clamp(1.0 - normalGloss.z, 0.04, 1.0);

	const float3 worldPos = RadianceCascades::ReconstructWorldPos(viewportUV, stdDepth);
	const float3 viewDirWS = RadianceCascades::SafeNormalize(-worldPos, float3(0.0, 0.0, 1.0));
	const float3 reflectDirWS = reflect(-viewDirWS, normalWS);

	// Depth-aware 2x2 Cascade 0 probe gather weights.
	const float probeSpacing = float(max(BaseProbeSpacing, 1u));
	const float2 probeF = (float2(dtid) + 0.5) / probeSpacing - 0.5;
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

	uint2 probeCoords[4];
	float probeWeights[4];
	float weightSum = 0.0;

	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		int2 pc = clamp(baseProbe + offsets[k], int2(0, 0), maxProbe);
		probeCoords[k] = uint2(pc);

		float pStdZ = Cascade0ProbeDepth.Load(int3(pc, 0)).x;
		float depthW = 0.0;
		if (pStdZ < 1.0 - RadianceCascades::kSkyDepthEpsilon) {
			float pLinZ = RadianceCascades::StandardDepthToLinear(pStdZ);
			float relDiff = abs(linZ - pLinZ) / max(linZ, 1.0);
			depthW = exp(-relDiff * BilateralDepthSigma);
		}
		probeWeights[k] = bilinearW[k] * depthW;
		weightSum += probeWeights[k];
	}

	if (weightSum <= 1e-5) {
		weightSum = 0.0;
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			probeWeights[k] = bilinearW[k];
			weightSum += probeWeights[k];
		}
	}
	const float invWeightSum = rcp(max(weightSum, 1e-5));
	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		probeWeights[k] *= invWeightSum;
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
				sampleRT += Cascade0Merged.Load(int3(tileOrigin + probeCoords[k], 0)) * probeWeights[k];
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

	// Enforce physical L1 SH realizability (|L1| <= sqrt(3) * L0) so ZH3 hallucination never rings.
	shY.x = max(shY.x, 0.0);
	if (shY.x <= 1e-6) {
		shY = 0.0;
		coCgSum = 0.0;
	} else {
		float l1Norm = length(shY.yzw);
		float maxL1 = shY.x * 1.7320508;
		if (l1Norm > maxL1 && l1Norm > 1e-6) {
			shY.yzw *= (maxL1 / l1Norm);
		} else if (l1Norm <= 1e-5) {
			// Guard against normalize(0) NaN inside SphericalHarmonics::SHHallucinateZH3Irradiance.
			shY.yzw = SphericalHarmonics::Evaluate(normalWS).yzw * (1e-4 * shY.x);
		}
	}

	const float rawOcclusion = 1.0 - saturate(aoVisSum / max(aoWeightSum, 1e-4));
	const float depthFade = 1.0 - RadianceCascades::GetDepthFade(linZ);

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

	// Optional lightweight temporal stabilization (off by default at TemporalBlend == 0 for zero lag).
	[branch] if (TemporalBlend > 1e-3 && ResetHistory == 0u)
	{
		const float2 motionVec = MotionVectorTexture.Load(int3(dtid, 0)).xy;
		const float2 prevUV = viewportUV + motionVec;
		if (all(prevUV >= 0.0) && all(prevUV < 1.0)) {
			const float2 frameScale = FrameDim * RcpTexDim;
			const float2 prevTexUV = prevUV * frameScale;
			const int2 prevPx = clamp(int2(prevUV * FrameDim), int2(0, 0), max(int2(FrameDim) - 1, int2(0, 0)));
			const float prevLinZ = PrevDepthTexture.Load(int3(prevPx, 0)).x;
			const float relDepthDiff = abs(linZ - prevLinZ) / max(linZ, 1.0);

			if (prevLinZ > RadianceCascades::kFirstPersonZ && relDepthDiff < 0.08) {
				const float blend = TemporalBlend * (1.0 - saturate(relDepthDiff / 0.08));
				const float prevAo = PrevAoTexture.SampleLevel(SamplerLinearClamp, prevTexUV, 0).x;
				const float4 prevY = PrevIlYTexture.SampleLevel(SamplerLinearClamp, prevTexUV, 0);
				const float2 prevCoCg = PrevIlCoCgTexture.SampleLevel(SamplerLinearClamp, prevTexUV, 0);
				const float4 prevSpec = PrevSpecularTexture.SampleLevel(SamplerLinearClamp, prevTexUV, 0);

				resolvedAo = lerp(resolvedAo, prevAo, blend);
				resolvedY = lerp(resolvedY, prevY, blend);
				resolvedCoCg = lerp(resolvedCoCg, prevCoCg, blend);
				resolvedSpec = lerp(resolvedSpec, prevSpec, blend);
			}
		}
	}

	OutAo[dtid] = saturate(RadianceCascades::SanitizeFloat(resolvedAo));
	OutIlY[dtid] = RadianceCascades::SanitizeFloat4(resolvedY);
	OutIlCoCg[dtid] = RadianceCascades::SanitizeFloat2(resolvedCoCg);
	OutSpecular[dtid] = RadianceCascades::SanitizeFloat4(max(resolvedSpec, 0.0));
}
