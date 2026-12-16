// Classify each candidate diffuse texture once. A small grid tolerates
// compression noise and avoids reading a full texture back to the CPU.
Texture2D<float4> Diffuse : register(t0);
RWBuffer<uint> Colored : register(u0);
groupshared uint Votes;

[numthreads(16, 16, 1)]
void main(uint2 coord : SV_GroupThreadID, uint index : SV_GroupIndex)
{
	if (index == 0)
		Votes = 0;
	GroupMemoryBarrierWithGroupSync();
	uint width, height;
	Diffuse.GetDimensions(width, height);
	float3 rgb = Diffuse.Load(int3(uint2((coord + 0.5) * float2(width, height) / 16.0), 0)).rgb;
	if (max(rgb.r, max(rgb.g, rgb.b)) - min(rgb.r, min(rgb.g, rgb.b)) > 0.06)
		InterlockedAdd(Votes, 1);
	GroupMemoryBarrierWithGroupSync();
	if (index == 0)
		Colored[0] = uint(Votes >= 4);
}
