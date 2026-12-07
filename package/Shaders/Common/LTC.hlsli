#ifndef __LTC_DEPENDENCY_HLSL__
#define __LTC_DEPENDENCY_HLSL__

#include "Common/Math.hlsli"

/**
 * @namespace LTC
 * @brief Linearly Transformed Cosines (Heitz et al. 2016 / Hill & Heitz 2017) analytic area lighting.
 *
 * Supports horizon-clipped polygonal quads, circular disks, finite spherical emitters,
 * and cylindrical/capsule tube lights using precomputed 64x64 GGX Smith-Joint LUTs:
 *   - LTC_Mat (R16G16B16A16_FLOAT): inverse LTC matrix entries (m00, m02, m20, m22) normalized so m11 = 1
 *   - LTC_Amp (R16G16_FLOAT):       GGX directional albedo norm (x) and Schlick Fresnel term (y)
 */
namespace LTC
{
	static const float LUT_SIZE = 64.0;
	static const float LUT_SCALE = (LUT_SIZE - 1.0) / LUT_SIZE;
	static const float LUT_BIAS = 0.5 / LUT_SIZE;

	namespace AreaLightType
	{
		static const uint Quad = 0;
		static const uint Tube = 1;
		static const uint Disk = 2;
	}

	namespace AreaLightFlags
	{
		static const uint TwoSided = (1u << 0);
	}

	// Mirrors LightLimitFix::AreaLightData (64 bytes, 16-byte aligned).
	struct AreaLightData
	{
		float3 centerWS;     // Camera-relative world-space center
		float maxDistance;   // Maximum influence distance for smooth window attenuation
		float3 color;        // Linear working radiance * intensity
		float tubeRadius;    // Tube cylinder radius (unused for Quad/Disk)
		float3 halfExtentU;  // Half-axis U vector (for Tube: half-segment from center to endpoint)
		uint type;           // AreaLightType::Quad / Tube / Disk
		float3 halfExtentV;  // Half-axis V vector (for Quad/Disk)
		uint flags;          // AreaLightFlags bitmask
	};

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
	 * @brief Exact 16-case clipping of a 4-vertex polygon against the z = 0 horizon plane (Heitz et al. 2016).
	 */
	void ClipQuadToHorizon(inout float3 L[5], out int n)
	{
		int config = 0;
		if (L[0].z > 0.0)
			config += 1;
		if (L[1].z > 0.0)
			config += 2;
		if (L[2].z > 0.0)
			config += 4;
		if (L[3].z > 0.0)
			config += 8;

		n = 0;

		if (config == 0) {
			// Clipped completely below horizon
		} else if (config == 1) {  // V0 above
			n = 3;
			L[1] = -L[1].z * L[0] + L[0].z * L[1];
			L[2] = -L[3].z * L[0] + L[0].z * L[3];
		} else if (config == 2) {  // V1 above
			n = 3;
			L[0] = -L[0].z * L[1] + L[1].z * L[0];
			L[2] = -L[2].z * L[1] + L[1].z * L[2];
		} else if (config == 3) {  // V0, V1 above
			n = 4;
			L[2] = -L[2].z * L[1] + L[1].z * L[2];
			L[3] = -L[3].z * L[0] + L[0].z * L[3];
		} else if (config == 4) {  // V2 above
			n = 3;
			L[0] = -L[3].z * L[2] + L[2].z * L[3];
			L[1] = -L[1].z * L[2] + L[2].z * L[1];
		} else if (config == 5) {  // V0, V2 above (degenerate non-convex configuration)
			n = 0;
		} else if (config == 6) {  // V1, V2 above
			n = 4;
			L[0] = -L[0].z * L[1] + L[1].z * L[0];
			L[3] = -L[3].z * L[2] + L[2].z * L[3];
		} else if (config == 7) {  // V0, V1, V2 above
			n = 5;
			L[4] = -L[3].z * L[0] + L[0].z * L[3];
			L[3] = -L[3].z * L[2] + L[2].z * L[3];
		} else if (config == 8) {  // V3 above
			n = 3;
			L[0] = -L[0].z * L[3] + L[3].z * L[0];
			L[1] = -L[2].z * L[3] + L[3].z * L[2];
			L[2] = L[3];
		} else if (config == 9) {  // V0, V3 above
			n = 4;
			L[1] = -L[1].z * L[0] + L[0].z * L[1];
			L[2] = -L[2].z * L[3] + L[3].z * L[2];
		} else if (config == 10) {  // V1, V3 above (degenerate)
			n = 0;
		} else if (config == 11) {  // V0, V1, V3 above
			n = 5;
			L[4] = L[3];
			L[3] = -L[2].z * L[3] + L[3].z * L[2];
			L[2] = -L[2].z * L[1] + L[1].z * L[2];
		} else if (config == 12) {  // V2, V3 above
			n = 4;
			L[1] = -L[1].z * L[2] + L[2].z * L[1];
			L[0] = -L[0].z * L[3] + L[3].z * L[0];
		} else if (config == 13) {  // V0, V2, V3 above
			n = 5;
			L[4] = L[3];
			L[3] = L[2];
			L[2] = -L[1].z * L[2] + L[2].z * L[1];
			L[1] = -L[1].z * L[0] + L[0].z * L[1];
		} else if (config == 14) {  // V1, V2, V3 above
			n = 5;
			L[4] = -L[0].z * L[3] + L[3].z * L[0];
			L[0] = -L[0].z * L[1] + L[1].z * L[0];
		} else if (config == 15) {  // All 4 above
			n = 4;
		}
	}

	/**
	 * @brief Horizon-clipped LTC quad evaluation given pre-combined cosine-space matrix M_inv.
	 * Winding convention: front face emits along cross(halfU, halfV), producing positive sum
	 * for vertices ordered (center - U - V, center - U + V, center + U + V, center + U - V).
	 */
	float EvaluateQuad(float3x3 M_inv, float3 P, float3 p0, float3 p1, float3 p2, float3 p3, bool twoSided)
	{
		float3 L[5];
		L[0] = mul(M_inv, p0 - P);
		L[1] = mul(M_inv, p1 - P);
		L[2] = mul(M_inv, p2 - P);
		L[3] = mul(M_inv, p3 - P);
		L[4] = L[3];

		int n = 0;
		ClipQuadToHorizon(L, n);

		float sum = 0.0;
		if (n == 3) {
			L[0] = SafeNormalize(L[0]);
			L[1] = SafeNormalize(L[1]);
			L[2] = SafeNormalize(L[2]);
			sum = IntegrateEdge(L[0], L[1]) + IntegrateEdge(L[1], L[2]) + IntegrateEdge(L[2], L[0]);
		} else if (n == 4) {
			L[0] = SafeNormalize(L[0]);
			L[1] = SafeNormalize(L[1]);
			L[2] = SafeNormalize(L[2]);
			L[3] = SafeNormalize(L[3]);
			sum = IntegrateEdge(L[0], L[1]) + IntegrateEdge(L[1], L[2]) + IntegrateEdge(L[2], L[3]) + IntegrateEdge(L[3], L[0]);
		} else if (n == 5) {
			L[0] = SafeNormalize(L[0]);
			L[1] = SafeNormalize(L[1]);
			L[2] = SafeNormalize(L[2]);
			L[3] = SafeNormalize(L[3]);
			L[4] = SafeNormalize(L[4]);
			sum = IntegrateEdge(L[0], L[1]) + IntegrateEdge(L[1], L[2]) + IntegrateEdge(L[2], L[3]) + IntegrateEdge(L[3], L[4]) + IntegrateEdge(L[4], L[0]);
		}

		return twoSided ? abs(sum) : max(0.0, sum);
	}

	float EvaluateQuad(float3x3 M_inv, float3 P, float3 center, float3 halfU, float3 halfV, bool twoSided)
	{
		if (!twoSided) {
			float3 planeNormal = cross(halfU, halfV);
			if (dot(P - center, planeNormal) <= 0.0)
				return 0.0;
		}
		float3 p0 = center - halfU - halfV;
		float3 p1 = center - halfU + halfV;
		float3 p2 = center + halfU + halfV;
		float3 p3 = center + halfU - halfV;
		return EvaluateQuad(M_inv, P, p0, p1, p2, p3, twoSided);
	}

	/**
	 * @brief Horizon-clipped LTC circular disk evaluation using an area-matched 8-gon in cosine space.
	 * Matches exact disk/elliptical-cone LTC to < 0.08% with smooth circular highlights and no extra LUT.
	 * Front face emits along cross(halfU, halfV).
	 */
	float EvaluateDiskCosineSpace(float3 C, float3 V1, float3 V2, bool twoSided)
	{
		// Circumradius of regular octagon matching unit disk area PI: sqrt(PI / (2 * sqrt(2)))
		static const float R8 = 1.05390731;
		static const float C45 = 0.70710678;

		float3 U = V1 * R8;
		float3 V = V2 * R8;
		float3 U45 = U * C45;
		float3 V45 = V * C45;

		float3 pts[8];
		pts[0] = C + U;
		pts[1] = C + U45 - V45;
		pts[2] = C - V;
		pts[3] = C - U45 - V45;
		pts[4] = C - U;
		pts[5] = C - U45 + V45;
		pts[6] = C + V;
		pts[7] = C + U45 + V45;

		// Streaming Sutherland-Hodgman clip against z = 0 without dynamic output arrays.
		float sum = 0.0;
		float3 firstClip = float3(0.0, 0.0, 1.0);
		float3 prevClip = float3(0.0, 0.0, 1.0);
		bool hasFirst = false;

		[unroll] for (uint i = 0; i < 8u; ++i)
		{
			float3 a = pts[i];
			float3 b = pts[(i + 1u) & 7u];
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

	float EvaluateDisk(float3x3 M_inv, float3 P, float3 center, float3 halfU, float3 halfV, bool twoSided)
	{
		if (!twoSided) {
			float3 planeNormal = cross(halfU, halfV);
			if (dot(P - center, planeNormal) <= 0.0)
				return 0.0;
		}
		float3 C = mul(M_inv, center - P);
		float3 V1 = mul(M_inv, halfU);
		float3 V2 = mul(M_inv, halfV);
		return EvaluateDiskCosineSpace(C, V1, V2, twoSided);
	}

	/**
	 * @brief Analytic LTC evaluation for a spherical emitter of radius emitterRadius at relative offset toLight = lightPos - P.
	 * Uses the exact tangent-cone silhouette disk so reflections stay bounded and circular at any distance.
	 * Returns raw LTC irradiance integral in [0, 1] (equals sin^2(theta) overhead for Lambertian).
	 */
	float EvaluateSphere(float3x3 M_inv, float3 toLight, float emitterRadius, out float sinThetaSq)
	{
		float distSq = max(dot(toLight, toLight), 1e-6);
		float invDist = rsqrt(distSq);
		float dist = distSq * invDist;
		float3 L = toLight * invDist;

		float sinTheta = min(emitterRadius * invDist, 0.96);
		sinThetaSq = sinTheta * sinTheta;
		float cosTheta = sqrt(saturate(1.0 - sinThetaSq));

		// Tangent silhouette disk: center at d*cos^2(theta), radius = r*cos(theta)
		float3 diskCenter = L * (dist * cosTheta * cosTheta);
		float diskRadius = emitterRadius * cosTheta;

		float3 refAxis = abs(L.z) < 0.99 ? float3(0.0, 0.0, 1.0) : float3(1.0, 0.0, 0.0);
		float3 diskU = SafeNormalize(cross(refAxis, L)) * diskRadius;
		float3 diskV = cross(diskU, L);  // cross(diskU, diskV) aligns with -L (facing P)

		float3 C = mul(M_inv, diskCenter);
		float3 V1 = mul(M_inv, diskU);
		float3 V2 = mul(M_inv, diskV);
		return EvaluateDiskCosineSpace(C, V1, V2, false);
	}

	/**
	 * @brief Photometrically normalized LTC specular response for a finite spherical point/particle light.
	 * Normalizes by 1 / (PI * sin^2(theta)) so multiplying by point-light irradiance E matches GGX
	 * in the small-radius limit while producing physical horizon-clipped area highlights up close.
	 */
	float3 EvaluateSphereSpecular(float3x3 M_inv, float3 specTint, float3 toLight, float emitterRadius)
	{
		float sinThetaSq = 0.0;
		float integral = EvaluateSphere(M_inv, toLight, emitterRadius, sinThetaSq);
		float invSolidAngle = rcp(max(Math::PI * sinThetaSq, 1e-6));
		return specTint * (integral * invSolidAngle);
	}

	/**
	 * @brief Analytic horizon-clipped LTC evaluation for a capsule/tube emitter between p0 and p1 with radius tubeRadius.
	 * Projects the cylinder silhouette onto a view-aligned tangent ribbon extended for hemispherical endcaps,
	 * falling back cleanly to a spherical endcap disk when viewed down the tube axis.
	 */
	float EvaluateTube(float3x3 M_inv, float3 P, float3 p0, float3 p1, float tubeRadius)
	{
		float3 seg = p1 - p0;
		float segLenSq = dot(seg, seg);
		float r = max(tubeRadius, 0.25);

		if (segLenSq < 1e-6) {
			float dummySinSq = 0.0;
			return EvaluateSphere(M_inv, 0.5 * (p0 + p1) - P, r, dummySinSq);
		}

		float invSegLen = rsqrt(segLenSq);
		float3 T = seg * invSegLen;
		float tClosest = saturate(dot(P - p0, T) * invSegLen);
		float3 closestPt = p0 + seg * tClosest;
		float3 toClosest = closestPt - P;
		float distSq = dot(toClosest, toClosest);

		if (distSq <= r * r * 1.02) {
			// Shading point touches/is inside the tube emitter: evaluate sphere fallback safely
			float dummySinSq = 0.0;
			return EvaluateSphere(M_inv, toClosest + float3(0.0, 0.0, 1e-3), r * 0.9, dummySinSq);
		}

		float invDist = rsqrt(distSq);
		float3 dirToClosest = toClosest * invDist;

		float3 perp = cross(T, dirToClosest);
		float perpLenSq = dot(perp, perp);
		if (perpLenSq < 1e-4) {
			// Viewing nearly along the tube axis: evaluate nearer endcap sphere
			float3 pNear = (dot(p0 - P, p0 - P) < dot(p1 - P, p1 - P)) ? p0 : p1;
			float dummySinSq = 0.0;
			return EvaluateSphere(M_inv, pNear - P, r, dummySinSq);
		}

		// Tangent-cone correction so the billboard ribbon matches the exact cylinder silhouette
		float sinTheta = min(r * invDist, 0.95);
		float cosTheta = sqrt(saturate(1.0 - sinTheta * sinTheta));
		float halfWidth = r * cosTheta;
		float3 shiftTowardP = -dirToClosest * (r * sinTheta);

		float3 W = perp * rsqrt(perpLenSq) * halfWidth;
		// Extend endpoints by (PI/4)*r along T to preserve exact hemispherical endcap projected area
		float3 endExt = T * (0.78539816 * halfWidth);

		float3 q0 = p0 - endExt + shiftTowardP - W;
		float3 q1 = p0 - endExt + shiftTowardP + W;
		float3 q2 = p1 + endExt + shiftTowardP + W;
		float3 q3 = p1 + endExt + shiftTowardP - W;

		// Two-sided because the ribbon is billboarded toward P and winding depends on sign of cross(T, dir)
		return EvaluateQuad(M_inv, P, q0, q1, q2, q3, true);
	}

	/**
	 * @brief Smooth distance windowing attenuation for finite-range Tier-2 area lights (Frostbite window).
	 * Measures distance to the nearest point on the emitter so large windows/tubes stay evenly lit.
	 */
	float ComputeAreaLightWindowAttenuation(float3 P, AreaLightData light)
	{
		float3 dVec = P - light.centerWS;
		float3 closestOffset = 0.0;

		if (light.type == AreaLightType::Tube) {
			float lenSq = max(dot(light.halfExtentU, light.halfExtentU), 1e-6);
			float t = clamp(dot(dVec, light.halfExtentU) / lenSq, -1.0, 1.0);
			closestOffset = light.halfExtentU * t;
		} else {
			float uLenSq = max(dot(light.halfExtentU, light.halfExtentU), 1e-6);
			float vLenSq = max(dot(light.halfExtentV, light.halfExtentV), 1e-6);
			float u = dot(dVec, light.halfExtentU) / uLenSq;
			float v = dot(dVec, light.halfExtentV) / vLenSq;
			if (light.type == AreaLightType::Disk) {
				float r2 = u * u + v * v;
				if (r2 > 1.0) {
					float invR = rsqrt(r2);
					u *= invR;
					v *= invR;
				}
			} else {
				u = clamp(u, -1.0, 1.0);
				v = clamp(v, -1.0, 1.0);
			}
			closestOffset = light.halfExtentU * u + light.halfExtentV * v;
		}

		float dist = length(dVec - closestOffset);
		float maxDist = max(light.maxDistance, 1.0);
		float ratio = dist / maxDist;
		if (ratio >= 1.0)
			return 0.0;
		float r2 = ratio * ratio;
		float w = saturate(1.0 - r2 * r2);
		return w * w;
	}

	/**
	 * @brief Evaluates diffuse and specular LTC contributions for a single Tier-2 AreaLightData entry.
	 */
	void EvaluateAreaLight(AreaLightData light, float3 P, float3x3 worldToTangent, float3x3 M_invSpec, out float diffIntegral, out float specIntegral)
	{
		diffIntegral = 0.0;
		specIntegral = 0.0;

		float windowAtten = ComputeAreaLightWindowAttenuation(P, light);
		if (windowAtten <= 1e-5)
			return;

		bool twoSided = (light.flags & AreaLightFlags::TwoSided) != 0;

		if (light.type == AreaLightType::Quad) {
			diffIntegral = EvaluateQuad(worldToTangent, P, light.centerWS, light.halfExtentU, light.halfExtentV, twoSided);
			if (diffIntegral > 0.0) {
				specIntegral = EvaluateQuad(M_invSpec, P, light.centerWS, light.halfExtentU, light.halfExtentV, twoSided);
			}
		} else if (light.type == AreaLightType::Tube) {
			float3 p0 = light.centerWS - light.halfExtentU;
			float3 p1 = light.centerWS + light.halfExtentU;
			diffIntegral = EvaluateTube(worldToTangent, P, p0, p1, light.tubeRadius);
			if (diffIntegral > 0.0) {
				specIntegral = EvaluateTube(M_invSpec, P, p0, p1, light.tubeRadius);
			}
		} else {
			diffIntegral = EvaluateDisk(worldToTangent, P, light.centerWS, light.halfExtentU, light.halfExtentV, twoSided);
			if (diffIntegral > 0.0) {
				specIntegral = EvaluateDisk(M_invSpec, P, light.centerWS, light.halfExtentU, light.halfExtentV, twoSided);
			}
		}

		diffIntegral *= windowAtten;
		specIntegral *= windowAtten;
	}
}

#endif  // __LTC_DEPENDENCY_HLSL__
