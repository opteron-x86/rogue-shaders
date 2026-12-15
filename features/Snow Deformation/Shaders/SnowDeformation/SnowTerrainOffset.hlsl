#if defined(VSHADER)
float4 main(uint id : SV_VertexID) : SV_POSITION
{
	float2 corner = float2((id << 1) & 2, id & 2);
	return float4(corner * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
#elif defined(PSHADER)
Texture2D<float> TerrainDepth : register(t0);
cbuffer OffsetProjection : register(b0)
{
	float4 Projection;
};

float main(float4 position : SV_POSITION) : SV_Depth
{
	// A is at or beyond far, so clear samples stay clear under either projection.
	float depth = TerrainDepth.Load(int3(position.xy, 0));
	return saturate(depth + (Projection.x - depth) * Projection.y);
}
#endif
