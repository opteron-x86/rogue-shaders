#ifndef __WATER_CAUSTICS_HLSLI__
#define __WATER_CAUSTICS_HLSLI__

// Shared WaterEffects SRV bindings (zero register collisions across Water, Lighting, RunGrass, and DeferredCompositeCS):
//   t58 = WaterSWENormals (R16G16B16A16_FLOAT: xy = wave slope, z = height, w = curl/foam mask)
//   t59 = WaterSWEParams  (1-element StructuredBuffer<SWEParams>)
//   t65 = WaterCaustics   (legacy tileable watercaustics.dds)

namespace WaterEffects
{
	/** @brief Mirrors WaterEffectsSim::SWEParamsGPU in src/Features/WaterEffects/ShallowWaterSim.h. */
	struct SWEParams
	{
		float2 worldOriginXY;
		float invWorldExtent;
		float gridResolution;

		float rippleStrength;
		float causticsIntensity;
		float causticsDispersion;
		float causticsMaxDepth;

		float waterHeightCameraRel;
		float simTime;
		uint flags;
		float windSpeed;

		float2 windDirXY;
		float rainIntensity;
		float waterClarity;
	};

	static const uint SWE_FLAG_ENABLED = 1u << 0;
	static const uint SWE_FLAG_CAUSTICS_ENABLED = 1u << 1;
	static const uint SWE_FLAG_CAMERA_UNDERWATER = 1u << 2;
	static const uint SWE_FLAG_IN_INTERIOR = 1u << 3;
	static const uint SWE_FLAG_WATER_OPTICS = 1u << 4;
	static const uint SWE_FLAG_CURRENT_DETAIL = 1u << 5;
}

Texture2D<float4> WaterSWENormals : register(t58);
StructuredBuffer<WaterEffects::SWEParams> WaterSWEParams : register(t59);
Texture2D<float4> WaterCaustics : register(t65);

namespace WaterEffects
{
	/**
	 * @brief Samples the camera-snapped SWE normal/height/foam map at a camera-relative world position.
	 *
	 * Clamps UVs by half a texel so linear-wrap and linear-clamp samplers produce identical results
	 * with zero wrap seams, and fades smoothly to zero before the grid border.
	 */
	float4 SampleSWEField(float3 cameraRelWorldPos, SamplerState linearSamp, out float edgeFade)
	{
		edgeFade = 0.0;
		SWEParams p = WaterSWEParams[0];
		if ((p.flags & SWE_FLAG_ENABLED) == 0u || p.gridResolution < 16.0 || p.invWorldExtent <= 0.0)
			return float4(0.0, 0.0, 0.0, 0.0);

		float2 absWorldXY = cameraRelWorldPos.xy + FrameBuffer::CameraPosAdjust.xy;
		float2 uv = (absWorldXY - p.worldOriginXY) * p.invWorldExtent;
		if (any(uv <= 0.0) || any(uv >= 1.0))
			return float4(0.0, 0.0, 0.0, 0.0);

		float border = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
		edgeFade = smoothstep(0.02, 0.14, border);
		if (edgeFade <= 0.0)
			return float4(0.0, 0.0, 0.0, 0.0);

		float halfTexel = 0.5 / p.gridResolution;
		float2 clampedUV = clamp(uv, halfTexel.xx, (1.0 - halfTexel).xx);
		float4 s = WaterSWENormals.SampleLevel(linearSamp, clampedUV, 0);
		return all(isfinite(s)) ? (s * edgeFade) : float4(0.0, 0.0, 0.0, 0.0);
	}

	/**
	 * @brief Computes a world-space SWE wave normal from the simulated slope field for Water.hlsl blending.
	 */
	float3 GetSWEPerturbationNormal(float3 cameraRelWorldPos, SamplerState linearSamp, out float foamMask, out float sweHeight)
	{
		float edgeFade = 0.0;
		float4 swe = SampleSWEField(cameraRelWorldPos, linearSamp, edgeFade);
		foamMask = swe.w;
		sweHeight = swe.z;

		float2 slope = swe.xy;
		float lenSq = dot(slope, slope);
		if (lenSq < 1e-8)
			return float3(0.0, 0.0, 1.0);

		float z = sqrt(max(1.0 - min(lenSq, 0.85), 0.15));
		return normalize(float3(slope.x, slope.y, z));
	}

	/**
	 * @brief Analytical multi-directional capillary/gravity wave normal for underwater caustic projection
	 * when the water surface normal is not directly available (e.g. underwater camera in DeferredCompositeCS).
	 */
	float3 EvaluateProceduralWaterNormal(float2 absWorldXY, float simTime, float2 windDir, float windSpeed)
	{
		float2 drift = windDir * (simTime * (14.0 + windSpeed * 22.0));
		float2 p = absWorldXY * 0.022 - drift * 0.022;

		float2 grad = float2(0.0, 0.0);
		// 4 non-orthogonal golden-angle wave trains for isotropic, tile-free ripples
		float2 d0 = float2(0.9239, 0.3827);
		float2 d1 = float2(-0.5556, 0.8315);
		float2 d2 = float2(-0.8819, -0.4714);
		float2 d3 = float2(0.3214, -0.9469);

		grad += d0 * cos(dot(p, d0) * 1.15 + simTime * 1.95) * 0.14;
		grad += d1 * cos(dot(p, d1) * 1.63 - simTime * 2.41 + 1.3) * 0.11;
		grad += d2 * cos(dot(p, d2) * 2.31 + simTime * 3.12 + 2.7) * 0.08;
		grad += d3 * cos(dot(p, d3) * 3.17 - simTime * 3.74 + 4.1) * 0.06;

		return normalize(float3(-grad.x, -grad.y, 1.0));
	}

	float2 CausticHash22(float2 p)
	{
		float3 p3 = frac(float3(p.xyx) * float3(0.1031, 0.1030, 0.0973));
		p3 += dot(p3, p3.yzx + 33.33);
		return frac((p3.xx + p3.yz) * p3.zy);
	}

	/**
	 * @brief Smooth animated Voronoi ridge caustic pattern evaluated at a Snell-refracted surface position.
	 * Returns sharp luminous caustic web filaments in [0, ~2.5] with zero tiling seams.
	 */
	float3 EvaluateVoronoiCausticOctave(float2 uv, float phase, float2 offsetR, float2 offsetB)
	{
		float2 n = floor(uv);
		float2 f = frac(uv);

		float3 minDist1 = 8.0;
		float3 minDist2 = 8.0;

		[unroll] for (int j = -1; j <= 1; ++j)
		{
			[unroll] for (int i = -1; i <= 1; ++i)
			{
				float2 g = float2(float(i), float(j));
				float2 h = CausticHash22(n + g);
				float2 o = 0.5 + 0.42 * sin(phase + 6.2831853 * h);
				float2 r = g + o - f;
				// The three transmitted rays are close enough to use one
				// animated lattice. Only the distances vary per channel.
				float3 d = float3(dot(r - offsetR, r - offsetR), dot(r, r), dot(r - offsetB, r - offsetB));
				minDist2 = min(minDist2, max(d, minDist1));
				minDist1 = min(minDist1, d);
			}
		}

		float3 edge = sqrt(minDist2) - sqrt(minDist1);
		float3 ridge = saturate(1.0 - edge * 2.35);
		return ridge * ridge * (0.4 + 1.6 * ridge);
	}

	float EvaluateVoronoiCausticOctave(float2 uv, float phase)
	{
		return EvaluateVoronoiCausticOctave(uv, phase, 0.0.xx, 0.0.xx).g;
	}

	/**
	 * @brief Evaluates the discrete SWE ray-convergence Jacobian at an absolute world XY surface point.
	 * Negative divergence of refracted ray tangents focuses light into bright caustic rings.
	 */
	float EvaluateSWECausticJacobian(float2 absSurfaceXY, float waterDepth, float eta, SWEParams p, SamplerState linearSamp)
	{
		if ((p.flags & SWE_FLAG_ENABLED) == 0u || p.gridResolution < 16.0 || p.invWorldExtent <= 0.0)
			return 1.0;

		float2 uv = (absSurfaceXY - p.worldOriginXY) * p.invWorldExtent;
		if (any(uv <= 0.02) || any(uv >= 0.98))
			return 1.0;

		float border = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
		float fade = smoothstep(0.02, 0.14, border);
		if (fade <= 0.0)
			return 1.0;

		float texel = 1.0 / p.gridResolution;
		float halfTexel = 0.5 * texel;
		float2 uvC = clamp(uv, halfTexel.xx, (1.0 - halfTexel).xx);

		float2 sL = WaterSWENormals.SampleLevel(linearSamp, clamp(uvC - float2(texel, 0.0), halfTexel.xx, (1.0 - halfTexel).xx), 0).xy;
		float2 sR = WaterSWENormals.SampleLevel(linearSamp, clamp(uvC + float2(texel, 0.0), halfTexel.xx, (1.0 - halfTexel).xx), 0).xy;
		float2 sD = WaterSWENormals.SampleLevel(linearSamp, clamp(uvC - float2(0.0, texel), halfTexel.xx, (1.0 - halfTexel).xx), 0).xy;
		float2 sU = WaterSWENormals.SampleLevel(linearSamp, clamp(uvC + float2(0.0, texel), halfTexel.xx, (1.0 - halfTexel).xx), 0).xy;

		// Divergence of refracted horizontal ray offset scales with (1 - eta) * depth * div(slope).
		float divSlope = (sR.x - sL.x) + (sU.y - sD.y);
		float focusScale = (1.0 - eta) * saturate(waterDepth / 180.0) * 1.45 * fade;
		float jacobian = max(1.0 + divSlope * focusScale, 0.32);
		return clamp(rcp(jacobian), 0.55, 2.8);
	}

	/**
	 * @brief Computes physically grounded Snell-refracted RGB chromatic underwater caustics.
	 *
	 * Refracts the directional sun/moon ray through the combined water + SWE surface normal for R, G, and B
	 * indices of refraction, back-projects onto the water plane at depth `waterDepth`, combines the real-time
	 * SWE Jacobian ray-focusing with a dual-octave refracted Voronoi caustic web, and attenuates via
	 * Beer-Lambert spectral absorption, shallow fade-in, deep fade-out, and distance fade.
	 *
	 * @param bedPosCameraRel   Camera-relative world position of the submerged surface point.
	 * @param bedNormalWS       World-space geometric/shading normal of the submerged surface.
	 * @param waterNormalWS     World-space normal of the water surface (ambient + SWE ripples).
	 * @param waterDepth        Vertical depth below the water surface in Skyrim game units.
	 * @param lightDir          Normalized direction toward the directional sun/moon light.
	 * @param linearSamp        Linear sampler for SWE normal lookup.
	 * @param surfaceOptics     Use measured RGB indices and a shared caustic lattice for the outdoor surface.
	 * @return Additive RGB caustic irradiance multiplier (linear space, >= 0).
	 */
	float3 EvaluateSnellCaustics(
		float3 bedPosCameraRel,
		float3 bedNormalWS,
		float3 waterNormalWS,
		float waterDepth,
		float3 lightDir,
		SamplerState linearSamp,
		bool surfaceOptics = false)
	{
		SWEParams p = WaterSWEParams[0];
		if ((p.flags & SWE_FLAG_CAUSTICS_ENABLED) == 0u || p.causticsIntensity <= 1e-4)
			return float3(0.0, 0.0, 0.0);

		if (waterDepth <= 0.25 || waterDepth >= p.causticsMaxDepth)
			return float3(0.0, 0.0, 0.0);

		float camDist = length(bedPosCameraRel);
		float distFade = 1.0 - smoothstep(1400.0, 3200.0, camDist);
		if (distFade <= 0.0)
			return float3(0.0, 0.0, 0.0);

		// Ensure upward-facing light direction and smooth horizon fade.
		float lightLenSq = dot(lightDir, lightDir);
		if (lightLenSq < 1e-6)
			return float3(0.0, 0.0, 0.0);
		float3 L = lightDir * rsqrt(lightLenSq);
		float sunElevFade = smoothstep(0.04, 0.22, L.z);
		if (sunElevFade <= 0.0)
			return float3(0.0, 0.0, 0.0);

		float bedNormalLenSq = dot(bedNormalWS, bedNormalWS);
		if (bedNormalLenSq < 1e-6)
			return float3(0.0, 0.0, 0.0);
		float3 bedN = bedNormalWS * rsqrt(bedNormalLenSq);

		// Smooth shallow fade-in and deep fade-out to avoid shoreline/bottom pops.
		float shallowFade = smoothstep(0.0, 22.0, waterDepth);
		float deepFade = 1.0 - smoothstep(p.causticsMaxDepth * 0.55, p.causticsMaxDepth, waterDepth);
		float depthEnvelope = shallowFade * deepFade;
		if (depthEnvelope <= 0.0)
			return float3(0.0, 0.0, 0.0);

		// Air-to-water refractive indices with subtle RGB chromatic dispersion.
		float disp = saturate(p.causticsDispersion * 0.3333) * 3.0;
		// Relative refractive indices of water at 20 C for 650, 550 and
		// 450 nm, from Daimon & Masumura (2007). Zero dispersion is achromatic.
		const float etaG = surfaceOptics ? 1.0 / 1.33468 : 1.0 / 1.333;
		const float etaR = surfaceOptics ? lerp(etaG, 1.0 / 1.33167, disp) : etaG * (1.0 + 0.013 * disp);
		const float etaB = surfaceOptics ? lerp(etaG, 1.0 / 1.33961, disp) : etaG * (1.0 - 0.015 * disp);

		float3 N = normalize(float3(waterNormalWS.xy, max(waterNormalWS.z, 0.25)));
		float3 incident = -L;

		float3 refrR = refract(incident, N, etaR);
		float3 refrG = refract(incident, N, etaG);
		float3 refrB = refract(incident, N, etaB);
		if (dot(refrR, refrR) < 1e-4)
			refrR = incident;
		if (dot(refrG, refrG) < 1e-4)
			refrG = incident;
		if (dot(refrB, refrB) < 1e-4)
			refrB = incident;

		// Only illuminate submerged geometry facing the refracted sunlight.
		float bedNdotL = saturate(dot(bedN, -refrG));
		if (bedNdotL <= 0.0)
			return float3(0.0, 0.0, 0.0);

		// Back-project refracted RGB rays from the bed up to the water plane.
		float2 bedAbsXY = bedPosCameraRel.xy + FrameBuffer::CameraPosAdjust.xy;
		float clampedDepth = min(waterDepth, 320.0);
		float2 surfR = bedAbsXY - refrR.xy * (clampedDepth / max(-refrR.z, 0.28));
		float2 surfG = bedAbsXY - refrG.xy * (clampedDepth / max(-refrG.z, 0.28));
		float2 surfB = bedAbsXY - refrB.xy * (clampedDepth / max(-refrB.z, 0.28));

		// Subtle refractive normal deflection amplifies chromatic caustic separation in rippling water.
		float dispDeflect = surfaceOptics ? 0.0 : clampedDepth * 0.14 * disp;
		surfR += N.xy * (dispDeflect * 0.65);
		surfB -= N.xy * (dispDeflect * 0.85);

		float2 windScroll = p.windDirXY * (p.simTime * (8.0 + p.windSpeed * 14.0));
		float phaseHi = p.simTime * 1.45;
		float phaseLo = p.simTime * 0.85;

		// Dual-octave refracted Voronoi caustic web (high-freq crisp in shallows, softer at depth).
		const float freqHi = 0.0145;
		const float freqLo = 0.0072;
		float hiOctaveWeight = 1.0 - saturate(waterDepth / 260.0);

		float3 causticPattern;
		[branch] if (surfaceOptics)
		{
			float2 offsetR = surfR - surfG;
			float2 offsetB = surfB - surfG;
			float3 hi = EvaluateVoronoiCausticOctave((surfG - windScroll) * freqHi, phaseHi, offsetR * freqHi, offsetB * freqHi);
			float3 lo = EvaluateVoronoiCausticOctave((surfG + windScroll * 0.5) * freqLo, phaseLo, offsetR * freqLo, offsetB * freqLo);
			// The broad wake focus is common to all wavelengths.
			float focus = EvaluateSWECausticJacobian(surfG, waterDepth, etaG, p, linearSamp);
			causticPattern = (hi * hiOctaveWeight + lo * (1.0 - 0.35 * hiOctaveWeight)) * focus + max(focus - 1.0, 0.0) * 0.75;
		}
		else
		{
			float cR = EvaluateVoronoiCausticOctave((surfR - windScroll) * freqHi, phaseHi) * hiOctaveWeight +
			           EvaluateVoronoiCausticOctave((surfR + windScroll * 0.5) * freqLo, phaseLo) * (1.0 - 0.35 * hiOctaveWeight);
			float cG = EvaluateVoronoiCausticOctave((surfG - windScroll) * freqHi, phaseHi) * hiOctaveWeight +
			           EvaluateVoronoiCausticOctave((surfG + windScroll * 0.5) * freqLo, phaseLo) * (1.0 - 0.35 * hiOctaveWeight);
			float cB = EvaluateVoronoiCausticOctave((surfB - windScroll) * freqHi, phaseHi) * hiOctaveWeight +
			           EvaluateVoronoiCausticOctave((surfB + windScroll * 0.5) * freqLo, phaseLo) * (1.0 - 0.35 * hiOctaveWeight);

			// Modulate by real-time SWE Jacobian ray-convergence for live ripple-focused caustics!
			float sweJacR = EvaluateSWECausticJacobian(surfR, waterDepth, etaR, p, linearSamp);
			float sweJacG = EvaluateSWECausticJacobian(surfG, waterDepth, etaG, p, linearSamp);
			float sweJacB = EvaluateSWECausticJacobian(surfB, waterDepth, etaB, p, linearSamp);

			float3 sweBoost = max(float3(sweJacR, sweJacG, sweJacB) - 1.0, 0.0);
			causticPattern = float3(cR, cG, cB) * float3(sweJacR, sweJacG, sweJacB) + sweBoost * 0.75;
		}

		// Beer-Lambert spectral absorption in liquid water (red attenuates fastest, blue deepest).
		float3 beerLambert = exp(-waterDepth * float3(0.0042, 0.0017, 0.0010));

		return causticPattern * beerLambert * (depthEnvelope * distFade * sunElevFade * bedNdotL * p.causticsIntensity);
	}

#if defined(PSHADER)
	/** @brief Panned caustics UV, unwrapped; wrap it with WrapCausticsUV before sampling. */
	float2 PanCausticsUV(float2 uv, float speed, float tiling)
	{
		return (float2(1, 0) * SharedData::Timer * speed) + (uv * tiling);
	}

	/**
	 * @brief frac() with the integer part taken from the quad's top-left pixel.
	 * The UV stays continuous inside each 2x2 quad, so implicit derivatives see no wrap seam.
	 */
	float4 WrapCausticsUV(float4 uv, float2 quadPixel)
	{
		return uv - Math::QuadReadTopLeft(floor(uv), quadPixel);
	}

	float SampleCaustics(float2 uv)
	{
		return WaterCaustics.SampleBias(SampColorSampler, uv, SharedData::MipBias).x;
	}

	// Approximate wavelength-dependent refraction by offsetting red/blue around green.
	float3 SampleCausticsDispersion(float2 uv, float2 dispersionOffset)
	{
		float center = SampleCaustics(uv);
		float3 dispersed = float3(
			SampleCaustics(uv - dispersionOffset * 0.75),
			center,
			SampleCaustics(uv + dispersionOffset));
		return lerp(center.xxx, dispersed, 0.5);
	}

	/**
	 * @brief Legacy directional-light caustics hook for Lighting.hlsl and RunGrass.hlsl.
	 *
	 * When real-time Snell-refracted caustics are active, Water.hlsl (above water) and
	 * DeferredCompositeCS.hlsl (underwater) project unified chromatic caustics without double-applying
	 * the legacy panning texture. When disabled or uninitialized, preserves clean passthrough/fallback.
	 *
	 * @param waterData     Water height and tint from SharedData::GetWaterData.
	 * @param worldPosition Camera-relative world position.
	 * @param pixelPos      SV_Position.xy.
	 */
	float3 ComputeCaustics(float4 waterData, float3 worldPosition, float2 pixelPos)
	{
		SWEParams p = WaterSWEParams[0];
		if (p.gridResolution >= 16.0) {
			// Snell-refracted caustics are projected in Water.hlsl & DeferredCompositeCS.hlsl (or disabled by user).
			return 1.0.xxx;
		}

		float3 result = 1.0.xxx;
		float causticsDistToWater = waterData.w - worldPosition.z;
		float shoreFactorCaustics = saturate(causticsDistToWater / 64.0);

		// Wrapped before the branch, since QuadReadTopLeft needs the whole quad active.
		float2 quadPixel = Math::QuadPixel(pixelPos);
		float2 causticsUV = (worldPosition.xy + FrameBuffer::CameraPosAdjust.xy) * 0.005;
		float4 causticsHighUV = WrapCausticsUV(float4(PanCausticsUV(causticsUV, 0.5 * 0.2, 1.0), PanCausticsUV(causticsUV, 1.0 * 0.2, -0.5)), quadPixel);
		causticsUV *= 0.5;
		float4 causticsLowUV = WrapCausticsUV(float4(PanCausticsUV(causticsUV, 0.5 * 0.1, 1.0), PanCausticsUV(causticsUV, 1.0 * 0.1, -0.5)), quadPixel);

		// Quads that diverge here sit at the shoreline, where shoreFactorCaustics is near 0 and hides the samples.
		if (shoreFactorCaustics > 0.0) {
			float causticsFade = 1.0 - saturate(causticsDistToWater / 1024.0);
			causticsFade *= causticsFade;

			float2 dispersionOffset = float2(0.6, 0.8) * (0.025 * shoreFactorCaustics * saturate(causticsDistToWater / 256.0));

			const float3 causticsHigh =
				(causticsFade > 0.0) ? (min(SampleCausticsDispersion(causticsHighUV.xy, dispersionOffset), SampleCausticsDispersion(causticsHighUV.zw, dispersionOffset)) * 4.0) : 1.0.xxx;

			dispersionOffset *= 0.5;

			const float3 causticsLow =
				(causticsFade < 1.0) ? (min(SampleCausticsDispersion(causticsLowUV.xy, dispersionOffset), SampleCausticsDispersion(causticsLowUV.zw, dispersionOffset)) * 4.0) : 1.0.xxx;

			const float3 caustics = lerp(causticsLow, causticsHigh, causticsFade);
			result = lerp(1.0.xxx, caustics, shoreFactorCaustics);
		}

		return result;
	}
#endif  // PSHADER
}

#endif  // __WATER_CAUSTICS_HLSLI__
