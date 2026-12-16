struct Tile
{
	float4 offsetSeedClear;
	float4 rightMotion;
	float4 upMotion;
	float4 fieldUV;
};

cbuffer Simulation : register(b0)
{
	float4 Time;  // dt, seconds, inverse atlas size, dissipation
	float4 Forces;  // buoyancy, confinement, cooling, wind coupling
	float4 GlobalWind;
	Tile Tiles[32];
};
