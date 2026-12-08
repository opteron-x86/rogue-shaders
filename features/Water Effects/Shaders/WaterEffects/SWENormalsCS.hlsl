// Derives world-space SWE wave normals, height, and curl/foam mask from the SWE state grid (DX11 SM 5.0).
// Output R16G16B16A16_FLOAT:
//   .xy = world-space wave slope / normal perturbation (-dh/dx, -dh/dy)
//   .z  = smoothed wave height h
//   .w  = vorticity / steepness / splash foam mask in [0, 1]

cbuffer SWENormalsCB : register(b0)
{
	uint GridResolution;
	float InvCellSize;
	float NormalScale;
	float FoamScale;
};

Texture2D<float4> StateTex : register(t0);
RWTexture2D<float4> NormalsUAV : register(u0);

float4 LoadState(int2 coord)
{
	int res = int(GridResolution);
	int2 clamped = clamp(coord, int2(0, 0), int2(res - 1, res - 1));
	float4 val = StateTex.Load(int3(clamped, 0));
	return all(isfinite(val)) ? val : float4(0.0, 0.0, 0.0, 0.0);
}

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	if (dispatchID.x >= GridResolution || dispatchID.y >= GridResolution)
		return;

	if (dispatchID.x <= 1 || dispatchID.y <= 1 || dispatchID.x >= GridResolution - 2 || dispatchID.y >= GridResolution - 2) {
		NormalsUAV[dispatchID.xy] = float4(0.0, 0.0, 0.0, 0.0);
		return;
	}

	int2 p = int2(dispatchID.xy);

	float4 c = LoadState(p);
	float4 l = LoadState(p + int2(-1, 0));
	float4 r = LoadState(p + int2(1, 0));
	float4 d = LoadState(p + int2(0, -1));
	float4 u = LoadState(p + int2(0, 1));
	float tl = LoadState(p + int2(-1, 1)).x;
	float tr = LoadState(p + int2(1, 1)).x;
	float bl = LoadState(p + int2(-1, -1)).x;
	float br = LoadState(p + int2(1, -1)).x;

	// 3x3 Sobel partial derivatives produce smooth, alias-free circular wave normals.
	float dhdx = ((tr + 2.0 * r.x + br) - (tl + 2.0 * l.x + bl)) * (0.125 * InvCellSize);
	float dhdy = ((tl + 2.0 * u.x + tr) - (bl + 2.0 * d.x + br)) * (0.125 * InvCellSize);

	float2 uv = (float2(dispatchID.xy) + 0.5) / float(GridResolution);
	float edgeDist = min(min(uv.x, 1.0 - uv.x), min(uv.y, 1.0 - uv.y));
	float edgeFade = smoothstep(0.015, 0.10, edgeDist);

	float2 slope = clamp(float2(-dhdx, -dhdy) * NormalScale, -0.85, 0.85) * edgeFade;

	// Approximate velocity vorticity (dv/dx - du/dy) + wave steepness + impulse foam.
	float dvdx = (r.z - l.z) * (0.5 * InvCellSize);
	float dudy = (u.y - d.y) * (0.5 * InvCellSize);
	float curl = abs(dvdx - dudy);
	float steepness = length(slope);
	float foam = saturate((c.w * 0.72 + curl * 6.5 + steepness * 0.42) * FoamScale) * edgeFade;

	float4 result = float4(slope.x, slope.y, c.x * edgeFade, foam);
	NormalsUAV[dispatchID.xy] = all(isfinite(result)) ? result : float4(0.0, 0.0, 0.0, 0.0);
}
