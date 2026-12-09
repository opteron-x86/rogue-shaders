// Conservative 16x16 Motion/Contrast-Adaptive Compute VRS Tile Classifier (DX11 SM 5.0).
//
// Outputs:
//   u0 OutShadingRateMask (R8_UINT):         0=1x1, 1=2x1, 2=1x2, 3=2x2
//   u1 OutDebugHeatmap    (R8G8B8A8_UNORM):  1x1 green, 2x1/1x2 yellow, 2x2 orange
//   u2 OutTileCounters    (uint[4]):         per-rate tile histogram for live UI telemetry

#include "AdaptiveVRS/AdaptiveVRS.hlsli"
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/PreExposure.hlsli"
#include "Common/SharedData.hlsli"

// Mirrors AdaptiveVRS::ClassifyCB in src/Features/AdaptiveVRS.h (64 bytes).
cbuffer AdaptiveVRSClassifyCB : register(b0)
{
	float2 TexDim;
	float2 RcpTexDim;

	float2 ActiveDim;
	uint2 TileDim;

	float MotionThreshold;
	float FastMotionThreshold;
	float ContrastThreshold;
	float DepthEdgeThreshold;

	float NormalEdgeDot;
	float MinRoughnessForVRS;
	float FarFogDistance;
	uint Flags;
};

Texture2D<float4> ColorTexture : register(t0);
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t1);
#else
Texture2D<SCENE_DEPTH_FORMAT> DepthTexture : register(t1);
#endif
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float2> MotionVectorTexture : register(t3);
Texture2D<float3> MasksTexture : register(t4);
Texture2D<unorm float> Masks2Texture : register(t5);
Texture2D<unorm float3> AlbedoTexture : register(t6);

RWTexture2D<uint> OutShadingRateMask : register(u0);
RWTexture2D<unorm float4> OutDebugHeatmap : register(u1);
RWStructuredBuffer<uint> OutTileCounters : register(u2);

static const uint kFlagEnabled = 1u << 0u;
static const uint kFlagAllow2x2 = 1u << 1u;
static const uint kFlagWriteHeatmap = 1u << 2u;

static const float kSkyStdDepthEpsilon = 1e-5;
static const float kAlbedoEdgeThreshold = 0.22;
static const float kVertexAOEdgeThreshold = 0.25;

// Shared tile scratch (~11 KB total): reused cleanly between neighbor checks and parallel reduction.
groupshared float4 gsBuf0[256];      // Phase 1: (normalVS.xyz, logLuma)  | Phase 2: (sumLuma, sumLumaSq, sumGx, sumGy)
groupshared float4 gsBuf1[256];      // Phase 1: (albedo.rgb, linDepth)   | Phase 2: (maxGx, maxGy, minMotion, validCount)
groupshared float2 gsBuf2[256];      // Phase 1: (vertexAO, unused)       | Phase 2: (sumAbsMotionX, sumAbsMotionY)
groupshared uint gsPixelFlags[256];  // bit0 = inBounds, bit1 = isSky
groupshared uint gsForce1x1;
groupshared uint gsAllSkyOrFar;

[numthreads(16, 16, 1)] void main(uint3 groupID : SV_GroupID, uint3 groupThreadID : SV_GroupThreadID, uint3 dispatchID : SV_DispatchThreadID) {
	const uint flatIdx = groupThreadID.y * 16u + groupThreadID.x;

	if (flatIdx == 0u) {
		gsForce1x1 = 0u;
		gsAllSkyOrFar = 1u;
	}

	const uint2 activeBounds = max(uint2(ActiveDim), uint2(1u, 1u));
	const bool inBounds = all(dispatchID.xy < activeBounds);
	const uint2 clampedPx = min(dispatchID.xy, activeBounds - 1u);

	float logLuma = 0.0;
	float linearDepth = 1e6;
	float3 normalVS = float3(0.0, 0.0, -1.0);
	float3 albedo = 0.0;
	float2 absMotionPx = 0.0;
	float motionMagPx = 0.0;
	float vertexAO = 1.0;
	bool isSky = true;
	bool localForce1x1 = false;

	if (inBounds) {
		float rawDepth = DepthTexture[clampedPx];
		float stdDepth = FrameBuffer::ToStandardDepth(rawDepth);
		isSky = (stdDepth >= 1.0 - kSkyStdDepthEpsilon);
		linearDepth = isSky ? 1e6 : SharedData::GetScreenDepth(rawDepth);

		float3 normalGloss = NormalRoughnessTexture[clampedPx];
		normalVS = GBuffer::DecodeNormal(normalGloss.xy);
		float roughness = saturate(1.0 - normalGloss.z);

		float2 motionUV = MotionVectorTexture[clampedPx];
		float2 motionPx = motionUV * ActiveDim;
		absMotionPx = abs(motionPx);
		motionMagPx = length(motionPx);

		float3 masks = MasksTexture[clampedPx];
		vertexAO = 1.0 - Masks2Texture[clampedPx].x;
		albedo = AlbedoTexture[clampedPx];

		float3 colorScene = max(PreExposure::Decode(ColorTexture[clampedPx].rgb), 0.0);
		float luma = Color::RGBToLuminance(colorScene);
		logLuma = log2(1.0 + luma);

		// Guardrail 1: Skin / character / face pixels always stay 1x1.
		if (masks.x > 0.004 || masks.y > 0.5) {
			localForce1x1 = true;
		}

		// Guardrail 2: Low-roughness glossy/specular surfaces (< 0.35 roughness) stay 1x1.
		if (!isSky && roughness < MinRoughnessForVRS) {
			localForce1x1 = true;
		}
	}

	gsBuf0[flatIdx] = float4(normalVS, logLuma);
	gsBuf1[flatIdx] = float4(albedo, linearDepth);
	gsBuf2[flatIdx] = float2(vertexAO, 0.0);
	gsPixelFlags[flatIdx] = (inBounds ? 1u : 0u) | (isSky ? 2u : 0u);

	GroupMemoryBarrierWithGroupSync();

	float gx = 0.0;
	float gy = 0.0;

	if (inBounds) {
		// Compare against right and bottom neighbors inside the 16x16 tile for silhouettes,
		// depth discontinuities, normal creases, foliage/alpha edges, and directional luma gradients.
		if (groupThreadID.x + 1u < 16u) {
			uint rIdx = flatIdx + 1u;
			uint rFlags = gsPixelFlags[rIdx];
			if ((rFlags & 1u) != 0u) {
				bool rSky = (rFlags & 2u) != 0u;
				float4 rNormLuma = gsBuf0[rIdx];
				float4 rAlbDepth = gsBuf1[rIdx];
				float rVertexAO = gsBuf2[rIdx].x;

				gx = abs(logLuma - rNormLuma.w);

				if (isSky != rSky) {
					localForce1x1 = true;
				} else if (!isSky) {
					float depthLimit = max(min(linearDepth, rAlbDepth.w) * DepthEdgeThreshold, 3.0);
					if (abs(linearDepth - rAlbDepth.w) > depthLimit) {
						localForce1x1 = true;
					}
					if (dot(normalVS, rNormLuma.xyz) < NormalEdgeDot) {
						localForce1x1 = true;
					}
					float3 albDiff = albedo - rAlbDepth.xyz;
					if (dot(albDiff, albDiff) > (kAlbedoEdgeThreshold * kAlbedoEdgeThreshold)) {
						localForce1x1 = true;
					}
					if (abs(vertexAO - rVertexAO) > kVertexAOEdgeThreshold) {
						localForce1x1 = true;
					}
				}
			}
		}

		if (groupThreadID.y + 1u < 16u) {
			uint dIdx = flatIdx + 16u;
			uint dFlags = gsPixelFlags[dIdx];
			if ((dFlags & 1u) != 0u) {
				bool dSky = (dFlags & 2u) != 0u;
				float4 dNormLuma = gsBuf0[dIdx];
				float4 dAlbDepth = gsBuf1[dIdx];
				float dVertexAO = gsBuf2[dIdx].x;

				gy = abs(logLuma - dNormLuma.w);

				if (isSky != dSky) {
					localForce1x1 = true;
				} else if (!isSky) {
					float depthLimit = max(min(linearDepth, dAlbDepth.w) * DepthEdgeThreshold, 3.0);
					if (abs(linearDepth - dAlbDepth.w) > depthLimit) {
						localForce1x1 = true;
					}
					if (dot(normalVS, dNormLuma.xyz) < NormalEdgeDot) {
						localForce1x1 = true;
					}
					float3 albDiff = albedo - dAlbDepth.xyz;
					if (dot(albDiff, albDiff) > (kAlbedoEdgeThreshold * kAlbedoEdgeThreshold)) {
						localForce1x1 = true;
					}
					if (abs(vertexAO - dVertexAO) > kVertexAOEdgeThreshold) {
						localForce1x1 = true;
					}
				}
			}
		}

		if (localForce1x1) {
			InterlockedOr(gsForce1x1, 1u);
		}
		if (!isSky && linearDepth < FarFogDistance) {
			InterlockedAnd(gsAllSkyOrFar, 0u);
		}
	}

	GroupMemoryBarrierWithGroupSync();

	// Phase 2: Parallel reduction of tile luminance variance, directional gradients, and motion vectors.
	gsBuf0[flatIdx] = inBounds ? float4(logLuma, logLuma * logLuma, gx, gy) : 0.0;
	gsBuf1[flatIdx] = inBounds ? float4(gx, gy, motionMagPx, 1.0) : float4(0.0, 0.0, 1e6, 0.0);
	gsBuf2[flatIdx] = inBounds ? absMotionPx : 0.0;

	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride = 128u; stride > 0u; stride >>= 1u)
	{
		if (flatIdx < stride) {
			uint other = flatIdx + stride;
			gsBuf0[flatIdx] += gsBuf0[other];
			float4 bA = gsBuf1[flatIdx];
			float4 bB = gsBuf1[other];
			gsBuf1[flatIdx] = float4(max(bA.x, bB.x), max(bA.y, bB.y), min(bA.z, bB.z), bA.w + bB.w);
			gsBuf2[flatIdx] += gsBuf2[other];
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (flatIdx == 0u && all(groupID.xy < TileDim)) {
		uint rate = AdaptiveVRS::kRate1x1;

		const bool vrsEnabled = (Flags & kFlagEnabled) != 0u;
		const bool allow2x2 = (Flags & kFlagAllow2x2) != 0u;
		const bool writeHeatmap = (Flags & kFlagWriteHeatmap) != 0u;

		float validCount = max(gsBuf1[0].w, 1.0);
		float invCount = rcp(validCount);

		float meanLuma = gsBuf0[0].x * invCount;
		float meanLumaSq = gsBuf0[0].y * invCount;
		float lumaVariance = max(0.0, meanLumaSq - meanLuma * meanLuma);
		float lumaStdDev = sqrt(lumaVariance);

		float meanGx = gsBuf0[0].z * invCount;
		float meanGy = gsBuf0[0].w * invCount;
		float maxGx = gsBuf1[0].x;
		float maxGy = gsBuf1[0].y;
		float minMotion = gsBuf1[0].z;
		float2 meanAbsMotion = gsBuf2[0] * invCount;

		if (vrsEnabled && gsForce1x1 == 0u && lumaStdDev <= ContrastThreshold) {
			const bool isFarFogOrSky = (gsAllSkyOrFar != 0u) && (max(maxGx, maxGy) <= ContrastThreshold * 1.5);
			const bool isFastMotion = (minMotion >= FastMotionThreshold) && (lumaStdDev <= ContrastThreshold * 0.85);
			const bool isFlatDiffuse = (lumaStdDev <= ContrastThreshold * 0.35) && (max(maxGx, maxGy) <= ContrastThreshold * 0.65);

			if (allow2x2 && (isFarFogOrSky || isFastMotion || isFlatDiffuse)) {
				rate = AdaptiveVRS::kRate2x2;
			} else if (meanAbsMotion.x >= MotionThreshold && meanAbsMotion.x > meanAbsMotion.y * 1.25 && maxGx <= ContrastThreshold * 1.15) {
				rate = AdaptiveVRS::kRate2x1;
			} else if (meanAbsMotion.y >= MotionThreshold && meanAbsMotion.y > meanAbsMotion.x * 1.25 && maxGy <= ContrastThreshold * 1.15) {
				rate = AdaptiveVRS::kRate1x2;
			} else if (maxGx <= ContrastThreshold * 0.5 && meanGx < meanGy * 0.7) {
				rate = AdaptiveVRS::kRate2x1;
			} else if (maxGy <= ContrastThreshold * 0.5 && meanGy < meanGx * 0.7) {
				rate = AdaptiveVRS::kRate1x2;
			} else if (minMotion >= MotionThreshold) {
				rate = (meanGx <= meanGy) ? AdaptiveVRS::kRate2x1 : AdaptiveVRS::kRate1x2;
			}
		}

		OutShadingRateMask[groupID.xy] = rate;
		InterlockedAdd(OutTileCounters[rate], 1u);

		if (writeHeatmap) {
			OutDebugHeatmap[groupID.xy] = float4(AdaptiveVRS::ShadingRateToDebugColor(rate), 1.0);
		}
	}
}
