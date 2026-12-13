#pragma once

#include "HearthSource.h"
#include "SparseFluidGrid.h"

#include <array>

// Transparent, camera-local draw path for lights that cannot use the
// deferred pass's previous-frame list (animated gear and batched add-ons).
class AttachedFlames
{
public:
	void Setup();
	void Compile();
	void Reset();
	void BeginFrame(const SparseFluidGrid::RenderFrameInputs& a_frame, const SparseFluidGrid::SimParams& a_sim,
		const SparseFluidGrid& a_wind, float a_seconds, float4 a_fireProfile);
	bool Replace(RE::BSGeometry& a_geometry, HearthSource::Attachment a_kind,
		ID3D11ShaderResourceView* a_noise, ID3D11SamplerState* a_sampler);
	[[nodiscard]] uint32_t Count() const { return count; }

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
	float3 eye{};
	float3 fieldOrigin{};
	float3 fieldScale{};
	uint32_t frame = UINT32_MAX;
	uint32_t renderThread = 0;
	uint32_t count = 0;
	uint64_t pixelBudget = 0;
	// Compared only during the current frame. Never dereferenced.
	std::vector<uintptr_t> completed;
	std::vector<uintptr_t> torches;
	std::vector<uintptr_t> previousTorches;
};
