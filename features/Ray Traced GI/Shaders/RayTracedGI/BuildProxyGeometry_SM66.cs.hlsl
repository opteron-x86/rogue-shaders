// DX12 SM 6.6 Proxy Geometry Builder for DX12RayTracing BLASes.
//
// Self-contained compute shader (cs_6_6, compiled at runtime via DX12ShaderCache):
//   Mode 0: Reconstructs a 63x63-quad (7,938-triangle) near-field surface mesh in
//           camera-relative world space from the current frame's single-plane R32_FLOAT
//           depth texture, collapsing sky / first-person / depth-discontinuous quads into
//           degenerate triangles so inline RayQuery never hits false silhouette walls.
//   Mode 1: Displaces a camera-snapped 64x64 Dynamic LOD terrain heightfield mesh from
//           the resident R16_UNORM terrain heightmap atlas.

// Mirrors DX12RayTracing::ProxyBuildCB in src/DX12/DX12RayTracing.h (144 bytes).
cbuffer ProxyBuildCB : register(b0)
{
	row_major float4x4 CameraViewProjInverse;

	float4 CameraData;  // x=far, y=near, z=far-near, w=far*near

	float2 FrameDim;
	float2 RcpFrameDim;

	float4 TerrainOriginAndScale;  // originX, originY, invExtentX, invExtentY

	float2 TerrainHeightMinMax;
	float2 TerrainSnapOriginXY;

	uint Mode;
	uint GridDim;
	uint ReverseZ;
	float TerrainHalfExtent;
};

Texture2D<float> DepthTexture : register(t0);
Texture2D<unorm float> TerrainHeightTexture : register(t1);

RWByteAddressBuffer OutNearFieldVB : register(u0);
RWByteAddressBuffer OutTerrainVB : register(u1);

SamplerState LinearClamp : register(s0);

static const float kSkyEps = 1e-6;
static const float kMinNearFieldZ = 18.0;
static const float kMaxNearFieldZ = 24000.0;

bool IsFiniteFloat(float v)
{
	return (asuint(v) & 0x7F800000u) != 0x7F800000u;
}

float ToStandardDepth(float rawDepth)
{
	return (ReverseZ != 0u) ? (1.0 - rawDepth) : rawDepth;
}

float RawDepthToLinear(float rawDepth)
{
	if (ReverseZ != 0u) {
		return CameraData.w / max(rawDepth * CameraData.z + CameraData.y, 1e-6);
	}
	return CameraData.w / max(-rawDepth * CameraData.z + CameraData.x, 1e-6);
}

bool SampleDepthCorner(float2 uv, out float3 outPosWS, out float outLinZ)
{
	outPosWS = 0.0;
	outLinZ = 0.0;

	const int2 maxPx = max(int2(FrameDim) - 1, int2(0, 0));
	const int2 px = clamp(int2(uv * FrameDim), int2(0, 0), maxPx);
	const float rawDepth = DepthTexture.Load(int3(px, 0)).x;
	const float stdDepth = ToStandardDepth(rawDepth);
	if (!IsFiniteFloat(rawDepth) || stdDepth >= 1.0 - kSkyEps || stdDepth <= 0.0)
		return false;

	const float linZ = RawDepthToLinear(rawDepth);
	if (!IsFiniteFloat(linZ) || linZ < kMinNearFieldZ || linZ > kMaxNearFieldZ)
		return false;

	const float2 exactUV = (float2(px) + 0.5) * RcpFrameDim;
	const float4 clipPos = float4(2.0 * float2(exactUV.x, 1.0 - exactUV.y) - 1.0, rawDepth, 1.0);
	const float4 worldPos = mul(CameraViewProjInverse, clipPos);
	const float invW = rcp(max(abs(worldPos.w), 1e-6)) * (worldPos.w >= 0.0 ? 1.0 : -1.0);
	outPosWS = worldPos.xyz * invW;
	if (!IsFiniteFloat(outPosWS.x) || !IsFiniteFloat(outPosWS.y) || !IsFiniteFloat(outPosWS.z))
		return false;

	outLinZ = linZ;
	return true;
}

void StoreVertex(RWByteAddressBuffer dst, uint vertexIndex, float3 p)
{
	dst.Store3(vertexIndex * 12u, asuint(p));
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const uint dim = max(GridDim, 2u);

	if (Mode == 0u) {
		// Near-field depth-surface proxy mesh: (dim - 1) x (dim - 1) quads -> 6 vertices/quad
		const uint quadDim = dim - 1u;
		if (dtid.x >= quadDim || dtid.y >= quadDim)
			return;

		const float invQuad = rcp(float(quadDim));
		const float2 uv00 = float2(dtid.x, dtid.y) * invQuad;
		const float2 uv10 = float2(dtid.x + 1u, dtid.y) * invQuad;
		const float2 uv01 = float2(dtid.x, dtid.y + 1u) * invQuad;
		const float2 uv11 = float2(dtid.x + 1u, dtid.y + 1u) * invQuad;

		float3 p00, p10, p01, p11;
		float z00, z10, z01, z11;
		const bool v00 = SampleDepthCorner(uv00, p00, z00);
		const bool v10 = SampleDepthCorner(uv10, p10, z10);
		const bool v01 = SampleDepthCorner(uv01, p01, z01);
		const bool v11 = SampleDepthCorner(uv11, p11, z11);

		const uint baseVert = (dtid.y * quadDim + dtid.x) * 6u;

		// Triangle 0: (00, 10, 11) — collapse across sharp silhouette depth jumps (curbs, rocks, road seams)
		bool tri0Valid = v00 && v10 && v11;
		if (tri0Valid) {
			const float zMin = min(z00, min(z10, z11));
			const float zMax = max(z00, max(z10, z11));
			tri0Valid = (zMax <= zMin * 1.18 + 16.0);
		}
		if (tri0Valid) {
			StoreVertex(OutNearFieldVB, baseVert + 0u, p00);
			StoreVertex(OutNearFieldVB, baseVert + 1u, p10);
			StoreVertex(OutNearFieldVB, baseVert + 2u, p11);
		} else {
			StoreVertex(OutNearFieldVB, baseVert + 0u, float3(0.0, 0.0, 0.0));
			StoreVertex(OutNearFieldVB, baseVert + 1u, float3(0.0, 0.0, 0.0));
			StoreVertex(OutNearFieldVB, baseVert + 2u, float3(0.0, 0.0, 0.0));
		}

		// Triangle 1: (00, 11, 01)
		bool tri1Valid = v00 && v11 && v01;
		if (tri1Valid) {
			const float zMin = min(z00, min(z11, z01));
			const float zMax = max(z00, max(z11, z01));
			tri1Valid = (zMax <= zMin * 1.18 + 16.0);
		}
		if (tri1Valid) {
			StoreVertex(OutNearFieldVB, baseVert + 3u, p00);
			StoreVertex(OutNearFieldVB, baseVert + 4u, p11);
			StoreVertex(OutNearFieldVB, baseVert + 5u, p01);
		} else {
			StoreVertex(OutNearFieldVB, baseVert + 3u, float3(0.0, 0.0, 0.0));
			StoreVertex(OutNearFieldVB, baseVert + 4u, float3(0.0, 0.0, 0.0));
			StoreVertex(OutNearFieldVB, baseVert + 5u, float3(0.0, 0.0, 0.0));
		}
		return;
	}

	// Mode 1: Dynamic LOD terrain heightfield patch (dim x dim vertices)
	if (dtid.x >= dim || dtid.y >= dim)
		return;

	const float invSpan = rcp(float(dim - 1u));
	const float2 gridUV = float2(dtid) * invSpan;
	const float2 localXY = (gridUV * 2.0 - 1.0) * TerrainHalfExtent;
	const float2 worldXY = TerrainSnapOriginXY + localXY;

	const float2 atlasUV = saturate((worldXY - TerrainOriginAndScale.xy) * TerrainOriginAndScale.zw);
	const float hNorm = TerrainHeightTexture.SampleLevel(LinearClamp, atlasUV, 0.0).x;
	const float heightZ = lerp(TerrainHeightMinMax.x, TerrainHeightMinMax.y, saturate(IsFiniteFloat(hNorm) ? hNorm : 0.0));

	const uint vertIdx = dtid.y * dim + dtid.x;
	StoreVertex(OutTerrainVB, vertIdx, float3(localXY.x, localXY.y, heightZ));
}
