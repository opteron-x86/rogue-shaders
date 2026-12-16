#pragma once

#include "FluidCardPolicy.h"
#include "SparseFluidGrid.h"

#include <mutex>

class FluidCardAtlas
{
public:
	using Key = FluidCards::Key;
	static constexpr unsigned Max = FluidCards::MaxTiles;
	struct Options
	{
		uint32_t budget;
		float softRange;
		float shimmer;
		bool torches;
		bool candles;
	};
	enum class Type
	{
		Hearth,
		Spell,
		Torch,
		Candle
	};
	struct Source
	{
		Key key;
		float3 base;
		float radius;
		float height;
		Type type;
		float3 wick{};
		bool firstPerson = false;
		float strength = 1.f;

		[[nodiscard]] bool Attached() const { return type == Type::Torch || type == Type::Candle; }
	};

	/// Compile SM5 programs. Unavailable programs leave the analytic path intact.
	void Compile();
	/// Invalidate all observations and delayed GPU samples.
	void Reset();
	/// Drop the atlas on mode changes.
	void Release();
	/// Step visible tiles and composite world sheets before transparency.
	void Render(const SparseFluidGrid::RenderFrameInputs& frame, const SparseFluidGrid::SimParams& sim,
		const SparseFluidGrid& wind, Options options, float seconds, float4 profile, std::vector<Source>& sources);
	/// Queue verified attachments for the next simulation and draw current residents in the live camera.
	void DrawAttached(std::span<const Source> sources, ID3D11ShaderResourceView* depth);
	/// Check whether the current frame contains a replacement for this key.
	[[nodiscard]] bool Contains(Key key) const;
	/// Match a published emission measurement by fixture or nearby flame bed.
	[[nodiscard]] float Multiplier(uint32_t ref, const RE::NiPoint3& pos, float fallback) const;
	[[nodiscard]] unsigned Count() const { return count; }
	[[nodiscard]] Texture2D* Preview() const { return count ? state[read].get() : nullptr; }
	[[nodiscard]] bool Ready() const { return advect && divergence && jacobi && project && flicker && vertex && pixel; }
	[[nodiscard]] bool ShimmerReady() const { return shimmerCS != nullptr; }

private:
	// Mirrors FluidCardSimCS and FluidCardFlickerCS. Active order is dense,
	// independent of the physical tile and the order of the transparent draws.
	struct Tile
	{
		float4 offsetSeedClear;
		float4 rightMotion;
		float4 upMotion;
		float4 fieldUV;
	};
	struct alignas(16) Simulation
	{
		float4 time;
		float4 forces;
		float4 globalWind;
		std::array<Tile, Max> tiles;
	};
	struct Sheet
	{
		float4 originRadius;
		float4 rightWidth;
		float4 upHeight;
		float4 tileFadePhase;
		float4 wick;
	};
	struct alignas(16) Draw
	{
		float4x4 viewProj;
		float4x4 inverse;
		float4 viewport;
		float4 profile;
		float4 shading;
		std::array<Sheet, Max * 3> sheets;
	};
	struct Patch
	{
		float4 rect;
		Sheet sheet;
		float4 copyOffset;
	};
	struct alignas(16) Heat
	{
		float4x4 inverse;
		float4 viewport;
		std::array<Patch, Max> patches;
	};
	static_assert(sizeof(Simulation) == 48 + 64 * Max);
	static_assert(sizeof(Draw) == 176 + 80 * Max * 3);
	static_assert(sizeof(Heat) == 80 + 112 * Max);

	struct Readback
	{
		std::unique_ptr<Buffer> staging;
		std::array<uint64_t, Max> generations{};
		bool pending = false;
	};
	struct History
	{
		float3 base{};
		FluidCards::Flicker emission;
	};
	struct Light
	{
		uint32_t ref;
		RE::NiPoint3 pos;
		float scale;
		float weight;
	};

	void Allocate(unsigned size);
	void Simulate(const Simulation& data, ID3D11ShaderResourceView* wind);
	void Reduce(float dt);
	void Shimmer(const SparseFluidGrid::RenderFrameInputs& frame, std::span<const Source* const> hot, float strength);
	Sheet MakeSheet(const Source& source, unsigned slot, int side) const;
	void DrawSheets(std::span<const Source* const> sources, ID3D11ShaderResourceView* depth, bool attached);
	unsigned Find(Key key) const;

	winrt::com_ptr<ID3D11ComputeShader> advect, divergence, jacobi, project, flicker, shimmerCS;
	winrt::com_ptr<ID3D11VertexShader> vertex;
	winrt::com_ptr<ID3D11PixelShader> pixel;
	winrt::com_ptr<ID3D11BlendState> blend;
	winrt::com_ptr<ID3D11RasterizerState> raster;
	winrt::com_ptr<ID3D11DepthStencilState> depthTest;
	winrt::com_ptr<ID3D11SamplerState> linear;
	std::unique_ptr<ConstantBuffer> simCB, drawCB, heatCB;
	std::array<std::unique_ptr<Texture2D>, 2> velocity, state, pressure;
	std::unique_ptr<Texture2D> scene;
	std::unique_ptr<Buffer> sums;
	std::array<Readback, 3> ring;
	unsigned cursor = 0;
	unsigned read = 0;
	unsigned count = 0;
	unsigned dimension = 0;
	uint32_t lastFrame = UINT32_MAX;
	FluidCards::Residency cache;
	std::array<History, Max> history{};
	std::vector<Source> pending;
	Draw draw{};
	float3 eye{};
	mutable std::mutex lightMutex;
	std::array<Light, Max> lights{};
	unsigned lightCount = 0;
};
