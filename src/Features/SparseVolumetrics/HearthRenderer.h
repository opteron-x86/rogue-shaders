#pragma once

#include "AttachedFlames.h"
#include "Buffer.h"
#include "HearthSource.h"
#include "SparseFluidGrid.h"

#include <memory>
#include <mutex>
#include <vector>

class HearthRenderer
{
public:
	void Setup();
	void Compile();
	void Reset();
	bool Observe(RE::BSRenderPass* a_pass, bool a_torches, bool a_candles);
	void Draw(const SparseFluidGrid::RenderFrameInputs& a_frame, const SparseFluidGrid::SimParams& a_sim,
		const SparseFluidGrid& a_wind, ID3D11UnorderedAccessView* a_main, float a_range, FluidCardAtlas::Options a_options,
		std::span<const VolumetricEmitterCatalog::ActiveEmitter> a_dynamic);
	FluidCardAtlas cards;
	void PublishSmoke(const SparseFluidGrid& a_grid);
	[[nodiscard]] bool Ready() const { return shader && noise && sampler && constants; }
	[[nodiscard]] auto& Plumes() const { return plumes; }
	struct Stats
	{
		uint32_t hearths;
		uint32_t torches;
		uint32_t candles;
		uint32_t skippedTorchPasses;
	};
	/// Snapshot of replacements and torch passes left to the game this frame.
	[[nodiscard]] Stats GetStats() const
	{
		std::scoped_lock lock(mutex);
		return { static_cast<uint32_t>(rendered.size()), attached.TorchCount(), attached.CandleCount(), skippedTorchPasses };
	}
	/// Total number of rendered flame sources.
	[[nodiscard]] uint32_t Count() const
	{
		const auto stats = GetStats();
		return stats.hearths + stats.torches + stats.candles;
	}

private:
	struct Source
	{
		HearthSource::Key key;
		float3 origin;
		float radius;
		float height;
		uint32_t lastSeen;
		HearthSource::Kind kind;
	};

	struct alignas(16) HearthCB
	{
		float4x4 inverse;
		float4 originRadius;
		float4 dimensions;
		float4 rect;
		float4 viewport;
		float4 wind;
		float4 fieldUV;
		float4 fireProfile;
	};
	static_assert(sizeof(HearthCB) == 176);

	std::unique_ptr<ConstantBuffer> constants;
	AttachedFlames attached;
	winrt::com_ptr<ID3D11ComputeShader> shader;
	winrt::com_ptr<ID3D11ShaderResourceView> noise;
	winrt::com_ptr<ID3D11SamplerState> sampler;
	std::vector<VolumetricEmitterCatalog::ActiveEmitter> plumes;
	std::vector<HearthSource::Key> plumeKeys;
	mutable std::mutex mutex;
	uint32_t skippedTorchPasses = 0;
	std::vector<Source> observed;
	std::vector<HearthSource::Key> rendered;
	uint32_t publishedFrame = UINT32_MAX;
	std::vector<HearthSource::Key> smoking;
	double clock = 0;
};
