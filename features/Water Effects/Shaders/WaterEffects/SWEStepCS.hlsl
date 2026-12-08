// Camera-snapped 2D Shallow Water Equations (SWE) compute step (DX11 SM 5.0).
// Uses a single-pass semi-implicit staggered MAC-grid formulation stored in R16G16B16A16_FLOAT:
//   .x = height h(i, j)
//   .y = normalized X-flux u(i+1/2, j)
//   .z = normalized Y-flux v(i, j+1/2)
//   .w = local splash/turbulence foam activity in [0, 1]

struct SWEImpulse
{
	float2 worldPosXY;
	float radius;
	float strength;

	float2 velocityXY;
	float foamAmount;
	uint flags;
};

cbuffer SWEStepCB : register(b0)
{
	int2 TexelShift;
	uint GridResolution;
	uint ImpulseCount;

	float2 WorldOriginXY;
	float CellSize;
	float InvCellSize;

	float Dt;
	float WaveSpeed;
	float Damping;
	float SimTime;

	float2 WindVelocity;
	float WindTurbulence;
	float RainIntensity;

	uint ClearState;
	float CflAlpha;
	float CflBeta;
	float RippleStrength;
};

Texture2D<float4> PrevStateTex : register(t0);
StructuredBuffer<SWEImpulse> Impulses : register(t1);
RWTexture2D<float4> CurrStateUAV : register(u0);

static const uint IMPULSE_FLAG_RING = 1u;
static const uint IMPULSE_FLAG_WAKE = 2u;

float4 LoadPrevState(int2 coord)
{
	int res = int(GridResolution);
	if (ClearState != 0 || coord.x < 0 || coord.y < 0 || coord.x >= res || coord.y >= res)
		return float4(0.0, 0.0, 0.0, 0.0);

	float4 val = PrevStateTex.Load(int3(coord, 0));
	return all(isfinite(val)) ? val : float4(0.0, 0.0, 0.0, 0.0);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (dispatchID.x >= GridResolution || dispatchID.y >= GridResolution)
		return;

	// Enforce calm zero boundary on outer 2 texels to prevent reflections and wrap artifacts.
	if (dispatchID.x <= 1 || dispatchID.y <= 1 || dispatchID.x >= GridResolution - 2 || dispatchID.y >= GridResolution - 2) {
		CurrStateUAV[dispatchID.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	float2 uv = (float2(dispatchID.xy) + 0.5) / float(GridResolution);
	float edgeDist = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
	float sponge = smoothstep(0.01, 0.11, edgeDist);

	int2 prevCoord = int2(dispatchID.xy) + TexelShift;
	float4 c = LoadPrevState(prevCoord);
	float4 l = LoadPrevState(prevCoord + int2(-1, 0));
	float4 r = LoadPrevState(prevCoord + int2(1, 0));
	float4 d = LoadPrevState(prevCoord + int2(0, -1));
	float4 u = LoadPrevState(prevCoord + int2(0, 1));

	// Smooth absorbing sponge layer damps outgoing waves before they reach the grid border.
	float velDamp = Damping * lerp(0.78, 1.0, sponge);
	float heightDamp = pow(max(Damping, 0.001), 0.55) * lerp(0.80, 1.0, sponge);

	// Staggered MAC-grid semi-implicit flux update (eliminates collocated checkerboard modes).
	float uRight = velDamp * c.y - CflAlpha * (r.x - c.x);
	float uLeft = velDamp * l.y - CflAlpha * (c.x - l.x);
	float vUp = velDamp * c.z - CflAlpha * (u.x - c.x);
	float vDown = velDamp * d.z - CflAlpha * (c.x - d.x);

	float lapH = 0.25 * (l.x + r.x + d.x + u.x) - c.x;
	float divUV = (uRight - uLeft) + (vUp - vDown);
	float newH = heightDamp * (c.x + 0.004 * lapH) - CflBeta * divUV;

	float foamDecay = exp(-1.65 * Dt);
	float newFoam = c.w * foamDecay * sponge;

	float2 worldXY = WorldOriginXY + (float2(dispatchID.xy) + 0.5) * CellSize;

	// Inject real-time actor wading/swimming wakes, splashes, and raindrop impulses.
	const uint count = min(ImpulseCount, 64u);
	[loop] for (uint i = 0; i < count; ++i)
	{
		SWEImpulse imp = Impulses[i];
		float radius = max(imp.radius, CellSize * 1.25);
		float2 delta = worldXY - imp.worldPosXY;
		float r2 = dot(delta, delta);
		float maxR = radius * 2.25;
		if (r2 > maxR * maxR)
			continue;

		float distNorm = sqrt(r2) / radius;
		float gaussian = exp(-distNorm * distNorm * 1.85);

		if ((imp.flags & IMPULSE_FLAG_WAKE) != 0u) {
			// Directional Kelvin bow wave: slight crest ahead, gentle trough behind.
			float wakeGrad = dot(delta / radius, imp.velocityXY);
			newH += imp.strength * gaussian * (0.48 * wakeGrad - 0.30) * sponge;
			uRight += imp.velocityXY.x * imp.strength * 0.22 * gaussian * sponge;
			vUp += imp.velocityXY.y * imp.strength * 0.22 * gaussian * sponge;
		} else {
			// Zero-mean radial profile preserves mean water level while generating crisp expanding rings.
			float ringProfile = (1.0 - 0.72 * distNorm * distNorm) * gaussian;
			newH += imp.strength * ringProfile * sponge;
		}

		newFoam = saturate(newFoam + imp.foamAmount * gaussian * sponge);
	}

	// Optional subtle wind-gust wave excitation aligned with external/sky wind field.
	if (WindTurbulence > 0.005 && Dt > 0.0) {
		float windLen = length(WindVelocity);
		float2 windDir = (windLen > 1e-4) ? (WindVelocity / windLen) : float2(1.0, 0.0);
		float2 windPerp = float2(-windDir.y, windDir.x);

		float along = dot(worldXY, windDir);
		float across = dot(worldXY, windPerp);
		float gustEnv = 0.5 + 0.5 * sin(along * 0.0045 - SimTime * (1.2 + windLen * 0.8) + sin(across * 0.0031 + SimTime * 0.4));
		float capillary = sin(along * 0.055 - SimTime * (3.6 + windLen * 1.5) + 0.65 * sin(across * 0.032 - SimTime * 1.1));
		float crossWave = sin((along * 0.72 + across * 0.69) * 0.041 - SimTime * (2.8 + windLen));

		float windForcing = (capillary * 0.65 + crossWave * 0.35) * gustEnv * min(WindTurbulence, 2.0) * 0.032 * Dt * sponge;
		newH += windForcing;
	}

	// Clamp amplitudes and sanitize against NaN/Inf to guarantee unconditional ping-pong stability.
	newH = clamp(newH, -3.5, 3.5);
	uRight = clamp(uRight, -3.5, 3.5);
	vUp = clamp(vUp, -3.5, 3.5);
	newFoam = saturate(newFoam + saturate(abs(divUV) * 1.6) * 0.12 * sponge);

	float4 outState = float4(newH, uRight, vUp, newFoam);
	CurrStateUAV[dispatchID.xy] = all(isfinite(outState)) ? outState : float4(0.0, 0.0, 0.0, 0.0);
}
