#include "FluidCardAtlas.h"

#include "Globals.h"
#include "Profiler.h"
#include "SavedFlamePass.h"
#include "Util.h"
#include "Utils/D3D.h"

namespace
{
	using FluidCards::Vector;

	Vector ToVector(float3 v) { return { v.x, v.y, v.z }; }

	float4 WithW(Vector v, float w) { return { v.x, v.y, v.z, w }; }

	std::unique_ptr<Texture2D> MakeTexture(unsigned width, unsigned height, DXGI_FORMAT format, const char* name, bool writable = true)
	{
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = format;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | (writable ? D3D11_BIND_UNORDERED_ACCESS : 0);
		auto texture = std::make_unique<Texture2D>(desc, name);
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = format;
		srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srv.Texture2D.MipLevels = 1;
		texture->CreateSRV(srv);
		if (writable) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uav{};
			uav.Format = format;
			uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			texture->CreateUAV(uav);
		}
		return texture;
	}

	// Unbind outputs before switching ping-pong roles. The deferred composite
	// leaves the low CS registers clear on entry.
	void Unbind()
	{
		auto* ctx = globals::d3d::context;
		ID3D11UnorderedAccessView* uavs[3]{};
		ID3D11ShaderResourceView* srvs[4]{};
		ctx->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
		ctx->CSSetShaderResources(0, 4, srvs);
	}

	float2 TileOrigin(unsigned index, unsigned dimension)
	{
		const unsigned row = dimension / 64;
		return { float(index % row * 64), float(index / row * 64) };
	}
}

void FluidCardAtlas::Compile()
{
	Reset();
	constexpr auto sim = L"Data\\Shaders\\SparseVolumetrics\\FluidCardSimCS.hlsl";
	constexpr auto render = L"Data\\Shaders\\SparseVolumetrics\\FluidCardRender.hlsl";
	auto compile = [](auto& result, const wchar_t* path, const char* target, const char* entry, const char* name) {
		result = nullptr;
		if (auto* raw = Util::CompileShader(path, {}, target, entry)) {
			result.attach(static_cast<decltype(result.get())>(raw));
			Util::SetResourceName(raw, "SparseVolumetrics::FluidCard%s", name);
		} else {
			logger::warn("[SparseVolumetrics] Could not compile FluidCard{} ({})", name, entry);
		}
	};
	compile(advect, sim, "cs_5_0", "Advect", "AdvectCS");
	compile(divergence, sim, "cs_5_0", "Divergence", "DivergenceCS");
	compile(jacobi, sim, "cs_5_0", "Jacobi", "JacobiCS");
	compile(project, sim, "cs_5_0", "Project", "ProjectCS");
	compile(flicker, L"Data\\Shaders\\SparseVolumetrics\\FluidCardFlickerCS.hlsl", "cs_5_0", "main", "FlickerCS");
	compile(shimmerCS, L"Data\\Shaders\\SparseVolumetrics\\HeatShimmerCS.hlsl", "cs_5_0", "main", "HeatShimmerCS");
	compile(vertex, render, "vs_5_0", "CardVS", "VS");
	compile(pixel, render, "ps_5_0", "CardPS", "PS");
	if (!Ready())
		Release();
}

void FluidCardAtlas::Reset()
{
	cache = {};
	lastFrame = UINT32_MAX;
	count = cursor = read = 0;
	pending.clear();
	for (auto& entry : ring)
		entry.pending = false;
	scene.reset();
	heatCB.reset();
	std::scoped_lock lock(lightMutex);
	lightCount = 0;
}

void FluidCardAtlas::Release()
{
	Reset();
	dimension = 0;
	state = {};
	velocity = {};
	pressure = {};
	ring = {};
	sums.reset();
	simCB.reset();
	drawCB.reset();
	linear = nullptr;
	raster = nullptr;
	blend = nullptr;
	depthTest = nullptr;
}

void FluidCardAtlas::Allocate(unsigned size)
{
	if (size == dimension)
		return;
	Release();
	for (unsigned i = 0; i < 2; ++i) {
		velocity[i] = MakeTexture(size, size, DXGI_FORMAT_R16G16B16A16_FLOAT, i ? "SparseVolumetrics::FluidCardVelocityB" : "SparseVolumetrics::FluidCardVelocityA");
		state[i] = MakeTexture(size, size, DXGI_FORMAT_R16G16B16A16_FLOAT, i ? "SparseVolumetrics::FluidCardStateB" : "SparseVolumetrics::FluidCardStateA");
		pressure[i] = MakeTexture(size, size, DXGI_FORMAT_R16_FLOAT, i ? "SparseVolumetrics::FluidCardPressureB" : "SparseVolumetrics::FluidCardPressureA");
	}
	simCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Simulation>(), "SparseVolumetrics::FluidCardSimCB");
	drawCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Draw>(), "SparseVolumetrics::FluidCardDrawCB");
	auto desc = StructuredBufferDesc<float>(Max, true, false);
	sums = std::make_unique<Buffer>(desc, nullptr, "SparseVolumetrics::FluidCardEmission");
	D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
	view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	view.Buffer.NumElements = Max;
	sums->CreateUAV(view);
	desc.Usage = D3D11_USAGE_STAGING;
	desc.BindFlags = desc.MiscFlags = desc.StructureByteStride = 0;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (unsigned i = 0; i < ring.size(); ++i) {
		const auto name = std::format("SparseVolumetrics::FluidCardReadback{}", i);
		ring[i].staging = std::make_unique<Buffer>(desc, nullptr, name.c_str());
	}
	auto* device = globals::d3d::device;
	D3D11_SAMPLER_DESC sampler{};
	sampler.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
	sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampler.MaxAnisotropy = 1;
	sampler.ComparisonFunc = D3D11_COMPARISON_NEVER;
	DX::ThrowIfFailed(device->CreateSamplerState(&sampler, linear.put()));
	Util::SetResourceName(linear.get(), "SparseVolumetrics::FluidCardLinear");
	D3D11_RASTERIZER_DESC rs{};
	rs.FillMode = D3D11_FILL_SOLID;
	rs.CullMode = D3D11_CULL_NONE;
	rs.DepthClipEnable = TRUE;
	DX::ThrowIfFailed(device->CreateRasterizerState(&rs, raster.put()));
	Util::SetResourceName(raster.get(), "SparseVolumetrics::FluidCardRaster");
	D3D11_DEPTH_STENCIL_DESC ds{};
	ds.DepthEnable = TRUE;
	ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
	ds.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;  // ReverseZ translates on bind.
	DX::ThrowIfFailed(device->CreateDepthStencilState(&ds, depthTest.put()));
	Util::SetResourceName(depthTest.get(), "SparseVolumetrics::FluidCardDepth");
	D3D11_BLEND_DESC bs{};
	bs.IndependentBlendEnable = TRUE;
	for (auto& rt : bs.RenderTarget) {
		rt.SrcBlend = rt.SrcBlendAlpha = D3D11_BLEND_ONE;
		rt.DestBlend = rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
	}
	bs.RenderTarget[0].BlendEnable = TRUE;
	bs.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
	DX::ThrowIfFailed(device->CreateBlendState(&bs, blend.put()));
	Util::SetResourceName(blend.get(), "SparseVolumetrics::FluidCardPremultiplied");
	dimension = size;
}

void FluidCardAtlas::Simulate(const Simulation& data, ID3D11ShaderResourceView* wind)
{
	auto* ctx = globals::d3d::context;
	auto* cb = simCB->CB();
	simCB->Update(&data, offsetof(Simulation, tiles) + count * sizeof(Tile));
	ctx->CSSetConstantBuffers(0, 1, &cb);
	const unsigned write = read ^ 1;
	auto dispatch = [&](ID3D11ComputeShader* shader, std::array<ID3D11ShaderResourceView*, 4> inputs, std::array<ID3D11UnorderedAccessView*, 3> outputs) {
		ctx->CSSetShaderResources(0, 4, inputs.data());
		ctx->CSSetUnorderedAccessViews(0, 3, outputs.data(), nullptr);
		ctx->CSSetShader(shader, nullptr, 0);
		ctx->Dispatch(count * 4, 4, 1);
		Unbind();
	};

	dispatch(advect.get(), { velocity[read]->srv.get(), state[read]->srv.get(), nullptr, wind },
		{ velocity[write]->uav.get(), state[write]->uav.get() });
	dispatch(divergence.get(), { velocity[write]->srv.get() }, { velocity[read]->uav.get(), nullptr, pressure[0]->uav.get() });
	// Divergence already computed the first Jacobi iterate.
	for (unsigned i = 0; i < 3; ++i)
		dispatch(jacobi.get(), { velocity[read]->srv.get(), nullptr, pressure[i & 1]->srv.get() },
			{ nullptr, nullptr, pressure[(i + 1) & 1]->uav.get() });
	dispatch(project.get(), { velocity[read]->srv.get(), nullptr, pressure[1]->srv.get() }, { velocity[write]->uav.get() });
	read = write;
}

void FluidCardAtlas::Reduce(float dt)
{
	auto* ctx = globals::d3d::context;
	auto& entry = ring[cursor];
	if (entry.pending) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		// Backpressure drops a sample. Never flush, wait or overwrite a busy slot.
		if (ctx->Map(entry.staging->resource.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
			return;
		const auto* values = static_cast<const float*>(mapped.pData);
		for (unsigned i = 0; i < Max; ++i) {
			const auto& slot = cache.slots[i];
			if (cache.Active(slot) && entry.generations[i] == slot.generation)
				history[i].emission.Sample(values[i], dt);
		}
		ctx->Unmap(entry.staging->resource.get(), 0);
	}
	for (unsigned i = 0; i < Max; ++i)
		entry.generations[i] = cache.Active(cache.slots[i]) ? cache.slots[i].generation : 0;
	auto* input = state[read]->srv.get();
	auto* output = sums->uav.get();
	ctx->CSSetShaderResources(0, 1, &input);
	ctx->CSSetUnorderedAccessViews(0, 1, &output, nullptr);
	ctx->CSSetShader(flicker.get(), nullptr, 0);
	ctx->Dispatch(count, 1, 1);
	Unbind();
	ctx->CopyResource(entry.staging->resource.get(), sums->resource.get());
	entry.pending = true;
	cursor = (cursor + 1) % 3;
}

unsigned FluidCardAtlas::Find(Key key) const
{
	for (unsigned i = 0; i < Max; ++i) {
		const auto& slot = cache.slots[i];
		if (cache.Active(slot) && slot.key == key)
			return i;
	}
	return Max;
}

bool FluidCardAtlas::Contains(Key key) const
{
	return count && Find(key) != Max;
}

float FluidCardAtlas::Multiplier(uint32_t ref, const RE::NiPoint3& pos, float fallback) const
{
	std::scoped_lock lock(lightMutex);
	const Light* match = nullptr;
	float best = 0.f;
	for (unsigned i = 0; i < lightCount; ++i) {
		const auto& light = lights[i];
		const float d2 = light.pos.GetSquaredDistance(pos);
		const bool same = ref && ref == light.ref;
		if (d2 > (same ? 320.f * 320.f : 48.f * 48.f))
			continue;
		const float score = same ? d2 : d2 + 320.f * 320.f;
		if (!match || score < best) {
			best = score;
			match = &light;
		}
	}
	return match ? std::clamp(std::lerp(fallback, match->scale, match->weight), .72f, 1.28f) : fallback;
}

void FluidCardAtlas::Render(const SparseFluidGrid::RenderFrameInputs& frame, const SparseFluidGrid::SimParams& sim,
	const SparseFluidGrid& wind, Options options, float seconds, float4 profile, std::vector<Source>& sources)
{
	if (frame.frameIndex - lastFrame == 1u) {
		for (const auto& source : pending)
			if (source.type == Type::Torch ? options.torches : options.candles)
				sources.push_back(source);
	}
	pending.clear();
	const float2 dims{ float(frame.activeWidth), float(frame.activeHeight) };
	const auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!main.RTV || (profile.y > 0.f && profile.x == 0.f)) {
		Reset();
		return;
	}
	// The conservative bounds include the pitch limit and rising soot.
	std::erase_if(sources, [&](const Source& s) {
		const float extent = 1.8f * s.radius + .55f * s.height;
		return !std::isfinite(s.base.LengthSquared()) || !(s.height > 0 && s.radius > 0) ||
		       (!s.firstPerson && Util::ProjectBoxToScreenRect(s.base + float3{ 0, 0, .7f * s.height },
									  { extent, extent, .7f * s.height }, dims)
									  .Empty());
	});
	if (sources.empty()) {
		if (count)
			Reset();
		// The first observation of a solitary torch arrives after this pass.
		// Keep the frame stamp even when there was no world work to submit.
		lastFrame = frame.frameIndex;
		return;
	}
	const unsigned budget = options.budget <= 16 ? 16 : 32;
	try {
		Allocate(budget == 16 ? 256 : 512);
	} catch (const std::exception& e) {
		logger::error("[SparseVolumetrics] Fluid card allocation failed: {}", e.what());
		Release();
		vertex = nullptr;
		return;
	}
	lastFrame = frame.frameIndex;
	auto priority = [&](const Source& s) {
		return (s.base - frame.eyePosWS).LengthSquared() / (s.radius * s.height);
	};
	std::ranges::sort(sources, {}, priority);
	std::vector<Key> ranked;
	ranked.reserve(sources.size());
	for (const auto& source : sources)
		ranked.push_back(source.key);
	const float dt = frame.paused ? 0.f : frame.deltaTime;
	cache.Select(ranked, budget, dt);
	const auto& field = wind.GetWindParams();
	auto* windSRV = sim.windCoupling > 0 && field.invExtentAndEnabled.w > .5f ? wind.GetWindSRV() : nullptr;
	Simulation params{};
	params.time = { dt, seconds, 1.f / dimension, sim.dissipationRate };
	params.forces = { sim.buoyancy, sim.vorticity, sim.coolingRate, sim.windCoupling };
	params.globalWind = { field.globalWind.x, field.globalWind.y, field.globalWind.z, field.originAndStrength.w };
	draw.viewport = { 1.f / dims.x, 1.f / dims.y, 1.f / dimension, 1.f };
	draw.profile = profile;
	draw.shading = { sim.fireIntensity * frame.preExposure, sim.smokeDensity, options.softRange, frame.preExposure };
	draw.viewProj = globals::game::frameBufferCached.GetCameraViewProj();
	draw.inverse = frame.cameraViewProjInverse;
	eye = frame.eyePosWS;

	count = 0;
	bool needsClear = false;
	std::array<const Source*, Max> active{}, world{}, hot{};
	unsigned worldCount = 0, hotCount = 0;
	for (unsigned i = 0; i < budget; ++i) {
		const auto& slot = cache.slots[i];
		if (!cache.Active(slot))
			continue;
		const auto& s = *std::ranges::find(sources, slot.key, &Source::key);
		active[count] = &s;
		if (!s.Attached())
			world[worldCount++] = &s;
		auto& h = history[i];
		if (slot.clear) {
			needsClear = true;
			h = { s.base, {} };
		}
		const auto delta = s.base - h.base;
		h.base = s.base;
		// Skyrim uses roughly 70 world units per metre. Do not impart
		// teleport or camera-cut velocity to a newly visible wick.
		const float3 motion = dt > 1e-4f && delta.LengthSquared() < 256.f * 256.f ? delta / (70.f * dt) : float3{};
		const auto basis = FluidCards::Billboard(ToVector(s.base - eye));
		const auto relative = basis.Project({}, ToVector(motion));
		const auto offset = TileOrigin(i, dimension);
		auto& tile = params.tiles[count++];
		const unsigned seed = slot.key.reference ^ (slot.key.bed * 2654435761u) ^ uint32_t(slot.key.root >> 4);
		tile.offsetSeedClear = { offset.x, offset.y, float(seed & 65535) * .017f, slot.clear ? 1.f : 0.f };
		tile.rightMotion = WithW(basis.right, relative[0]);
		tile.upMotion = WithW(basis.up, relative[1]);
		const float3 uv{
			(s.base.x - field.originAndStrength.x) * field.invExtentAndEnabled.x,
			(s.base.y - field.originAndStrength.y) * field.invExtentAndEnabled.y,
			(s.base.z - field.originAndStrength.z) * field.invExtentAndEnabled.z
		};
		const bool inside = windSRV && uv.x > 0 && uv.x < 1 && uv.y > 0 && uv.y < 1 && uv.z > 0 && uv.z < 1;
		tile.fieldUV = { uv.x, uv.y, uv.z, inside ? 1.f : 0.f };
		// Reproject the last world position of attached gear here, while the
		// background depth is readable. The gear itself draws later.
		if (h.emission.hot)
			hot[hotCount++] = &s;
	}

	const auto work = FluidCards::Schedule(count, frame.paused, needsClear, hotCount && shimmerCS, options.shimmer);
	if (!work.shimmer) {
		scene.reset();
		heatCB.reset();
	}
	if (!work.render)
		return;

	auto* ctx = globals::d3d::context;
	globals::profiler->BeginPass("SparseVolumetrics::FluidCards");
	auto* sampler = linear.get();
	ctx->CSSetSamplers(0, 1, &sampler);
	if (work.step) {
		Simulate(params, windSRV);
		if (!frame.paused)
			Reduce(dt);
	}
	if (work.shimmer)
		Shimmer(frame, std::span(hot).first(hotCount), options.shimmer);
	sampler = nullptr;
	ID3D11Buffer* cb = nullptr;
	ctx->CSSetSamplers(0, 1, &sampler);
	ctx->CSSetConstantBuffers(0, 1, &cb);
	ctx->CSSetShader(nullptr, nullptr, 0);
	if (worldCount) {
		// Premultiplied soot must be composited back to front.
		auto order = std::span(world).first(worldCount);
		std::ranges::sort(order, std::greater{}, [&](const Source* s) { return (s->base - eye).LengthSquared(); });
		DrawSheets(order, frame.depthSRV, false);
	}
	globals::profiler->EndPass();

	std::scoped_lock lock(lightMutex);
	lightCount = 0;
	for (auto* source : std::span(active).first(count)) {
		if (source->type != Type::Hearth && source->type != Type::Torch)
			continue;
		const auto i = Find(source->key);
		const auto& emission = history[i].emission;
		if (emission.mean <= .001f)
			continue;
		const auto& p = source->base;
		lights[lightCount++] = { source->key.reference, { p.x, p.y, p.z }, emission.scale, cache.slots[i].fade };
	}
}

FluidCardAtlas::Sheet FluidCardAtlas::MakeSheet(const Source& source, unsigned slot, int side) const
{
	const auto pos = source.base - eye;
	const auto basis = FluidCards::Billboard(ToVector(pos), side);
	const auto tile = TileOrigin(slot, dimension);
	const float weight = source.type == Type::Hearth ? (side ? .26f : .48f) : 1.f;
	return {
		{ pos.x, pos.y, pos.z, source.radius },
		WithW(basis.right, source.radius * 3.6f),
		WithW(basis.up, source.height * 1.4f),
		{ tile.x, tile.y, cache.slots[slot].fade * weight * source.strength, float(side) * .09f },
		{ source.wick.x, source.wick.y, source.wick.z, source.type == Type::Torch ? 1.f : 0.f }
	};
}

void FluidCardAtlas::DrawAttached(std::span<const Source> sources, ID3D11ShaderResourceView* depth)
{
	std::array<const Source*, Max> resident{};
	unsigned n = 0;
	for (const auto& source : sources) {
		if (pending.size() < 512 && std::ranges::find(pending, source.key, &Source::key) == pending.end())
			pending.push_back(source);
		if (Contains(source.key) && n < Max)
			resident[n++] = &source;
	}
	if (n)
		DrawSheets(std::span(resident).first(n), depth, true);
}

void FluidCardAtlas::DrawSheets(std::span<const Source* const> sources, ID3D11ShaderResourceView* depth, bool attached)
{
	auto* ctx = globals::d3d::context;
	SparseVolumetricsDetail::SavedFlamePass saved(ctx);
	std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
	UINT n = static_cast<UINT>(viewports.size());
	ctx->RSGetViewports(&n, viewports.data());
	if (attached) {
		const auto& fb = globals::game::frameBufferCached;
		draw.viewProj = fb.GetCameraViewProj();
		draw.inverse = fb.GetCameraViewProjInverse();
		draw.viewport.x = 1.f / viewports[0].Width;
		draw.viewport.y = 1.f / viewports[0].Height;
	} else {
		// DeferredPasses has detached the engine targets for compute.
		auto* target = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].RTV;
		ctx->OMSetRenderTargets(1, &target, nullptr);
		const D3D11_VIEWPORT vp{ 0, 0, 1.f / draw.viewport.x, 1.f / draw.viewport.y, 0.f, 1.f };
		ctx->RSSetViewports(1, &vp);
	}
	draw.viewport.w = depth ? 1.f : 0.f;
	unsigned instances = 0;
	for (const auto* s : sources) {
		const unsigned slot = Find(s->key);
		if (s->type == Type::Hearth) {
			draw.sheets[instances++] = MakeSheet(*s, slot, -1);
			draw.sheets[instances++] = MakeSheet(*s, slot, 1);
		}
		draw.sheets[instances++] = MakeSheet(*s, slot, 0);
	}
	drawCB->Update(&draw, offsetof(Draw, sheets) + instances * sizeof(Sheet));
	auto* cb = drawCB->CB();
	auto* sampler = linear.get();
	ID3D11ShaderResourceView* views[]{ depth, state[read]->srv.get() };
	ctx->IASetInputLayout(nullptr);
	ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	ctx->VSSetShader(vertex.get(), nullptr, 0);
	ctx->GSSetShader(nullptr, nullptr, 0);
	ctx->HSSetShader(nullptr, nullptr, 0);
	ctx->DSSetShader(nullptr, nullptr, 0);
	ctx->PSSetShader(pixel.get(), nullptr, 0);
	ctx->VSSetConstantBuffers(0, 1, &cb);
	ctx->PSSetConstantBuffers(0, 1, &cb);
	ctx->PSSetShaderResources(0, 2, views);
	ctx->PSSetSamplers(0, 1, &sampler);
	ctx->RSSetState(raster.get());
	ctx->OMSetBlendState(blend.get(), nullptr, UINT32_MAX);
	ctx->OMSetDepthStencilState(depthTest.get(), 0);
	ctx->DrawInstanced(4, instances, 0, 0);
	if (!attached) {
		ctx->OMSetRenderTargets(0, nullptr, nullptr);
		ctx->RSSetViewports(n, viewports.data());
	}
}

void FluidCardAtlas::Shimmer(const SparseFluidGrid::RenderFrameInputs& frame, std::span<const Source* const> hot, float strength)
{
	// Pack disjoint patches into one scratch surface and dispatch in Z.
	// Overlapping fires use successive batches so each pixel has one writer.
	const auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
	main.UAV->GetDesc(&view);
	const auto matrix = draw.viewProj.Transpose();
	std::array<Sheet, Max> sheets;
	std::array<FluidCards::Rect, Max> rects;
	std::array<FluidCards::HeatBatch, Max> batches{};
	unsigned n = 0, batchCount = 0;
	for (auto* source : hot) {
		const auto slot = Find(source->key);
		auto sheet = MakeSheet(*source, slot, 0);
		sheet.tileFadePhase.z = cache.slots[slot].fade * source->strength;
		float4 bounds{ float(frame.activeWidth), float(frame.activeHeight), 0, 0 };
		bool behind = false;
		for (unsigned corner = 0; corner < 4; ++corner) {
			const float x = sheet.rightWidth.w * ((corner & 1) ? .5f : -.5f);
			const float y = sheet.upHeight.w * ((corner & 2) ? 1.f : .18f);
			auto p = sheet.originRadius + sheet.rightWidth * x + sheet.upHeight * y;
			p.w = 1.f;
			const auto clip = float4::Transform(p, matrix);
			if (clip.w < .01f) {
				behind = true;
				break;
			}
			const float u = (.5f + .5f * clip.x / clip.w) * frame.activeWidth;
			const float v = (.5f - .5f * clip.y / clip.w) * frame.activeHeight;
			bounds.x = std::min(bounds.x, std::floor(u) - 1.f);
			bounds.y = std::min(bounds.y, std::floor(v) - 1.f);
			bounds.z = std::max(bounds.z, std::ceil(u) + 1.f);
			bounds.w = std::max(bounds.w, std::ceil(v) + 1.f);
		}
		bounds.x = std::max(0.f, bounds.x);
		bounds.y = std::max(0.f, bounds.y);
		bounds.z = std::min(float(frame.activeWidth), bounds.z);
		bounds.w = std::min(float(frame.activeHeight), bounds.w);
		if (behind || bounds.x >= bounds.z || bounds.y >= bounds.w)
			continue;
		rects[n] = { unsigned(bounds.x), unsigned(bounds.y), unsigned(bounds.z), unsigned(bounds.w) };
		sheets[n] = sheet;
		unsigned b = 0;
		while (b < batchCount && !batches[b].Add(rects, n))
			++b;
		if (b == batchCount)
			batches[batchCount++].Add(rects, n);
		++n;
	}
	if (!n) {
		heatCB.reset();
		scene.reset();
		return;
	}
	const auto groups = std::span(batches).first(batchCount);
	unsigned width = 0, height = 0;
	for (const auto& batch : groups) {
		width = std::max(width, batch.columns * batch.width);
		height = std::max(height, ((batch.count + batch.columns - 1) / batch.columns) * batch.height);
	}
	try {
		if (!heatCB)
			heatCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<Heat>(), "SparseVolumetrics::FluidCardHeatCB");
		if (!scene || scene->desc.Format != view.Format || width > scene->desc.Width || height > scene->desc.Height)
			scene = MakeTexture((width + 127) & ~127u, (height + 127) & ~127u, view.Format, "SparseVolumetrics::FluidCardScene", false);
	} catch (const std::exception& e) {
		logger::warn("[SparseVolumetrics] Disabling heat shimmer: {}", e.what());
		shimmerCS = nullptr;
		scene.reset();
		return;
	}

	auto* ctx = globals::d3d::context;
	auto* cb = heatCB->CB();
	ID3D11ShaderResourceView* inputs[]{ frame.depthSRV, state[read]->srv.get(), velocity[read]->srv.get(), scene->srv.get() };
	ctx->CSSetShader(shimmerCS.get(), nullptr, 0);
	Heat data{};
	data.inverse = draw.inverse;
	data.viewport = { draw.viewport.x, draw.viewport.y, draw.viewport.z, strength };
	for (const auto& batch : groups) {
		for (unsigned i = 0; i < batch.count; ++i) {
			const unsigned patch = batch.indices[i];
			const auto& r = rects[patch];
			const D3D11_BOX box{ r.left, r.top, 0, r.right, r.bottom, 1 };
			const unsigned x = (i % batch.columns) * batch.width;
			const unsigned y = (i / batch.columns) * batch.height;
			ctx->CopySubresourceRegion(scene->resource.get(), 0, x, y, 0, main.texture, 0, &box);
			data.patches[i] = { { float(r.left), float(r.top), float(r.right), float(r.bottom) },
				sheets[patch], { float(x), float(y), 0, 0 } };
		}
		heatCB->Update(&data, offsetof(Heat, patches) + batch.count * sizeof(Patch));
		ctx->CSSetConstantBuffers(0, 1, &cb);
		ctx->CSSetShaderResources(0, 4, inputs);
		ctx->CSSetUnorderedAccessViews(0, 1, &main.UAV, nullptr);
		ctx->Dispatch((batch.width + 7) / 8, (batch.height + 7) / 8, batch.count);
		Unbind();
	}
}
