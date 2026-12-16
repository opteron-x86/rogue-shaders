#pragma once

#include "FluidCardAtlas.h"
#include "SparseFluidGrid.h"

#include <array>

// Draw equipment and batched add-ons in the active camera, even when
// the deferred solver stepped their tiles using the last observed pose.
class AttachedFlames
{
public:
	void Setup();
	void Compile();
	void Reset();
	void BeginFrame(const SparseFluidGrid::RenderFrameInputs& a_frame, const SparseFluidGrid::SimParams& a_sim,
		const SparseFluidGrid& a_wind, float a_seconds, float4 a_fireProfile, FluidCardAtlas* a_cards);
	/// Locate the attachment before inspecting custom flame textures.
	[[nodiscard]] static const RE::NiAVObject* TorchNode(const RE::NiAVObject& a_node);
	/// Draw an exact match or validate a custom effect under a TorchFire node.
	bool Replace(RE::BSGeometry& a_geometry, HearthSource::Attachment a_kind, const RE::NiAVObject* a_torch, std::string_view a_texture,
		ID3D11ShaderResourceView* a_noise, ID3D11SamplerState* a_sampler);
	/// Instances submitted in this frame, excluding duplicate sprite passes.
	[[nodiscard]] uint32_t TorchCount() const { return torchCount; }
	[[nodiscard]] uint32_t CandleCount() const { return candleCount; }

private:
	static constexpr uint32_t kMaxSources = 512;
	struct alignas(16) Source
	{
		float4 originRadius;
		float4 shape;
		float4 rect;
		float4 fieldUV;
		float4 wickAxis;
	};
	struct alignas(16) Batch
	{
		float4x4 inverse;
		float4x4 viewProj;
		float4 viewport;
		float4 wind;
		float4 frame;
		float4 fireProfile;
		std::array<Source, kMaxSources> sources;
	};
	static_assert(sizeof(Batch) == 192 + 80 * kMaxSources);
	static_assert(sizeof(Batch) <= D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16);

	winrt::com_ptr<ID3D11VertexShader> vertex;
	winrt::com_ptr<ID3D11PixelShader> pixel;
	winrt::com_ptr<ID3D11BlendState> additive;
	winrt::com_ptr<ID3D11RasterizerState> rasterizer;
	winrt::com_ptr<ID3D11DepthStencilState> forwardDepth;
	winrt::com_ptr<ID3D11ShaderResourceView> windField;
	std::unique_ptr<ConstantBuffer> buffer;
	Batch batch{};
	FluidCardAtlas* cards = nullptr;
	std::vector<FluidCardAtlas::Source> attachments;
	float3 eye{};
	float3 fieldOrigin{};
	float3 fieldScale{};
	uint32_t frame = UINT32_MAX;
	uint32_t renderThread = 0;
	uint32_t torchCount = 0;
	uint32_t candleCount = 0;
	uint64_t pixelBudget = 0;
	// Compared only during the current frame. Never dereferenced.
	std::vector<uintptr_t> completed;
	std::vector<uintptr_t> torches;
	std::vector<uintptr_t> previousTorches;
};
