// ============================================================================
// StreamLOD Milestone 3 — GPU Static Object Instance Culling Compute Shader
// ----------------------------------------------------------------------------
// Culls worldspace static object placements (mountains, cliffs, rocks, castles,
// forts, bridges, ruins, walls, towers, architecture) on the GPU using:
//   1. Active bit + optional runtime EnableParent visibility bitset
//   2. Per-model GpuStaticModelBucket residency + exact 3D Euler XYZ framing sphere
//   3. Live active 5x5 (uGridsToLoad^2) loaded-cell handoff bitmask
//   4. Camera-relative min/max distance culling
//   5. 6-plane world-space frustum sphere culling
//   6. Screen-space projected pixel size culling
//   7. Conservative Hi-Z depth pyramid occlusion culling (Standard-Z & Reverse-Z)
//   8. Atomic compaction into per-model buckets (finalized by FinalizeMesh3DArgs)
//      plus a groupshared-reduced total visible counter for zero-stall readback.
// ============================================================================

#include "Common/FrameBuffer.hlsli"
#include "StreamLOD/Common.hlsli"

// Byte-for-byte match with `streamlod::GpuStaticInstanceData` (64 bytes, 16-byte aligned).
// `rotQuat` is precomputed on CPU from exact Skyrim NiMatrix3::SetEulerAnglesXYZ (zero sincos on GPU).
struct GpuStaticInstanceData
{
	float4 posAndScale;  // xyz = absolute world pos, w = uniform scale
	float4 rotQuat;      // xyzw = unit quaternion matching NiMatrix3::SetEulerAnglesXYZ
	uint4 meta;          // x = modelIndex, y = flags, z = extraIndex, w = reserved
	float4 colorAndFade; // rgb = tint, w = fadeParam
};

// Byte-for-byte match with `streamlod::adapter::GpuStaticModelBucket` (32 bytes, 16-byte aligned).
struct GpuStaticModelBucket
{
	float4 boundCenterAndRadius; // xyz = local tight framing sphere center, w = local tight framing sphere radius
	uint bucketIndex;            // bits 0..23 = bucketIdx, bit 24 = hasMidLod, bit 25 = hasUltraFarLod (or STREAMLOD_INVALID_BUCKET)
	uint instanceOffset;         // Start slot in shared StaticVisibleIndices buffer
	uint instanceCapacity;       // Max visible instances reserved for this bucket
	float readyTime;             // SharedData::Timer when static model became resident
};

// Byte-for-byte match with `streamlod::adapter::GpuStaticCullParamsCB`.
cbuffer StaticCullParams : register(b0)
{
	float4 FrustumPlanes[6];

	float MaxDistSq;
	float MinDistSq;
	float ProjScale;
	float MinPixelSize;

	float HiZEnabled;
	float HiZWidth;
	float HiZHeight;
	float HiZTexelPixels;

	float HiZMipCount;
	float OcclusionBias;
	float2 HiZUVScale;

	int2 ActiveGridOrigin;
	uint ActiveGridLength;
	uint ActiveGridEnabled;

	uint2 ActiveMaskLoHi;
	uint InstanceCount;
	uint CullFlags; // bit 0=frustum, bit 1=reverseZ, bit 2=checkVisibilityBits, bit 3=forceFarLod, bit 4=motion history

	uint BucketCount;
	uint ModelCount;
	float FarLodDistSq;      // Tier 1 (Mid LOD1) distance^2 (0 = disabled)
	float UltraFarLodDistSq; // Tier 2 (Ultra-Far LOD2) distance^2 (0 = disabled)

	float4 TierCrossFadeHalf;         // x = midHalfBand, y = farHalfBand, z = midDist, w = farDist
	float4 LandmarkCullParams;        // x = landmarkMaxDistSq, y = landmarkMinPixelSize, zw = full-detail history limits (distance squared, pixels)
	float4 LandmarkTierCrossFadeHalf; // x = lmMidHalfBand, y = lmFarHalfBand, z = lmMidDist, w = lmFarDist
};

StructuredBuffer<GpuStaticInstanceData> StaticInstances : register(t0);
Texture2D<float> HiZ : register(t1);
StructuredBuffer<GpuStaticModelBucket> StaticBuckets : register(t2);
StructuredBuffer<uint> EnableVisibilityBits : register(t3);

RWStructuredBuffer<uint> StaticVisibleIndices : register(u0);
RWByteAddressBuffer StaticModelCounts : register(u1);
RWByteAddressBuffer TotalVisibleCounter : register(u2);

static const uint kStaticCullFlagFrustum = 1u << 0;
static const uint kStaticCullFlagReverseZ = 1u << 1;
static const uint kStaticCullFlagCheckVisibilityBits = 1u << 2;
static const uint kStaticCullFlagForceFarLod = 1u << 3;

static const uint kStaticBucketIndexMask  = 0x00FFFFFFu;
static const uint kStaticBucketHasMid     = 1u << 24;
static const uint kStaticBucketHasUltra   = 1u << 25;
static const uint kStaticBucketIsLandmark = 1u << 26;

// 6-FMA unit quaternion rotation matching exact Skyrim NiMatrix3::SetEulerAnglesXYZ (zero sincos!).
float3 StreamLODRotateQuat(float3 v, float4 q)
{
	const float3 t = 2.0f * cross(q.xyz, v);
	return v + q.w * t + cross(q.xyz, t);
}

groupshared uint sGroupVisibleCount;

// Check the previous occluder across a padded footprint. A mip whose
// texel is at least the diameter covers the square with at most four loads.
bool CoversFootprint(float2 center, float radius, float depth, bool reverseZ)
{
	const float mip = ceil(log2(max(2.0 * radius, 1.0)));
	if (mip >= HiZMipCount)
		return false;

	const float scale = exp2(-mip);
	const int2 lo = int2(floor((center - radius) * scale));
	const int2 hi = int2(floor((center + radius) * scale));
	uint w, h, levels;
	HiZ.GetDimensions(uint(mip), w, h, levels);
	if (any(lo < 0) || any(hi >= int2(w, h)) || any(hi - lo > 1))
		return false;

	const float4 z = float4(
		HiZ.Load(int3(lo, mip)), HiZ.Load(int3(hi.x, lo.y, mip)),
		HiZ.Load(int3(lo.x, hi.y, mip)), HiZ.Load(int3(hi, mip)));
	const float bias = max(OcclusionBias * 1.02, OcclusionBias + 1e-6);
	return reverseZ ? all(depth < z - bias) : all(depth > z + bias);
}

[numthreads(64, 1, 1)]
void main(uint3 tid : SV_DispatchThreadID, uint gtid : SV_GroupIndex)
{
	if (gtid == 0u) {
		sGroupVisibleCount = 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	const uint idx = tid.x;
	// The first 3N words remain the exact counts consumed by indirect
	// rendering. The next N hold flags for adaptive-only hits (bit 0),
	// potential visibility after camera motion (bit 1) or objects hidden
	// by attached cells (bit 2). Bit 3 rejects fragile occlusion history.
	// The final word identifies this layout to the asynchronous reader.
	const bool trackHistory = LandmarkCullParams.z > 0.0f;
#if defined(FRAMEBUFFER_STEREOSCOPIC)
	const bool trackMotion = false;
#else
	const bool trackMotion = trackHistory && (CullFlags & 16u) != 0u;
#endif
	if (idx == 0u && trackHistory)
		StaticModelCounts.Store(4u * BucketCount * 4u, trackMotion ? 3u : 1u);
	uint historyFlags = 0u;
	bool potential = false;
	bool guarded = true;
	bool covered = false;
	bool historyOnly = false;
	bool visible = (idx < InstanceCount) && (BucketCount > 0u) && (ModelCount > 0u);

	GpuStaticInstanceData inst = (GpuStaticInstanceData)0;
	GpuStaticModelBucket bucket = (GpuStaticModelBucket)0;
	bucket.bucketIndex = STREAMLOD_INVALID_BUCKET;

	// 0a. Active flag + optional EnableParent visibility bitset check.
	if (visible) {
		inst = StaticInstances[idx];
		if ((inst.meta.y & STREAMLOD_INST_ACTIVE) == 0u) {
			visible = false;
		} else if ((CullFlags & kStaticCullFlagCheckVisibilityBits) != 0u) {
			if (!StreamLODIsBitSet(EnableVisibilityBits, idx)) {
				visible = false;
			}
		}
	}

	// 0b. Model residency lookup via GpuStaticModelBucket.
	uint bucketIdx = 0u;
	bool hasMidLod = false;
	bool hasUltraFarLod = false;
	bool isLandmark = false;
	if (visible) {
		const uint modelIndex = inst.meta.x;
		if (modelIndex >= ModelCount) {
			visible = false;
		} else {
			bucket = StaticBuckets[modelIndex];
			if (bucket.bucketIndex == STREAMLOD_INVALID_BUCKET) {
				visible = false;
			} else {
				bucketIdx = bucket.bucketIndex & kStaticBucketIndexMask;
				hasMidLod = (bucket.bucketIndex & kStaticBucketHasMid) != 0u;
				hasUltraFarLod = (bucket.bucketIndex & kStaticBucketHasUltra) != 0u;
				isLandmark = (bucket.bucketIndex & kStaticBucketIsLandmark) != 0u;
				if (bucketIdx >= BucketCount) {
					visible = false;
				}
			}
		}
	}

	// 1. Live active 5x5 (or uGridsToLoad^2) loaded-cell handoff culling on REFR origin cell.
	if (visible && ActiveGridEnabled != 0u && ActiveGridLength > 0u) {
		const int2 cellCoord = StreamLODWorldToCell(inst.posAndScale.xy);
		if (StreamLODIsCellAttached(cellCoord, ActiveGridOrigin, ActiveGridLength, ActiveMaskLoHi)) {
			historyFlags = trackMotion ? 4u : 0u;
			visible = false;
		}
	}

	// Compute exact world-space framing sphere using precomputed unit quaternion.
	float3 sphereCenterWorld = float3(0.0f, 0.0f, 0.0f);
	float boundRadius = 1.0f;
	float3 dv = float3(0.0f, 0.0f, 0.0f);
	float distSq = 0.0f;

	// 2. Camera-relative distance culling (landmarks use un-scaled base MaxDistance).
	if (visible) {
		const float scale = max(inst.posAndScale.w, 0.01f);
		sphereCenterWorld = inst.posAndScale.xyz + StreamLODRotateQuat(bucket.boundCenterAndRadius.xyz * scale, inst.rotQuat);
		boundRadius = max(bucket.boundCenterAndRadius.w * scale, 1.0f);

		dv = sphereCenterWorld - StreamLODStereoMidpointPos();
		distSq = dot(dv, dv);
		// The CPU checks that the eye moved at most 96 units and that both
		// frame-buffer positions were within 64 of their respective eyes.
		// Test the entire 256-unit range before adaptive LOD and Hi-Z.
		if (trackMotion) {
			const float d = sqrt(distSq);
			const float nearest = max(d - 256.0, 0.0);
			const float minPixels = isLandmark ? min(LandmarkCullParams.y, LandmarkCullParams.w) : LandmarkCullParams.w;
			potential = nearest * nearest <= LandmarkCullParams.z && (d + 256.0) * (d + 256.0) >= MinDistSq &&
				(boundRadius / max(nearest, 1.0)) * ProjScale >= minPixels;
		}
		const float effMaxDistSq = isLandmark ? LandmarkCullParams.x : MaxDistSq;
		if (distSq > effMaxDistSq || distSq < MinDistSq) {
			historyOnly = trackHistory && !isLandmark && distSq >= MinDistSq && distSq <= LandmarkCullParams.z;
			visible = historyOnly;
		}
	}

	// 3. World-space 6-plane frustum sphere culling (conservative IPD padding under VR stereo).
	if ((visible || potential) && (CullFlags & kStaticCullFlagFrustum) != 0u) {
#if defined(FRAMEBUFFER_STEREOSCOPIC)
		const float frustumRadius = boundRadius + 32.0f;
#else
		const float frustumRadius = boundRadius;
#endif
		// See CoversCameraMotion. Limit the plane rotation term by the
		// distance to the original eye, plus a fixed offset allowance.
		const float margin = 192.0 + 0.125 * sqrt(distSq);
		const float nearMargin = 192.0 + 0.034 * sqrt(distSq);
		[unroll]
		for (uint p = 0u; p < 6u; ++p) {
			const float side = dot(FrustumPlanes[p].xyz, sphereCenterWorld) - FrustumPlanes[p].w;
			if (side < -frustumRadius)
				visible = false;
			if (side < -frustumRadius - nearMargin)
				guarded = false;
			if (side < -frustumRadius - margin)
				potential = false;
		}
	}

	// 4. Screen-space projected pixel size culling (landmarks exempt from Adaptive LOD pixel boost).
	float dist = 1.0f;
	float projPx = 0.0f;
	if (visible) {
		dist = max(sqrt(distSq), 1.0f);
		projPx = (boundRadius / dist) * ProjScale;
		const float effMinPixelSize = isLandmark ? LandmarkCullParams.y : MinPixelSize;
		if (effMinPixelSize > 0.0f && projPx < effMinPixelSize) {
			historyOnly = trackHistory && !isLandmark && projPx >= LandmarkCullParams.w;
			visible = historyOnly;
		}
	}

	// 5. Conservative Hi-Z depth pyramid occlusion culling (Standard-Z & Reverse-Z; disabled under VR stereo).
	// Skip Hi-Z when camera is inside or nearly touching the object's bounding sphere
	// (e.g., giant nearby mountains) so near-plane clamping never falsely occludes it.
#if !defined(FRAMEBUFFER_STEREOSCOPIC)
	if (visible && HiZEnabled > 0.5f && HiZWidth > 0.0f && HiZHeight > 0.0f && dist > boundRadius * 1.05f) {
		const float4 clipCenter = mul(StreamLODCameraViewProj(0u), float4(dv, 1.0f));
		if (clipCenter.w > 0.0f) {
			const float2 uv = (clipCenter.xy / clipCenter.w) * float2(0.5f, -0.5f) + 0.5f;
			const float2 hiZSize = float2(HiZWidth, HiZHeight);
			const float2 tc = uv * hiZSize * HiZUVScale;
			const float rTexels = projPx / max(HiZTexelPixels, 1.0f);

			const float wantLevel = ceil(log2(max(2.0f * rTexels, 1.0f)));
			[branch]
			if (wantLevel <= (HiZMipCount - 1.0f)) {
				const int level = (int)wantLevel;
				const float mipScale = exp2((float)level);
				const float2 tcL = tc / mipScale;
				const float rTL = rTexels / mipScale;
				uint texMipW = 1u, texMipH = 1u, texMipCount = 1u;
				HiZ.GetDimensions((uint)level, texMipW, texMipH, texMipCount);
				const int2 dimL = min(
					max(int2(ceil(hiZSize / mipScale)), int2(1, 1)),
					max(int2((int)texMipW, (int)texMipH), int2(1, 1)));

				const int2 t0 = int2(floor(tcL - rTL));
				const int2 t1 = int2(floor(tcL + rTL));

				const float nearScale = max(dist - boundRadius, 0.0f) / dist;
				const float3 dvNear = dv * nearScale;
				const float4 clipNear = mul(StreamLODCameraViewProj(0u), float4(dvNear, 1.0f));
				if (clipNear.w > 1e-4f) {
					const float nearZ = clipNear.z / clipNear.w;

#if defined(STREAMLOD_REVERSE_Z)
					const bool reverseZ = true;
#else
					const bool reverseZ = (CullFlags & kStaticCullFlagReverseZ) != 0u;
#endif
					float tileRefDepth = reverseZ ? 1.0f : 0.0f;

					[unroll]
					for (int y = 0; y < 3; ++y) {
						[unroll]
						for (int x = 0; x < 3; ++x) {
							if (t0.x + x <= t1.x && t0.y + y <= t1.y) {
								const int2 coord = clamp(t0 + int2(x, y), int2(0, 0), dimL - 1);
								const float sampleDepth = HiZ.Load(int3(coord, level));
								tileRefDepth = reverseZ
									? min(tileRefDepth, sampleDepth)
									: max(tileRefDepth, sampleDepth);
							}
						}
					}

					const bool occluded = reverseZ
						? (nearZ < tileRefDepth - OcclusionBias)
						: (nearZ > tileRefDepth + OcclusionBias);
					if (occluded) {
						// Pad readback occlusion without changing the current draw.
						[branch] if (trackMotion && potential && guarded)
							covered = CoversFootprint(tc, rTexels + 36.0 / max(HiZTexelPixels, 1.0), nearZ, reverseZ);
						visible = false;
					}
				}
			}
		}
	}
#endif

	// Apply the same frustum, cell, visibility-bit and Hi-Z tests to
	// full-detail candidates. Never add a history-only instance to a draw.
	if (visible && historyOnly) {
		historyFlags = 1u;
		visible = false;
	} else if (!visible && potential) {
		historyFlags = guarded && !covered ? (2u | 8u) : 2u;
	}
	if (historyFlags != 0u)
		StaticModelCounts.InterlockedOr((3u * BucketCount + bucketIdx) * 4u, historyFlags);

	// 6. Compact surviving static instance into its per-model 3-tier indirect bucket,
	//    coalescing absent Mid/Ultra-Far tiers identically to CPU Render() to eliminate split draws,
	//    and emitting both neighbor tiers across the narrow cross-fade band for pop-free transitions.
	if (visible) {
		const bool forceFar = (CullFlags & kStaticCullFlagForceFarLod) != 0u;
		uint tierA = 0u;
		uint tierB = 0xFFFFFFFFu;
		if (forceFar) {
			tierA = hasUltraFarLod ? 2u : (hasMidLod ? 1u : 0u);
		} else {
			const float3 instDv = inst.posAndScale.xyz - StreamLODStereoMidpointPos();
			const float instDist = sqrt(dot(instDv, instDv));
			const float4 effTierFade = isLandmark ? LandmarkTierCrossFadeHalf : TierCrossFadeHalf;
			const float midDist = effTierFade.z;
			const float midHalf = effTierFade.x;
			const float farDist = effTierFade.w;
			const float farHalf = effTierFade.y;

			if (hasUltraFarLod && farDist > 1.0f && instDist > (farDist - farHalf)) {
				const uint lowerTier = hasMidLod ? 1u : 0u;
				if (farHalf > 1.0f && instDist < (farDist + farHalf)) {
					tierA = lowerTier;
					tierB = 2u;
				} else {
					tierA = 2u;
				}
			} else if (hasMidLod && midDist > 1.0f && instDist > (midDist - midHalf)) {
				if (midHalf > 1.0f && instDist < (midDist + midHalf)) {
					tierA = 0u;
					tierB = 1u;
				} else {
					tierA = 1u;
				}
			} else {
				tierA = 0u;
			}
		}

		const uint counterByteA = (bucketIdx * 3u + tierA) * 4u;
		uint localSlotA = 0u;
		StaticModelCounts.InterlockedAdd(counterByteA, 1u, localSlotA);
		if (localSlotA < bucket.instanceCapacity) {
			const uint writeIdxA = bucket.instanceOffset + tierA * bucket.instanceCapacity + localSlotA;
			StaticVisibleIndices[writeIdxA] = idx;
			InterlockedAdd(sGroupVisibleCount, 1u);
		}

		if (tierB != 0xFFFFFFFFu) {
			const uint counterByteB = (bucketIdx * 3u + tierB) * 4u;
			uint localSlotB = 0u;
			StaticModelCounts.InterlockedAdd(counterByteB, 1u, localSlotB);
			if (localSlotB < bucket.instanceCapacity) {
				const uint writeIdxB = bucket.instanceOffset + tierB * bucket.instanceCapacity + localSlotB;
				StaticVisibleIndices[writeIdxB] = idx;
			}
		}
	}

	GroupMemoryBarrierWithGroupSync();
	if (gtid == 0u && sGroupVisibleCount > 0u) {
		TotalVisibleCounter.InterlockedAdd(0u, sGroupVisibleCount);
	}
}
