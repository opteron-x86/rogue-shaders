// Final Single-Frame Resolve Pass (DX11 SM 5.0).
//
// Integrates Cascade 0's merged omnidirectional octahedral probes into DeferredCompositeCS's
// unified t10-t13 GI contract using depth-weighted bilateral probe interpolation (excluding sky
// probes without rejecting crossed foliage normals or attenuating fine grass/tree AO):
//   u0 (t10): Directional Ambient Occlusion (R8_UNORM, 0 = unoccluded, 1 = occluded)
//   u1 (t11): L1 Spherical Harmonics indirect luminance Y (R16G16B16A16_FLOAT)
//   u2 (t12): Indirect chrominance CoCg (R16G16_FLOAT)
//   u3 (t13): High-frequency glossy specular excess rgb + specular occlusion excess a (R16G16B16A16_FLOAT)
//   u4:       Packed surface history when the post pass is bypassed (R32_UINT)

#include "RadianceCascadesGI/Common.hlsli"

Texture2D<float4> Cascade0Merged : register(t0);
Texture2D<float> Cascade0ProbeDepth : register(t1);
Texture2D<float> DepthTexture : register(t2);
Texture2D<unorm float3> NormalRoughnessTexture : register(t3);

// The cache trains after composite, so its prediction belongs to the previous viewport.
Texture2D<float4> PredictedRadiance : register(t4);
Texture2D<float2> MotionVectorTexture : register(t5);
Texture2D<uint> PrevHistoryTexture : register(t6);
#ifdef RCGI_SEPARATE_AO
Texture2D<float> Cascade0MergedAo : register(t7);
#endif

RWTexture2D<unorm float> OutAo : register(u0);
RWTexture2D<float4> OutIlY : register(u1);
RWTexture2D<float2> OutIlCoCg : register(u2);
RWTexture2D<float4> OutSpecular : register(u3);
RWTexture2D<uint> OutHistory : register(u4);

float3 ReprojectBounce(uint2 pixel, float2 uv, float3 worldPos, float3 normalWS)
{
	const float2 motion = MotionVectorTexture.Load(int3(pixel, 0));
	const float2 prevUV = uv + motion;
	if (!RadianceCascades::IsFiniteFloat(motion.x) || !RadianceCascades::IsFiniteFloat(motion.y) ||
		any(prevUV < 0.0) || any(prevUV >= 1.0))
		return 0.0;

	const float3 prevWS = worldPos + FrameBuffer::CameraPosAdjust.xyz - FrameBuffer::CameraPreviousPosAdjust.xyz;
	const float prevDepth = mul(FrameBuffer::CameraPreviousViewProjUnjittered, float4(prevWS, 1.0)).w;
	const float2 prevPxF = prevUV * FrameDim - 0.5;
	const int2 prevBase = int2(floor(prevPxF));
	const float2 prevFrac = saturate(prevPxF - float2(prevBase));
	const int2 maxCoord = max(int2(FrameDim) - 1, int2(0, 0));
	const float w00 = (1.0 - prevFrac.x) * (1.0 - prevFrac.y);
	const float w10 = prevFrac.x * (1.0 - prevFrac.y);
	const float w01 = (1.0 - prevFrac.x) * prevFrac.y;
	const float w11 = prevFrac.x * prevFrac.y;
	const float confidence = saturate(
		w00 * RadianceCascades::HistoryConfidence(PrevHistoryTexture.Load(int3(clamp(prevBase + int2(0, 0), int2(0, 0), maxCoord), 0)), prevDepth, normalWS) +
		w10 * RadianceCascades::HistoryConfidence(PrevHistoryTexture.Load(int3(clamp(prevBase + int2(1, 0), int2(0, 0), maxCoord), 0)), prevDepth, normalWS) +
		w01 * RadianceCascades::HistoryConfidence(PrevHistoryTexture.Load(int3(clamp(prevBase + int2(0, 1), int2(0, 0), maxCoord), 0)), prevDepth, normalWS) +
		w11 * RadianceCascades::HistoryConfidence(PrevHistoryTexture.Load(int3(clamp(prevBase + int2(1, 1), int2(0, 0), maxCoord), 0)), prevDepth, normalWS));
	if (confidence <= 0.0)
		return 0.0;

	// NRC already premultiplies by its warm-up, distance and edge mask. Both
	// inference resolutions span the active viewport, including dynamic resolution.
	const float4 prediction = RadianceCascades::SanitizeFloat4(PredictedRadiance.SampleLevel(SamplerLinearClamp, prevUV, 0));
	const float3 bounce = clamp(prediction.rgb, 0.0, 1.25 * saturate(prediction.a));
	// Cap the diffuse return even for corrupt weights or very bright feedback
	// from kMAIN. 4 units of incident light * 0.28 average reflectance / pi.
	const float3 yCoCg = Color::RGBToYCoCg(bounce);
	return yCoCg * (confidence * min(1.0, 0.35 / max(yCoCg.x, 1e-5)));
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint2 activeDim = uint2(FrameDim);
	if (any(dtid >= activeDim))
		return;

	const float stdDepth = FrameBuffer::ToStandardDepth(DepthTexture.Load(int3(dtid, 0)).x);
	if (stdDepth >= 1.0 - RadianceCascades::kSkyDepthEpsilon) {
		if (WriteResolveHistory != 0u)
			OutHistory[dtid] = 0u;
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		if (RadianceCascades::GlossyEnabled())
			OutSpecular[dtid] = 0.0;
		return;
	}

	const float linZ = RadianceCascades::StandardDepthToLinear(stdDepth);

	if (linZ < RadianceCascades::kFirstPersonZ || linZ >= DepthFadeEnd) {
		if (WriteResolveHistory != 0u)
			OutHistory[dtid] = 0u;
		OutAo[dtid] = 0.0;
		OutIlY[dtid] = 0.0;
		OutIlCoCg[dtid] = 0.0;
		if (RadianceCascades::GlossyEnabled())
			OutSpecular[dtid] = 0.0;
		return;
	}

	const float2 viewportUV = (float2(dtid) + 0.5) * RcpFrameDim;
	const float3 normalGloss = NormalRoughnessTexture.Load(int3(dtid, 0)).xyz;
	const float3 normalVS = RadianceCascades::SafeNormalize(GBuffer::DecodeNormal(normalGloss.xy), float3(0.0, 0.0, -1.0));
	const float3 normalWS = RadianceCascades::SafeNormalize(mul(FrameBuffer::CameraViewInverse, float4(normalVS, 0.0)).xyz, float3(0.0, 0.0, 1.0));
	const float roughness = clamp(1.0 - normalGloss.z, 0.04, 1.0);

	const float3 worldPos = RadianceCascades::ReconstructWorldPos(viewportUV, stdDepth);
	const float3 viewDirWS = RadianceCascades::SafeNormalize(-worldPos, float3(0.0, 0.0, 1.0));
	const float3 reflectDirWS = reflect(-viewDirWS, normalWS);

	// Depth-aware 2x2 Cascade 0 probe gather aligned exactly to ComputeProbePixel centers.
	// Probes store the full 360-degree octahedral field and are integrated against the pixel's
	// own normalWS below, so we weight by depth similarity only (preserving full AO contrast on
	// crossed grass blades, pine fronds, and curved stone arches while blocking sky probe leaks).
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

	uint2 probeCoords[4];
	float probeWeights[4];
	float weightSum = 0.0;
	int bestLocalIdx = -1;
	float bestLocalRelDiff = 1e6;

	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		int2 pc = clamp(baseProbe + offsets[k], int2(0, 0), maxProbe);
		probeCoords[k] = uint2(pc);

		float pStdZ = Cascade0ProbeDepth.Load(int3(pc, 0)).x;
		float depthW = 0.0;
		if (pStdZ < 1.0 - RadianceCascades::kSkyDepthEpsilon) {
			float pLinZ = RadianceCascades::StandardDepthToLinear(pStdZ);
			float relDiff = abs(linZ - pLinZ) / max(linZ, 1.0);
			if (relDiff < bestLocalRelDiff) {
				bestLocalRelDiff = relDiff;
				bestLocalIdx = int(k);
			}
			depthW = exp(-relDiff * BilateralDepthSigma);
		}
		probeWeights[k] = bilinearW[k] * depthW;
		weightSum += probeWeights[k];
	}

	// If all 4 immediate probes landed on sky or across a deep silhouette jump, locate the nearest
	// depth-matched non-sky probe in the surrounding 4x4 ring so thin grass/tree tips keep full AO
	// without ever pulling sky background probes onto foreground silhouettes.
	[branch] if (weightSum <= 1e-5)
	{
		bool found = false;
		uint2 bestCoord = probeCoords[0];
		float bestRelDiff = 1e6;

		if (bestLocalIdx >= 0 && bestLocalRelDiff < 0.45) {
			bestCoord = probeCoords[bestLocalIdx];
			bestRelDiff = bestLocalRelDiff;
			found = true;
		} else {
			float bestScore = 0.0;
			[unroll] for (int oy = -1; oy <= 2; ++oy)
			{
				[unroll] for (int ox = -1; ox <= 2; ++ox)
				{
					if (ox >= 0 && ox <= 1 && oy >= 0 && oy <= 1)
						continue;

					int2 nc = clamp(baseProbe + int2(ox, oy), int2(0, 0), maxProbe);
					float nStdZ = Cascade0ProbeDepth.Load(int3(nc, 0)).x;
					if (nStdZ >= 1.0 - RadianceCascades::kSkyDepthEpsilon)
						continue;

					float nLinZ = RadianceCascades::StandardDepthToLinear(nStdZ);
					float relDiff = abs(linZ - nLinZ) / max(linZ, 1.0);
					if (relDiff < 0.45) {
						float2 d = float2(ox, oy) - fracProbe;
						float score = exp(-relDiff * 6.0) * rcp(1.0 + 0.5 * dot(d, d));
						if (score > bestScore) {
							bestScore = score;
							bestRelDiff = relDiff;
							bestCoord = uint2(nc);
							found = true;
						}
					}
				}
			}

			// Final fallback: reuse the closest non-sky immediate probe rather than zeroing out foliage AO.
			if (!found && bestLocalIdx >= 0) {
				bestCoord = probeCoords[bestLocalIdx];
				found = true;
			}
		}

		if (!found) {
			if (WriteResolveHistory != 0u)
				OutHistory[dtid] = 0u;
			OutAo[dtid] = 0.0;
			OutIlY[dtid] = 0.0;
			OutIlCoCg[dtid] = 0.0;
			if (RadianceCascades::GlossyEnabled())
				OutSpecular[dtid] = 0.0;
			return;
		}

		probeCoords[0] = bestCoord;
		probeWeights[0] = 1.0;
		probeWeights[1] = 0.0;
		probeWeights[2] = 0.0;
		probeWeights[3] = 0.0;
	}
	else
	{
		const float invWeightSum = rcp(max(weightSum, 1e-5));
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			probeWeights[k] *= invWeightSum;
		}
	}

#ifndef RCGI_REFERENCE_RESOLVE
	// Factor the normalized 2x2 spatial weights into one hardware bilinear
	// sample and, on a depth edge, one corner. Subtracting det(W) / W11
	// from W00 makes det(W) zero. Choose the larger opposite entry to keep
	// the correction nonnegative and at most 1/2. Reuse the split for all directions.
	const float4 weights = float4(probeWeights[0], probeWeights[1], probeWeights[2], probeWeights[3]);
	const float det = weights.x * weights.w - weights.y * weights.z;
	const float2 diagonal = det >= 0.0 ? weights.xw : weights.yz;
	const float cornerW = abs(det) / max(max(diagonal.x, diagonal.y), 1e-6);
	const bool bottom = diagonal.x > diagonal.y;
	const float2 corner = float2((det >= 0.0) == bottom, bottom);
	const float2 fraction = saturate((float2(weights.y + weights.w, weights.z + weights.w) - cornerW * corner) / (1.0 - cornerW));
	const float2 probeUV = lerp(float2(probeCoords[0]), float2(probeCoords[3]), fraction) + 0.5;
	const uint2 extraProbe = uint2(lerp(float2(probeCoords[0]), float2(probeCoords[3]), corner));
#endif

	// Integrate Cascade 0 angular probes into L1 SH Y, CoCg, Directional AO, and Glossy Specular.
	// Only cascade zero reaches this pass. A constant bound lets the driver
	// fold the octahedral directions without forcing a large unrolled shader.
#ifdef RCGI_BASE_ANGULAR_RES
	const uint angRes = RCGI_BASE_ANGULAR_RES;
#else
	const uint angRes = max(AngularRes, 2u);
#endif
	const float invAngRes = rcp(float(angRes));

	const float specAlpha = roughness * roughness;
	const float specExp = clamp(2.0 / max(specAlpha * specAlpha, 1e-3) - 2.0, 2.0, 64.0);

	sh2 shY = SphericalHarmonics::Zero();
	float3 diffuseSum = 0.0;
	float cosineSum = 0.0;
	float aoVisSum = 0.0;
#ifdef RCGI_SEPARATE_AO
	float transportVisSum = 0.0;
#endif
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
#ifdef RCGI_SEPARATE_AO
			float aoTrans = 0.0;
#endif
#ifdef RCGI_REFERENCE_RESOLVE
			float4 sampleRT = 0.0;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				if (probeWeights[k] > 1e-5) {
					const int3 coord = int3(tileOrigin + probeCoords[k], 0);
					sampleRT += Cascade0Merged.Load(coord) * probeWeights[k];
#	ifdef RCGI_SEPARATE_AO
					aoTrans += Cascade0MergedAo.Load(coord) * probeWeights[k];
#	endif
				}
			}
#else
			const float2 atlasUV = (float2(tileOrigin) + probeUV) * RcpAtlasTexDim;
			float4 sampleRT = Cascade0Merged.SampleLevel(SamplerLinearClamp, atlasUV, 0);
#	ifdef RCGI_SEPARATE_AO
			aoTrans = Cascade0MergedAo.SampleLevel(SamplerLinearClamp, atlasUV, 0);
#	endif
			[branch] if (cornerW > 1e-5)
			{
				const float4 correction = Cascade0Merged.Load(int3(tileOrigin + extraProbe, 0));
				sampleRT = lerp(sampleRT, correction, cornerW);
#	ifdef RCGI_SEPARATE_AO
				aoTrans = lerp(aoTrans, Cascade0MergedAo.Load(int3(tileOrigin + extraProbe, 0)), cornerW);
#	endif
			}
#endif

			const float3 rad = max(sampleRT.rgb, 0.0) * hemiMask;
			const float ndotl = saturate(ndotlRaw);
#ifdef RCGI_SEPARATE_AO
			transportVisSum += saturate(sampleRT.a) * ndotl;
			aoTrans = saturate(aoTrans);
#else
			const float aoTrans = saturate(sampleRT.a);
#endif

			const float3 yCoCg = Color::RGBToYCoCg(rad);
			shY += SphericalHarmonics::Evaluate(dirWS) * yCoCg.x;
			diffuseSum += yCoCg * ndotl;
			cosineSum += hemiMask * ndotl;

			aoVisSum += aoTrans * ndotl;
			aoWeightSum += ndotl;

			if (RadianceCascades::GlossyEnabled()) {
				float rdotl = saturate(dot(reflectDirWS, dirWS));
				float specW = pow(max(rdotl, 1e-5), specExp) * ndotl;
				specRadSum += rad * specW;
				specOccSum += (1.0 - aoTrans) * specW;
				specWeightSum += specW;
			}
		}
	}

	// Use one normalized cosine integral for all three channels. Keep the angular
	// distribution of the SH coefficients for low-frequency specular, scaling the
	// entire lobe so the deferred decoder returns the same Y as the direct integral.
	const float rawOcclusion = 1.0 - saturate(aoVisSum / max(aoWeightSum, 1e-4));
	float3 diffuse = diffuseSum / max(cosineSum, 1e-5);
	[branch] if (NRCStrength > 0.001f)
	{
		// Only fill the luminance shortfall in directions that transmitted
		// through the hierarchy. Never add a second copy of resolved lighting.
		const float3 bounce = ReprojectBounce(dtid, viewportUV, worldPos, normalWS);
		const float shortfall = saturate((bounce.x - diffuse.x) / max(bounce.x, 1e-5));
		const float environment = (SharedData::InInterior || SharedData::HideSky) ? 1.0 : 0.35;
#ifdef RCGI_SEPARATE_AO
		const float transportOcc = 1.0 - saturate(transportVisSum / max(aoWeightSum, 1e-4));
#else
		const float transportOcc = rawOcclusion;
#endif
		const float3 fill = bounce * (shortfall * (1.0 - transportOcc) * environment * saturate(GIStrength) * NRCStrength);
		diffuse += fill;
		// An ambient prediction has no preferred direction. Add just the DC
		// coefficient for half the sphere before normalizing the SH lobe.
		shY.x += 0.28209479 * (0.5 * float(angRes * angRes)) * fill.x;
	}

	float2 coCgSum = diffuse.yz * GISaturation;
	RadianceCascades::EnforceL1SHRealizability(shY, coCgSum, normalWS);
	if (diffuse.x > 1e-6 && shY.x > 1e-6) {
		const float decoded = SphericalHarmonics::SHHallucinateZH3Irradiance(shY, normalWS);
		shY *= diffuse.x / max(decoded, 1e-6);
	} else {
		shY = SphericalHarmonics::Zero();
		coCgSum = 0.0;
	}

	const float depthFade = 1.0 - RadianceCascades::GetDepthFade(linZ);

	float resolvedAo = RadianceCascades::ApplyAOPower(rawOcclusion * depthFade);
	float4 resolvedY = shY * depthFade;
	float2 resolvedCoCg = coCgSum * depthFade;

	// High-frequency glossy specular excess over the low-frequency L1 SH lobe already evaluated in SampleSSGISpecular.
	float4 resolvedSpec = 0.0;
	if (RadianceCascades::GlossyEnabled() && specWeightSum > 1e-5) {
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
	if (RadianceCascades::GlossyEnabled())
		OutSpecular[dtid] = RadianceCascades::SanitizeFloat4(max(resolvedSpec, 0.0));
	if (WriteResolveHistory != 0u)
		OutHistory[dtid] = RadianceCascades::PackHistory(linZ, normalWS, 1.0);
}
