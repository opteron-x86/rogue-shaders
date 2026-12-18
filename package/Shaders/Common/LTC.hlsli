#ifndef __LTC_DEPENDENCY_HLSL__
#define __LTC_DEPENDENCY_HLSL__

#include "Common/Math.hlsli"

/**
 * @namespace LTC
 * @brief Specular lighting for spherical emitters using Linearly Transformed Cosines
 * (Heitz et al. 2016 / Hill & Heitz 2017) and precomputed 64x64 GGX Smith-Joint LUTs.
 *   - LTC_Mat (R16G16B16A16_FLOAT): inverse LTC matrix entries (m00, m02, m20, m22) normalized so m11 = 1
 *   - LTC_Amp (R16G16_FLOAT):       GGX directional albedo norm (x) and Schlick Fresnel term (y)
 */
namespace LTC
{
	static const float LUT_SIZE = 64.0;
	static const float LUT_SCALE = (LUT_SIZE - 1.0) / LUT_SIZE;
	static const float LUT_BIAS = 0.5 / LUT_SIZE;

	float3 SafeNormalize(float3 v)
	{
		float lenSq = dot(v, v);
		return lenSq > 1e-12 ? v * rsqrt(lenSq) : float3(0.0, 0.0, 1.0);
	}

	float2 GetLutUV(float roughness, float NdotV)
	{
		float2 uv = float2(saturate(roughness), sqrt(saturate(1.0 - saturate(NdotV))));
		return uv * LUT_SCALE + LUT_BIAS;
	}

	/**
	 * @brief Constructs a right-handed world-to-tangent basis (T1, T2, N) aligned with view vector V.
	 * In this frame V lies in the +X/+Z half-plane: V = (sinTheta, 0, cosTheta).
	 */
	float3x3 BuildTangentBasis(float3 N, float3 V)
	{
		float3 T1 = V - N * dot(V, N);
		float lenSq = dot(T1, T1);
		T1 = lenSq > 1e-8 ? T1 * rsqrt(lenSq) : SafeNormalize(abs(N.z) < 0.999 ? cross(float3(0.0, 0.0, 1.0), N) : float3(1.0, 0.0, 0.0));
		float3 T2 = cross(N, T1);
		return float3x3(T1, T2, N);
	}

	/**
	 * @brief Samples the GGX inverse LTC matrix LUT and combines it with the pixel's tangent basis.
	 * Hoist this call outside per-light loops so every light shares a single LUT fetch.
	 */
	float3x3 SampleInverseMatrix(Texture2D<float4> ltcMatTex, SamplerState samp, float roughness, float NdotV, float3x3 worldToTangent, out float2 lutUV)
	{
		lutUV = GetLutUV(roughness, NdotV);
		float4 t1 = ltcMatTex.SampleLevel(samp, lutUV, 0);
		float3x3 invM = float3x3(
			float3(t1.x, 0.0, t1.y),
			float3(0.0, 1.0, 0.0),
			float3(t1.z, 0.0, t1.w));
		return mul(invM, worldToTangent);
	}

	float2 SampleAmplitude(Texture2D<float2> ltcAmpTex, SamplerState samp, float2 lutUV)
	{
		return ltcAmpTex.SampleLevel(samp, lutUV, 0);
	}

	/**
	 * @brief Computes GGX specular Fresnel weighting from LTC_Amp = (norm, fresnel).
	 * Equals F0 * (norm - fresnel) + 1.0 * fresnel = F0 * norm + (1 - F0) * fresnel.
	 */
	float3 ComputeSpecularTint(float3 F0, float2 amp)
	{
		return F0 * amp.x + (1.0 - F0) * amp.y;
	}

	/**
	 * @brief Vector irradiance contribution of a unit-sphere geodesic arc from v1 to v2 (Hill rational fit).
	 * Includes the 1 / (2 * PI) factor so integrating a full upper-hemisphere horizon equals 1.0.
	 */
	float3 IntegrateEdgeVec(float3 v1, float3 v2)
	{
		float x = clamp(dot(v1, v2), -1.0, 1.0);
		float y = abs(x);
		float a = 0.8543985 + (0.4965155 + 0.0145206 * y) * y;
		float b = 3.4175940 + (4.1616724 + y) * y;
		float v = a / b;
		float theta_sintheta = (x > 0.0) ? v : 0.5 * rsqrt(max(1.0 - x * x, 1e-7)) - v;
		return cross(v1, v2) * theta_sintheta;
	}

	float IntegrateEdge(float3 v1, float3 v2)
	{
		return IntegrateEdgeVec(v1, v2).z;
	}

	/**
	 * @brief Closed-form exact unclipped cosine-space irradiance of an elliptical cone C + u*V1 + v*V2 (u^2 + v^2 <= 1).
	 * Diagonalizes the 3x3 symmetric cone quadric V1*V1^T + V2*V2^T - C*C^T via analytic Cardano eigenvalues
	 * so large low-roughness disks avoid polygon chord faceting near the cosine-space pole.
	 */
	float EvaluateEllipticalConeUnclipped(float3 C, float3 V1, float3 V2)
	{
		float invScale = rsqrt(max(max(dot(C, C), max(dot(V1, V1), dot(V2, V2))), 1e-24));
		float3 c = C * invScale;
		float3 u = V1 * invScale;
		float3 v = V2 * invScale;

		float m00 = u.x * u.x + v.x * v.x - c.x * c.x;
		float m11 = u.y * u.y + v.y * v.y - c.y * c.y;
		float m22 = u.z * u.z + v.z * v.z - c.z * c.z;
		float m01 = u.x * u.y + v.x * v.y - c.x * c.y;
		float m02 = u.x * u.z + v.x * v.z - c.x * c.z;
		float m12 = u.y * u.z + v.y * v.z - c.y * c.z;

		float q = (m00 + m11 + m22) * (1.0 / 3.0);
		float d00 = m00 - q;
		float d11 = m11 - q;
		float d22 = m22 - q;
		float p1 = m01 * m01 + m02 * m02 + m12 * m12;
		float p2 = d00 * d00 + d11 * d11 + d22 * d22 + 2.0 * p1;
		float p = sqrt(max(p2 * (1.0 / 6.0), 0.0));
		if (p <= 1e-7)
			return 0.0;

		float invP = rcp(p);
		float b00 = d00 * invP;
		float b11 = d11 * invP;
		float b22 = d22 * invP;
		float b01 = m01 * invP;
		float b02 = m02 * invP;
		float b12 = m12 * invP;

		float detB = b00 * (b11 * b22 - b12 * b12) - b01 * (b01 * b22 - b12 * b02) + b02 * (b01 * b12 - b11 * b02);
		float phi = acos(clamp(0.5 * detB, -1.0, 1.0)) * (1.0 / 3.0);

		float eig2 = q + 2.0 * p * cos(phi);
		float eig0 = q + 2.0 * p * cos(phi + 2.09439510);
		float eig1 = 3.0 * q - eig0 - eig2;

		float lamZ = max(-eig0, 0.0);
		float lamX = max(eig1, 0.0);
		float lamY = max(eig2, 0.0);
		if (lamZ <= 1e-7)
			return 0.0;

		float3 r0 = float3(m00 - eig0, m01, m02);
		float3 r1 = float3(m01, m11 - eig0, m12);
		float3 r2 = float3(m02, m12, m22 - eig0);
		float3 c0 = cross(r0, r1);
		float3 c1 = cross(r0, r2);
		float3 c2 = cross(r1, r2);
		float l0 = dot(c0, c0);
		float l1 = dot(c1, c1);
		float l2 = dot(c2, c2);
		float3 ez = (l0 >= l1 && l0 >= l2) ? c0 : ((l1 >= l2) ? c1 : c2);
		ez = SafeNormalize(ez);
		if (dot(ez, c) < 0.0)
			ez = -ez;

		float formFactor = sqrt((lamX * lamY) * rcp(max((lamZ + lamX) * (lamZ + lamY), 1e-18)));
		return max(0.0, formFactor * ez.z);
	}

	/**
	 * @brief Horizon-clipped LTC circular disk evaluation in cosine space.
	 * Uses exact differential form factor for tiny cones, exact analytic elliptical cone for large
	 * unclipped cones (preventing low-roughness polygon chord faceting), unclipped 8-gon for mid-sized
	 * cones, and a streaming horizon-clipped 12-gon when straddling z = 0.
	 * Front face emits along cross(halfU, halfV).
	 */
	float EvaluateDiskCosineSpace(float3 C, float3 V1, float3 V2, bool twoSided)
	{
		float zExt = sqrt(V1.z * V1.z + V2.z * V2.z);
		if (C.z + zExt <= 0.0)
			return 0.0;

		float3 planeNormal = cross(V1, V2);
		float signedVol = dot(C, planeNormal);
		if (!twoSided && signedVol >= 0.0)
			return 0.0;

		if (C.z >= zExt) {
			float cLenSq = max(dot(C, C), 1e-24);
			float invCLenSq = rcp(cLenSq);
			float rCsSq = 0.5 * (dot(V1, V1) + dot(V2, V2)) * invCLenSq;
			if (rCsSq < 0.0016)
				return max(0.0, (abs(signedVol) * invCLenSq) * (C.z * invCLenSq));
			if (rCsSq >= 0.12)
				return EvaluateEllipticalConeUnclipped(C, V1, V2);

			// Unclipped mid-sized cone: area-matched 8-gon without horizon clipping.
			static const float R8 = 1.05390731;
			static const float C45 = 0.70710678;

			float3 U = V1 * R8;
			float3 V = V2 * R8;
			float3 U45 = U * C45;
			float3 V45 = V * C45;

			float3 u0 = SafeNormalize(C + U);
			float3 u1 = SafeNormalize(C + U45 - V45);
			float3 u2 = SafeNormalize(C - V);
			float3 u3 = SafeNormalize(C - U45 - V45);
			float3 u4 = SafeNormalize(C - U);
			float3 u5 = SafeNormalize(C - U45 + V45);
			float3 u6 = SafeNormalize(C + V);
			float3 u7 = SafeNormalize(C + U45 + V45);

			float sum8 = IntegrateEdge(u0, u1) + IntegrateEdge(u1, u2) + IntegrateEdge(u2, u3) + IntegrateEdge(u3, u4) +
			             IntegrateEdge(u4, u5) + IntegrateEdge(u5, u6) + IntegrateEdge(u6, u7) + IntegrateEdge(u7, u0);
			return twoSided ? abs(sum8) : max(0.0, sum8);
		}

		// Horizon-clipped disk: area-matched 12-gon with streaming Sutherland-Hodgman clip against z = 0.
		// Circumradius matching unit disk area PI: sqrt(PI / 3) = 1.02332671.
		static const float R12 = 1.02332671;
		static const float C30 = 0.86602540;
		static const float S30 = 0.5;

		float3 U = V1 * R12;
		float3 V = V2 * R12;
		float3 U30 = U * C30;
		float3 U60 = U * S30;
		float3 V30 = V * C30;
		float3 V60 = V * S30;

		float3 pts[12];
		pts[0] = C + U;
		pts[1] = C + U30 - V60;
		pts[2] = C + U60 - V30;
		pts[3] = C - V;
		pts[4] = C - U60 - V30;
		pts[5] = C - U30 - V60;
		pts[6] = C - U;
		pts[7] = C - U30 + V60;
		pts[8] = C - U60 + V30;
		pts[9] = C + V;
		pts[10] = C + U60 + V30;
		pts[11] = C + U30 + V60;

		float sum = 0.0;
		float3 firstClip = float3(0.0, 0.0, 1.0);
		float3 prevClip = float3(0.0, 0.0, 1.0);
		bool hasFirst = false;

		[unroll] for (uint i = 0; i < 12u; ++i)
		{
			float3 a = pts[i];
			float3 b = pts[(i + 1u) < 12u ? (i + 1u) : 0u];
			bool aIn = a.z > 0.0;
			bool bIn = b.z > 0.0;

			if (aIn) {
				float3 ua = SafeNormalize(a);
				if (!hasFirst) {
					firstClip = ua;
					prevClip = ua;
					hasFirst = true;
				} else {
					sum += IntegrateEdge(prevClip, ua);
					prevClip = ua;
				}

				if (!bIn) {
					float3 clipPt = SafeNormalize(-b.z * a + a.z * b);
					sum += IntegrateEdge(prevClip, clipPt);
					prevClip = clipPt;
				}
			} else if (bIn) {
				float3 clipPt = SafeNormalize(-a.z * b + b.z * a);
				if (!hasFirst) {
					firstClip = clipPt;
					prevClip = clipPt;
					hasFirst = true;
				} else {
					sum += IntegrateEdge(prevClip, clipPt);
					prevClip = clipPt;
				}
			}
		}

		if (hasFirst)
			sum += IntegrateEdge(prevClip, firstClip);

		return twoSided ? abs(sum) : max(0.0, sum);
	}

	/**
	 * @brief Builds the scale-free cosine-space tangent silhouette disk (unit distance = 1) for a spherical emitter.
	 */
	void BuildSphereDiskCosineSpace(float3x3 M_inv, float3 L, float sinTheta, float cosTheta, out float3 C, out float3 V1, out float3 V2)
	{
		// Unit-distance tangent silhouette disk: center at cos^2(theta) * L, radius = sin(theta) * cos(theta).
		// Scale invariance keeps C, V1, V2 O(1) across arbitrary world distances for FP32 stability.
		float3 diskCenter = L * (cosTheta * cosTheta);
		float diskRadius = sinTheta * cosTheta;

		float3 refAxis = abs(L.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
		float3 diskU = SafeNormalize(cross(refAxis, L)) * diskRadius;
		float3 diskV = cross(diskU, L);  // cross(diskU, diskV) aligns with -L (facing P)

		C = mul(M_inv, diskCenter);
		V1 = mul(M_inv, diskU);
		V2 = mul(M_inv, diskV);
	}

	/**
	 * @brief Photometrically normalized soft-core LTC specular response for a finite spherical point/particle light.
	 * Combines exact analytical point-light LTC density at small subtended angles with a flux-conserving
	 * Gaussian-core harmonic dome modulation on the finite-sphere LTC disk integral, eliminating uniform
	 * top-hat flat plateaus and hard disc edges on curved low-roughness skin/wet surfaces while converging
	 * smoothly to exact analytical GGX as emitterRadius -> 0.
	 */
	float3 EvaluateSphereSpecular(float3x3 M_inv, float3 specTint, float3 toLight, float emitterRadius)
	{
		float distSq = max(dot(toLight, toLight), 1e-6);
		float invDist = rsqrt(distSq);
		float3 L = toLight * invDist;

		float sinTheta = min(max(emitterRadius, 0.0) * invDist, 0.96);
		float sinThetaSq = sinTheta * sinTheta;

		// Exact analytical point-light LTC density limit as sinTheta -> 0 (avoids 0/0 FP32 cancellation).
		float3 wPt = mul(M_inv, L);
		float invWLenSq = rcp(max(dot(wPt, wPt), 1e-12));
		float detM = abs(dot(M_inv[0], cross(M_inv[1], M_inv[2])));
		float ptDensity = (max(wPt.z, 0.0) * invWLenSq) * (detM * Math::INV_PI * invWLenSq);

		if (sinTheta <= 0.002)
			return specTint * ptDensity;

		float cosTheta = sqrt(saturate(1.0 - sinThetaSq));
		float3 C, V1, V2;
		BuildSphereDiskCosineSpace(M_inv, L, sinTheta, cosTheta, C, V1, V2);

		float diskIntegral = EvaluateDiskCosineSpace(C, V1, V2, false);
		if (diskIntegral <= 0.0) {
			if (sinTheta < 0.008) {
				float t = saturate((sinTheta - 0.002) * (1.0 / 0.006));
				t = t * t * (3.0 - 2.0 * t);
				return specTint * (ptDensity * (1.0 - t));
			}
			return 0.0;
		}

		// Intersect the LTC lobe peak ray (0, 0, +z) with the cosine-space disk plane C + u*V1 + v*V2
		// to obtain the squared normalized impact parameter q = u^2 + v^2 on the emitter disk.
		float3 planeNormal = cross(V1, V2);
		float detXY = planeNormal.z;
		float dPlane = dot(C, planeNormal);
		float q = 1e6;
		if (abs(detXY) > 1e-12 && (dPlane * detXY) > 0.0) {
			float invDet = rcp(detXY);
			float uHit = (-C.x * V2.y + V2.x * C.y) * invDet;
			float vHit = (-V1.x * C.y + C.x * V1.y) * invDet;
			q = uHit * uHit + vHit * vHit;
		}

		// Smooth C-infinity radial saturation into [0, 1] and flux-conserving Gaussian core profile:
		// D(q) = (k / (1 - exp(-k))) * exp(-k * q), k = 2.2 => mean over unit disk equals 1.0 exactly.
		static const float DOME_EPS = 0.15;
		static const float DOME_K = 2.2;
		static const float DOME_NORM = 2.4741428;  // 2.2 / (1 - exp(-2.2))

		float qm1 = q - 1.0;
		float qSmooth = saturate(0.5 * (q + 1.0 - sqrt(qm1 * qm1 + DOME_EPS * DOME_EPS)));
		float domeProfile = DOME_NORM * exp(-DOME_K * qSmooth);

		// Harmonic soft-core blend F(I, D) = (I * D) / ((1 - I) * D + I):
		// Strictly increasing in I (no rim bumps), strictly decreasing in q (no flat plateau),
		// reduces to exact I as I -> 0 (rough surfaces / far tails) and to D(q) as I -> 1 (glossy surfaces).
		float clampedI = saturate(diskIntegral);
		float softIntegral = (clampedI * domeProfile) * rcp(max((1.0 - clampedI) * domeProfile + clampedI, 1e-12));

		float sphereDensity = softIntegral * rcp(max(Math::PI * sinThetaSq, 1e-12));
		if (sinTheta < 0.008) {
			float t = saturate((sinTheta - 0.002) * (1.0 / 0.006));
			t = t * t * (3.0 - 2.0 * t);
			sphereDensity = lerp(ptDensity, sphereDensity, t);
		}
		return specTint * sphereDensity;
	}
}

#endif  // __LTC_DEPENDENCY_HLSL__
