// Online Neural Radiance Cache — Pass 2: In-Place GPU Adam Optimizer & Telemetry Writer (DX11 SM 5.0).
//
// Updates all 1,635 MLP weights and all touched entries across the 65,536-bucket (4-level) spatial hash grid
// using Adam (beta1=0.9, beta2=0.99, eps=1e-4) with gradient clipping and IEEE-754 NaN/Inf guards.
// Clears gradient accumulators for the next frame and emits the 4-float live convergence telemetry packet.
//
// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.

#include "NeuralRadianceCache/NRCCommon.hlsli"

// Unified u0..u7 layout (matches DX12/NRCTrain_SM66.cs.hlsl OptimizeAdam entry point).
RWStructuredBuffer<int> MlpGradInt : register(u0);
RWStructuredBuffer<int> HashGradInt : register(u1);
RWStructuredBuffer<uint> TrainStatsInt : register(u2);
RWStructuredBuffer<float> MlpWeights : register(u3);
RWStructuredBuffer<float2> MlpAdamMV : register(u4);     // .x = m, .y = v
RWStructuredBuffer<float2> HashFeatures : register(u5);  // 65,536 float2 buckets
RWStructuredBuffer<float4> HashAdamMV : register(u6);    // .xy = m, .zw = v
RWStructuredBuffer<float4> TelemetryOut : register(u7);  // [meanLoss, validSamples, touchedBuckets, activeBuckets]

groupshared uint gs_touchedBuckets;
groupshared uint gs_activeBuckets;

void ApplyAdamScalar(inout float param, inout float m, inout float v, float grad, float lr, float bc1, float bc2, float weightDecay, float paramClamp)
{
	float g = NRCIsFiniteFloat(grad) ? clamp(grad, -NRC_ADAM_GRAD_CLIP, NRC_ADAM_GRAD_CLIP) : 0.0;
	if (weightDecay > 0.0) {
		g += weightDecay * param;
	}

	float mNext = NRC_ADAM_BETA1 * m + (1.0 - NRC_ADAM_BETA1) * g;
	float vNext = NRC_ADAM_BETA2 * v + (1.0 - NRC_ADAM_BETA2) * g * g;
	float mHat = mNext * bc1;
	float vHat = max(vNext * bc2, 0.0);

	float step = lr * mHat / (sqrt(vHat) + NRC_ADAM_EPS);
	float pNext = clamp(param - step, -paramClamp, paramClamp);

	if (NRCIsFiniteFloat(pNext) && NRCIsFiniteFloat(mNext) && NRCIsFiniteFloat(vNext)) {
		param = pNext;
		m = mNext;
		v = vNext;
	} else {
		param = NRCSanitizeFloat(param);
		m = 0.0;
		v = 0.0;
	}
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint groupIndex : SV_GroupIndex) {
	if (groupIndex == 0u) {
		gs_touchedBuckets = 0u;
		gs_activeBuckets = 0u;
	}
	GroupMemoryBarrierWithGroupSync();

	uint tid = dtid.x;
	uint currStatBase = (FrameIndex & 1u) * 4u;
	uint prevStatBase = ((FrameIndex + 1u) & 1u) * 4u;

	uint validSamples = TrainStatsInt[currStatBase + 1u];
	float invSampleScale = (validSamples > 0u) ? (NRC_INV_GRAD_FIXED_SCALE / float(validSamples)) : 0.0;

	// Adam bias-correction factors (clamped step index avoids denormal pow underflow)
	uint stepIdx = max(TrainingStep, 1u);
	float bc1 = rcp(max(1.0 - pow(NRC_ADAM_BETA1, float(min(stepIdx, 2000u))), 1e-4));
	float bc2 = rcp(max(1.0 - pow(NRC_ADAM_BETA2, float(min(stepIdx, 4000u))), 1e-4));
	float lr = clamp(NRCSanitizeFloat(LearningRate), 1e-5, 0.1);

	// 1. Update all 1,635 MLP weights (threads 0..1634)
	if (tid < NRC_MLP_WEIGHT_COUNT) {
		int gradInt = MlpGradInt[tid];
		MlpGradInt[tid] = 0;

		if (validSamples > 0u) {
			float w = NRCSanitizeFloat(MlpWeights[tid]);
			float2 mv = NRCSanitizeFloat2(MlpAdamMV[tid]);
			float g = float(gradInt) * invSampleScale;
			float wd = (tid < NRC_OFFSET_B2) ? NRC_ADAM_WEIGHT_DECAY : 0.0;
			ApplyAdamScalar(w, mv.x, mv.y, g, lr, bc1, bc2, wd, 8.0);
			MlpWeights[tid] = w;
			MlpAdamMV[tid] = mv;
		}
	}

	// 2. Update touched entries across all 65,536 spatial hash buckets (threads 0..65535)
	if (tid < NRC_TOTAL_HASH_BUCKETS) {
		uint gradBase = tid * 2u;
		int gxInt = HashGradInt[gradBase + 0u];
		int gyInt = HashGradInt[gradBase + 1u];
		HashGradInt[gradBase + 0u] = 0;
		HashGradInt[gradBase + 1u] = 0;

		float4 mv = HashAdamMV[tid];
		bool touched = (gxInt != 0 || gyInt != 0) && (validSamples > 0u);
		if (touched) {
			float2 hVal = NRCSanitizeFloat2(HashFeatures[tid]);
			mv = float4(NRCSanitizeFloat2(mv.xy), max(NRCSanitizeFloat2(mv.zw), 0.0));

			// Sparse hash buckets only receive gradients from local samples; normalize gently so
			// fine voxels converge quickly without coarse-voxel gradient spikes.
			float hashGradScale = NRC_INV_GRAD_FIXED_SCALE * rcp(max(sqrt(float(validSamples) * (1.0 / 256.0)), 1.0));
			float hashLr = min(lr * 2.0, 0.1);

			ApplyAdamScalar(hVal.x, mv.x, mv.z, float(gxInt) * hashGradScale, hashLr, bc1, bc2, 0.0, 4.0);
			ApplyAdamScalar(hVal.y, mv.y, mv.w, float(gyInt) * hashGradScale, hashLr, bc1, bc2, 0.0, 4.0);

			HashFeatures[tid] = hVal;
			HashAdamMV[tid] = mv;
			InterlockedAdd(gs_touchedBuckets, 1u);
		}

		if (mv.z > 1e-12 || mv.w > 1e-12) {
			InterlockedAdd(gs_activeBuckets, 1u);
		}
	}

	GroupMemoryBarrierWithGroupSync();

	if (groupIndex == 0u) {
		if (gs_touchedBuckets > 0u) {
			InterlockedAdd(TrainStatsInt[currStatBase + 2u], gs_touchedBuckets);
		}
		if (gs_activeBuckets > 0u) {
			InterlockedAdd(TrainStatsInt[currStatBase + 3u], gs_activeBuckets);
		}
	}

	// Thread 0 publishes frame F loss + sample count and previous frame's race-free hash bucket counts,
	// then resets the previous frame's double-buffered stat slot to 0 for frame F+1.
	if (tid == 0u) {
		uint lossSumInt = TrainStatsInt[currStatBase + 0u];
		float meanLoss = (validSamples > 0u) ? (float(lossSumInt) / (NRC_LOSS_FIXED_SCALE * float(validSamples))) : 0.0;
		uint prevTouched = TrainStatsInt[prevStatBase + 2u];
		uint prevActive = TrainStatsInt[prevStatBase + 3u];

		TelemetryOut[0] = float4(
			NRCSanitizeFloat(meanLoss),
			float(validSamples),
			float(prevTouched),
			float(prevActive));

		TrainStatsInt[prevStatBase + 0u] = 0u;
		TrainStatsInt[prevStatBase + 1u] = 0u;
		TrainStatsInt[prevStatBase + 2u] = 0u;
		TrainStatsInt[prevStatBase + 3u] = 0u;
	}
}
