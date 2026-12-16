#include "SparseVolumetrics/FluidCardCommon.hlsli"
#include "SparseVolumetrics/FluidCardSim.hlsli"

Texture2D<float4> Flow : register(t0);
Texture2D<float4> Gas : register(t1);
Texture2D<float> Pressure : register(t2);
Texture3D<float4> WindField : register(t3);
SamplerState LinearClamp : register(s0);
RWTexture2D<float4> NextFlow : register(u0);
RWTexture2D<float4> NextGas : register(u1);
RWTexture2D<float> NextPressure : register(u2);

// Four 16x16 groups along each axis. The dense dispatch list can address
// any resident tile, including holes left by recently culled emitters.
[numthreads(16, 16, 1)]
void Advect(uint2 id : SV_DispatchThreadID)
{
	Tile tile = Tiles[id.x >> 6];
	uint2 cell = id & 63;
	uint2 p = uint2(tile.offsetSeedClear.xy) + cell;
	float2 uv = (float2(cell) + 0.5) / 64.0;
	float dt = Time.x;
	float2 v = 0.0;
	float4 gas = 0.0;
	// On reassignment no previous-owner data may enter the backtrace.
	[branch] if (tile.offsetSeedClear.w == 0.0) {
		float2 trace = uv - Flow[p].xy * (dt / 64.0);
		float2 prev = AtlasUV(tile.offsetSeedClear.xy, trace, Time.z);
		v = Flow.SampleLevel(LinearClamp, prev, 0).xy;
		gas = Gas.SampleLevel(LinearClamp, prev, 0);
		// Open sides and a fresh-air inlet prevent recirculating hot boundary texels.
		gas *= saturate(min(trace.y, min(trace.x, 1.0 - trace.x)) * 64.0);
	}

	float3 wind = GlobalWind.xyz;
	[branch] if (tile.fieldUV.w > 0.0)
		wind = WindField.SampleLevel(LinearClamp, clamp(tile.fieldUV.xyz, 0.016, 0.984), 0).xyz * GlobalWind.w;
	float2 air = Forces.w * float2(dot(wind, tile.rightMotion.xyz), dot(wind, tile.upMotion.xyz));
	air += float2(tile.rightMotion.w, tile.upMotion.w);
	air *= 42.0 * rsqrt(16.0 + dot(air, air));

	// A varying fuel bed sheds independent vortices. Frequencies and phases
	// are independent of the allocator's physical slot and camera motion.
	float x = uv.x * 2.0 - 1.0;
	float phase = tile.offsetSeedClear.z;
	float time = Time.y;
	float eddy = sin(17.0 * x + phase + time * 9.7) + 0.6 * sin(33.0 * x - time * 14.1 + phase * 3.1);
	float surge = sin(8.0 * x + time * 6.8 + phase) + 0.6 * sin(5.0 * x - time * 10.3 + phase);
	float jet = saturate(0.88 - 1.9 * abs(x) + 0.56 * eddy + 0.32 * surge);
	float feed = jet * saturate(1.65 - uv.y * 15.0);
	// Seed a short, already lit cone on a cold start, including when paused.
	// Every channel is independent of the previous occupant.
	if (tile.offsetSeedClear.w > 0.0) {
		float core = saturate(1.3 - 2.7 * abs(x) - 2.4 * uv.y + 0.16 * eddy);
		gas = float4(0.25 * feed, 1.14 * core, 0.0, core);
		v = float2(4.0 * surge, 39.0) * core;
	}
	float burn = min(gas.x, dt * (1.4 + 1.3 * gas.y));
	float cooling = Time.x * Forces.z * (0.52 + 1.20 * uv.y + 0.42 * abs(x));
	gas.x = min(1.0, gas.x - burn + dt * 12.0 * feed);
	gas.y = clamp(gas.y + 1.6 * burn + dt * 15.0 * feed - cooling, 0.0, 1.18);
	float soot = smoothstep(0.08, 0.32, gas.y) * (1.0 - smoothstep(0.32, 0.75, gas.y));
	gas.z = saturate(gas.z + dt * 1.55 * soot - dt * (Time.w + gas.y) * gas.z);
	gas.w = max(saturate(gas.y * 1.6), gas.w * saturate(1.0 - dt * 1.8));

	// Velocity is in cells/second. Relax towards ambient flow above the wick.
	v += dt * (air * (1.1 + 3.0 * uv.y) - 2.1 * v);
	v.y += dt * Forces.x * (gas.y + 0.24 * gas.w);
	v += feed * dt * float2(270.0 * surge, 360.0 + 190.0 * eddy);
	if (cell.x == 0 || cell.x == 63)
		v.x = 0.0;
	if (cell.y == 0)
		v.y = max(v.y, 0.0);
	NextFlow[p] = float4(clamp(v, -96.0, 96.0), 0.0, 0.0);
	NextGas[p] = gas;
}

struct Stencil
{
	uint2 p, l, r, b, t;
};

Stencil Neighbors(uint2 id)
{
	uint2 cell = id & 63;
	Stencil s;
	s.p = uint2(Tiles[id.x >> 6].offsetSeedClear.xy) + cell;
	s.l = s.p - uint2(min(cell.x, 1u), 0);
	s.r = s.p + uint2(min(63u - cell.x, 1u), 0);
	s.b = s.p - uint2(0, min(cell.y, 1u));
	s.t = s.p + uint2(0, min(63u - cell.y, 1u));
	return s;
}

[numthreads(16, 16, 1)]
void Divergence(uint2 id : SV_DispatchThreadID)
{
	Stencil s = Neighbors(id);
	float2 dx = Flow[s.r].xy - Flow[s.l].xy;
	float2 dy = Flow[s.t].xy - Flow[s.b].xy;
	float div = 0.5 * (dx.x + dy.y);
	NextFlow[s.p] = float4(Flow[s.p].xy, div, 0.5 * (dx.y - dy.x));
	// First Jacobi iteration from zero pressure, also clears reused tiles.
	NextPressure[s.p] = -0.25 * div;
}

[numthreads(16, 16, 1)]
void Jacobi(uint2 id : SV_DispatchThreadID)
{
	Stencil s = Neighbors(id);
	float sum = Pressure[s.l] + Pressure[s.r] + Pressure[s.b] + Pressure[s.t];
	NextPressure[s.p] = 0.25 * (sum - Flow[s.p].z);
}

[numthreads(16, 16, 1)]
void Project(uint2 id : SV_DispatchThreadID)
{
	Stencil s = Neighbors(id);
	float4 flow = Flow[s.p];
	float2 gradient = float2(abs(Flow[s.r].w) - abs(Flow[s.l].w), abs(Flow[s.t].w) - abs(Flow[s.b].w));
	float2 normal = gradient * rsqrt(dot(gradient, gradient) + 1e-5);
	flow.xy += 9.0 * Forces.y * Time.x * flow.w * float2(normal.y, -normal.x);
	flow.xy -= 0.5 * float2(Pressure[s.r] - Pressure[s.l], Pressure[s.t] - Pressure[s.b]);
	NextFlow[s.p] = flow;
}
