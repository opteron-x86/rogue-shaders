#include "AttachedFlames.h"

#include "Features/ReverseZ.h"
#include "Globals.h"
#include "Profiler.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <cmath>

namespace
{
	using AssetPath::PathEquals;
	using Attachment = HearthSource::Attachment;

	// Intercepting a single particle pass must not invalidate the game's
	// state cache. Save exactly the bindings changed by the instanced draw.
	// Keep the current targets, depth surface and camera viewport bound.
	struct SavedPass
	{
		ID3D11DeviceContext* ctx;
		winrt::com_ptr<ID3D11InputLayout> layout;
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11GeometryShader> gs;
		winrt::com_ptr<ID3D11HullShader> hs;
		winrt::com_ptr<ID3D11DomainShader> ds;
		winrt::com_ptr<ID3D11PixelShader> ps;
		winrt::com_ptr<ID3D11Buffer> vsCB;
		winrt::com_ptr<ID3D11Buffer> psCB;
		winrt::com_ptr<ID3D11SamplerState> sampler;
		winrt::com_ptr<ID3D11BlendState> blend;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		winrt::com_ptr<ID3D11DepthStencilState> depth;
		ID3D11ShaderResourceView* views[3]{};
		float factors[4]{};
		UINT mask = 0;
		UINT stencil = 0;

		explicit SavedPass(ID3D11DeviceContext* a_ctx) : ctx(a_ctx)
		{
			ctx->IAGetInputLayout(layout.put());
			ctx->IAGetPrimitiveTopology(&topology);
			ctx->VSGetShader(vs.put(), nullptr, nullptr);
			ctx->GSGetShader(gs.put(), nullptr, nullptr);
			ctx->HSGetShader(hs.put(), nullptr, nullptr);
			ctx->DSGetShader(ds.put(), nullptr, nullptr);
			ctx->PSGetShader(ps.put(), nullptr, nullptr);
			ctx->VSGetConstantBuffers(0, 1, vsCB.put());
			ctx->PSGetConstantBuffers(0, 1, psCB.put());
			ctx->PSGetShaderResources(0, 3, views);
			ctx->PSGetSamplers(0, 1, sampler.put());
			ctx->RSGetState(raster.put());
			ctx->OMGetBlendState(blend.put(), factors, &mask);
			ctx->OMGetDepthStencilState(depth.put(), &stencil);
		}

		~SavedPass()
		{
			auto* vCB = vsCB.get();
			auto* pCB = psCB.get();
			auto* sample = sampler.get();
			ctx->IASetInputLayout(layout.get());
			ctx->IASetPrimitiveTopology(topology);
			ctx->VSSetShader(vs.get(), nullptr, 0);
			ctx->GSSetShader(gs.get(), nullptr, 0);
			ctx->HSSetShader(hs.get(), nullptr, 0);
			ctx->DSSetShader(ds.get(), nullptr, 0);
			ctx->PSSetShader(ps.get(), nullptr, 0);
			ctx->VSSetConstantBuffers(0, 1, &vCB);
			ctx->PSSetConstantBuffers(0, 1, &pCB);
			ctx->PSSetShaderResources(0, 3, views);
			ctx->PSSetSamplers(0, 1, &sample);
			ctx->RSSetState(raster.get());
			ctx->OMSetBlendState(blend.get(), factors, mask);
			ctx->OMSetDepthStencilState(depth.get(), stencil);
			for (auto* view : views)
				if (view)
					view->Release();
		}
	};

	bool IsTorch(RE::TESObjectREFR& a_ref, const RE::Actor* a_actor)
	{
		if (a_ref.IsDisabled() || a_ref.IsDeleted())
			return false;
		if (a_actor)
			return VolumetricEmitterCatalog::EquippedTorchHand(*a_actor) != nullptr;
		const auto* base = a_ref.GetBaseObject();
		const auto* model = base ? base->As<RE::TESModel>() : nullptr;
		const auto* path = model ? model->GetModel() : nullptr;
		const auto* light = base ? base->As<RE::TESObjectLIGH>() : nullptr;
		const bool carryable = light && light->CanBeCarried();
		return path && (HearthSource::IsTorchModelPath(path, false) || (carryable && HearthSource::IsTorchModelPath(path, true)));
	}

	bool HasCulledAncestor(const RE::NiAVObject& a_node)
	{
		const auto* parent = a_node.parent;
		for (unsigned i = 0; i < 64 && parent; ++i, parent = parent->parent) {
			if (parent->GetAppCulled())
				return true;
		}
		return false;
	}

	// An emitter's position and reference distinguish adjacent wicks on
	// one candlestick. Array order changes with camera distance.
	float Phase(uint32_t id, const RE::NiPoint3& p)
	{
		auto mix = [](uint32_t x) {
			x ^= x >> 16;
			x *= 0x7feb352du;
			x ^= x >> 15;
			return x;
		};
		auto cell = [](float x) { return static_cast<uint32_t>(std::lround(x * 4.f)); };
		return float(mix(id ^ mix(cell(p.x)) ^ (mix(cell(p.y)) << 1u) ^ (mix(cell(p.z)) << 2u)) & 0xffffu) / 65536.f;
	}
}

const RE::NiAVObject* AttachedFlames::TorchNode(const RE::NiAVObject& a_node)
{
	auto* parent = a_node.parent;
	for (unsigned i = 0; i < 64 && parent; ++i, parent = parent->parent) {
		if (PathEquals(parent->name, "torchfire"))
			return parent;
	}
	return nullptr;
}

void AttachedFlames::Setup()
{
	auto* device = globals::d3d::device;
	buffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Batch>(), "SparseVolumetrics::AttachedCB");
	D3D11_BLEND_DESC blend{};
	blend.IndependentBlendEnable = TRUE;
	for (auto& target : blend.RenderTarget) {
		target.SrcBlend = target.SrcBlendAlpha = D3D11_BLEND_ONE;
		target.DestBlend = target.DestBlendAlpha = D3D11_BLEND_ONE;
		target.BlendOp = target.BlendOpAlpha = D3D11_BLEND_OP_ADD;
	}
	blend.RenderTarget[0].BlendEnable = TRUE;
	blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
	D3D11_RASTERIZER_DESC raster{};
	raster.FillMode = D3D11_FILL_SOLID;
	raster.CullMode = D3D11_CULL_NONE;
	raster.DepthClipEnable = TRUE;
	D3D11_DEPTH_STENCIL_DESC depth{};
	depth.DepthEnable = TRUE;
	depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
	additive = nullptr;
	rasterizer = nullptr;
	forwardDepth = nullptr;
	if (FAILED(device->CreateBlendState(&blend, additive.put())) ||
		FAILED(device->CreateRasterizerState(&raster, rasterizer.put())) ||
		FAILED(device->CreateDepthStencilState(&depth, forwardDepth.put()))) {
		logger::warn("[SparseVolumetrics] Could not set up attached flames. Keeping original effects.");
		return;
	}
	Util::SetResourceName(additive.get(), "SparseVolumetrics::FlameAdditive");
	Util::SetResourceName(rasterizer.get(), "SparseVolumetrics::FlameRasterizer");
	Util::SetResourceName(forwardDepth.get(), "SparseVolumetrics::FlameDepth");
}

void AttachedFlames::Compile()
{
	constexpr auto file = L"Data\\Shaders\\SparseVolumetrics\\AttachedFlame.hlsl";
	vertex = nullptr;
	pixel = nullptr;
	vertex.attach(reinterpret_cast<ID3D11VertexShader*>(Util::CompileShader(file, {}, "vs_5_0", "FlameVS")));
	pixel.attach(reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(file, {}, "ps_5_0", "FlamePS")));
	if (vertex && pixel) {
		Util::SetResourceName(vertex.get(), "SparseVolumetrics::FlameVS");
		Util::SetResourceName(pixel.get(), "SparseVolumetrics::FlamePS");
	} else {
		logger::warn("[SparseVolumetrics] Could not compile attached flames. Keeping original effects.");
	}
}

void AttachedFlames::Reset()
{
	completed.clear();
	torches.clear();
	previousTorches.clear();
	frame = UINT32_MAX;
	renderThread = torchCount = candleCount = 0;
	windField = nullptr;
}

void AttachedFlames::BeginFrame(const SparseFluidGrid::RenderFrameInputs& a_frame,
	const SparseFluidGrid::SimParams& a_sim, const SparseFluidGrid& a_wind, float a_seconds, float4 a_fireProfile)
{
	completed.clear();
	previousTorches.clear();
	if (a_frame.frameIndex - frame == 1u)
		previousTorches.swap(torches);
	torches.clear();
	frame = a_frame.frameIndex;
	renderThread = GetCurrentThreadId();
	torchCount = candleCount = 0;
	pixelBudget = uint64_t(a_frame.activeWidth) * a_frame.activeHeight * 2u;
	eye = a_frame.eyePosWS;
	const auto& params = a_wind.GetWindParams();
	batch.wind = { params.globalWind.x, params.globalWind.y, a_sim.windCoupling, params.originAndStrength.w };
	batch.frame = { a_seconds, a_frame.preExposure * a_sim.fireIntensity, 0.f, 0.f };
	batch.fireProfile = a_fireProfile;
	fieldOrigin = { params.originAndStrength.x, params.originAndStrength.y, params.originAndStrength.z };
	fieldScale = { params.invExtentAndEnabled.x, params.invExtentAndEnabled.y, params.invExtentAndEnabled.z };
	auto* srv = a_sim.windCoupling > 0.f && params.invExtentAndEnabled.w > .5f ? a_wind.GetWindSRV() : nullptr;
	if (windField.get() != srv)
		windField.copy_from(srv);
}

bool AttachedFlames::Replace(RE::BSGeometry& a_geometry, Attachment a_kind, const RE::NiAVObject* a_torch, std::string_view a_texture,
	ID3D11ShaderResourceView* a_noise, ID3D11SamplerState* a_sampler)
{
	if (frame != globals::state->frameCount || GetCurrentThreadId() != renderThread ||
		!vertex || !pixel || !forwardDepth || !buffer || !a_noise || !a_sampler)
		return false;
	const bool candles = a_kind == Attachment::Candles;
	const bool shared = candles || (!a_torch && a_kind == Attachment::Torches);
	bool isHeld = false;
	RE::FormID ownerID = 0;
	RE::BSMasterParticleSystem* master = nullptr;
	if (shared) {
		auto* root = a_geometry.parent->parent;
		if (!root || !root->parent)
			return false;
		master = netimmerse_cast<RE::BSMasterParticleSystem*>(root->parent);
		if (!master || master->name.empty() ||
			!PathEquals(master->name.c_str(), candles ? "mpscandleflame01.nif" : "mpstorchfire01.nif"))
			return false;
	} else {
		auto* owner = a_geometry.GetUserData();
		if (!a_torch || !owner)
			return false;
		const auto* actor = owner->As<RE::Actor>();
		if (!IsTorch(*owner, actor))
			return false;
		if (a_kind == Attachment::None) {
			const bool sprite = a_geometry.GetType().get() == RE::BSGeometry::Type::kParticles ||
			                    netimmerse_cast<RE::NiBillboardNode*>(a_geometry.parent) != nullptr;
			if (!HearthSource::IsTorchFlameFallback(a_texture, a_geometry.name, sprite))
				return false;
		}
		isHeld = actor != nullptr;
		ownerID = owner->GetFormID();
	}

	auto* ctx = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	if (!ctx || !renderer)
		return false;
	winrt::com_ptr<ID3D11RenderTargetView> target;
	winrt::com_ptr<ID3D11DepthStencilView> dsv;
	ctx->OMGetRenderTargets(1, target.put(), dsv.put());
	if (!dsv || !target || target.get() != renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].RTV)
		return false;
	const auto key = a_torch ? reinterpret_cast<uintptr_t>(a_torch) : reinterpret_cast<uintptr_t>(master);
	if (a_kind == Attachment::TorchHalo)
		return std::ranges::find(torches, key) != torches.end() ||
		       std::ranges::find(previousTorches, key) != previousTorches.end();
	// The torch's soft disc and core can arrive in either order.
	if (std::ranges::find(completed, key) != completed.end())
		return true;
	D3D11_VIEWPORT vp{};
	UINT n = 1;
	ctx->RSGetViewports(&n, &vp);
	if (n != 1 || vp.TopLeftX != 0.f || vp.TopLeftY != 0.f || vp.Width < 1.f || vp.Height < 1.f || vp.MaxDepth <= vp.MinDepth)
		return false;

	const auto& camera = globals::game::frameBufferCached;
	const bool reverse = ReverseZ::IsReversedUploadedProjection(camera.GetCameraProj());
	const auto& offset = camera.GetCameraPosAdjust();
	const float3 origin{ offset.x, offset.y, offset.z };
	const float2 viewport{ vp.Width, vp.Height };
	const bool firstPerson = vp.MaxDepth - vp.MinDepth < .25f;
	const auto& worldDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	auto* depth = !candles && !firstPerson && (dsv.get() == worldDepth.views[0] || dsv.get() == worldDepth.readOnlyViews[0]) ?
	                  Util::GetCurrentSceneDepthSRV(false) :
	                  nullptr;
	batch.inverse = camera.GetCameraViewProjInverse();
	batch.viewProj = camera.GetCameraViewProj();
	// ReverseZ exposes canonical viewport and state values to callers.
	// It flips the state on bind. SV_Depth needs the actual hardware range.
	batch.viewport = { 1.f / vp.Width, 1.f / vp.Height, reverse ? 1.f - vp.MaxDepth : vp.MinDepth, vp.MaxDepth - vp.MinDepth };
	batch.frame.z = candles ? 1.f : 0.f;
	batch.frame.w = depth ? 1.f : 0.f;

	uint32_t instances = 0;
	uint64_t pixels = 0;
	auto add = [&](const RE::NiAVObject& node, uint32_t id) {
		const auto& p = node.world.translate;
		const float scale = node.world.scale;
		if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !(scale >= .05f && scale <= 6.f))
			return false;
		// TorchFire sits halfway along the wrapped cloth, six units from
		// either end. The handheld model's shaft follows its parent's +Y.
		RE::NiPoint3 wick{ 0.f, 0.f, 1.f };
		if (isHeld && node.parent) {
			wick = node.parent->world.rotate * RE::NiPoint3{ 0.f, 1.f, 0.f };
			if (!std::isfinite(wick.x) || !std::isfinite(wick.y) || !std::isfinite(wick.z))
				return false;
		}
		const float3 base{ p.x, p.y, p.z - (candles ? .19f : 6.f) * scale };
		const float radius = (candles ? .59f : 8.f) * scale;
		const float height = (candles ? 3.5f : 32.f) * scale;
		const float extent = radius * (candles ? 1.65f : 1.16f) + (batch.wind.z > 0.f ? height * .57f : 0.f);
		const auto rect = Util::ProjectBoxToScreenRect(base + float3{ 0.f, 0.f, height * .5f },
			{ extent, extent, height * (candles ? .66f : .54f) }, viewport);
		if (rect.Empty())
			return true;
		pixels += uint64_t(rect.Width()) * rect.Height();
		if (instances >= kMaxSources || pixels > pixelBudget)
			return false;
		auto& source = batch.sources[instances++];
		const float3 rel = base - origin;
		const auto field = (firstPerson ? eye + rel : base) - fieldOrigin;
		// Do not derive a carried torch's phase from its moving position.
		const float phase = Phase(id, isHeld ? RE::NiPoint3{} : p);
		source.originRadius = { rel.x, rel.y, rel.z, radius };
		source.wickAxis = { wick.x, wick.y, wick.z, 0.f };
		source.shape = { height, height * viewport.y / std::max(1.f, rel.Length()), phase, 0.f };
		source.rect = { float(rect.left), float(rect.top), float(rect.right), float(rect.bottom) };
		source.fieldUV = { field.x * fieldScale.x, field.y * fieldScale.y, field.z * fieldScale.z, windField ? 1.f : 0.f };
		return true;
	};
	// Publish halo suppression only for projected wicks after the entire draw succeeds.
	std::array<uintptr_t, kMaxSources> anchors;
	uint32_t anchorCount = 0;
	if (master) {
		// Invisible emitters do not participate in the batch. Unknown visible
		// emitters and over-budget batches must retain the whole vanilla draw.
		const auto& nodes = master->GetMasterParticleSystemRuntimeData().emitterObjs;
		if (nodes.size() > 4096)
			return false;
		for (const auto& node : nodes) {
			if (!node || node->GetAppCulled() || !std::isfinite(node->world.scale) || node->world.scale < .05f || HasCulledAncestor(*node))
				continue;
			const auto* owner = node->GetUserData();
			if (owner && (owner->IsDisabled() || owner->IsDeleted()))
				continue;
			const std::string_view name = node->name;
			const auto* anchor = candles ? nullptr : TorchNode(*node);
			const bool known = candles ? HearthSource::AddOnName(name, true) : anchor || HearthSource::MasterTorchEmitterName(name);
			if (!known) {
				// Renamed add-ons retain the master ID at offset +4 in the runtime data.
				const auto* valueNode = netimmerse_cast<RE::BSValueNode*>(node.get());
				if (!valueNode || REL::RelocateMember<const uint32_t>(&valueNode->GetValueNodeRuntimeData(), 4) != (candles ? 49u : 46u))
					return false;
			}
			const auto before = instances;
			if (!add(*node, owner ? owner->GetFormID() : 0u))
				return false;
			if (instances != before && !candles && (anchor || PathEquals(name, "torchfire")))
				anchors[anchorCount++] = reinterpret_cast<uintptr_t>(anchor ? anchor : node.get());
		}
	} else if (!add(*a_torch, ownerID)) {
		return false;
	}
	if (!instances)
		return false;

	globals::profiler->BeginPass(candles ? "SparseVolumetrics::Candles" : "SparseVolumetrics::Torches");
	{
		SavedPass saved(ctx);
		buffer->Update(&batch, offsetof(Batch, sources) + instances * sizeof(Source));
		auto* cb = buffer->CB();
		ID3D11ShaderResourceView* views[]{ depth, a_noise, windField.get() };
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		ctx->VSSetShader(vertex.get(), nullptr, 0);
		ctx->GSSetShader(nullptr, nullptr, 0);
		ctx->HSSetShader(nullptr, nullptr, 0);
		ctx->DSSetShader(nullptr, nullptr, 0);
		ctx->PSSetShader(pixel.get(), nullptr, 0);
		ctx->VSSetConstantBuffers(0, 1, &cb);
		ctx->PSSetConstantBuffers(0, 1, &cb);
		ctx->PSSetShaderResources(0, 3, views);
		ctx->PSSetSamplers(0, 1, &a_sampler);
		ctx->RSSetState(rasterizer.get());
		ctx->OMSetBlendState(additive.get(), nullptr, UINT32_MAX);
		ctx->OMSetDepthStencilState(forwardDepth.get(), 0);
		ctx->DrawInstanced(4, instances, 0, 0);
	}
	globals::profiler->EndPass();
	pixelBudget -= pixels;
	completed.push_back(key);
	if (candles) {
		candleCount += instances;
	} else {
		torchCount += instances;
		if (a_torch)
			torches.push_back(key);
		else
			torches.insert(torches.end(), anchors.begin(), anchors.begin() + anchorCount);
	}
	return true;
}
