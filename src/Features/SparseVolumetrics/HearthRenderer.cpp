#include "HearthRenderer.h"

#include "FeatureOverridePolicy.h"
#include "Globals.h"
#include "Profiler.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace
{
	// Deterministic across launches. Scramble nearby ref IDs independently.
	constexpr uint32_t Scatter(uint32_t x)
	{
		x ^= x >> 16u;
		x *= 0x7feb352du;
		x ^= x >> 15u;
		x *= 0x846ca68bu;
		return x ^ (x >> 16u);
	}
}

void HearthRenderer::Setup()
{
	auto* device = globals::d3d::device;
	if (!device)
		return;
	constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<HearthCB>(), "SparseVolumetrics::HearthCB");
	// One immutable, seamless lattice shared by every fire. No streamed
	// texture dependencies, readbacks or per-frame uploads.
	constexpr uint32_t dim = 64;
	std::vector<uint32_t> data(dim * dim * dim);
	for (uint32_t i = 0; i < data.size(); ++i)
		data[i] = Scatter(i + 1u);
	D3D11_TEXTURE3D_DESC desc{};
	desc.Width = desc.Height = desc.Depth = dim;
	desc.MipLevels = 1;
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	desc.Usage = D3D11_USAGE_IMMUTABLE;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	const D3D11_SUBRESOURCE_DATA initial{ data.data(), dim * 4, dim * dim * 4 };
	winrt::com_ptr<ID3D11Texture3D> texture;
	D3D11_SAMPLER_DESC sample{};
	sample.AddressU = sample.AddressV = sample.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
	sample.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
	sample.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sample.MaxAnisotropy = 1;
	sample.MaxLOD = D3D11_FLOAT32_MAX;
	noise = nullptr;
	sampler = nullptr;
	if (FAILED(device->CreateTexture3D(&desc, &initial, texture.put())) ||
		FAILED(device->CreateShaderResourceView(texture.get(), nullptr, noise.put())) ||
		FAILED(device->CreateSamplerState(&sample, sampler.put()))) {
		logger::warn("[SparseVolumetrics] Could not create hearth resources. Keeping original effects.");
		return;
	}
	Util::SetResourceName(texture.get(), "SparseVolumetrics::Lattice");
	Util::SetResourceName(noise.get(), "SparseVolumetrics::LatticeSRV");
	Util::SetResourceName(sampler.get(), "SparseVolumetrics::HearthSampler");
	attached.Setup();
	Compile();
}

void HearthRenderer::Compile()
{
	attached.Compile();
	cards.Compile();
	shader = nullptr;
	if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\SparseVolumetrics\\HearthCS.hlsl", {}, "cs_5_0"))) {
		shader.attach(raw);
		Util::SetResourceName(shader.get(), "SparseVolumetrics::HearthCS");
	} else {
		logger::warn("[SparseVolumetrics] Could not compile HearthCS.hlsl. Keeping original effects.");
	}
	Reset();
}

void HearthRenderer::Reset()
{
	std::scoped_lock lock(mutex);
	attached.Reset();
	cards.Reset();
	skippedTorchPasses = 0;
	observed.clear();
	rendered.clear();
	plumes.clear();
	plumeKeys.clear();
	publishedFrame = UINT32_MAX;
	smoking.clear();
}

bool HearthRenderer::Observe(RE::BSRenderPass* a_pass, bool a_torches, bool a_candles)
{
	using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
	using Layer = HearthSource::Layer;
	using Kind = HearthSource::Kind;
	if (!globals::state || !a_pass || !a_pass->shader || a_pass->shader->shaderType.get() != RE::BSShader::Type::Effect ||
		!a_pass->geometry || !a_pass->shaderProperty || !a_pass->shaderProperty->flags.any(Flag::kZBufferTest) ||
		a_pass->shaderProperty->flags.any(Flag::kZBufferWrite) ||
		a_pass->shaderProperty->GetRTTI() != globals::rtti::BSEffectShaderPropertyRTTI.get())
		return false;
	const uint32_t flags = globals::state->permutationData.ExtraShaderDescriptor;
	if (!(flags & static_cast<uint32_t>(State::ExtraShaderDescriptors::InWorld)) ||
		(flags & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections)))
		return false;
	const auto* parent = a_pass->geometry->parent;
	if (!parent)
		return false;
	auto* property = static_cast<RE::BSEffectShaderProperty*>(a_pass->shaderProperty);
	const auto* material = static_cast<RE::BSEffectShaderMaterial*>(property->GetMaterial());
	if (!material || material->sourceTexturePath.empty())
		return false;
	const bool particle = a_pass->geometry->GetType().get() == RE::BSGeometry::Type::kParticles;
	if (a_torches || a_candles) {
		using Attachment = HearthSource::Attachment;
		const std::string_view texture = material->sourceTexturePath;
		const auto type = HearthSource::Attached(texture, parent->name, a_pass->geometry->name, material->greyscaleTexturePath, particle);
		const bool candles = type == Attachment::Candles;
		const auto* torch = a_torches && !candles ? AttachedFlames::TorchNode(*a_pass->geometry) : nullptr;
		if ((type != Attachment::None || torch) && (candles ? a_candles : a_torches)) {
			std::scoped_lock lock(mutex);
			const bool replaced = attached.Replace(*a_pass->geometry, type, torch, texture, noise.get(), sampler.get());
			if (!replaced && !candles && type != Attachment::TorchHalo)
				++skippedTorchPasses;
			return replaced;
		}
	}
	if (property->lightData || parent->name.empty() || a_pass->geometry->name.empty())
		return false;
	const bool lite = !particle && !material->greyscaleTexturePath.empty() &&
	                  HearthSource::LiteFlame(material->sourceTexturePath.c_str(), parent->name.c_str(), a_pass->geometry->name.c_str(), material->greyscaleTexturePath.c_str());
	const auto layer = lite ? Layer::Flame : HearthSource::Classify(material->sourceTexturePath.c_str(), parent->name.c_str(), a_pass->geometry->name.c_str(), particle);
	if (layer == Layer::Other)
		return false;

	// World-space particle geometry often has an identity transform.
	// Resolve its live scene root, never the nearest light or a billboard.
	auto* ref = a_pass->geometry->GetUserData();
	const auto* tes = RE::TES::GetSingleton();
	if (!tes || !ref || !ref->GetParentCell() || (tes->interiorCell && ref->GetParentCell() != tes->interiorCell))
		return false;
	auto* base = ref->GetBaseObject();
	if (!base || base->IsDynamicForm() ||
		!base->Is(RE::FormType::MovableStatic, RE::FormType::Static, RE::FormType::Activator, RE::FormType::Furniture))
		return false;
	const auto* model = base->As<RE::TESModel>();
	const auto* path = model ? model->GetModel() : nullptr;
	if (!path)
		return false;
	auto size = HearthSource::Size(path, material->sourceTexturePath.c_str());
	if (size.kind == Kind::Unknown || (lite && size.kind != Kind::Lite))
		return false;
	if (layer == Layer::Halo && (size.kind == Kind::Hearth || size.kind == Kind::Lite))
		return false;
	const auto* root = ref->Get3D();
	if (!root || !root->parent || root->GetAppCulled())
		return false;
	auto p = root->world.translate;
	float scale = root->world.scale;
	HearthSource::Key key{ ref->GetFormID(), base->GetFormID(), reinterpret_cast<uintptr_t>(root) };
	if (size.kind == Kind::Pit) {
		// Embers places a large centre bed, two shoulders and two ends
		// on one reference. Resolve live transforms even on rotated pits.
		const auto* bed = parent->parent;
		if (!bed || bed->name.empty() || bed->GetAppCulled())
			return false;
		const float x = bed->local.translate.x;
		if (AssetPath::PathEquals(bed->name.c_str(), "fxfirewithemberss")) {
			key.bed = x < 0.f ? 3 : 4;
			size = { 19.f, 53.f, 0.f, Kind::Pit };
		} else if (AssetPath::PathEquals(bed->name.c_str(), "fxfirewithembersl")) {
			if (std::abs(x) > 1.f)
				key.bed = x < 0.f ? 1 : 2;
		} else {
			return false;
		}
		p = bed->world.translate;
		scale = bed->world.scale;
	} else if (size.kind == Kind::Oven) {
		p = root->world * RE::NiPoint3{ 0.f, 23.f, 0.f };
	}
	if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z) || !size.Fits(scale))
		return false;

	const uint32_t frame = globals::state->frameCount;
	std::scoped_lock lock(mutex);
	if (layer == Layer::Flame) {
		const Source source{ key, { p.x, p.y, p.z + size.z * scale }, size.radius * scale, size.height * scale,
			frame, size.kind };
		const auto found = std::ranges::find(observed, key, &Source::key);
		if (found != observed.end())
			*found = source;
		else if (observed.size() < 128)
			observed.push_back(source);
	}
	const auto& completed = layer == Layer::Smoke ? smoking : rendered;
	return frame == publishedFrame && std::ranges::find(completed, key) != completed.end();
}

void HearthRenderer::PublishSmoke(const SparseFluidGrid& a_grid)
{
	std::scoped_lock lock(mutex);
	for (size_t i = 0; i < std::min(plumes.size(), plumeKeys.size()); ++i) {
		if (a_grid.ContainsSmokeSource(plumes[i].worldPos))
			smoking.push_back(plumeKeys[i]);
	}
}

void HearthRenderer::Draw(const SparseFluidGrid::RenderFrameInputs& a_frame, const SparseFluidGrid::SimParams& a_sim,
	const SparseFluidGrid& a_wind, ID3D11UnorderedAccessView* a_main, float a_range, FluidCardAtlas::Options a_options,
	std::span<const VolumetricEmitterCatalog::ActiveEmitter> a_dynamic)
{
	const bool useCards = a_options.budget && cards.Ready();
	// This deferred pass precedes the game's transparent draws. A fire
	// first seen this frame stays vanilla until the next successful draw.
	std::array<Source, 128> candidates;
	size_t count = 0;
	{
		std::scoped_lock lock(mutex);
		rendered.clear();
		skippedTorchPasses = 0;
		if (!Ready() || !(a_sim.fireIntensity > 0.f))
			attached.Reset();
		smoking.clear();
		publishedFrame = a_frame.frameIndex;
		std::erase_if(observed, [&](const auto& s) { return a_frame.frameIndex - s.lastSeen > 1u; });
		for (const auto& s : observed) {
			if ((s.origin - a_frame.eyePosWS).LengthSquared() < a_range * a_range)
				candidates[count++] = s;
		}
	}
	plumes.clear();
	plumeKeys.clear();
	if (!a_frame.paused)
		clock += static_cast<double>(a_frame.deltaTime);
	if (!Ready() || !(a_sim.fireIntensity > 0.f)) {
		cards.Reset();
		return;
	}
	const float seconds = static_cast<float>(std::fmod(clock, 4096.0));
	// Replacement draws bypass Effect.hlsl. Follow the preset's blended
	// FIRE controls here, once per frame for both world and attached fire.
	float4 fireProfile{};
	if (FeatureOverride::IsOwned(FeatureOverride::Slot::HearthFlames)) {
		const auto fire = FeatureOverride::GetSnapshot().fire;
		if (std::isfinite(fire.intensity) && std::isfinite(fire.curve))
			fireProfile = { std::max(0.f, fire.intensity), std::clamp(fire.curve, .1f, 8.f), 0.f, 0.f };
	}
	{
		std::scoped_lock lock(mutex);
		attached.BeginFrame(a_frame, a_sim, a_wind, seconds, fireProfile, useCards ? &cards : nullptr);
	}
	auto valid = [](const Source& source) {
		auto* ref = RE::TESForm::LookupByID<RE::TESObjectREFR>(source.key.reference);
		if (!ref || ref->IsDisabled() || ref->IsDeleted() || !ref->GetBaseObject() || ref->GetBaseObject()->GetFormID() != source.key.base)
			return false;
		const auto* root = ref->Get3D();
		return root && reinterpret_cast<uintptr_t>(root) == source.key.root && root->parent && !root->GetAppCulled();
	};

	std::array<HearthSource::Key, FluidCardAtlas::Max> complete;
	size_t draws = 0;
	auto seedFor = [](const Source& s) {
		return static_cast<float>(Scatter(s.key.reference ^ (s.key.bed * 0x9E3779B9u)) & 0xffffu) / 65536.f;
	};
	auto record = [&](const Source& source) {
		complete[draws++] = source.key;
		// Bonfires use their own authored smoke, outside hearth-grid scale.
		if (!a_sim.hearthSmoke || source.kind == HearthSource::Kind::Giant || source.kind == HearthSource::Kind::Beacon)
			return;
		const float3 pos = source.origin;
		const float radius = source.radius;
		const float height = source.height;
		plumeKeys.push_back(source.key);
		auto& smoke = plumes.emplace_back();
		smoke.refID = source.key.reference;
		smoke.worldPos = { pos.x, pos.y, pos.z + height * .46f };
		smoke.velocity = { 0.f, 0.f, 85.f };
		smoke.radius = radius * .65f;
		smoke.height = height * .26f;
		smoke.fuelRate = 0.f;
		smoke.temperature = .34f;
		// A wider bed lengthens the optical path. A taller source also
		// heats the plume for longer. Keep the small-brazier rate while
		// tapering the density of scaled fireplaces.
		const float widthScale = std::min(1.f, 24.f / radius);
		const float heightScale = std::min(1.f, 70.f / height);
		smoke.smokeRate = .82f * widthScale * std::sqrt(heightScale);
		smoke.flickerPhase = seedFor(source) * 37.f;
		smoke.turbulence = .42f;
		smoke.plumeHeightBricks = 2;
	};

	if (useCards) {
		std::vector<FluidCardAtlas::Source> sources;
		sources.reserve(count + a_dynamic.size());
		for (const auto& s : std::span(candidates).first(count)) {
			if (valid(s))
				sources.push_back({ s.key, s.origin, s.radius, s.height, FluidCardAtlas::Type::Hearth });
		}
		for (const auto& e : a_dynamic) {
			if (e.kind != VolumetricEmitterCatalog::EmitterKind::FireSpell && e.kind != VolumetricEmitterCatalog::EmitterKind::FireSmoke)
				continue;
			sources.push_back({ { e.refID, 0, 0, e.sourceIndex }, e.worldPos, e.radius, e.height,
				FluidCardAtlas::Type::Spell, {}, false, std::clamp(e.temperature * .45f, .02f, 1.f) });
		}
		cards.Render(a_frame, a_sim, a_wind, a_options, seconds, fireProfile, sources);
		for (const auto& s : std::span(candidates).first(count)) {
			if (cards.Contains(s.key))
				record(s);
		}
		std::scoped_lock lock(mutex);
		rendered.assign(complete.begin(), complete.begin() + draws);
		return;
	}
	if (count == 0)
		return;

	auto priority = [&](const Source& s) { return (s.origin - a_frame.eyePosWS).LengthSquared() / (s.radius * s.radius); };
	std::sort(candidates.begin(), candidates.begin() + count, [&](const Source& a, const Source& b) {
		const float da = priority(a);
		const float db = priority(b);
		if (da != db)
			return da < db;
		return a.key.reference == b.key.reference ? a.key.bed < b.key.bed : a.key.reference < b.key.reference;
	});

	auto* context = globals::d3d::context;
	const auto& wind = a_wind.GetWindParams();
	const bool field = a_wind.GetWindSRV() && wind.invExtentAndEnabled.w > .5f && a_sim.windCoupling > 0.f;
	std::array<ID3D11ShaderResourceView*, 3> views{ a_frame.depthSRV, noise.get(), field ? a_wind.GetWindSRV() : nullptr };
	ID3D11SamplerState* sample = sampler.get();
	ID3D11Buffer* buffer = constants->CB();
	globals::profiler->BeginPass("SparseVolumetrics::Hearths");
	context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
	context->CSSetSamplers(0, 1, &sample);
	context->CSSetUnorderedAccessViews(0, 1, &a_main, nullptr);
	context->CSSetShader(shader.get(), nullptr, 0);
	const float2 dims{ static_cast<float>(a_frame.activeWidth), static_cast<float>(a_frame.activeHeight) };
	HearthCB cb{};
	cb.inverse = a_frame.cameraViewProjInverse;
	cb.fireProfile = fireProfile;
	cb.wind = { wind.globalWind.x, wind.globalWind.y, a_sim.windCoupling, wind.originAndStrength.w };
	// Fire radiance is additive. Visit larger sources first so a crowded
	// scene can keep the remaining game draws when the pixel budget runs out.
	uint64_t budget = uint64_t(a_frame.activeWidth) * a_frame.activeHeight * 2u;
	for (size_t i = 0; i < count && draws < complete.size(); ++i) {
		const auto& source = candidates[i];
		if (!valid(source))
			continue;
		const float3 pos = source.origin;
		const float radius = source.radius;
		const float height = source.height;
		const float seed = seedFor(source);
		const bool giant = source.kind == HearthSource::Kind::Giant;
		const bool beacon = source.kind == HearthSource::Kind::Beacon;
		// HearthCS caps the tilted volume at 1.02 heights. Allow for
		// shear plus curvature at the maximum wind slope of 0.53.
		const float extent = radius * 1.16f + (a_sim.windCoupling > 0.f ? height * .57f : 0.f);
		const float3 center{ pos.x, pos.y, pos.z + .51f * height };
		const auto rect = Util::ProjectBoxToScreenRect(center, { extent, extent, height * .53f }, dims);
		const auto pixels = uint64_t(rect.Width()) * rect.Height();
		if (rect.Empty() || pixels > budget)
			continue;
		budget -= pixels;

		const auto rel = pos - a_frame.eyePosWS;
		cb.originRadius = { rel.x, rel.y, rel.z, radius };
		cb.dimensions = { height, giant ? 2.f : (beacon ? 1.f : 0.f), seconds, seed };
		cb.rect = { float(rect.left), float(rect.top), float(rect.right), float(rect.bottom) };
		const float size = height * dims.y / std::max(rel.Length(), 1.f);
		cb.viewport = { 1.f / dims.x, 1.f / dims.y, a_frame.preExposure * a_sim.fireIntensity, size };
		cb.fieldUV = { (pos.x - wind.originAndStrength.x) * wind.invExtentAndEnabled.x,
			(pos.y - wind.originAndStrength.y) * wind.invExtentAndEnabled.y,
			(pos.z - wind.originAndStrength.z) * wind.invExtentAndEnabled.z, field ? 1.f : 0.f };
		constants->Update(cb);
		context->CSSetConstantBuffers(0, 1, &buffer);
		context->Dispatch((rect.Width() + 7u) / 8u, (rect.Height() + 7u) / 8u, 1u);
		record(source);
	}
	views.fill(nullptr);
	sample = nullptr;
	buffer = nullptr;
	a_main = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &a_main, nullptr);
	context->CSSetShaderResources(0, static_cast<UINT>(views.size()), views.data());
	context->CSSetSamplers(0, 1, &sample);
	context->CSSetConstantBuffers(0, 1, &buffer);
	context->CSSetShader(nullptr, nullptr, 0);
	globals::profiler->EndPass();

	std::scoped_lock lock(mutex);
	rendered.assign(complete.begin(), complete.begin() + draws);
}
