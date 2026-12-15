#include "Features/StreamLOD.h"

#include "Buffer.h"
#include "Features/RemoteControl/DevFlags.h"
#include "FrameTrace.h"
#include "Globals.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "ShaderPrograms.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <algorithm>
#include <cmath>

namespace
{
	constexpr uint32_t kRenderFlagReverseZ = 1u << 0;
	constexpr uint32_t kRenderFlagInReflection = 1u << 1;
	constexpr uint32_t kRenderFlagTree3DBrightnessGamma = 1u << 3;
}

void StreamLOD::PrepareShaders()
{
	if (!settings.Enabled || !globals::d3d::device || globals::game::quitGame)
		return;

	// New passes can be enabled from the live menu, presets or remote tools.
	// Avoid any allocations or queue lookups in unchanged frames.
	const std::array requested{
		settings.EnableTerrainLOD, settings.EnableTerrainRvt, settings.EnableStaticObjectLOD,
		settings.EnableTreeImpostors, IsSurfelModeActive(), settings.EnableTree3DMeshes,
		settings.EnableDistantLights, settings.EnableDistantVfx,
		settings.EnableDistantGrassLOD, settings.EnableReflectionsPass,
		settings.RenderTree3DInReflections, settings.RenderStaticsInReflections
	};
	if (requested == preparedPasses_)
		return;
	preparedPasses_ = requested;

	// Request the variants before world discovery and streaming. The same
	// key includes the ordered host defines, depth mode and shader stage.
	using Defines = Util::ShaderWarmup::Defines;
	auto& programs = streamlod::host::ShaderPrograms();
	const bool reverseZ = streamlod::host::IsReverseZActive();
	const bool reflections = settings.EnableReflectionsPass;
	const auto host = [reverseZ](bool deferred, Defines defines = {}) {
		streamlod::host::AppendHostShaderDefines(defines, deferred, reverseZ);
		return defines;
	};
	Defines depth{ { "DEPTH_ONLY", "1" } };
	Defines cull;
	if (reverseZ) {
		depth.emplace_back("STREAMLOD_REVERSE_Z", "1");
		cull.emplace_back("STREAMLOD_REVERSE_Z", "1");
	}
	const auto surface = [&](const wchar_t* path, bool forward) {
		programs.Queue(path, host(true), "ps_5_0");
		if (forward && reflections)
			programs.Queue(path, host(false), "ps_5_0");
		programs.Queue(path, depth, "ps_5_0");
		programs.Queue(path, {}, "vs_5_0");
	};

	if (settings.EnableTerrainLOD) {
		surface(L"Data\\Shaders\\StreamLOD\\TerrainClipmap.hlsl", true);
		if (settings.EnableTerrainRvt) {
			programs.Queue(L"Data\\Shaders\\StreamLOD\\TerrainRvtBake.hlsl", {}, "vs_5_0");
			programs.Queue(L"Data\\Shaders\\StreamLOD\\TerrainRvtBake.hlsl", {}, "ps_5_0");
		}
	}
	if (settings.EnableStaticObjectLOD) {
		constexpr auto path = L"Data\\Shaders\\StreamLOD\\StaticObject3D.hlsl";
		for (bool deferred : { true, false }) {
			if (!deferred && !(reflections && settings.RenderStaticsInReflections))
				continue;
			Defines vs;
			if (deferred)
				vs.emplace_back("DEFERRED", "1");
			auto ps = host(deferred);
			programs.Queue(path, vs, "vs_5_0");
			programs.Queue(path, ps, "ps_5_0");
			ps.emplace_back("STATIC_NO_DISCARD", "1");
			programs.Queue(path, ps, "ps_5_0");
			ps.emplace_back("BATCHED_ARRAY", "1");
			vs.emplace_back("BATCHED_ARRAY", "1");
			vs.emplace_back("STATIC_NO_DISCARD", "1");
			programs.Queue(path, ps, "ps_5_0");
			programs.Queue(path, vs, "vs_5_0");
		}
		for (const char* macro : { "DEPTH_ONLY", "DEPTH_NULL_VS", "DEPTH_COMPACTED_VS" })
			programs.Queue(path, { { macro, "1" } }, "vs_5_0");
		programs.Queue(path, depth, "ps_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CullStatics.cs.hlsl", cull, "cs_5_0");
	}
	if (settings.EnableTreeImpostors) {
		surface(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", true);
		if (IsSurfelModeActive())
			surface(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", true);
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeImpostor.hlsl", {}, "vs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeImpostor.hlsl", {}, "ps_5_0");
	}
	if (settings.EnableTree3DMeshes) {
		constexpr auto path = L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl";
		surface(path, settings.RenderTree3DInReflections);
		Defines compact{ { "DEPTH_COMPACTED", "1" }, { "DEPTH_ONLY", "1" } };
		programs.Queue(path, compact, "vs_5_0");
		programs.Queue(path, compact, "ps_5_0");
		compact.back().first = "DEPTH_NULL_VS";
		programs.Queue(path, compact, "vs_5_0");
	}
	if (settings.EnableTreeImpostors || settings.EnableTree3DMeshes)
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CullInstances.cs.hlsl", cull, "cs_5_0");
	if (settings.EnableTree3DMeshes || settings.EnableStaticObjectLOD) {
		programs.Queue(L"Data\\Shaders\\StreamLOD\\FinalizeMesh3DArgs.cs.hlsl", {}, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CompactMeshTasks.cs.hlsl", {}, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\CompactMeshChunks.cs.hlsl", {}, "cs_5_0");
	}
	const auto billboard = [&](const wchar_t* path) {
		programs.Queue(path, host(false, { { "VSHADER", "" } }), "vs_5_0");
		programs.Queue(path, host(false, { { "PSHADER", "" } }), "ps_5_0");
	};
	if (settings.EnableDistantLights)
		billboard(L"Data\\Shaders\\StreamLOD\\DistantLights.hlsl");
	if (settings.EnableDistantVfx)
		billboard(L"Data\\Shaders\\StreamLOD\\DistantVfx.hlsl");
	if (settings.EnableDistantGrassLOD) {
		Defines vs;
		streamlod::host::AppendHostShaderDefines(vs, false, false);
		programs.Queue(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", vs, "vs_5_0");
		for (const bool deferred : { true, false }) {
			if (!deferred && !reflections)
				continue;
			Defines grass;
			streamlod::host::AppendGrassShaderDefines(grass, deferred, reverseZ);
			programs.Queue(L"Data\\Shaders\\StreamLOD\\DistantGrass.hlsl", grass, "ps_5_0");
		}
		programs.Queue(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", {}, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\GenerateDistantGrass.cs.hlsl", { { "CULL_CACHED_BLADES", "1" } }, "cs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", {}, "vs_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", {}, "ps_5_0");
		programs.Queue(L"Data\\Shaders\\StreamLOD\\BakeGrassCard.hlsl", { { "CSHADER", "1" } }, "cs_5_0");
	}
}

void StreamLOD::ClearShaderCache()
{
	treeCullPipeline_.ClearShaderCache();
	impostorBaker_.ClearShaderCache();
	surfelBaker_.ClearShaderCache();
	tree3DManager_.ClearShaderCache();
	terrainManager_.ClearShaderCache();
	staticObjectManager_.ClearShaderCache();
	distantLightManager_.ClearShaderCache();
	distantVfxManager_.ClearShaderCache();
	distantGrassManager_.ClearShaderCache();
	localHiZ_.ClearShaderCache();

	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(treeVS_);
	releasePtr(treePSDeferred_);
	releasePtr(treePSForward_);
	releasePtr(treePSDepth_);
	releasePtr(tree3DVS_);
	releasePtr(tree3DPSDeferred_);
	releasePtr(tree3DPSForward_);
	releasePtr(tree3DPSDepth_);
	releasePtr(surfelVS_);
	releasePtr(surfelPSDeferred_);
	releasePtr(surfelPSForward_);
	releasePtr(surfelPSDepth_);
	streamlod::host::ShaderPrograms().Clear();
	preparedPasses_ = {};
	if (resourcesReady_)
		PrepareShaders();
}

bool StreamLOD::CreateQuadIndexBuffer(ID3D11Device* device)
{
	static constexpr uint16_t kQuadIndices[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
	D3D11_BUFFER_DESC ibd{};
	ibd.ByteWidth = sizeof(kQuadIndices);
	ibd.Usage = D3D11_USAGE_IMMUTABLE;
	ibd.BindFlags = D3D11_BIND_INDEX_BUFFER;
	D3D11_SUBRESOURCE_DATA init{ kQuadIndices, 0, 0 };
	if (FAILED(device->CreateBuffer(&ibd, &init, quadIndexBuf_.put())) || !quadIndexBuf_) {
		return false;
	}
	Util::SetResourceName(quadIndexBuf_.get(), "StreamLOD::ImpostorQuadIndices");
	return true;
}

bool StreamLOD::CreatePipelineStates(ID3D11Device* device)
{
	{
		D3D11_DEPTH_STENCIL_DESC ds{};
		ds.DepthEnable = TRUE;
		ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateStandardZ_.put())))
			return false;
		Util::SetResourceName(dsStateStandardZ_.get(), "StreamLOD::DS_StandardZ");

		ds.DepthFunc = D3D11_COMPARISON_GREATER_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&ds, dsStateReverseZ_.put())))
			return false;
		Util::SetResourceName(dsStateReverseZ_.get(), "StreamLOD::DS_ReverseZ");

		D3D11_DEPTH_STENCIL_DESC dsEq{};
		dsEq.DepthEnable = TRUE;
		dsEq.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		dsEq.DepthFunc = D3D11_COMPARISON_EQUAL;
		if (FAILED(device->CreateDepthStencilState(&dsEq, dsStateDepthEqual_.put())))
			return false;
		Util::SetResourceName(dsStateDepthEqual_.get(), "StreamLOD::DS_DepthEqual");
	}
	{
		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		rs.CullMode = D3D11_CULL_BACK;
		rs.FrontCounterClockwise = TRUE;
		rs.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateSolid_.put())))
			return false;

		rs.CullMode = D3D11_CULL_NONE;
		if (FAILED(device->CreateRasterizerState(&rs, rsStateDoubleSided_.put())))
			return false;

		// Straddling borderland .btr rasterizer states: push partially-covered .btr tiles
		// (e.g., Beyond Skyrim: Bruma's 46 Y=32 tiles) slightly farther behind StreamLOD M2
		// where M2 covers Y>=34 while keeping uncovered Y=32..33 borderlands 100% seamless.
		// NOTE: The ReverseZ RSSetState hook automatically negates DepthBias,
		// SlopeScaledDepthBias & DepthBiasClamp when Reverse-Z (D32F) is active, so both
		// states specify POSITIVE (Standard-Z farther-away) bias magnitudes!
		D3D11_RASTERIZER_DESC btrRev{};
		btrRev.FillMode = D3D11_FILL_SOLID;
		btrRev.CullMode = D3D11_CULL_NONE;
		btrRev.FrontCounterClockwise = FALSE;
		btrRev.DepthBias = 8192;
		btrRev.DepthBiasClamp = 0.0002f;
		btrRev.SlopeScaledDepthBias = 2.0f;
		btrRev.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&btrRev, rsBtrStraddleRevZ_.put())))
			return false;
		Util::SetResourceName(rsBtrStraddleRevZ_.get(), "StreamLOD::RS_BtrStraddleRevZ");

		D3D11_RASTERIZER_DESC btrStd{};
		btrStd.FillMode = D3D11_FILL_SOLID;
		btrStd.CullMode = D3D11_CULL_NONE;
		btrStd.FrontCounterClockwise = FALSE;
		btrStd.DepthBias = 64;
		btrStd.DepthBiasClamp = 0.00008f;
		btrStd.SlopeScaledDepthBias = 2.0f;
		btrStd.DepthClipEnable = TRUE;
		if (FAILED(device->CreateRasterizerState(&btrStd, rsBtrStraddleStdZ_.put())))
			return false;
		Util::SetResourceName(rsBtrStraddleStdZ_.get(), "StreamLOD::RS_BtrStraddleStdZ");
	}
	{
		D3D11_BLEND_DESC bs{};
		bs.RenderTarget[0].BlendEnable = FALSE;
		bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		if (FAILED(device->CreateBlendState(&bs, blendStateOpaque_.put())))
			return false;
	}
	{
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxAnisotropy = 1;
		sd.MinLOD = 0.0f;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(device->CreateSamplerState(&sd, linearSampler_.put())))
			return false;

		sd.Filter = D3D11_FILTER_ANISOTROPIC;
		sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		sd.MipLODBias = -0.25f;
		sd.MaxAnisotropy = 4u;
		sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
		if (FAILED(device->CreateSamplerState(&sd, anisoWrapSampler_.put())))
			return false;
	}
	return true;
}

bool StreamLOD::CreateVisibilityReadbackResources(ID3D11Device* device)
{
	if (!device) {
		return false;
	}
	constexpr UINT kStagingBytes = ((1u + kMaxReadbackBuckets) * static_cast<UINT>(sizeof(uint32_t)) + 15u) & ~15u;
	D3D11_BUFFER_DESC bd{};
	bd.ByteWidth = kStagingBytes;
	bd.Usage = D3D11_USAGE_STAGING;
	bd.BindFlags = 0u;
	bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	bd.MiscFlags = 0u;

	bool allOk = true;
	for (uint32_t i = 0u; i < kVisReadbackSlots; ++i) {
		visReadbackSlots_[i] = {};
		if (FAILED(device->CreateBuffer(&bd, nullptr, visReadbackSlots_[i].staging.put())) ||
			!visReadbackSlots_[i].staging) {
			allOk = false;
		} else {
			visReadbackSlots_[i].copied.Create(device);
			Util::SetResourceName(visReadbackSlots_[i].staging.get(), "StreamLOD::VisReadbackStaging%u", i);
		}
	}
	visReadbackWriteIdx_ = 0u;
	return allOk;
}

void StreamLOD::PollVisibilityReadbacks(ID3D11DeviceContext* ctx, uint32_t currentFrame)
{
	if (!ctx) {
		return;
	}

	// Build a reusable per-bucket capacity map lazily only when a readback actually maps.
	std::vector<uint32_t> bucketCaps;
	bool capsBuilt = false;

	for (auto& slot : visReadbackSlots_) {
		if (!slot.pending || !slot.staging) {
			continue;
		}
		// A two-frame gap alone does not guarantee that the copy is complete.
		if (currentFrame < slot.submitFrame || (currentFrame - slot.submitFrame) < 2u || !slot.copied.Ready(ctx)) {
			continue;
		}

		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = ctx->Map(slot.staging.get(), 0u, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
			continue;
		}
		if (FAILED(hr) || !mapped.pData) {
			slot.pending = false;
			continue;
		}

		const auto* u32 = static_cast<const uint32_t*>(mapped.pData);
		const uint32_t impVis = slot.hasImpostors ? u32[0] : 0u;

		uint32_t mesh3DVis = 0u;
		const uint32_t bucketCount = std::min(slot.bucketCount, kMaxReadbackBuckets);
		if (bucketCount > 0u) {
			if (!capsBuilt) {
				bucketCaps.assign(kMaxReadbackBuckets, 0u);
				for (const auto& sub : tree3DManager_.GetResidentSubmeshes()) {
					if (sub.bucketIndex < kMaxReadbackBuckets) {
						bucketCaps[sub.bucketIndex] = std::max(bucketCaps[sub.bucketIndex], sub.instanceCapacity);
					}
				}
				capsBuilt = true;
			}
			for (uint32_t b = 0u; b < bucketCount; ++b) {
				const uint32_t cap = bucketCaps[b];
				if (cap > 0u) {
					mesh3DVis += std::min(u32[1u + b], cap);
				}
			}
		}

		ctx->Unmap(slot.staging.get(), 0u);
		slot.pending = false;

		if (!lastVisReadbackValid_ || slot.submitFrame >= lastVisReadbackFrame_) {
			lastVisibleImpostors_ = impVis;
			lastVisible3D_ = mesh3DVis;
			lastVisReadbackFrame_ = slot.submitFrame;
			lastVisReadbackFromPrepass_ = slot.fromPrepass;
			lastVisReadbackValid_ = true;
		}

		if (slot.fromPrepass && !prepassVisReadbackLogged_) {
			prepassVisReadbackLogged_ = true;
			logger::info(
				"[StreamLOD] DepthPrepass first completed GPU visibility readback (frame {}): mesh3D={}, impostors={}",
				slot.submitFrame,
				mesh3DVis,
				impVis);
		}
	}
}

void StreamLOD::SubmitVisibilityReadback(
	ID3D11DeviceContext* ctx,
	uint32_t currentFrame,
	bool has3DResident,
	bool drawImpostors,
	bool fromPrepass)
{
	if (!ctx) {
		return;
	}

	VisReadbackSlot* target = nullptr;
	for (uint32_t probe = 0u; probe < kVisReadbackSlots; ++probe) {
		auto& candidate = visReadbackSlots_[(visReadbackWriteIdx_ + probe) % kVisReadbackSlots];
		if (candidate.staging && !candidate.pending) {
			target = &candidate;
			visReadbackWriteIdx_ = (visReadbackWriteIdx_ + probe + 1u) % kVisReadbackSlots;
			break;
		}
	}
	if (!target) {
		return;  // All slots still in flight; skip without stalling.
	}

	bool copiedAny = false;
	if (drawImpostors) {
		if (ID3D11Buffer* argsBuf = treeCullPipeline_.GetIndirectArgsBuffer()) {
			const D3D11_BOX srcBox{ 4u, 0u, 0u, 8u, 1u, 1u };
			ctx->CopySubresourceRegion(target->staging.get(), 0u, 0u, 0u, 0u, argsBuf, 0u, &srcBox);
			copiedAny = true;
		}
	}

	uint32_t copiedBuckets = 0u;
	if (has3DResident) {
		const uint32_t buckets = std::min(tree3DManager_.GetBucketCapacity(), kMaxReadbackBuckets);
		if (buckets > 0u) {
			if (ID3D11Buffer* countsBuf = tree3DManager_.GetModelCountsBuffer()) {
				const D3D11_BOX srcBox{ 0u, 0u, 0u, buckets * 4u, 1u, 1u };
				ctx->CopySubresourceRegion(target->staging.get(), 0u, 4u, 0u, 0u, countsBuf, 0u, &srcBox);
				copiedBuckets = buckets;
				copiedAny = true;
			}
		}
	}

	if (!copiedAny) {
		return;
	}

	target->copied.Signal(ctx);
	target->submitFrame = currentFrame;
	target->bucketCount = copiedBuckets;
	target->hasImpostors = drawImpostors;
	target->fromPrepass = fromPrepass;
	target->pending = true;
}

void StreamLOD::ClearPixelShaderCache()
{
	auto releasePtr = [](auto*& p) {
		if (p) {
			p->Release();
			p = nullptr;
		}
	};
	releasePtr(treePSDeferred_);
	releasePtr(treePSForward_);
	releasePtr(treePSDepth_);
	releasePtr(tree3DPSDeferred_);
	releasePtr(tree3DPSForward_);
	releasePtr(tree3DPSDepth_);
	releasePtr(surfelPSDeferred_);
	releasePtr(surfelPSForward_);
	releasePtr(surfelPSDepth_);
}

ID3D11VertexShader* StreamLOD::GetTreeImpostorVS()
{
	if (!treeVS_) {
		treeVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", {}, "vs_5_0"));
	}
	return treeVS_;
}

ID3D11PixelShader* StreamLOD::GetTreeImpostorPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? treePSDeferred_ : treePSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11PixelShader* StreamLOD::GetTreeImpostorDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!treePSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		treePSDepth_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\TreeImpostor.hlsl", defines, "ps_5_0"));
	}
	return treePSDepth_;
}

ID3D11VertexShader* StreamLOD::GetTree3DVS()
{
	if (!tree3DVS_) {
		tree3DVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl", {}, "vs_5_0"));
	}
	return tree3DVS_;
}

ID3D11PixelShader* StreamLOD::GetTree3DPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? tree3DPSDeferred_ : tree3DPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11PixelShader* StreamLOD::GetTree3DDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!tree3DPSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		tree3DPSDepth_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\Tree3D.hlsl", defines, "ps_5_0"));
	}
	return tree3DPSDepth_;
}

ID3D11VertexShader* StreamLOD::GetGaussianSurfelVS()
{
	if (!surfelVS_) {
		surfelVS_ = static_cast<ID3D11VertexShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", {}, "vs_5_0"));
	}
	return surfelVS_;
}

ID3D11PixelShader* StreamLOD::GetGaussianSurfelPS(bool deferredPass, bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	ID3D11PixelShader*& slot = deferredPass ? surfelPSDeferred_ : surfelPSForward_;
	if (!slot) {
		std::vector<std::pair<const char*, const char*>> defines;
		streamlod::host::AppendHostShaderDefines(defines, deferredPass, reverseZ);
		slot = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", defines, "ps_5_0"));
	}
	return slot;
}

ID3D11PixelShader* StreamLOD::GetGaussianSurfelDepthPS(bool reverseZ)
{
	if (cachedPSReverseZ_ != reverseZ) {
		ClearPixelShaderCache();
		cachedPSReverseZ_ = reverseZ;
	}
	if (!surfelPSDepth_) {
		std::vector<std::pair<const char*, const char*>> defines;
		defines.push_back({ "DEPTH_ONLY", "1" });
		if (reverseZ) {
			defines.push_back({ "STREAMLOD_REVERSE_Z", "1" });
		}
		surfelPSDepth_ = static_cast<ID3D11PixelShader*>(
			streamlod::host::ShaderPrograms().Require(L"Data\\Shaders\\StreamLOD\\GaussianSurfel.hlsl", defines, "ps_5_0"));
	}
	return surfelPSDepth_;
}

void StreamLOD::RenderDepthPrepass(bool a1, bool a2)
{
	if (!loaded || !resourcesReady_ || !settings.Enabled || GetEffectiveDepthPrepassMode() == 0u) {
		return;
	}
	if (!settings.EnableTreeImpostors && !settings.EnableTree3DMeshes &&
		!settings.EnableTerrainLOD && !settings.EnableStaticObjectLOD) {
		return;
	}
	const bool shaderCacheEnabled = globals::shaderCache && globals::shaderCache->IsEnabled();
	const bool inReflection = streamlod::host::IsInReflectionPass();
	const bool isInterior = Util::IsInterior();
	const bool isMapMenu = globals::state && globals::state->isMapMenuOpen;
	const bool isFullScreenMenu = streamlod::host::IsFullScreenOrLoadingMenuOpen();
	const bool tbInMainDepth = streamlod::host::IsTerrainBlendingInMainDepthPass();

	if (!shaderCacheEnabled || !globals::state || inReflection || isInterior || isMapMenu || isFullScreenMenu || !tbInMainDepth) {
		if (!prepassGuardSkipLogged_ && activeWorldspaceId_ != streamlod::kInvalidFormId) {
			prepassGuardSkipLogged_ = true;
			logger::info(
				"[StreamLOD] DepthPrepass guard skip: a1={}, a2={}, shaderCache={}, inRefl={}, activeRefl={}, "
				"tbRenderDepth={}, interior={}, mapMenu={}, fullScreenMenu={}, frame={}, attemptedFrame={}",
				a1,
				a2,
				shaderCacheEnabled,
				inReflection,
				globals::state ? globals::state->activeReflections : false,
				streamlod::host::GetTerrainBlendingRenderDepthState(),
				isInterior,
				isMapMenu,
				isFullScreenMenu,
				globals::state ? globals::state->frameCount : 0u,
				prepassAttemptedFrame_);
		}
		return;
	}

	const uint32_t currentFrame = globals::state->frameCount;
	if (prepassAttemptedFrame_ == currentFrame) {
		return;
	}
	prepassAttemptedFrame_ = currentFrame;

	if (prepassCullFrame_ != currentFrame) {
		prepassCullValid_ = false;
		prepassStaticCullValid_ = false;
		prepassHasStatics_ = false;
	}
	lastDepthPrepassActive_ = false;
	lastPrepassUsedFallbackPerFrame_ = false;

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const bool reverseZ = streamlod::host::IsReverseZActive();
	lastReverseZ_ = reverseZ;

	const auto pfCheck = streamlod::host::ValidatePerFrameCamera(*cam, reverseZ);
	const bool livePerFramePtrValid = (globals::game::perFrame.get() && *globals::game::perFrame.get());
	const bool shadowCamReady = streamlod::host::IsShadowStateCameraReady(*cam, reverseZ);

	ID3D11Buffer* perFrameOverride = nullptr;
	bool usedFallback = false;

	if (!pfCheck.valid || !livePerFramePtrValid) {
		if (!prepassPerFrameCB_) {
			return;
		}
		streamlod::host::FallbackPerFrameCB fallbackCB{};
		if (!streamlod::host::BuildFallbackPerFrameBuffer(cam, reverseZ, fallbackCB)) {
			if (!prepassDiagLogged_) {
				prepassDiagLogged_ = true;
				logger::warn(
					"[StreamLOD] DepthPrepass skipped (fallback perFrame build failed): a1={}, a2={}, tbRenderDepth={}, "
					"pfValid={}, eyeDist={:.2f}, persp={}, rev={}, shadowCamReady={}, shadowDS={}, reverseZ={}",
					a1,
					a2,
					streamlod::host::GetTerrainBlendingRenderDepthState(),
					pfCheck.valid,
					pfCheck.eyeDist,
					pfCheck.perspective,
					pfCheck.reversed,
					shadowCamReady,
					pfCheck.shadowDepthStencil,
					reverseZ);
			}
			return;
		}
		prepassPerFrameCB_->Update(fallbackCB);
		perFrameOverride = prepassPerFrameCB_->CB();
		usedFallback = true;
	} else if (!shadowCamReady && globals::game::graphicsState) {
		// Ensure shadowState and ReverseZ::g_projectionReversed are synced to WorldRootCamera
		// before binding depth-stencil states so auto-flip LESS_EQUAL -> GREATER_EQUAL is active.
		globals::game::graphicsState->SetCameraData(cam, 1);
	}

	lastPrepassUsedFallbackPerFrame_ = usedFallback;

	PollWorldDataAndActivateWorldspace(device, ctx);

	const auto [drewDepth, has3D, drawImp] = RenderWorldPass(
		device, ctx, cam, WorldPassKind::DepthPrepass, reverseZ, perFrameOverride);

	if (!prepassDiagLogged_ &&
		(drewDepth || treeCullPipeline_.GetInstanceCount() > 0u || terrainManager_.IsAtlasReady() || staticObjectManager_.IsReady())) {
		prepassDiagLogged_ = true;
		logger::info(
			"[StreamLOD] DepthPrepass diag (frame {}): a1={}, a2={}, tbRenderDepth={}, "
			"pfValid={}, eyeDist={:.2f}, persp={}, rev={}, shadowCamReady={}, usedFallback={}, "
			"shadowDS={}, hiZValid={}, has3D={}, drawImp={}, terrain={}, statics={}, targetsBound={}, reverseZ={}",
			currentFrame,
			a1,
			a2,
			streamlod::host::GetTerrainBlendingRenderDepthState(),
			pfCheck.valid,
			pfCheck.eyeDist,
			pfCheck.perspective,
			pfCheck.reversed,
			shadowCamReady,
			usedFallback,
			pfCheck.shadowDepthStencil,
			lastHiZValid_,
			has3D,
			drawImp,
			terrainManager_.IsAtlasReady(),
			staticObjectManager_.GetResidentModelCount(),
			drewDepth,
			reverseZ);
	}
}

void StreamLOD::RenderWorldMapPass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	bool reverseZ)
{
	if (!device || !ctx || !cam || !terrainManager_.IsAtlasReady()) {
		return;
	}
	const auto& p = cam->world.translate;
	const auto mapFrustum = streamlod::host::ComputeWorldCameraFrustum(*cam, 512.0f);
	terrainManager_.Tick(device, ctx, { p.x, p.y, p.z }, settings.TerrainRvtBakesPerFrame, &mapFrustum);

	RenderParamsCB rcb{};
	const auto fog = streamlod::host::ReadWeatherFogParams();
	rcb.fogNearColor[0] = fog.nearColor[0];
	rcb.fogNearColor[1] = fog.nearColor[1];
	rcb.fogNearColor[2] = fog.nearColor[2];
	rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
	rcb.fogFarColor[0] = fog.farColor[0];
	rcb.fogFarColor[1] = fog.farColor[1];
	rcb.fogFarColor[2] = fog.farColor[2];
	rcb.fogFarColor[3] = 0.0f;
	rcb.fogParam[0] = fog.fogParam[0];
	rcb.fogParam[1] = fog.fogParam[1];
	rcb.fogParam[2] = fog.fogParam[2];
	rcb.fogParam[3] = fog.fogParam[3];
	rcb.flags = (reverseZ ? kRenderFlagReverseZ : 0u) |
	            (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
	rcb.crossFadeParams[3] = settings.TreeBrightness;
	rcb.currentTimer = globals::state ? globals::state->timer : 0.0f;
	rcb.ditherFrameCount = globals::state ? globals::state->frameCount : 0u;
	rcb.previousTimer = previousTimer_;
	rcb.treeGamma = settings.TreeGamma;
	renderParamsCB_->Update(rcb);

	CellFadeCB fadeCB{};
	for (float& f : fadeCB.cellFade) f = 1.0f;
	cellFadeCB_->Update(fadeCB);

	streamlod::adapter::TerrainRenderInput ti{};
	ti.passKind = streamlod::adapter::TerrainPassKind::DeferredColor;
	ti.reverseZ = reverseZ;
	ti.enableRvt = settings.EnableTerrainRvt;
	ti.enableNearRvt = false;  // Macro Atlas + Far RVT cover the entire overhead 3D World Map cleanly
	ti.enableDistantWater = settings.EnableDistantWater;
	ti.enableActiveCellCutout = false;  // No 5x5 cutout hole on 3D World Map!
	ti.bindTargets = true;
	ti.hasFrustum = settings.EnableFrustumCulling;
	ti.maxRenderDistance = 0.0f;  // Unlimited map span
	ti.cameraPos = { p.x, p.y, p.z };
	ti.frustum = mapFrustum;
	ti.renderParamsCB = renderParamsCB_->CB();
	ti.cellFadeCB = cellFadeCB_->CB();
	terrainManager_.Render(ctx, ti);
}

void StreamLOD::RenderDeferred()
{
	postDeferredValidFrame_ = UINT32_MAX;
	postDeferredPerFrameValid_ = false;

	if (!loaded || !resourcesReady_ || !settings.Enabled) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || !globals::state->inWorld) {
		return;
	}

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const bool reverseZ = streamlod::host::IsReverseZActive();
	lastReverseZ_ = reverseZ;

	// M6 3D World Map rendering (runs even when opened from an interior if worldspace atlas is active!).
	// Checked BEFORE IsFullScreenOrLoadingMenuOpen() because State::IsFullScreenMenuOpen()
	// includes `isMapMenuOpen`, whereas 3D perspective World Map LOD is gated explicitly below.
	if (globals::state->isMapMenuOpen) {
		if (settings.EnableWorldMapLOD && settings.EnableTerrainLOD &&
			streamlod::host::IsWorldMapPerspectiveActive(cam)) {
			PollWorldDataAndActivateWorldspace(device, ctx);
			RenderWorldMapPass(device, ctx, cam, reverseZ);
		}
		return;
	}

	if (streamlod::host::IsFullScreenOrLoadingMenuOpen()) {
		return;
	}

	if (Util::IsInterior()) {
		return;
	}

	if (settings.EnableTreeImpostors || settings.EnableTree3DMeshes ||
		settings.EnableTerrainLOD || settings.EnableStaticObjectLOD ||
		settings.EnableDistantLights || settings.EnableDistantVfx ||
		settings.EnableDistantGrassLOD) {
		const auto pfCheck = streamlod::host::ValidatePerFrameCamera(*cam, reverseZ);
		const bool livePerFramePtrValid = (globals::game::perFrame.get() && *globals::game::perFrame.get());
		const bool shadowCamReady = streamlod::host::IsShadowStateCameraReady(*cam, reverseZ);

		ID3D11Buffer* deferredPerFrameOverride = nullptr;
		if (!pfCheck.valid || !livePerFramePtrValid) {
			if (!prepassPerFrameCB_) {
				return;
			}
			streamlod::host::FallbackPerFrameCB fallbackCB{};
			if (!streamlod::host::BuildFallbackPerFrameBuffer(cam, reverseZ, fallbackCB)) {
				if (!deferredFallbackLogged_) {
					deferredFallbackLogged_ = true;
					logger::warn(
						"[StreamLOD] RenderDeferred skipped (non-world b12 & fallback build failed): "
						"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, "
						"shadowCamReady={}, shadowDS={}, reverseZ={}",
						pfCheck.eyeDist,
						pfCheck.orientMatch,
						pfCheck.fwdDot,
						pfCheck.upDot,
						pfCheck.fovMatch,
						pfCheck.perspective,
						pfCheck.reversed,
						shadowCamReady,
						pfCheck.shadowDepthStencil,
						reverseZ);
				}
				return;
			}
			prepassPerFrameCB_->Update(fallbackCB);
			deferredPerFrameOverride = prepassPerFrameCB_->CB();
			if (postDeferredPerFrameCB_) {
				postDeferredPerFrameCB_->Update(fallbackCB);
				postDeferredPerFrameValid_ = true;
			}
			if (!deferredFallbackLogged_) {
				deferredFallbackLogged_ = true;
				logger::info(
					"[StreamLOD] RenderDeferred used verified WorldRootCamera fallback b12: "
					"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, shadowCamReady={}, reverseZ={}",
					pfCheck.eyeDist,
					pfCheck.orientMatch,
					pfCheck.fwdDot,
					pfCheck.upDot,
					pfCheck.fovMatch,
					pfCheck.perspective,
					pfCheck.reversed,
					shadowCamReady,
					reverseZ);
			}
		} else {
			if (postDeferredPerFrameCB_) {
				postDeferredPerFrameCB_->Update(streamlod::host::SnapshotCachedFrameBuffer());
				postDeferredPerFrameValid_ = true;
			}
			if (!shadowCamReady && globals::game::graphicsState) {
				// Keep shadowState and ReverseZ::g_projectionReversed synced to WorldRootCamera
				// before binding depth-stencil states so auto-flip matches kMAIN depth.
				globals::game::graphicsState->SetCameraData(cam, 1);
			}
		}

		PollWorldDataAndActivateWorldspace(device, ctx);
		RenderWorldPass(device, ctx, cam, WorldPassKind::DeferredColor, reverseZ, deferredPerFrameOverride);
	}
}

void StreamLOD::RenderPostDeferred()
{
	if (!loaded || !resourcesReady_ || !settings.Enabled) {
		return;
	}
	if (!settings.EnableDistantVfx && !settings.EnableDistantLights) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || !globals::state->inWorld ||
		Util::IsInterior() || globals::state->isMapMenuOpen ||
		streamlod::host::IsFullScreenOrLoadingMenuOpen()) {
		postDeferredValidFrame_ = UINT32_MAX;
		postDeferredPerFrameValid_ = false;
		return;
	}
	const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0u;
	if (postDeferredValidFrame_ != currentFrame) {
		return;
	}
	// Consume single-shot snapshot immediately so repeated invocations or paused-frame
	// retries can never double-draw stale post-deferred overlays.
	postDeferredValidFrame_ = UINT32_MAX;
	const bool hasSnapshotPerFrame = postDeferredPerFrameValid_ && (postDeferredPerFrameCB_ != nullptr);
	postDeferredPerFrameValid_ = false;

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam || !postDeferredRenderParamsCB_ || !postDeferredCellFadeCB_) {
		return;
	}

	const auto lodVis = streamlod::host::QueryEngineLodVisibility();
	if (lodVis.AllHidden()) {
		return;
	}

	const bool wantVfx = settings.EnableDistantVfx && distantVfxManager_.IsReady();
	const bool wantLights = settings.EnableDistantLights && distantLightManager_.IsReady();
	if (!wantVfx && !wantLights) {
		if (globals::profiler) {
			globals::profiler->MarkPassSkipped("StreamLOD::DistantVfx");
			globals::profiler->MarkPassSkipped("StreamLOD::DistantLights");
		}
		return;
	}

	// By the time Main_RenderWorld returns, later passes (water reflections/cubemaps,
	// displacement, shadow/skylighting, first-person, or paused Console/Menu paths) can leave
	// a non-world camera in `*globals::game::perFrame` (`b12`) or turn off Reverse-Z projection
	// reversal. Validate live `b12` against `WorldRootCamera` (eye + orientation + FOV + Reverse-Z)
	// and prefer the verified `WorldRootCamera` snapshot captured during RenderDeferred().
	const auto pfCheck = streamlod::host::ValidatePerFrameCamera(*cam, postDeferredReverseZ_);
	const bool livePerFramePtrValid = (globals::game::perFrame.get() && *globals::game::perFrame.get());
	const bool liveValid = pfCheck.valid && livePerFramePtrValid;

	ID3D11Buffer* postPerFrameOverride = nullptr;
	if (hasSnapshotPerFrame) {
		postPerFrameOverride = postDeferredPerFrameCB_->CB();
		if (!liveValid && !postDeferredFallbackLogged_) {
			postDeferredFallbackLogged_ = true;
			logger::info(
				"[StreamLOD] RenderPostDeferred overrode non-world live b12 with verified Deferred snapshot (frame {}): "
				"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, shadowProjRev={}, reverseZ={}",
				currentFrame,
				pfCheck.eyeDist,
				pfCheck.orientMatch,
				pfCheck.fwdDot,
				pfCheck.upDot,
				pfCheck.fovMatch,
				pfCheck.perspective,
				pfCheck.reversed,
				streamlod::host::IsShadowStateProjectionReversed(),
				postDeferredReverseZ_);
		}
	} else if (!liveValid) {
		if (!postDeferredPerFrameCB_) {
			return;
		}
		streamlod::host::FallbackPerFrameCB fallbackCB{};
		if (!streamlod::host::BuildFallbackPerFrameBuffer(cam, postDeferredReverseZ_, fallbackCB)) {
			if (!postDeferredFallbackLogged_) {
				postDeferredFallbackLogged_ = true;
				logger::warn(
					"[StreamLOD] RenderPostDeferred skipped (non-world b12 & fallback build failed, frame {}): "
					"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, shadowProjRev={}, reverseZ={}",
					currentFrame,
					pfCheck.eyeDist,
					pfCheck.orientMatch,
					pfCheck.fwdDot,
					pfCheck.upDot,
					pfCheck.fovMatch,
					pfCheck.perspective,
					pfCheck.reversed,
					streamlod::host::IsShadowStateProjectionReversed(),
					postDeferredReverseZ_);
			}
			return;
		}
		postDeferredPerFrameCB_->Update(fallbackCB);
		postPerFrameOverride = postDeferredPerFrameCB_->CB();
		if (!postDeferredFallbackLogged_) {
			postDeferredFallbackLogged_ = true;
			logger::info(
				"[StreamLOD] RenderPostDeferred rebuilt fallback b12 (frame {}): "
				"eyeDist={:.2f}, orient={} (fwd={:.3f}, up={:.3f}), fov={}, persp={}, rev={}, reverseZ={}",
				currentFrame,
				pfCheck.eyeDist,
				pfCheck.orientMatch,
				pfCheck.fwdDot,
				pfCheck.upDot,
				pfCheck.fovMatch,
				pfCheck.perspective,
				pfCheck.reversed,
				postDeferredReverseZ_);
		}
	}

	// Compute manual Reverse-Z depth-stencil override AFTER any fallback SetCameraData call:
	// if ReverseZ's `g_projectionReversed` is currently false because a non-world pass ran
	// after RenderDeferred(), ReverseZ will not auto-flip `LESS_EQUAL -> GREATER_EQUAL`, so
	// DistantVfx & DistantLights bind `GREATER_EQUAL` directly against kMAIN depth.
	const bool forceManualReverseDS = postDeferredReverseZ_ &&
	                                  (!streamlod::host::HostAutoFlipsDepthStencilState() || !streamlod::host::IsShadowStateProjectionReversed());

	{
		// Full D3D11 pipeline state guard (RTV/DSV/OM/RS/VP/IA/VS/PS/CB/SRV/Sampler) so Skyrim's
		// post-world Sky/Water/Bloom/Upscaling passes see zero leaked bindings from DistantVfx/DistantLights.
		streamlod::host::ScopedD3D11StateGuard stateGuard(ctx);

		if (streamlod::host::BindMainColorAndReadOnlyDepthTarget(ctx)) {
			const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
			const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
			D3D11_VIEWPORT vp{ 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
			ctx->RSSetViewports(1, &vp);

			if (wantVfx) {
				(void)distantVfxManager_.Tick(device, ctx, postDeferredTimer_, 4u);
				if (globals::profiler)
					globals::profiler->BeginPass("StreamLOD::DistantVfx");
				streamlod::adapter::DistantVfxRenderInput vi{};
				vi.renderParamsCB = postDeferredRenderParamsCB_->CB();
				vi.cellFadeCB = postDeferredCellFadeCB_->CB();
				vi.perFrameCBOverride = postPerFrameOverride;
				vi.activeCells = postDeferredCullGrid_;
				vi.frustum = postDeferredFrustum_;
				vi.enableFrustumCull = settings.EnableFrustumCulling;
				vi.enableActiveCellCull = settings.EnableActiveCellCulling;
				vi.reverseZ = postDeferredReverseZ_;
				vi.forceManualReverseDS = forceManualReverseDS;
				vi.maxDistance = std::min(settings.DistantVfxMaxDistance, settings.MaxRenderDistance);
				vi.minDistance = 2048.0f;  // WaterSurface river rapids enforce >= 8192u + per-pixel cell cutout in DistantVfx.hlsl
				vi.globalAlphaScale = settings.DistantVfxAlpha;
				(void)distantVfxManager_.Render(ctx, vi);
				if (globals::profiler)
					globals::profiler->EndPass();
				const uint32_t vDraws = distantVfxManager_.GetStats().lastSubmittedDraws;
				lastVfxDraws_ = vDraws;
				lastFrameDrawCalls_ += vDraws;
			} else if (globals::profiler) {
				globals::profiler->MarkPassSkipped("StreamLOD::DistantVfx");
			}

			if (wantLights) {
				if (globals::profiler)
					globals::profiler->BeginPass("StreamLOD::DistantLights");
				streamlod::adapter::DistantLightRenderInput li{};
				li.renderParamsCB = postDeferredRenderParamsCB_->CB();
				li.cellFadeCB = postDeferredCellFadeCB_->CB();
				li.perFrameCBOverride = postPerFrameOverride;
				li.activeCells = postDeferredCullGrid_;
				li.enableActiveCellCull = settings.EnableActiveCellCulling;
				li.reverseZ = postDeferredReverseZ_;
				li.forceManualReverseDS = forceManualReverseDS;
				li.maxDistance = std::min(settings.DistantLightsMaxDistance, settings.MaxRenderDistance);
				li.minDistance = 3072.0f;
				li.nightFactor = streamlod::host::ComputeSkyrimNightFactor();
				li.intensityScale = settings.DistantLightsIntensity;
				li.sizeScale = settings.DistantLightsSize;
				const bool drewLights = distantLightManager_.Render(ctx, li);
				if (globals::profiler)
					globals::profiler->EndPass();
				if (drewLights) {
					lastLightDraws_ = 1u;
					lastFrameDrawCalls_ += 1u;
				}
			} else if (globals::profiler) {
				globals::profiler->MarkPassSkipped("StreamLOD::DistantLights");
			}
		}
	}

	if (globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}
}

void StreamLOD::ReflectionsPrepass()
{
	// Reflections execute in RenderReflections() while reflection cubemap targets are bound.
}

void StreamLOD::RenderReflections(RE::NiCamera* reflectionCamera)
{
	if (!loaded || !resourcesReady_ || !settings.Enabled || !settings.EnableReflectionsPass) {
		return;
	}
	if (!globals::shaderCache->IsEnabled() || Util::IsInterior() || globals::state->isMapMenuOpen ||
		streamlod::host::IsFullScreenOrLoadingMenuOpen()) {
		return;
	}

	auto* device = globals::d3d::device;
	auto* ctx = globals::d3d::context;
	auto* cam = reflectionCamera ? reflectionCamera : RE::Main::WorldRootCamera();
	if (!device || !ctx || !cam) {
		return;
	}

	const uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	if (frame != reflectionCallFrame_) {
		if (reflectionCallFrame_ != UINT32_MAX) {
			reflectionCallsMax_ = std::max(reflectionCallsMax_, reflectionCallsThisFrame_);
			if (++reflectionFramesSampled_ == 600u) {
				const auto& a = reflectionCamSample_[0];
				const auto& b = reflectionCamSample_[1];
				logger::info(
					"[StreamLOD] Water reflections over 600 frames: up to {} renders per frame, {} of {} renders after the depth prepass; "
					"last frame render 1 at ({:.0f}, {:.0f}, {:.0f}) axis ({:.3f}, {:.3f}, {:.3f}), render 2 at ({:.0f}, {:.0f}, {:.0f}) axis ({:.3f}, {:.3f}, {:.3f})",
					reflectionCallsMax_, reflectionCallsAfterPrepass_, reflectionCallsTotal_,
					a[0], a[1], a[2], a[3], a[4], a[5], b[0], b[1], b[2], b[3], b[4], b[5]);
			}
		}
		reflectionCallFrame_ = frame;
		reflectionCallsThisFrame_ = 0u;
	}
	++reflectionCallsThisFrame_;
	++reflectionCallsTotal_;
	if (reflectionCallsThisFrame_ <= reflectionCamSample_.size()) {
		const auto& w = cam->world;
		reflectionCamSample_[reflectionCallsThisFrame_ - 1u] = { w.translate.x, w.translate.y, w.translate.z,
			w.rotate.entry[0][0], w.rotate.entry[1][0], w.rotate.entry[2][0] };
	}
	if (prepassDepthFrame_ == frame)
		++reflectionCallsAfterPrepass_;

	// Candidate trim: draw distant LOD into the first reflection render of a frame only.
	if (DEV_FLAG("streamlod.refl.oncePerFrame") && reflectionRenderedFrame_ == frame)
		return;
	reflectionRenderedFrame_ = frame;

	const bool reverseZ = streamlod::host::IsReverseZActive();
	if (settings.EnableTreeImpostors ||
		(settings.EnableTree3DMeshes && settings.RenderTree3DInReflections) ||
		settings.EnableTerrainLOD ||
		(settings.EnableStaticObjectLOD && settings.RenderStaticsInReflections)) {
		// Every profiler pass inside RenderWorldPass is primary-view only, so this one does not nest.
		if (globals::profiler)
			globals::profiler->BeginPass("StreamLOD::Reflections");
		RenderWorldPass(device, ctx, cam, WorldPassKind::Reflections, reverseZ);
		if (globals::profiler)
			globals::profiler->EndPass();
	}
}

// The prepass snapshot outlives this view. Reflection culls may overwrite the
// GPU buffers, but the snapshot keeps depth and color fades in sync.
struct StreamLOD::WorldPass
{
	ID3D11Device* device;
	ID3D11DeviceContext* ctx;
	RE::NiCamera* cam;
	WorldPassKind kind;
	bool reverseZ;
	ID3D11Buffer* perFrameOverride;
	uint32_t depthPrepassMode;
	uint32_t currentFrame;
	bool hasPrepassDepth;
	float reflectionTreeScale;

	const bool isDepthPrepass = kind == WorldPassKind::DepthPrepass;
	const bool isDeferredColor = kind == WorldPassKind::DeferredColor;
	const bool isPrimaryView = kind != WorldPassKind::Reflections;
	streamlod::Vec3 cameraPos{ cam->world.translate.x, cam->world.translate.y, cam->world.translate.z };
	ID3D11Buffer* perFrame = nullptr;
	ID3D11DepthStencilState* depthState = nullptr;
	D3D11_VIEWPORT viewport{};
	streamlod::ActiveCellGrid liveGrid{};
	ActiveCellFadeState fades{};
	float timer = 0.0f;
	uint32_t ditherFrame = 0u;
	bool anyCellFading = false;

	bool drawTerrain = false;
	bool drawGrass = false;
	bool drawStatics = false;
	streamlod::adapter::StaticCullDispatchInput statics{};
	struct TreeDraws
	{
		ID3D11VertexShader* impVS = nullptr;
		ID3D11PixelShader* impPS = nullptr;
		ID3D11VertexShader* surfelVS = nullptr;
		ID3D11PixelShader* surfelPS = nullptr;
		ID3D11VertexShader* mesh3DVS = nullptr;
		ID3D11PixelShader* mesh3DPS = nullptr;
		bool hybrid = false;
		bool drawImpostors = false;
		bool drawSurfels = false;
		bool draw3DMeshes = false;
		bool has3DResident = false;
		float maxDistance = 0.0f;
		float crossFadeStart = 0.0f;
		float crossFadeInvWidth = 0.0f;
		float crossFadeEnd = 0.0f;

		bool HasFarTrees() const { return drawImpostors || drawSurfels; }
		bool Enabled() const { return draw3DMeshes || HasFarTrees(); }
	} trees{};

	streamlod::AdaptiveLodOutput adaptive{};
	streamlod::FrustumPlanes frustum{};
	float projScale = 0.0f;
	streamlod::host::HiZSnapshot hiZ{};
	bool allowHiZForStatics = false;
	bool allowHiZForTrees = false;
	bool reuseStaticPrepassCull = false;
	bool reuseTreePrepassCull = false;
	bool trackPrimaryCull = false;
	bool trackStaticCull = false;
	uint64_t handoffCells = 0u;

	bool NeedsTreeCull() const { return trees.Enabled() && !reuseTreePrepassCull; }
	bool NeedsStaticCull() const { return drawStatics && !reuseStaticPrepassCull; }

	const streamlod::ActiveCellGrid& ObjectGrid() const
	{
		return isDepthPrepass ? fades.depthObjectCullGrid : fades.colorObjectCullGrid;
	}

	const CellFadeCB& ObjectFade() const
	{
		return isDepthPrepass ? fades.depthObjectFadeCB : fades.colorObjectFadeCB;
	}

	const streamlod::ActiveCellGrid& StaticGrid() const
	{
		return handoffCells ? fades.colorObjectCullGrid : ObjectGrid();
	}
};

StreamLOD::WorldPassResult StreamLOD::RenderWorldPass(
	ID3D11Device* device,
	ID3D11DeviceContext* ctx,
	RE::NiCamera* cam,
	WorldPassKind passKind,
	bool reverseZ,
	ID3D11Buffer* perFrameOverride)
{
	if (!cellFadeCB_ || !terrainCellFadeCB_ || !renderParamsCB_)
		return {};

	const uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	const uint32_t depthMode = GetEffectiveDepthPrepassMode();
	const bool hasPrepassDepth = passKind == WorldPassKind::DeferredColor && depthMode > 0u && prepassDepthFrame_ == frame;
	const float reflectionScale = passKind == WorldPassKind::Reflections ? settings.ReflectionTreeDistanceScale : 1.0f;
	WorldPass pass{
		.device = device,
		.ctx = ctx,
		.cam = cam,
		.kind = passKind,
		.reverseZ = reverseZ,
		.perFrameOverride = perFrameOverride,
		.depthPrepassMode = depthMode,
		.currentFrame = frame,
		.hasPrepassDepth = hasPrepassDepth,
		.reflectionTreeScale = reflectionScale
	};
	UpdateWorldStreaming(pass);
	if (!SelectWorldDraws(pass))
		return {};

	ZoneScoped;
	const char* zoneName = pass.isDepthPrepass ? "StreamLOD::WorldDepthPrepass" : (pass.isDeferredColor ? "StreamLOD::WorldDeferred" : "StreamLOD::WorldReflections");
	TracyD3D11Zone(globals::state->tracyCtx, zoneName);
	if (pass.isPrimaryView && globals::state->frameAnnotations) {
		globals::state->BeginPerfEvent(zoneName);
	}

	streamlod::host::ScopedD3D11StateGuard stateGuard(pass.ctx);

	PrepareWorldView(pass);

	// Terrain depth must be visible in Hi-Z before culling objects and trees behind mountains.
	const bool drewTerrainInPrepass = pass.isDepthPrepass && pass.drawTerrain && pass.perFrame && RenderTerrainDepth(pass);
	const bool needTreeCull = pass.NeedsTreeCull();
	const bool needStaticCull = pass.NeedsStaticCull();
	const bool needHiZ = (needStaticCull && pass.allowHiZForStatics) || (needTreeCull && pass.allowHiZForTrees);
	if (pass.isPrimaryView && (needTreeCull || needStaticCull) && (pass.isDepthPrepass || needHiZ))
		ctx->OMSetRenderTargets(0, nullptr, nullptr);
	if (needHiZ) {
		pass.hiZ = streamlod::host::AcquireHiZPyramid(localHiZ_, device, ctx);
		lastHiZValid_ = pass.hiZ.valid;
	}

	const bool staticsCulled = pass.drawStatics && CullStaticObjects(pass);
	const bool treesCulled = pass.trees.Enabled() && CullTrees(pass);
	if (pass.isDepthPrepass) {
		prepassCullFrame_ = pass.currentFrame;
		prepassTimer_ = pass.timer;
		prepassDitherFrame_ = pass.ditherFrame;
		prepassActiveGrid_ = pass.liveGrid;
		prepassFadeState_ = pass.fades;
		prepassFrustum_ = pass.frustum;
	}

	if (pass.isPrimaryView && lastTimerFrame_ != pass.currentFrame) {
		previousTimer_ = (lastTimerFrame_ == UINT32_MAX) ? pass.timer : currentFrameTimer_;
		currentFrameTimer_ = pass.timer;
		lastTimerFrame_ = pass.currentFrame;
	}

	const bool wantPostDeferred = pass.isDeferredColor &&
	                              ((settings.EnableDistantLights && distantLightManager_.IsReady()) ||
									  (settings.EnableDistantVfx && distantVfxManager_.IsReady()));
	const bool drawTerrain = pass.drawTerrain && !drewTerrainInPrepass;
	const bool drawTrees = treesCulled && (pass.trees.has3DResident || pass.trees.HasFarTrees());
	const bool anythingToDraw = drawTerrain || staticsCulled || drawTrees || pass.drawGrass;
	if (anythingToDraw || wantPostDeferred)
		UpdateWorldRenderParams(pass);

	const bool targetsBound = anythingToDraw && pass.perFrame && BindWorldTargets(pass);
	if (targetsBound) {
		if (drawTerrain)
			RenderTerrainPass(pass);
		if (staticsCulled)
			RenderStaticObjectsPass(pass);
		if (drawTrees) {
			if (pass.trees.has3DResident && tree3DManager_.GetIndirectArgsBuffer())
				RenderTreeMeshes(pass);
			if (pass.trees.HasFarTrees())
				RenderFarTrees(pass);
		}
		if (pass.drawGrass)
			RenderDistantGrassPass(pass);
		else if (pass.isDeferredColor && globals::profiler) {
			lastGrassDraws_ = 0u;
			globals::profiler->MarkPassSkipped("StreamLOD::DistantGrass");
		}

		if (pass.isDeferredColor) {
			lastFrameRendered_ = globals::game::graphicsState ? globals::game::graphicsState->frameCount : 0u;
		}
	}

	if (pass.isPrimaryView && globals::game::stateUpdateFlags) {
		globals::game::stateUpdateFlags->set(
			RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET,
			RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND,
			RE::BSGraphics::ShaderFlags::DIRTY_DEPTH_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_RASTER_CULL_MODE,
			RE::BSGraphics::ShaderFlags::DIRTY_VERTEX_DESC,
			RE::BSGraphics::ShaderFlags::DIRTY_PRIMITIVE_TOPO);
	}

	if (pass.isPrimaryView && globals::state->frameAnnotations) {
		globals::state->EndPerfEvent();
	}
	return { drewTerrainInPrepass || targetsBound, pass.trees.has3DResident, pass.trees.HasFarTrees() };
}

void StreamLOD::UpdateWorldStreaming(const WorldPass& pass)
{
	FrameTrace::CpuStages timings;
	if (!pass.isPrimaryView) {
		// Invalidate only the GPU cull buffers that reflections can overwrite.
		// Keep the primary depth snapshot for identical dither and fade values.
		if (pass.reflectionTreeScale > 0.0f && (settings.EnableTreeImpostors || (settings.EnableTree3DMeshes && settings.RenderTree3DInReflections))) {
			prepassCullValid_ = false;
		}
		if (settings.EnableStaticObjectLOD && settings.RenderStaticsInReflections) {
			prepassStaticCullValid_ = false;
		}
		return;
	}

	if (lastDrawCountFrame_ != pass.currentFrame) {
		lastDrawCountFrame_ = pass.currentFrame;
		lastFrameDrawCalls_ = 0u;
		lastTerrainDraws_ = 0u;
		lastStaticDraws_ = 0u;
		lastTree3DDraws_ = 0u;
		lastImpostorDraws_ = 0u;
		lastSurfelDraws_ = 0u;
		lastVfxDraws_ = 0u;
		lastLightDraws_ = 0u;
		lastGrassDraws_ = 0u;
	}
	PollVisibilityReadbacks(pass.ctx, pass.currentFrame);
	timings.Mark("LOD.Readback");

	if (pass.isDeferredColor) {
		lastDepthPrepassActive_ = pass.hasPrepassDepth;
		if (!pass.hasPrepassDepth) {
			lastPrepassUsedFallbackPerFrame_ = false;
			if (globals::profiler) {
				globals::profiler->MarkPassSkipped("StreamLOD::TerrainDepth");
				globals::profiler->MarkPassSkipped("StreamLOD::StaticDepth");
				globals::profiler->MarkPassSkipped("StreamLOD::Tree3DDepth");
				globals::profiler->MarkPassSkipped("StreamLOD::TreeDepth");
			}
		} else if (!prepassHasStatics_ && globals::profiler) {
			globals::profiler->MarkPassSkipped("StreamLOD::StaticDepth");
		}
	}

	// Streaming runs once per primary frame, in the first pass that renders the world.
	if (pass.hasPrepassDepth)
		return;

	if ((settings.EnableTerrainLOD || settings.EnableDistantGrassLOD) && terrainManager_.IsInitialized()) {
		const auto tickFrustum = streamlod::host::ComputeWorldCameraFrustum(*pass.cam, 256.0f);
		terrainManager_.Tick(pass.device, pass.ctx, pass.cameraPos, settings.TerrainRvtBakesPerFrame, &tickFrustum);
		SyncTerrainShadowsAndGrassAfterAtlasReady(pass.device);
		timings.Mark("LOD.Terrain");
	}
	if (settings.EnableDistantGrassLOD && distantGrassManager_.IsReady()) {
		distantGrassManager_.Tick(pass.device, pass.ctx, 4u);
		timings.Mark("LOD.Grass");
	}
	if (settings.EnableStaticObjectLOD && staticObjectManager_.IsReady()) {
		const uint32_t staticUploadsBudget = settings.PrewarmCurrentWorldspace ? 8u : 4u;
		const float staticDist = (settings.StaticMaxDistance <= 0.0f) ? settings.MaxRenderDistance : std::min(settings.StaticMaxDistance, settings.MaxRenderDistance);
		(void)staticObjectManager_.Tick(pass.device, pass.ctx, pass.cameraPos, staticDist, globals::state->timer, staticUploadsBudget);
		timings.Mark("LOD.Statics");
	}
	{
		const auto sStats = staticObjectManager_.GetStats();
#ifdef ENABLE_LOOPBACK_SERVER
		FrameTrace::StaticResidency(sStats);
#endif
		const uint32_t targetCount = (sStats.inRangeVariants > 0u) ? sStats.inRangeVariants : sStats.totalModelsQueued;
		const uint32_t minModelsForSuppress = std::min(16u, targetCount);
		staticLodSuppressionReady_ =
			sStats.totalInstances > 0u &&
			((minModelsForSuppress > 0u && sStats.residentModels >= minModelsForSuppress) ||
				(sStats.residentModels > 0u && sStats.pendingPrepare == 0u && sStats.pendingUpload == 0u));
	}
	if (impostorBaker_.IsReady() && !IsSurfelModeActive()) {
		const uint32_t bakesBudget = settings.PrewarmCurrentWorldspace ? std::max(4u, settings.MaxBakesPerFrame) : std::clamp(settings.MaxBakesPerFrame, 1u, 8u);
		const uint32_t uploadsBudget = settings.PrewarmCurrentWorldspace ? 16u : 8u;
		impostorBaker_.Tick(pass.device, pass.ctx, globals::state->timer, bakesBudget, uploadsBudget);
		timings.Mark("LOD.Impostors");
	}
	if (IsSurfelModeActive() && surfelBaker_.IsReady()) {
		const uint32_t surfelUploadsBudget = settings.PrewarmCurrentWorldspace ? 16u : 8u;
		surfelBaker_.Tick(pass.device, pass.ctx, globals::state->timer, surfelUploadsBudget);
		timings.Mark("LOD.Surfels");
	}
	if (settings.EnableTree3DMeshes && tree3DManager_.IsReady()) {
		const uint32_t meshUploadsBudget = settings.PrewarmCurrentWorldspace ? 8u : 4u;
		tree3DManager_.Tick(pass.device, pass.ctx, globals::state->timer, meshUploadsBudget);
		timings.Mark("LOD.Trees");
	}
	UpdateEnableParentBitset(pass.ctx, false);
	timings.Mark("LOD.Parents");

	worldProxyExteriorActive_ = settings.Enabled && settings.EnableWorldSceneProxy;
	worldSceneProxy_.Update(
		pass.device,
		pass.ctx,
		pass.cameraPos,
		settings.WorldSceneProxyRadius,
		pass.currentFrame,
		settings.EnableWorldSceneProxy,
		terrainManager_,
		staticObjectManager_,
		treeCullPipeline_,
		surfelBaker_.GetModelMeanAlbedos(),
		surfelBaker_.GetAlbedoRevision());
	timings.Mark("LOD.Proxy");
}

bool StreamLOD::SelectWorldDraws(WorldPass& pass)
{
	const auto lodVis = streamlod::host::QueryEngineLodVisibility();
	if (lodVis.AllHidden())
		return false;

	auto& trees = pass.trees;
	pass.drawGrass = pass.isDeferredColor &&
	                 !lodVis.terrainHidden &&
	                 settings.EnableDistantGrassLOD &&
	                 distantGrassManager_.IsReady() &&
	                 terrainManager_.IsAtlasReady();
	pass.drawTerrain =
		!lodVis.terrainHidden &&
		settings.EnableTerrainLOD &&
		terrainManager_.IsAtlasReady();
	pass.drawStatics =
		!lodVis.objectsHidden &&
		settings.EnableStaticObjectLOD &&
		staticObjectManager_.IsReady() &&
		!staticObjectManager_.GetResidentSubmeshes().empty() &&
		(!pass.isDepthPrepass || pass.depthPrepassMode >= 2u) &&
		(pass.isPrimaryView || settings.RenderStaticsInReflections);

	const auto treeLodMode = static_cast<TreeLodVisualMode>(std::min(settings.TreeFarLodMode, 2u));
	const bool wantSurfels =
		treeLodMode == TreeLodVisualMode::GaussianSurfels ||
		treeLodMode == TreeLodVisualMode::HybridMeshPlusSurfels;
	trees.hybrid = treeLodMode == TreeLodVisualMode::HybridMeshPlusSurfels;

	const bool hasTreeInstances = !lodVis.treesHidden && (treeCullPipeline_.GetInstanceCount() > 0u);
	const bool useSurfels =
		hasTreeInstances &&
		settings.EnableTreeImpostors &&
		wantSurfels &&
		surfelBaker_.IsReady() &&
		surfelBaker_.GetModelMetaSRV() != nullptr &&
		surfelBaker_.GetSurfelPoolSRV() != nullptr;
	const bool useImpostors =
		hasTreeInstances &&
		settings.EnableTreeImpostors &&
		!wantSurfels &&
		impostorBaker_.IsReady() &&
		quadIndexBuf_ &&
		impostorBaker_.GetModelMetaSRV() != nullptr;
	const bool use3DMeshes =
		hasTreeInstances &&
		settings.EnableTree3DMeshes &&
		tree3DManager_.IsReady() &&
		(pass.isPrimaryView || settings.RenderTree3DInReflections);

	trees.impVS = useImpostors ? GetTreeImpostorVS() : nullptr;
	trees.impPS = useImpostors ? (pass.isDepthPrepass ? GetTreeImpostorDepthPS(pass.reverseZ) : GetTreeImpostorPS(pass.isDeferredColor, pass.reverseZ)) : nullptr;
	trees.surfelVS = useSurfels ? GetGaussianSurfelVS() : nullptr;
	trees.surfelPS = useSurfels ? (pass.isDepthPrepass ? GetGaussianSurfelDepthPS(pass.reverseZ) : GetGaussianSurfelPS(pass.isDeferredColor, pass.reverseZ)) : nullptr;
	trees.mesh3DVS = use3DMeshes ? GetTree3DVS() : nullptr;
	trees.mesh3DPS = use3DMeshes ? (pass.isDepthPrepass ? GetTree3DDepthPS(pass.reverseZ) : GetTree3DPS(pass.isDeferredColor, pass.reverseZ)) : nullptr;

	// Reflections have no Hi-Z or adaptive scaling. A zero distance scale suppresses all trees.
	const bool reflNoTrees = !pass.isPrimaryView && pass.reflectionTreeScale <= 0.0f;
	trees.drawImpostors = useImpostors && trees.impVS && trees.impPS && !reflNoTrees;
	trees.drawSurfels = useSurfels && trees.surfelVS && trees.surfelPS && !reflNoTrees;
	trees.draw3DMeshes = use3DMeshes && trees.mesh3DVS && trees.mesh3DPS && !reflNoTrees;
	return pass.drawGrass || pass.drawTerrain || pass.drawStatics || trees.Enabled();
}

void StreamLOD::PrepareWorldView(WorldPass& pass)
{
	const auto [screenW, screenH] = globals::game::renderer->GetScreenSize();
	if (pass.isPrimaryView) {
		const float2 renderSize = Util::ConvertToDynamic({ static_cast<float>(screenW), static_cast<float>(screenH) });
		pass.viewport = { 0.0f, 0.0f, std::max(1.0f, renderSize.x), std::max(1.0f, renderSize.y), 0.0f, 1.0f };
	}

	if (pass.hasPrepassDepth) {
		// Keep bit-identical cell handoff grid, dither seed, and timer between DepthPrepass and DeferredColor!
		pass.liveGrid = prepassActiveGrid_;
		pass.fades = prepassFadeState_;
		pass.timer = prepassTimer_;
		pass.ditherFrame = prepassDitherFrame_;
	} else {
		for (float& f : pass.fades.terrainFadeCB.cellFade) f = 1.0f;
		for (float& f : pass.fades.depthObjectFadeCB.cellFade) f = 1.0f;
		for (float& f : pass.fades.colorObjectFadeCB.cellFade) f = 1.0f;
		pass.timer = globals::state->timer;
		pass.ditherFrame = pass.currentFrame;
		pass.liveGrid = streamlod::host::ReadActiveCellGrid();
		pass.fades.terrainCullGrid = pass.liveGrid;
		pass.fades.depthObjectCullGrid = pass.liveGrid;
		pass.fades.colorObjectCullGrid = pass.liveGrid;
		if (pass.isPrimaryView) {
			BuildActiveCellFadeState(pass.liveGrid, pass.timer, pass.fades);
			lastActiveGrid_ = pass.liveGrid;
		}
	}

	pass.anyCellFading = std::ranges::any_of(pass.ObjectFade().cellFade, [](float f) { return f > 0.005f && f < 0.995f; });

	// Live objects need time to appear. Color keeps their distant stand-ins
	// while depth must leave the cell open. In occluder-only mode we can
	// cull once against the color grid and omit models in those cells from
	// depth. Trees and full static depth still use separate masks.
	pass.trackPrimaryCull = pass.isPrimaryView && !(pass.isDepthPrepass && pass.fades.anyObjectInAttachHandoff);
	pass.handoffCells = pass.isDepthPrepass && pass.depthPrepassMode == 2u && pass.fades.anyObjectInAttachHandoff ?
	                        streamlod::adapter::SharedCullHandoffMask(pass.fades.depthObjectCullGrid, pass.fades.colorObjectCullGrid) :
	                        0ull;
	pass.trackStaticCull = pass.trackPrimaryCull || pass.handoffCells != 0u;
	pass.reuseTreePrepassCull =
		pass.hasPrepassDepth &&
		prepassCullValid_ &&
		(prepassCullFrame_ == pass.currentFrame) &&
		!pass.fades.anyObjectInAttachHandoff;
	pass.reuseStaticPrepassCull =
		pass.hasPrepassDepth &&
		prepassStaticCullValid_ &&
		(prepassCullFrame_ == pass.currentFrame) &&
		prepassHasStatics_;

	// Avoid self-occlusion when reculling geometry that wrote primary depth.
	// Terrain-and-trees mode leaves statics out of depth, so they can still use Hi-Z.
	const auto& vf = pass.cam->GetRuntimeData2().viewFrustum;
	pass.projScale = pass.isPrimaryView ? (static_cast<float>(screenH) / (2.0f * std::max(0.01f, std::abs(vf.fTop)))) : 256.0f;
	pass.allowHiZForStatics = pass.isPrimaryView && settings.EnableHiZCulling &&
	                          (!pass.hasPrepassDepth || (!prepassHasStatics_ && !pass.fades.anyObjectInAttachHandoff));
	pass.allowHiZForTrees = pass.isPrimaryView && settings.EnableHiZCulling && !pass.hasPrepassDepth;
	if (pass.isPrimaryView && !settings.EnableHiZCulling) {
		lastHiZValid_ = false;
	}

	if (pass.hasPrepassDepth && !pass.NeedsTreeCull() && !pass.NeedsStaticCull()) {
		pass.frustum = prepassFrustum_;
	} else {
		pass.frustum = streamlod::host::ComputeWorldCameraFrustum(*pass.cam, 256.0f);
	}

	pass.perFrame = pass.perFrameOverride ? pass.perFrameOverride : (globals::game::perFrame.get() ? *globals::game::perFrame.get() : nullptr);

	if (pass.isPrimaryView) {
		UpdateAdaptiveLodForFrame(pass.currentFrame);
		pass.adaptive = adaptiveOut_;
	}
}

bool StreamLOD::RenderTerrainDepth(const WorldPass& pass)
{
	RenderParamsCB terrainRcb{};
	terrainRcb.activeGridOriginX = pass.fades.terrainCullGrid.originCellX;
	terrainRcb.activeGridOriginY = pass.fades.terrainCullGrid.originCellY;
	terrainRcb.activeGridLength = pass.fades.terrainCullGrid.gridLength;
	terrainRcb.flags = (pass.reverseZ ? kRenderFlagReverseZ : 0u) |
	                   (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
	terrainRcb.crossFadeParams[3] = settings.TreeBrightness;
	terrainRcb.currentTimer = pass.timer;
	terrainRcb.ditherFrameCount = pass.ditherFrame;
	terrainRcb.previousTimer = previousTimer_;
	terrainRcb.treeGamma = settings.TreeGamma;
	renderParamsCB_->Update(terrainRcb);
	terrainCellFadeCB_->Update(pass.fades.terrainFadeCB);

	if (!streamlod::host::BindMainDepthOnlyTarget(pass.ctx))
		return false;

	pass.ctx->RSSetViewports(1, &pass.viewport);
	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const bool manualReverseDS = pass.reverseZ && !streamlod::host::HostAutoFlipsDepthStencilState();
	pass.ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
	pass.ctx->OMSetDepthStencilState(manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get(), 0u);
	pass.ctx->IASetInputLayout(nullptr);
	pass.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	RenderTerrainPass(pass);
	prepassDepthFrame_ = pass.currentFrame;
	lastDepthPrepassActive_ = true;
	return true;
}

bool StreamLOD::CullStaticObjects(WorldPass& pass)
{
	// Keep landmark distances independent of adaptive scaling. Draw and cull consume
	// the same thresholds, including when color reuses the depth cull.
	const float baseStaticMaxDist = (settings.StaticMaxDistance <= 0.0f) ? settings.MaxRenderDistance : std::min(settings.StaticMaxDistance, settings.MaxRenderDistance);
	float staticMaxDist = baseStaticMaxDist;
	if (pass.adaptive.staticMaxDistScale < 0.999f) {
		const float baseStaticCap = (settings.StaticMaxDistance <= 0.0f) ? std::min(settings.MaxRenderDistance, 160000.0f) : settings.StaticMaxDistance;
		staticMaxDist = std::max(12288.0f, std::min(staticMaxDist, baseStaticCap * pass.adaptive.staticMaxDistScale));
	}
	const float baseStaticFarLodDist = std::max(0.0f, settings.StaticFarLodDistance);
	const float baseStaticUltraFarLodDist = std::max(0.0f, settings.StaticUltraFarLodDistance);
	const float effectiveStaticFarLodDist = (baseStaticFarLodDist > 0.0f) ? std::max(8192.0f, baseStaticFarLodDist * pass.adaptive.staticMidDistScale) : ((pass.adaptive.staticMidDistScale < 0.999f) ? std::max(8192.0f, 36000.0f * pass.adaptive.staticMidDistScale) : 0.0f);
	const float effectiveStaticUltraFarLodDist = (baseStaticUltraFarLodDist > 0.0f) ? std::max(16384.0f, baseStaticUltraFarLodDist * pass.adaptive.staticFarDistScale) : ((pass.adaptive.staticFarDistScale < 0.999f) ? std::max(16384.0f, 80000.0f * pass.adaptive.staticFarDistScale) : 0.0f);
	const float staticMinPixelSize = pass.isPrimaryView ? std::clamp(settings.StaticMinPixelSize + pass.adaptive.staticMinPixelAdd, 0.0f, 24.0f) : std::max(3.0f, settings.StaticMinPixelSize);
	const float landmarkMinPixelSize = pass.isPrimaryView ? std::min(settings.StaticMinPixelSize, 2.0f) : std::max(2.0f, std::min(settings.StaticMinPixelSize, 3.0f));

	auto& sc = pass.statics;
	sc.frustum = pass.frustum;
	sc.activeCells = pass.StaticGrid();
	sc.hiZ = pass.allowHiZForStatics ? pass.hiZ : streamlod::host::HiZSnapshot{};
	sc.perFrameCBOverride = pass.perFrameOverride;
	sc.cameraPos = pass.cameraPos;
	sc.maxRenderDistance = staticMaxDist;
	sc.minRenderDistance = 0.0f;
	sc.farLodDistance = effectiveStaticFarLodDist;
	sc.ultraFarLodDistance = effectiveStaticUltraFarLodDist;
	sc.landmarkMaxRenderDistance = baseStaticMaxDist;
	sc.landmarkMinPixelSize = landmarkMinPixelSize;
	sc.landmarkFarLodDistance = baseStaticFarLodDist;
	sc.landmarkUltraFarLodDistance = baseStaticUltraFarLodDist;
	sc.forceFarLod = !pass.isPrimaryView;
	sc.projScale = pass.projScale;
	sc.minPixelSize = staticMinPixelSize;

	if (pass.reuseStaticPrepassCull)
		return true;

	if (pass.isPrimaryView && settings.EnableAdaptiveLOD && settings.EnableZeroInstanceDrawSkip) {
		sc.fullDetailPixels = std::clamp(settings.StaticMinPixelSize, 0.0f, 24.0f);
		// The depth prepass override is built from this camera. Live
		// buffers may lag when switching views or entering a cell.
		const auto& eye = globals::game::frameBufferCached.GetCameraPosAdjust();
		const float x = eye.x - sc.cameraPos.x;
		const float y = eye.y - sc.cameraPos.y;
		const float z = eye.z - sc.cameraPos.z;
		sc.boundedCullEye = pass.perFrameOverride || (x * x + y * y + z * z <= 64.0f * 64.0f);
	}
	sc.occlusionBias = settings.OcclusionBias;
	sc.enableFrustumCull = settings.EnableFrustumCulling;
	sc.enableActiveCellCull = settings.EnableActiveCellCulling;
	sc.reverseZ = pass.reverseZ;
	sc.updateReadback = pass.trackStaticCull;

	if (pass.isPrimaryView)
		globals::profiler->BeginPass("StreamLOD::StaticCull");
	const bool staticsCulled = staticObjectManager_.DispatchCullAndFinalize(pass.ctx, sc);
	if (pass.isPrimaryView)
		globals::profiler->EndPass();

	if (pass.isDepthPrepass && staticsCulled) {
		prepassStaticCullValid_ = pass.trackStaticCull;
		prepassHasStatics_ = true;
	}
	return staticsCulled;
}

bool StreamLOD::CullTrees(WorldPass& pass)
{
	auto& trees = pass.trees;
	trees.maxDistance = std::max(8192.0f, settings.MaxRenderDistance * pass.adaptive.treeMaxDistScale * pass.reflectionTreeScale);
	float mesh3DMaxDist = 0.0f;
	float mesh3DFadeWidth = 0.0f;
	if (pass.hasPrepassDepth) {
		// A reflection can invalidate the indirect buffers without invalidating
		// the cross-fade parameters already written to primary depth.
		trees.has3DResident = trees.draw3DMeshes && prepassHas3D_;
		trees.drawImpostors = trees.drawImpostors && prepassDrawImpostors_;
		trees.drawSurfels = trees.drawSurfels && prepassDrawSurfels_;
		trees.crossFadeStart = prepassCrossFadeStart_;
		trees.crossFadeInvWidth = prepassCrossFadeInvWidth_;
		trees.crossFadeEnd = prepassCrossFadeEnd_;
		if (pass.reuseTreePrepassCull)
			return true;
		mesh3DMaxDist = trees.crossFadeEnd;
		mesh3DFadeWidth = (trees.crossFadeInvWidth > 0.0f) ? (1.0f / trees.crossFadeInvWidth) : 0.0f;
	} else {
		trees.has3DResident = trees.draw3DMeshes && tree3DManager_.GetResidentModelCount() > 0u;
		const bool adaptCaps3D = (pass.adaptive.tree3DMaxDistScale < 0.999f);
		const bool unlimited3DDist = (settings.Tree3DMaxDistance <= 0.0f) && !adaptCaps3D;
		const float base3DDist = (settings.Tree3DMaxDistance <= 0.0f) ? 48000.0f : std::clamp(settings.Tree3DMaxDistance, 8192.0f, 80000.0f);
		mesh3DMaxDist = unlimited3DDist ? (trees.maxDistance + 1024.0f) : std::clamp(base3DDist * pass.adaptive.tree3DMaxDistScale, 8192.0f, 80000.0f);
		mesh3DFadeWidth = unlimited3DDist ? 0.0f : std::clamp(settings.Tree3DFadeWidth, 512.0f, mesh3DMaxDist * 0.5f);
		const float mesh3DFadeStart = unlimited3DDist ? mesh3DMaxDist : std::max(0.0f, mesh3DMaxDist - mesh3DFadeWidth);
		const bool crossFadeActive = !unlimited3DDist && trees.has3DResident && trees.HasFarTrees() && mesh3DFadeWidth >= 1.0f;

		trees.crossFadeStart = mesh3DFadeStart;
		trees.crossFadeInvWidth = crossFadeActive ? (1.0f / mesh3DFadeWidth) : 0.0f;
		trees.crossFadeEnd = mesh3DMaxDist;
	}

	const bool hasFarTreePass = trees.HasFarTrees();
	// In HybridMeshPlusSurfels mode, near-ring trees render opaque 3D trunks via Tree3D AND
	// volumetric foliage canopies via GaussianSurfels, so emit both tiers from distance 0.
	const float cullMesh3DFadeWidth = (trees.hybrid && trees.drawSurfels && trees.has3DResident) ? mesh3DMaxDist : mesh3DFadeWidth;

	streamlod::adapter::CullDispatchInput cullInput{};
	cullInput.frustum = pass.frustum;
	cullInput.activeCells = pass.ObjectGrid();
	cullInput.hiZ = pass.allowHiZForTrees ? pass.hiZ : streamlod::host::HiZSnapshot{};
	cullInput.modelMetaSRV = trees.drawSurfels ? surfelBaker_.GetModelMetaSRV() : (trees.drawImpostors ? impostorBaker_.GetModelMetaSRV() : nullptr);
	cullInput.enableVisibilitySRV = visibilityBitsBuf_ ? visibilityBitsBuf_->srv.get() : nullptr;
	cullInput.tree3DBucketsSRV = trees.has3DResident ? tree3DManager_.GetBucketsSRV() : nullptr;
	cullInput.mesh3DVisibleIndicesUAV = trees.has3DResident ? tree3DManager_.GetVisibleIndicesUAV() : nullptr;
	cullInput.mesh3DModelCountsUAV = trees.has3DResident ? tree3DManager_.GetModelCountsUAV() : nullptr;
	cullInput.perFrameOverride = pass.perFrameOverride;
	cullInput.mesh3DBucketCount = trees.has3DResident ? tree3DManager_.GetBucketCapacity() : 0u;
	cullInput.mesh3DMaxDist = trees.has3DResident ? mesh3DMaxDist : 0.0f;
	cullInput.mesh3DFadeWidth = cullMesh3DFadeWidth;
	cullInput.enableImpostors = hasFarTreePass;
	cullInput.enableMesh3D = trees.has3DResident;
	cullInput.maxRenderDistance = trees.maxDistance;
	cullInput.minRenderDistance = 0.0f;
	cullInput.projScale = pass.projScale;
	cullInput.minPixelSize = pass.isPrimaryView ? settings.MinPixelSize : std::max(2.0f, settings.MinPixelSize);
	cullInput.occlusionBias = settings.OcclusionBias;
	cullInput.enableFrustumCull = settings.EnableFrustumCulling;
	cullInput.enableActiveCellCull = settings.EnableActiveCellCulling;
	cullInput.reverseZ = pass.reverseZ;

	if (pass.isPrimaryView)
		globals::profiler->BeginPass("StreamLOD::TreeCull");
	const bool treesCulled = treeCullPipeline_.DispatchCull(pass.ctx, cullInput);
	if (treesCulled && trees.has3DResident) {
		(void)tree3DManager_.FinalizeIndirectArgs(pass.ctx);
		if (pass.trackPrimaryCull) {
			streamlod::adapter::Tree3DReadbackContext rbCtx{};
			rbCtx.cameraPos = pass.cameraPos;
			rbCtx.frustum = pass.frustum;
			rbCtx.activeCells = pass.ObjectGrid();
			rbCtx.max3DDistance = mesh3DMaxDist;
			rbCtx.enableFrustumCull = settings.EnableFrustumCulling;
			rbCtx.enableActiveCellCull = settings.EnableActiveCellCulling;
			rbCtx.hiZValid = pass.allowHiZForTrees && pass.hiZ.valid;
			rbCtx.reverseZ = pass.reverseZ;
			tree3DManager_.UpdateVisibilityReadback(pass.ctx, rbCtx);
		}
	}
	if (pass.isPrimaryView)
		globals::profiler->EndPass();

	if (treesCulled && pass.trackPrimaryCull) {
		SubmitVisibilityReadback(pass.ctx, pass.currentFrame, trees.has3DResident, hasFarTreePass, pass.isDepthPrepass);
	}

	if (pass.isDepthPrepass && treesCulled) {
		prepassCullValid_ = pass.trackPrimaryCull;
		prepassHas3D_ = trees.has3DResident;
		prepassDrawImpostors_ = trees.drawImpostors;
		prepassDrawSurfels_ = trees.drawSurfels;
		prepassCrossFadeStart_ = trees.crossFadeStart;
		prepassCrossFadeInvWidth_ = trees.crossFadeInvWidth;
		prepassCrossFadeEnd_ = trees.crossFadeEnd;
	}
	return treesCulled;
}

void StreamLOD::UpdateWorldRenderParams(const WorldPass& pass)
{
	const auto& trees = pass.trees;
	const streamlod::host::WeatherFogSnapshot fog = pass.isDepthPrepass ? streamlod::host::WeatherFogSnapshot{} : streamlod::host::ReadWeatherFogParams();
	const auto bakerStats = impostorBaker_.GetStats();

	RenderParamsCB rcb{};
	rcb.fogNearColor[0] = fog.nearColor[0];
	rcb.fogNearColor[1] = fog.nearColor[1];
	rcb.fogNearColor[2] = fog.nearColor[2];
	rcb.fogNearColor[3] = fog.valid ? 1.0f : 0.0f;
	rcb.fogFarColor[0] = fog.farColor[0];
	rcb.fogFarColor[1] = fog.farColor[1];
	rcb.fogFarColor[2] = fog.farColor[2];
	rcb.fogFarColor[3] = settings.DebugColorByCell ? 1.0f : 0.0f;
	for (int i = 0; i < 4; ++i) rcb.fogParam[i] = fog.fogParam[i];
	const auto& rcbGrid = pass.isPrimaryView ? pass.ObjectGrid() : pass.liveGrid;
	rcb.activeGridOriginX = rcbGrid.originCellX;
	rcb.activeGridOriginY = rcbGrid.originCellY;
	rcb.activeGridLength = rcbGrid.gridLength;
	rcb.flags = (pass.reverseZ ? kRenderFlagReverseZ : 0u) |
	            ((pass.kind == WorldPassKind::Reflections) ? kRenderFlagInReflection : 0u) |
	            (settings.ApplyTreeBrightnessTo3D ? kRenderFlagTree3DBrightnessGamma : 0u);
	rcb.impostorTuning[0] = settings.ImpostorAlphaCutoff;
	rcb.impostorTuning[1] = settings.ImpostorParallaxStrength;
	rcb.impostorTuning[2] = settings.ImpostorFadeInSeconds;
	rcb.impostorTuning[3] = static_cast<float>(std::max(64u, bakerStats.sheetResolution));
	rcb.crossFadeParams[0] = trees.crossFadeStart;
	rcb.crossFadeParams[1] = trees.crossFadeInvWidth;
	rcb.crossFadeParams[2] = trees.crossFadeEnd;
	rcb.crossFadeParams[3] = settings.TreeBrightness;
	rcb.currentTimer = pass.timer;
	rcb.ditherFrameCount = pass.ditherFrame;
	rcb.previousTimer = previousTimer_;
	rcb.treeGamma = settings.TreeGamma;
	renderParamsCB_->Update(rcb);
	cellFadeCB_->Update(pass.ObjectFade());
	terrainCellFadeCB_->Update(pass.fades.terrainFadeCB);

	if (pass.isDeferredColor) {
		postDeferredValidFrame_ = pass.currentFrame;
		postDeferredCullGrid_ = pass.ObjectGrid();
		postDeferredFrustum_ = pass.frustum;
		postDeferredTimer_ = pass.timer;
		postDeferredReverseZ_ = pass.reverseZ;
		if (postDeferredRenderParamsCB_) {
			postDeferredRenderParamsCB_->Update(rcb);
		}
		if (postDeferredCellFadeCB_) {
			postDeferredCellFadeCB_->Update(pass.ObjectFade());
		}
	}
}

bool StreamLOD::BindWorldTargets(WorldPass& pass)
{
	if (pass.isDepthPrepass) {
		if (!streamlod::host::BindMainDepthOnlyTarget(pass.ctx)) {
			prepassCullValid_ = false;
			prepassStaticCullValid_ = false;
			return false;
		}
		prepassDepthFrame_ = pass.currentFrame;
		lastDepthPrepassActive_ = true;
	} else if (pass.isDeferredColor) {
		streamlod::host::BindDeferredGBufferTargets(pass.ctx);
	}
	if (pass.isPrimaryView)
		pass.ctx->RSSetViewports(1, &pass.viewport);

	const float blendFactor[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
	const bool manualReverseDS = pass.reverseZ &&
	                             (!streamlod::host::HostAutoFlipsDepthStencilState() ||
									 (pass.isPrimaryView && !streamlod::host::IsShadowStateProjectionReversed()));
	pass.ctx->OMSetBlendState(blendStateOpaque_.get(), blendFactor, 0xFFFFFFFFu);
	pass.depthState = manualReverseDS ? dsStateReverseZ_.get() : dsStateStandardZ_.get();
	pass.ctx->OMSetDepthStencilState(pass.depthState, 0u);
	pass.ctx->IASetInputLayout(nullptr);
	pass.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	return true;
}

void StreamLOD::RenderTerrainPass(const WorldPass& pass)
{
	if (pass.isPrimaryView)
		globals::profiler->BeginPass(pass.isDepthPrepass ? "StreamLOD::TerrainDepth" : "StreamLOD::TerrainDraw");
	streamlod::adapter::TerrainRenderInput ti{};
	ti.passKind = pass.isDepthPrepass ? streamlod::adapter::TerrainPassKind::DepthPrepass : (pass.isDeferredColor ? streamlod::adapter::TerrainPassKind::DeferredColor : streamlod::adapter::TerrainPassKind::Reflections);
	ti.reverseZ = pass.reverseZ;
	ti.enableRvt = settings.EnableTerrainRvt;
	ti.enableNearRvt = settings.EnableNearTerrainRvt;
	ti.enableDistantWater = settings.EnableDistantWater;
	ti.enableActiveCellCutout = settings.EnableActiveCellCulling;
	ti.bindTargets = false;
	// Terrain clipmap spans the full stitched worldspace horizon (7 rings <= 524,288u, ~0.04 ms)
	// bounded naturally by `inAtlas`, so distant horizon peaks like Red Mountain (cell(93,-3),
	// ~285k from Winterhold) never clip out beneath native animated plumes while
	// `MaxRenderDistance` continues to control trees & static objects.
	ti.maxRenderDistance = 0.0f;
	ti.cameraPos = pass.cameraPos;
	ti.hasFrustum = pass.isPrimaryView && settings.EnableFrustumCulling;
	ti.frustum = pass.frustum;
	ti.activeCells = pass.isPrimaryView ? pass.fades.terrainCullGrid : pass.liveGrid;
	ti.renderParamsCB = renderParamsCB_->CB();
	ti.cellFadeCB = terrainCellFadeCB_->CB();
	ti.perFrameCB = pass.perFrame;
	terrainManager_.Render(pass.ctx, ti);
	if (pass.isPrimaryView) {
		globals::profiler->EndPass();
		const uint32_t tDraws = terrainManager_.GetStats().lastDrawCalls;
		lastTerrainDraws_ += tDraws;
		lastFrameDrawCalls_ += tDraws;
	}
}

void StreamLOD::RenderStaticObjectsPass(const WorldPass& pass)
{
	const auto& sc = pass.statics;
	if (pass.isPrimaryView)
		globals::profiler->BeginPass(pass.isDepthPrepass ? "StreamLOD::StaticDepth" : "StreamLOD::StaticDraw");
	streamlod::adapter::StaticRenderInput sr{};
	sr.passKind = pass.isDepthPrepass ? streamlod::adapter::StaticPassKind::DepthPrepass : (pass.isDeferredColor ? streamlod::adapter::StaticPassKind::DeferredColor : streamlod::adapter::StaticPassKind::Reflections);
	sr.reverseZ = pass.reverseZ;
	sr.renderParamsCB = renderParamsCB_->CB();
	sr.cellFadeCB = cellFadeCB_->CB();
	sr.perFrameCBOverride = pass.perFrame;
	sr.anisoWrapSampler = anisoWrapSampler_.get();
	sr.linearSampler = linearSampler_.get();
	sr.rsSolid = rsStateSolid_.get();
	sr.rsDoubleSided = rsStateDoubleSided_.get();
	sr.currentTimer = pass.timer;
	sr.fadeInSeconds = settings.ImpostorFadeInSeconds;
	sr.anyActiveCellFading = pass.anyCellFading;
	sr.handoffCells = pass.handoffCells;
	sr.frustum = pass.frustum;
	sr.enableFrustumCull = settings.EnableFrustumCulling;
	sr.cameraPos = pass.cameraPos;
	sr.maxRenderDistance = sc.maxRenderDistance;
	sr.projScale = sc.projScale;
	sr.minPixelSize = sc.minPixelSize;
	sr.farLodDistance = sc.farLodDistance;
	sr.ultraFarLodDistance = sc.ultraFarLodDistance;
	sr.landmarkMaxRenderDistance = sc.landmarkMaxRenderDistance;
	sr.landmarkMinPixelSize = sc.landmarkMinPixelSize;
	sr.landmarkFarLodDistance = sc.landmarkFarLodDistance;
	sr.landmarkUltraFarLodDistance = sc.landmarkUltraFarLodDistance;
	sr.forceFarLod = sc.forceFarLod;
	sr.depthOccluderOnly = pass.isDepthPrepass && (pass.depthPrepassMode == 2u);
	sr.occluderMinRadius = settings.StaticOccluderMinRadius;
	sr.prepassFullStaticDepth =
		pass.isDeferredColor &&
		pass.reuseStaticPrepassCull &&
		!lastPrepassUsedFallbackPerFrame_ &&
		(pass.perFrameOverride == nullptr) &&
		(pass.depthPrepassMode >= 3u);
	sr.dsDepthEqual = dsStateDepthEqual_.get();
	sr.dsRestore = pass.depthState;
	sr.activeCells = pass.isPrimaryView ? pass.StaticGrid() : pass.liveGrid;
	sr.enableActiveCellCull = settings.EnableActiveCellCulling;
	sr.enableOpaqueDepthCompaction = settings.EnableOpaqueDepthCompaction;
	sr.enableZeroInstanceSkip = settings.EnableZeroInstanceDrawSkip && pass.trackStaticCull;
	sr.enableMaterialArrayBatching = settings.EnableMaterialArrayBatching;
	const bool staticRendered = staticObjectManager_.Render(pass.ctx, sr);
	if (pass.isDepthPrepass && !staticRendered) {
		prepassHasStatics_ = false;
		prepassStaticCullValid_ = false;
	}
	if (pass.isPrimaryView) {
		globals::profiler->EndPass();
		const uint32_t sDraws = staticObjectManager_.GetStats().lastSubmittedDraws;
		lastStaticDraws_ += sDraws;
		lastFrameDrawCalls_ += sDraws;
	}
}

void StreamLOD::RenderTreeMeshes(const WorldPass& pass)
{
	const auto& trees = pass.trees;
	if (pass.isPrimaryView)
		globals::profiler->BeginPass(pass.isDepthPrepass ? "StreamLOD::Tree3DDepth" : "StreamLOD::Tree3DDraw");
	streamlod::adapter::Tree3DRenderInput tr{};
	tr.isDepthPrepass = pass.isDepthPrepass;
	tr.isPrimaryView = pass.isPrimaryView;
	tr.vs = trees.mesh3DVS;
	tr.ps = trees.mesh3DPS;
	tr.renderParamsCB = renderParamsCB_->CB();
	tr.cellFadeCB = cellFadeCB_->CB();
	tr.perFrameCB = pass.perFrame;
	tr.instancesSRV = treeCullPipeline_.GetInstancesSRV();
	tr.impostorMetaSRV = trees.drawSurfels ? surfelBaker_.GetModelMetaSRV() : (trees.drawImpostors ? impostorBaker_.GetModelMetaSRV() : nullptr);
	tr.anisoWrapSampler = anisoWrapSampler_.get();
	tr.linearSampler = linearSampler_.get();
	tr.rsSolid = rsStateSolid_.get();
	tr.rsDoubleSided = rsStateDoubleSided_.get();
	tr.currentTimer = pass.timer;
	tr.fadeInSeconds = settings.ImpostorFadeInSeconds;
	tr.anyActiveCellFading = pass.anyCellFading;
	tr.crossFadeActive = (trees.crossFadeInvWidth > 0.0f);
	tr.frustum = pass.frustum;
	tr.enableFrustumCull = settings.EnableFrustumCulling;
	tr.activeCells = pass.isPrimaryView ? pass.ObjectGrid() : pass.liveGrid;
	tr.cameraPos = pass.cameraPos;
	tr.max3DDistance = (trees.crossFadeEnd > 1.0f) ? trees.crossFadeEnd : settings.MaxRenderDistance;
	tr.skipFoliageSubmeshes = trees.hybrid && trees.drawSurfels;
	tr.enableOpaqueDepthCompaction = settings.EnableOpaqueDepthCompaction;
	tr.enableZeroInstanceSkip = settings.EnableZeroInstanceDrawSkip && pass.trackPrimaryCull;
	(void)tree3DManager_.Render(pass.ctx, tr);
	if (pass.isPrimaryView) {
		globals::profiler->EndPass();
		const uint32_t m3Draws = tree3DManager_.GetStats().lastSubmittedDraws;
		lastTree3DDraws_ += m3Draws;
		lastFrameDrawCalls_ += m3Draws;
	}
}

void StreamLOD::RenderFarTrees(const WorldPass& pass)
{
	const auto& trees = pass.trees;
	ID3D11Buffer* renderCB[1]{ renderParamsCB_->CB() };
	ID3D11Buffer* cellFadeBuf[1]{ cellFadeCB_->CB() };
	ID3D11Buffer* sharedCB[1]{ globals::state->sharedDataCB->CB() };
	ID3D11Buffer* perFrameCB[1]{ pass.perFrame };
	ID3D11Buffer* hostPSCBs[3]{
		globals::state->permutationCB->CB(),
		globals::state->sharedDataCB->CB(),
		globals::state->featureDataCB->CB()
	};

	if (trees.drawSurfels) {
		streamlod::adapter::SurfelDrawParamsCB scb{};
		scb.surfelScale = std::clamp(settings.SurfelScale, 0.5f, 2.0f);
		scb.alphaBoost = std::clamp(settings.SurfelAlphaBoost, 0.6f, 2.0f);
		scb.lodThinStartDist = 28000.0f;
		scb.lodThinEndDist = std::max(64000.0f, trees.maxDistance * 0.65f);
		scb.maxSurfelsPerTree = std::clamp(settings.SurfelBudgetPerTree, 64u, 512u);
		scb.minFarSurfels = std::min(24u, scb.maxSurfelsPerTree);
		scb.drawFlags =
			((trees.hybrid && trees.has3DResident) ? 1u : 0u) |
			(settings.SurfelTemporalJitter ? 2u : 0u);
		scb.grazingTiltStrength = 0.45f;
		scb.minScreenRadiusPx = pass.isPrimaryView ? 0.85f : 1.5f;
		scb.projScale = pass.projScale;
		surfelBaker_.UpdateDrawParams(scb);

		if (surfelBaker_.GetDrawParamsCB() &&
			surfelBaker_.GetIndirectArgsBuffer() &&
			surfelBaker_.PrepareIndirectDrawArgs(
				pass.ctx,
				treeCullPipeline_.GetIndirectArgsBuffer(),
				scb.maxSurfelsPerTree)) {
			pass.ctx->RSSetState(rsStateDoubleSided_.get());
			pass.ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0u);

			ID3D11Buffer* surfelCB[1]{ surfelBaker_.GetDrawParamsCB() };
			ID3D11ShaderResourceView* vsSRVs[5]{
				treeCullPipeline_.GetInstancesSRV(),
				treeCullPipeline_.GetVisibleIndicesSRV(),
				surfelBaker_.GetModelMetaSRV(),
				surfelBaker_.GetSurfelPoolSRV(),
				trees.has3DResident ? tree3DManager_.GetBucketsSRV() : nullptr
			};
			ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

			pass.ctx->VSSetShader(trees.surfelVS, nullptr, 0);
			pass.ctx->VSSetConstantBuffers(0, 1, renderCB);
			pass.ctx->VSSetConstantBuffers(1, 1, surfelCB);
			pass.ctx->VSSetConstantBuffers(2, 1, cellFadeBuf);
			pass.ctx->VSSetConstantBuffers(5, 1, sharedCB);
			pass.ctx->VSSetConstantBuffers(12, 1, perFrameCB);
			pass.ctx->VSSetShaderResources(0, 5, vsSRVs);

			pass.ctx->PSSetShader(trees.surfelPS, nullptr, 0);
			pass.ctx->PSSetConstantBuffers(0, 1, renderCB);
			pass.ctx->PSSetConstantBuffers(1, 1, surfelCB);
			pass.ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
			pass.ctx->PSSetConstantBuffers(12, 1, perFrameCB);
			pass.ctx->PSSetSamplers(0, 1, psSamplers);

			{
				if (pass.isPrimaryView && globals::profiler)
					globals::profiler->BeginPass(pass.isDepthPrepass ? "StreamLOD::TreeDepth" : "StreamLOD::TreeDraw");
				pass.ctx->DrawInstancedIndirect(surfelBaker_.GetIndirectArgsBuffer(), 0u);
				if (pass.isPrimaryView) {
					if (globals::profiler)
						globals::profiler->EndPass();
					lastSurfelDraws_ += 1u;
					lastFrameDrawCalls_ += 1u;
				}
			}

			ID3D11ShaderResourceView* nullSRVs[5]{ nullptr, nullptr, nullptr, nullptr, nullptr };
			ID3D11Buffer* nullCB[1]{ nullptr };
			pass.ctx->VSSetShaderResources(0, 5, nullSRVs);
			pass.ctx->VSSetConstantBuffers(1, 1, nullCB);
			pass.ctx->PSSetConstantBuffers(1, 1, nullCB);
		}
	}

	if (trees.drawImpostors) {
		pass.ctx->RSSetState(rsStateDoubleSided_.get());
		pass.ctx->IASetIndexBuffer(quadIndexBuf_.get(), DXGI_FORMAT_R16_UINT, 0u);

		ID3D11ShaderResourceView* vsSRVs[4]{
			treeCullPipeline_.GetInstancesSRV(),
			treeCullPipeline_.GetVisibleIndicesSRV(),
			impostorBaker_.GetModelMetaSRV(),
			trees.has3DResident ? tree3DManager_.GetBucketsSRV() : nullptr
		};
		ID3D11ShaderResourceView* psSRVs[3]{
			impostorBaker_.GetAlbedoArraySRV(),
			pass.isDepthPrepass ? nullptr : impostorBaker_.GetNormalRoughArraySRV(),
			impostorBaker_.GetDepthArraySRV()
		};
		ID3D11SamplerState* psSamplers[1]{ linearSampler_.get() };

		pass.ctx->VSSetShader(trees.impVS, nullptr, 0);
		pass.ctx->VSSetConstantBuffers(0, 1, renderCB);
		pass.ctx->VSSetConstantBuffers(2, 1, cellFadeBuf);
		pass.ctx->VSSetConstantBuffers(5, 1, sharedCB);
		pass.ctx->VSSetConstantBuffers(12, 1, perFrameCB);
		pass.ctx->VSSetShaderResources(0, 4, vsSRVs);

		pass.ctx->PSSetShader(trees.impPS, nullptr, 0);
		pass.ctx->PSSetConstantBuffers(0, 1, renderCB);
		pass.ctx->PSSetConstantBuffers(4, 3, hostPSCBs);
		pass.ctx->PSSetConstantBuffers(12, 1, perFrameCB);
		pass.ctx->PSSetShaderResources(0, 3, psSRVs);
		pass.ctx->PSSetSamplers(0, 1, psSamplers);

		{
			if (pass.isPrimaryView)
				globals::profiler->BeginPass(pass.isDepthPrepass ? "StreamLOD::TreeDepth" : "StreamLOD::TreeDraw");
			pass.ctx->DrawIndexedInstancedIndirect(treeCullPipeline_.GetIndirectArgsBuffer(), 0u);
			if (pass.isPrimaryView) {
				globals::profiler->EndPass();
				lastImpostorDraws_ += 1u;
				lastFrameDrawCalls_ += 1u;
			}
		}

		ID3D11ShaderResourceView* nullSRVs[4]{ nullptr, nullptr, nullptr, nullptr };
		pass.ctx->VSSetShaderResources(0, 4, nullSRVs);
		pass.ctx->PSSetShaderResources(0, 3, nullSRVs);
	}
}

void StreamLOD::RenderDistantGrassPass(const WorldPass& pass)
{
	const auto& meta = terrainManager_.GetAtlasMeta();
	streamlod::adapter::DistantGrassRenderInput gi{};
	gi.renderParamsCB = renderParamsCB_->CB();
	gi.cellFadeCB = terrainCellFadeCB_->CB();
	gi.perFrameCBOverride = pass.perFrame;
	gi.srvHeightmap = terrainManager_.GetHeightmapSRV();
	gi.srvWorldNormal = terrainManager_.GetWorldNormalSRV();
	gi.srvVertexColor = terrainManager_.GetVertexColorSRV();
	gi.srvQuadPalettes = terrainManager_.GetQuadPalettesSRV();
	gi.srvSplatWeights = terrainManager_.GetSplatWeightsSRV();
	gi.srvMacroAlbedo = terrainManager_.GetMacroAlbedoSRV();
	gi.atlasMinX = meta.WorldOriginX();
	gi.atlasMinY = meta.WorldOriginY();
	gi.atlasExtentX = meta.WorldExtentX();
	gi.atlasExtentY = meta.WorldExtentY();
	gi.atlasWidth = meta.width;
	gi.atlasHeight = meta.height;
	gi.quadsX = meta.quadsX;
	gi.quadsY = meta.quadsY;
	gi.splatWidth = meta.splatWidth;
	gi.splatHeight = meta.splatHeight;
	gi.minHeight = meta.minHeight;
	gi.maxHeight = meta.maxHeight;
	gi.defaultWaterHeight = meta.defaultWaterHeight;
	gi.cameraPos = pass.cameraPos;
	gi.cameraForward = { pass.cam->world.rotate.entry[0][0], pass.cam->world.rotate.entry[1][0], pass.cam->world.rotate.entry[2][0] };
	gi.frustum = pass.frustum;
	gi.activeCells = pass.fades.terrainCullGrid;
	gi.enableFrustumCull = settings.EnableFrustumCulling;
	gi.reverseZ = pass.reverseZ;
	gi.deferredPass = pass.isDeferredColor;

	// The live grid defines the native grass edge even with an unlimited grass
	// distance. The padded handoff grid also contains a detached ring.
	const float activeGridHalfSpan = (pass.liveGrid.valid && pass.liveGrid.gridLength > 0u) ?
	                                     static_cast<float>(pass.liveGrid.gridLength) * 0.5f * streamlod::kCellSize :
	                                     10240.0f;
	const float autoGrassDist = streamlod::host::QueryActiveGrassFadeDistance();
	if (settings.DistantGrassMinDistanceOverride > 0.0f) {
		gi.enableActiveCellCull = false;
		gi.minDistance = settings.DistantGrassMinDistanceOverride;
	} else if (autoGrassDist >= activeGridHalfSpan - 1024.0f) {
		gi.enableActiveCellCull = settings.EnableActiveCellCulling;
		gi.minDistance = std::max(2048.0f, activeGridHalfSpan - 3072.0f);
	} else {
		gi.enableActiveCellCull = false;
		gi.minDistance = std::max(2048.0f, autoGrassDist - 1024.0f);
	}
	gi.maxDistance = std::max(gi.minDistance + 4096.0f, std::min(settings.DistantGrassMaxDistance, settings.MaxRenderDistance));
	gi.densityScale = settings.DistantGrassDensity;
	gi.bladeHeightScale = settings.DistantGrassHeightScale;
	gi.brightness = settings.DistantGrassBrightness;
	gi.saturation = settings.DistantGrassSaturation;
	gi.terrainBlend = settings.DistantGrassTerrainBlend;
	gi.subsurfaceScale = settings.DistantGrassSubsurfaceScale;
	gi.rootAO = settings.DistantGrassRootAO;
	gi.widthScale = settings.DistantGrassWidthScale;
	gi.windStrength = settings.DistantGrassWindStrength;
	gi.fadeWidth = 2048.0f;

	if (globals::profiler)
		globals::profiler->BeginPass("StreamLOD::DistantGrass");
	const bool drewGrass = distantGrassManager_.GenerateAndRender(pass.ctx, gi);
	if (globals::profiler)
		globals::profiler->EndPass();
	const uint32_t gDraws = drewGrass ? distantGrassManager_.GetStats().lastDrawCalls : 0u;
	lastGrassDraws_ = gDraws;
	lastFrameDrawCalls_ += gDraws;
}
