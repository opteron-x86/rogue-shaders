// Sparse active-brick fluid emitter, actor-collider, and 3D wind-field injection pass (SM 5.0).
// Dispatched via DispatchIndirect strictly over active bricks (groups = activeBricks*2, 2, 4).

#include "SparseVolumetrics/Common.hlsli"

cbuffer FluidSimCB : register(b0)
{
	uint4 GridBricks;
	uint4 AtlasBricks;
	float4 VoxelAndTime;
	float4 EmitterAndColliderCounts;
	float4 CombustionParams;
	float4 DecayParams;
	float4 ScaleParams;
	float4 GridToWindOffset;
	float4 WindInvExtentAndStrength;
	float4 GlobalWindAndGust;
	uint4 PassParams;
	float4 GridExtentAndBrickSize;
};

Texture3D<float4> VelocitySrc : register(t0);
Texture3D<float4> StateSrc : register(t1);
Texture3D<float> PressureSrc : register(t2);
Texture3D<uint> IndirectionTable : register(t3);
StructuredBuffer<ActiveBrickGPU> ActiveBricks : register(t4);
StructuredBuffer<FluidEmitterGPU> Emitters : register(t5);
StructuredBuffer<FluidColliderGPU> Colliders : register(t6);
Texture3D<float4> ExternalWindField : register(t7);

RWTexture3D<float4> VelocityOut : register(u0);
RWTexture3D<float4> StateOut : register(u1);

SamplerState SamplerPointClamp : register(s0);
SamplerState SamplerLinearClamp : register(s1);

[numthreads(8, 8, 4)] void main(uint3 groupId : SV_GroupID, uint3 gtid : SV_GroupThreadID) {
	uint activeIdx = groupId.x >> 1u;
	if (activeIdx >= GridBricks.w)
		return;

	uint3 localVoxel = uint3(((groupId.x & 1u) << 3u) + gtid.x, (groupId.y << 3u) + gtid.y, (groupId.z << 2u) + gtid.z);
	ActiveBrickGPU brick = ActiveBricks[activeIdx];
	uint physId = brick.physicalIdAndFlags & 0xFFFFu;
	bool clearBrick = (brick.physicalIdAndFlags & kBrickFlagClear) != 0u;

	uint3 virtBrick = uint3(brick.virtualX, brick.virtualY, brick.virtualZ);
	uint3 virtVoxel = virtBrick * kBrickSize + localVoxel;
	uint3 atlasCoord = PhysicalBrickOrigin(physId) + localVoxel;

	float voxelSize = VoxelAndTime.x;
	float dt = VoxelAndTime.z;
	float simTime = VoxelAndTime.w;
	float3 posGrid = (float3(virtVoxel) + 0.5) * voxelSize;

	float4 vel = clearBrick ? float4(0.0, 0.0, 0.0, 0.0) : SanitizeFloat4(VelocitySrc.Load(int4(int3(atlasCoord), 0)));
	float4 state = clearBrick ? float4(0.0, 0.0, 0.0, 0.0) : SanitizeFloat4(StateSrc.Load(int4(int3(atlasCoord), 0)));

	// 1. Inject active emitters (campfires, hearths, braziers, torches, steam jets, waterfall mist, spells)
	uint emitterCount = uint(EmitterAndColliderCounts.x + 0.5);
	[loop] for (uint i = 0u; i < emitterCount; ++i)
	{
		FluidEmitterGPU em = Emitters[i];
		float radius = max(em.posGridAndRadius.w, voxelSize * 1.25);
		float height = max(em.velAndHeight.w, radius);
		float3 delta = posGrid - em.posGridAndRadius.xyz;

		// Fast bounding-sphere reject before evaluating plume kernel
		float maxReach = max(radius, height) * 1.35;
		if (dot(delta, delta) > maxReach * maxReach)
			continue;

		float horizDist = length(delta.xy);
		float vertOffset = delta.z;
		float radialMask = 1.0 - smoothstep(radius * 0.2, radius, horizDist);
		float vertMask = 1.0 - smoothstep(0.0, height, abs(vertOffset - height * 0.25));
		float mask = radialMask * vertMask;

		if (mask > 1e-4) {
			float turbAmp = em.turbKindPhaseFlags.x;
			float phase = em.turbKindPhaseFlags.z;
			float3 noiseCoord = posGrid * (0.045 * VoxelAndTime.y * 10.0) + float3(0.0, 0.0, -simTime * 2.4) + phase;
			float3 curl = ProceduralCurl3D(noiseCoord);
			float flicker = 0.78 + 0.34 * saturate(curl.z * 0.5 + 0.5);
			float w = mask * dt * flicker;

			float targetFuel = em.fuelTempDensityTint.x;
			float targetTemp = em.fuelTempDensityTint.y;
			float smokeRate = em.fuelTempDensityTint.z;
			float mediumTint = em.fuelTempDensityTint.w;

			float addedDensity = smokeRate * w * 1.35;
			float prevDensity = max(state.x, 0.0);
			float newDensity = min(prevDensity + addedDensity, 6.0);
			if (addedDensity > 1e-4) {
				float blendWeight = saturate(addedDensity / max(newDensity, 1e-4));
				state.w = lerp(state.w, mediumTint, blendWeight);
			}
			state.x = newDensity;

			if (targetTemp > 0.01) {
				float tempDrive = saturate(mask * dt * 6.5 * flicker);
				state.y = max(state.y, lerp(state.y, targetTemp * (0.85 + 0.3 * curl.x), tempDrive));
			}
			if (targetFuel > 0.01) {
				state.z = min(state.z + targetFuel * w * 1.15, 5.0);
			}

			float3 injectVel = em.velAndHeight.xyz + curl * (turbAmp * 65.0);
			float velBlend = saturate(mask * dt * 5.0);
			vel.xyz = lerp(vel.xyz, injectVel, velBlend);
		}
	}

	// 2. Player & NPC body collision capsules: walking or sprinting through smoke parts & swirls it
	uint colliderCount = uint(EmitterAndColliderCounts.y + 0.5);
	[loop] for (uint c = 0u; c < colliderCount; ++c)
	{
		FluidColliderGPU col = Colliders[c];
		float colRadius = max(col.baseGridAndRadius.w, 16.0);
		float colHeight = max(col.velAndHeight.w, 40.0);
		float3 rel = posGrid - col.baseGridAndRadius.xyz;

		if (rel.z < -colRadius || rel.z > colHeight + colRadius)
			continue;

		float clampedZ = clamp(rel.z, 0.0, colHeight);
		float3 closest = float3(0.0, 0.0, clampedZ);
		float3 pushDir = rel - closest;
		float dist = length(pushDir);
		float influenceRadius = colRadius * 1.85;

		if (dist < influenceRadius) {
			float falloff = 1.0 - smoothstep(colRadius * 0.35, influenceRadius, dist);
			float3 radialDir = (dist > 1e-3) ? (pushDir / dist) : float3(0.0, 1.0, 0.0);
			float3 actorVel = col.velAndHeight.xyz;
			float actorSpeed = length(actorVel);

			// Radial displacement around body + forward/swirl wake proportional to actor movement speed
			float3 swirl = cross(float3(0.0, 0.0, 1.0), radialDir) * (actorSpeed * 0.45);
			float3 impulse = actorVel * 1.35 + radialDir * (45.0 + actorSpeed * 0.85) + swirl;
			vel.xyz += impulse * (falloff * saturate(dt * 8.0));

			// Gently clear core interior of solid actor body so smoke wraps around rather than through
			if (dist < colRadius * 0.65) {
				state.x *= lerp(1.0, 0.72, falloff);
			}
		}
	}

	// 3. External 3D Wind Field coupling (TreeWind 64x64x32 Texture3D or global wind fallback)
	float windCoupling = ScaleParams.z;
	if (windCoupling > 1e-4 && (state.x > 1e-3 || state.y > 0.05 || state.z > 1e-3)) {
		float3 windMPS = GlobalWindAndGust.xyz;
		float gust = GlobalWindAndGust.w;

		if (GridToWindOffset.w > 0.5) {
			float3 windUV = (posGrid + GridToWindOffset.xyz) * WindInvExtentAndStrength.xyz;
			if (all(windUV >= 0.0) && all(windUV <= 1.0)) {
				float4 sampled = SanitizeFloat4(ExternalWindField.SampleLevel(SamplerLinearClamp, windUV, 0.0));
				windMPS = sampled.xyz * WindInvExtentAndStrength.w;
				gust = sampled.w;
			}
		} else {
			// Add coherent curl gust modulation when only global wind vector is supplied
			float3 gustCurl = ProceduralCurl3D(posGrid * 0.008 + float3(simTime * 0.35, simTime * 0.21, 0.0));
			windMPS += gustCurl * (0.45 + gust * 1.25);
		}

		float3 targetWindVel = windMPS * (kSkyrimUnitsPerMeter * windCoupling);
		// Hot core fire resists wind slightly more than cooler rising smoke plumes
		float dragScale = lerp(2.2, 0.75, saturate(state.y * 0.45));
		vel.xyz = lerp(vel.xyz, targetWindVel + float3(0.0, 0.0, vel.z), saturate(dt * dragScale * 0.65));
	}

	// Clamp to safe physical speed envelope and sanitize against NaN/Inf
	float maxSpeed = max(ScaleParams.w, 256.0);
	float speed = length(vel.xyz);
	if (speed > maxSpeed)
		vel.xyz *= maxSpeed / speed;

	vel = SanitizeFloat4(vel);
	state = SanitizeFloat4(float4(clamp(state.x, 0.0, 8.0), clamp(state.y, 0.0, 6.0), clamp(state.z, 0.0, 6.0), clamp(state.w, -1.0, 1.0)));

	VelocityOut[atlasCoord] = vel;
	StateOut[atlasCoord] = state;
}
