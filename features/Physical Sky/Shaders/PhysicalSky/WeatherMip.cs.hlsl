// Each weather map is 512x512. Every mip has an exact 2x2 footprint.
#ifdef CIRRUS_MIPS
#	define WEATHER_CHANNELS float2
#else
#	define WEATHER_CHANNELS float
#endif

Texture2D<WEATHER_CHANNELS> Source : register(t0);
RWTexture2D<WEATHER_CHANNELS> FirstMip : register(u0);
RWTexture2D<WEATHER_CHANNELS> SecondMip : register(u1);
RWTexture2D<WEATHER_CHANNELS> ThirdMip : register(u2);

groupshared WEATHER_CHANNELS tile[64];

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID, uint lane : SV_GroupIndex)
{
	uint width, height;
	FirstMip.GetDimensions(width, height);

	// The final dispatch is 4x4. All lanes participate in both barriers.
	const bool inside = id.x < width && id.y < height;
	int3 p = int3(id.xy * 2, 0);
	WEATHER_CHANNELS a = Source.Load(p) + Source.Load(p, int2(1, 0));
	WEATHER_CHANNELS b = Source.Load(p, int2(0, 1)) + Source.Load(p, int2(1, 1));
	WEATHER_CHANNELS average = (a + b) * 0.25;
	tile[lane] = average;
	if (inside)
		FirstMip[id.xy] = average;

	// Reduce disjoint blocks at full precision before storing in FP16.
	GroupMemoryBarrierWithGroupSync();
	if (inside && ((id.x | id.y) & 1) == 0) {
		average = ((tile[lane] + tile[lane + 1]) + (tile[lane + 8] + tile[lane + 9])) * 0.25;
		tile[lane] = average;
		SecondMip[id.xy >> 1] = average;
	}

	GroupMemoryBarrierWithGroupSync();
	if (inside && ((id.x | id.y) & 3) == 0)
		ThirdMip[id.xy >> 2] = ((tile[lane] + tile[lane + 2]) + (tile[lane + 16] + tile[lane + 18])) * 0.25;
}
