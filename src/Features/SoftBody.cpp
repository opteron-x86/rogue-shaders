#include "SoftBody.h"

#include <imgui.h>

#include "../I18n/I18n.h"
#include "Features/FurShells.h"
#include "Globals.h"
#include "Profiler.h"
#include "ShaderCache.h"
#include "SoftBodyProviders.h"
#include "State.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.soft_body."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SoftBody::Settings,
	PressureBlanch,
	Curved,
	CurvePixelsPerSegment,
	CurveStrength)

namespace
{
	// Mirror SoftBody::Vertices, the two buffers after it and SoftBody::Shape in SoftBody.hlsli
	constexpr UINT kRecordSlot = 90;
	constexpr UINT kShapeSlot = 8;
	constexpr uint32_t kHasVertices = 1 << 0;
	constexpr uint32_t kHasContacts = 1 << 1;
	constexpr uint32_t kHasSurfaces = 1 << 2;
	constexpr uint32_t kSettled = 1 << 3;
	constexpr uint32_t kSettling = 1 << 4;

	constexpr const char* kPoolNames[] = { "SoftBody::Vertices", "SoftBody::Contacts", "SoftBody::Surfaces" };
	constexpr UINT kRecordSizes[] = { sizeof(CSVertexDeformationVertex), sizeof(uint32_t), sizeof(CSVertexDeformationSurface) };
	constexpr float kMinPixelsPerSegment = 4.0f;
	constexpr float kMaxPixelsPerSegment = 40.0f;
	constexpr float kMaxSegments = 16.0f;

	// A shadow map is cut finer than the screen: what its flat pieces miss of the curve must stay inside the shadow bias
	constexpr float kShadowSegmentScale = 0.5f;

	constexpr auto kUtilityShadowMap = static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmap);
	constexpr auto kCurvedUtilityPasses = static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderDepth) | kUtilityShadowMap;
	// Utility passes that keep flat triangles: Utility.hlsl has no domain shader for them
	constexpr auto kFlatUtilityPasses = static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderNormal) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::DebugShadowSplit) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmask) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmaskSpot) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmaskPb) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmaskDpb) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderBaseTexture) |
	                                    static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::LocalMapFogOfWar);

	/** @brief The descriptor bit that selects a shader type's SOFT_BODY variant. */
	uint32_t GetVariantBit(RE::BSShader::Type a_type)
	{
		switch (a_type) {
		case RE::BSShader::Type::Lighting:
			return static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::SoftBody);
		case RE::BSShader::Type::Utility:
			return static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::SoftBody);
		default:
			return static_cast<uint32_t>(SIE::ShaderCache::EffectShaderFlags::SoftBody);
		}
	}
}

bool SoftBody::CanCurveUtility(uint32_t a_descriptor)
{
	// The paraboloid bit only selects a projection in a shadow map pass.
	constexpr auto paraboloid = kUtilityShadowMap | static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmapPb);
	return (a_descriptor & kCurvedUtilityPasses) && !(a_descriptor & kFlatUtilityPasses) && (a_descriptor & paraboloid) != paraboloid;
}

struct SoftBody::Hooks
{
	template <RE::BSShader::Type>
	struct SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			func(a_shader, a_pass, a_renderFlags);
			globals::features::softBody.BeginDraw(*a_shader, a_pass);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <RE::BSShader::Type>
	struct RestoreGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			globals::features::softBody.EndDraw();
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	template <RE::BSShader::Type Type>
	static void Install(REL::VariantID a_vtable)
	{
		stl::write_vfunc<0x6, SetupGeometry<Type>>(a_vtable);
		stl::write_vfunc<0x7, RestoreGeometry<Type>>(a_vtable);
	}
};

void SoftBody::DrawSettings()
{
	if (publishing)
		ImGui::Text("%s", std::vformat(T(TKEY("status_active"), "Soft body plugin connected. Shapes published: {}"), std::make_format_args(publishedShapes)).c_str());
	else
		ImGui::Text("%s", T(TKEY("status_idle"), "No soft body plugin is publishing. This feature is idle."));

	ImGui::SeparatorText(T(TKEY("curve"), "Curved Surface"));
	ImGui::Checkbox(T(TKEY("curved"), "Curve Triangles"), &settings.Curved);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("curved_tooltip"), "Draws each triangle of a published shape as a curved surface made of smaller triangles, which rounds its outline up close. Needs a plugin that publishes surface data."));
	}
	{
		auto _ = Util::DisableGuard(!settings.Curved);
		ImGui::SliderFloat(T(TKEY("curve_pixels"), "Segment Length (pixels)"), &settings.CurvePixelsPerSegment, kMinPixelsPerSegment, kMaxPixelsPerSegment, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("curve_pixels_tooltip"), "An edge is cut into pieces about this long on screen. Lower is rounder and costs more."));
		}
		ImGui::SliderFloat(T(TKEY("curve_strength"), "Curve Strength"), &settings.CurveStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("curve_strength_tooltip"), "How far the smaller triangles leave the original flat triangle. 0 = flat."));
		}
	}

	ImGui::SeparatorText(T(TKEY("contact"), "Contact"));
	ImGui::SliderFloat(T(TKEY("pressure_blanch"), "Pressed Skin Paleness"), &settings.PressureBlanch, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("pressure_blanch_tooltip"), "How pale skin turns where something presses into it. Needs a plugin that publishes contact data."));
	}
}

void SoftBody::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Paints the plugin's per-vertex data onto the shapes it publishes. A shape nothing touches is one flat colour in the pressure and stretch views."));

	ImGui::Text(T(TKEY("debug_card"), "Shapes drawn from the plugin's graphics card buffers: %u of %u."), cardShapes, publishedShapes);
	ImGui::Text(T(TKEY("debug_shared"), "Draws of layers over a published shape: %u."), sharedDrawsLastFrame);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("debug_shared_tooltip"), "A layer another mod draws over a shape, such as a body overlay, uses the shape's vertices and is deformed with it. Zero with an overlay on screen means the overlay has vertices of its own and stays undeformed."));
	}

	const auto stats = SoftBodyProviders::GetTimingStats();
	ImGui::Text(T(TKEY("debug_providers"), "Registered providers: %u   Callbacks last frame: %u   Last published serial: %llu"),
		stats.providerCount, stats.callbackCount, static_cast<unsigned long long>(stats.lastSerial));
	ImGui::Text(T(TKEY("debug_callbacks"), "Provider callbacks: %.3f ms (EMA %.3f ms)"), stats.callbackMs, stats.callbackEmaMs);
	ImGui::Text(T(TKEY("debug_locks"), "Render thread registry lock wait: %.3f ms (EMA %.3f ms)"), stats.lockMs, stats.lockEmaMs);
	ImGui::Text(T(TKEY("debug_copy"), "Last publish validation and copy: %.3f ms (EMA %.3f ms)"), stats.copyMs, stats.copyEmaMs);

	const char* views[] = {
		T(TKEY("debug_view_off"), "Off"),
		T(TKEY("debug_view_pressure"), "Pressure"),
		T(TKEY("debug_view_stretch"), "Stretch (red) / compression (blue)"),
		T(TKEY("debug_view_curve"), "Curve weight")
	};
	int view = static_cast<int>(debugView);
	if (ImGui::Combo(T(TKEY("debug_view"), "Show"), &view, views, static_cast<int>(std::size(views))))
		debugView = static_cast<DebugView>(view);
}

void SoftBody::LoadSettings(json& o_json)
{
	settings = o_json;
}

void SoftBody::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SoftBody::RestoreDefaultSettings()
{
	settings = {};
}

void SoftBody::ClearShaderCache()
{
	curveShaders.Cancel();
	curveStages.clear();
}

SoftBody::CommonBufferData SoftBody::GetCommonBufferData() const
{
	return {
		std::clamp(settings.PressureBlanch, 0.0f, 1.0f),
		static_cast<uint>(debugView)
	};
}

void SoftBody::DataLoaded()
{
	Hooks::Install<RE::BSShader::Type::Lighting>(RE::VTABLE_BSLightingShader[0]);
	Hooks::Install<RE::BSShader::Type::Utility>(RE::VTABLE_BSUtilityShader[0]);
	Hooks::Install<RE::BSShader::Type::Effect>(RE::VTABLE_BSEffectShader[0]);
}

void SoftBody::BeginFrame()
{
	curveShaders.Publish();
	shapes.clear();
	byVertexBuffer.clear();
	sharedDrawsLastFrame = std::exchange(sharedDraws, 0);
	curveStrength = settings.Curved && settings.CurveStrength > 0.0f ? std::min(settings.CurveStrength, 1.0f) : 0.0f;

	auto* device = globals::d3d::device;
	if (device != resourceDevice) {
		ClearShaderCache();
		pools = {};
		surfaceRanges = {};
		slots.clear();
		curveBuffer.reset();
		curveBufferData = {};
		resourceDevice = device;
	}

	auto* state = globals::state;
	const bool enabled = device && globals::d3d::context && globals::shaderCache->IsEnabled() && state->enableVShaders &&
	                     state->ShaderEnabled(RE::BSShader::Type::Lighting) &&
	                     state->ShaderEnabled(RE::BSShader::Type::Utility) &&
	                     state->ShaderEnabled(RE::BSShader::Type::Effect);
	SoftBodyProviders::SetReady(device, enabled);
	const auto previous = std::exchange(publications, {});
	if (enabled) {
		SoftBodyProviders::RunCallbacks(frame, globals::d3d::context);
		publications = SoftBodyProviders::Snapshot();
	}

	const auto findPreviousPublication = [&previous](uint64_t a_provider) {
		const auto prior = std::ranges::lower_bound(previous, a_provider, {}, [](const auto& a_publication) { return a_publication->provider; });
		return prior != previous.end() && (*prior)->provider == a_provider ? prior->get() : nullptr;
	};
	for (const auto& publication : publications) {
		const auto* prior = findPreviousPublication(publication->provider);
		const uint64_t previousSerial = prior ? prior->serial : 0;
		for (const auto& shape : publication->shapes)
			shapes.push_back({ &shape, publication->provider, publication->serial, previousSerial });
	}

	const auto byGeometry = [](const FrameShape& a_shape) { return a_shape.shape->geometry; };
	std::ranges::sort(shapes, [&](const FrameShape& a_left, const FrameShape& a_right) {
		if (byGeometry(a_left) == byGeometry(a_right))
			return a_left.provider < a_right.provider;
		return std::less<const void*>{}(byGeometry(a_left), byGeometry(a_right));
	});
	shapes.erase(std::ranges::unique(shapes, {}, byGeometry).begin(), shapes.end());

	std::array<uint32_t, kDynamicKinds> records{};
	std::array<std::unordered_map<const void*, uint32_t>, kDynamicKinds> placed;
	for (auto& entry : shapes) {
		const auto& shape = *entry.shape;
		auto& slot = slots[shape.geometry];
		if (slot.provider != entry.provider || slot.vertexCount != shape.vertexCount || slot.generation != shape.generation) {
			FreeSurfaceRange(slot);
			slot = {};
			slot.provider = entry.provider;
			slot.vertexCount = shape.vertexCount;
			slot.generation = shape.generation;
		} else if (!shape.surfaces) {
			FreeSurfaceRange(slot);
			slot.surface = {};
		}
		entry.settling = shape.rest && entry.serial != entry.previousSerial && entry.previousSerial != 0 &&
		                 slot.ranges[kVertices].uploaded == entry.previousSerial && slot.lastDrawn == frame - 1;
		const bool needsRecords[kDynamicKinds] = { shape.vertices || entry.settling, shape.contacts != nullptr };
		bool shared[kDynamicKinds]{};
		bool fits = true;
		for (size_t kind = 0; kind < kDynamicKinds; ++kind) {
			if (!needsRecords[kind])
				continue;
			if (const auto it = placed[kind].find(RecordsOf(shape, kind)); it != placed[kind].end()) {
				entry.first[kind] = it->second;
				shared[kind] = true;
				continue;
			}
			if (shape.vertexCount > UINT_MAX / kRecordSizes[kind] - records[kind]) {
				fits = false;
				break;
			}
			entry.first[kind] = records[kind];
		}
		if (!fits)
			continue;

		slot.seen = frame;
		entry.slot = &slot;
		for (size_t kind = 0; kind < kDynamicKinds; ++kind) {
			if (!needsRecords[kind] || shared[kind])
				continue;
			if (const void* data = RecordsOf(shape, kind))
				placed[kind].emplace(data, records[kind]);
			records[kind] += shape.vertexCount;
		}
	}
	std::erase_if(slots, [this](const auto& a_slot) {
		if (a_slot.second.seen == frame)
			return false;
		FreeSurfaceRange(a_slot.second);
		return true;
	});
	for (size_t kind = 0; kind < kDynamicKinds; ++kind) {
		if (records[kind] > pools[kind].capacity)
			GrowPool(static_cast<Kind>(kind), records[kind]);
	}
	std::erase_if(shapes, [this](const FrameShape& a_entry) {
		if (!a_entry.slot)
			return true;
		for (size_t kind = 0; kind < kDynamicKinds; ++kind) {
			if (a_entry.first[kind] && *a_entry.first[kind] + a_entry.shape->vertexCount > pools[kind].capacity) {
				a_entry.slot->ranges = {};
				return true;
			}
		}
		return false;
	});
	AllocateSurfaceRanges();

	cardShapes = 0;
	std::array<std::unordered_map<const void*, uint32_t>, kDynamicKinds> sources;
	for (uint32_t index = 0; index < shapes.size(); ++index) {
		auto& entry = shapes[index];
		auto& ranges = entry.slot->ranges;
		for (size_t kind = 0; kind < kDynamicKinds; ++kind) {
			auto& range = ranges[kind];
			if (range.first != entry.first[kind] || range.epoch != pools[kind].epoch)
				range = { entry.first[kind], pools[kind].epoch };
			const void* data = RecordsOf(*entry.shape, kind);
			entry.source[kind] = data ? sources[kind].try_emplace(data, index).first->second : index;
		}
		auto& vertices = ranges[kVertices];
		if (entry.settling && !vertices.uploaded) {
			// A moved REST range still needs the preceding CPU offsets for motion vectors.
			const auto& oldShapes = findPreviousPublication(entry.provider)->shapes;
			const auto old = std::ranges::find(oldShapes, entry.shape->geometry, &SoftBodyProviders::Shape::geometry);
			if (old != oldShapes.end() && old->generation == entry.shape->generation && old->vertices && old->vertices->size() == entry.shape->vertexCount) {
				Upload(kVertices, *vertices.first, entry.shape->vertexCount, old->vertices->data());
				vertices.uploaded = entry.previousSerial;
			} else {
				entry.settling = false;
			}
		}

		if (entry.shape->vertexBuffer)
			byVertexBuffer.push_back(&entry);
		cardShapes += entry.shape->vertexView.get() != nullptr;
	}
	std::ranges::sort(byVertexBuffer, [](const FrameShape* a_left, const FrameShape* a_right) {
		if (a_left->shape->vertexBuffer != a_right->shape->vertexBuffer)
			return std::less<const void*>{}(a_left->shape->vertexBuffer, a_right->shape->vertexBuffer);
		if (a_left->provider != a_right->provider)
			return a_left->provider < a_right->provider;
		return std::less<const void*>{}(a_left->shape->geometry, a_right->shape->geometry);
	});

	publishing = !publications.empty();
	publishedShapes = static_cast<uint32_t>(shapes.size());
}

const void* SoftBody::RecordsOf(const SoftBodyProviders::Shape& a_shape, size_t a_kind)
{
	return a_kind == kVertices ? static_cast<const void*>(a_shape.vertices.get()) : a_shape.contacts.get();
}

void SoftBody::AllocateSurfaceRanges()
{
	const auto allocate = [this](const FrameShape& a_entry) {
		auto& first = a_entry.slot->surface.first;
		if (first || !a_entry.shape->surfaces)
			return true;
		const auto offset = surfaceRanges.Allocate(a_entry.shape->vertexCount);
		if (offset == UINT32_MAX)
			return false;
		first = offset;
		return true;
	};

	uint64_t unplaced = 0;
	for (const auto& entry : shapes) {
		if (!allocate(entry))
			unplaced += entry.shape->vertexCount;
	}
	if (!unplaced)
		return;

	// Grow once for all pending surfaces, keeping the offsets already assigned.
	const auto capacity = surfaceRanges.Capacity();
	const auto requested = static_cast<uint32_t>(std::min<uint64_t>(UINT_MAX / kRecordSizes[kSurfaces], capacity + unplaced));
	if (requested > capacity) {
		GrowPool(kSurfaces, requested);
		surfaceRanges.Grow(pools[kSurfaces].capacity);
	}
	std::erase_if(shapes, [&](const FrameShape& a_entry) {
		if (allocate(a_entry))
			return false;
		a_entry.slot->ranges = {};
		return true;
	});
}

void SoftBody::FreeSurfaceRange(const Slot& a_slot)
{
	if (a_slot.surface.first)
		surfaceRanges.Free(*a_slot.surface.first, a_slot.vertexCount);
}

void SoftBody::GrowPool(Kind a_kind, uint32_t a_records)
try {
	const UINT stride = kRecordSizes[a_kind];
	const auto capacity = std::min(UINT_MAX / stride, a_records + a_records / 2);
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = stride * capacity;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	desc.StructureByteStride = stride;
	auto buffer = std::make_unique<Buffer>(desc, nullptr, kPoolNames[a_kind]);
	buffer->CreateSRV(SoftBodyProviders::ViewOfRecords(capacity));
	auto& pool = pools[a_kind];
	if (a_kind == kSurfaces && pool.buffer) {
		const D3D11_BOX oldRange{ 0, 0, 0, pool.buffer->desc.ByteWidth, 1, 1 };
		globals::d3d::context->CopySubresourceRegion(buffer->resource.get(), 0, 0, 0, 0, pool.buffer->resource.get(), 0, &oldRange);
	}
	pool = { std::move(buffer), capacity, pool.epoch + 1 };
} catch (const std::exception& a_error) {
	logger::warn("[Soft Body] Could not allocate {} for {} CPU records: {}", kPoolNames[a_kind], a_records, a_error.what());
}

void SoftBody::Upload(Kind a_kind, uint32_t a_first, uint32_t a_count, const void* a_records)
{
	const auto& pool = *pools[a_kind].buffer;
	const UINT stride = pool.desc.StructureByteStride;
	const D3D11_BOX row{ a_first * stride, 0, 0, (a_first + a_count) * stride, 1, 1 };
	globals::d3d::context->UpdateSubresource(pool.resource.get(), 0, &row, a_records, 0, 0);
}

void SoftBody::BeginDraw(const RE::BSShader& a_shader, const RE::BSRenderPass* a_pass)
{
	EndDraw();
	if (const uint current = globals::state->frameCount; frame != current) {
		frame = current;
		// Runs inside the first draw of the frame, so it is timed apart from whichever pass made that draw
		const Profiler::ScopedPass timing(*globals::profiler, "SoftBody::Frame");
		BeginFrame();
	}
	if (shapes.empty())
		return;

	const auto* geometry = a_pass->geometry;
	if (!geometry)
		return;
	const auto* skin = geometry->GetGeometryRuntimeData().skinInstance.get();
	if (!skin)
		return;
	const void* skeleton = skin->rootParent;

	const auto it = std::ranges::lower_bound(shapes, geometry, std::less<const void*>{},
		[](const FrameShape& a_entry) { return a_entry.shape->geometry; });
	const bool own = it != shapes.end() && it->shape->geometry == geometry;
	const auto* entry = own ? &*it : FindShared(skin, skeleton);
	if (!entry)
		return;

	const auto& shape = *entry->shape;
	auto& slot = *entry->slot;
	if (own)
		slot.skeleton = skeleton;

	auto& vertices = shapes[entry->source[kVertices]].slot->ranges[kVertices];
	auto& contacts = shapes[entry->source[kContacts]].slot->ranges[kContacts];
	auto& surfaces = slot.surface;
	const bool uploadVertices = shape.vertices && vertices.uploaded != entry->serial;
	const bool uploadContacts = contacts.first && contacts.uploaded != entry->serial;
	const bool uploadSurfaces = surfaces.first && !surfaces.uploaded;
	std::optional<Profiler::ScopedPass> uploadTiming;
	if (uploadVertices || uploadContacts || uploadSurfaces)
		uploadTiming.emplace(*globals::profiler, "SoftBody::Upload");
	if (uploadVertices) {
		Upload(kVertices, *vertices.first, shape.vertexCount, shape.vertices->data());
		vertices.uploaded = entry->serial;
	}
	if (uploadContacts) {
		contactScratch.assign(shape.vertexCount, 0);
		for (uint32_t i = 0; i < shape.vertexCount; ++i)
			std::memcpy(&contactScratch[i], &(*shape.contacts)[i], sizeof(CSVertexDeformationContact));
		Upload(kContacts, *contacts.first, shape.vertexCount, contactScratch.data());
		contacts.uploaded = entry->serial;
	}
	if (uploadSurfaces) {
		Upload(kSurfaces, *surfaces.first, shape.vertexCount, shape.surfaces->data());
		surfaces.uploaded = true;
	}
	uploadTiming.reset();
	// A shape drawn from another's records holds them as well: its range is the same
	slot.ranges[kVertices].uploaded = vertices.uploaded;
	slot.ranges[kContacts].uploaded = contacts.uploaded;

	const bool onCard = shape.vertexView.get() != nullptr;
	const bool hasVertices = onCard || shape.vertices;
	const bool hasContacts = shape.contactView.get() || shape.contacts;
	const bool hasSurfaces = surfaces.first.has_value();
	const bool repeated = entry->serial == entry->previousSerial;
	const bool continued = slot.lastDrawn == frame - 1 || (slot.lastDrawn == frame && !slot.resetMotion);
	const uint32_t flags = (hasVertices ? kHasVertices : 0) | (hasContacts ? kHasContacts : 0) | (hasSurfaces ? kHasSurfaces : 0) | (entry->settling ? kSettling : 0);
	if (!flags)
		return;

	// Only this draw switches to the variants built with SOFT_BODY; the shader technique's own stay bound for everything else
	auto* state = globals::state;
	auto* shaderCache = globals::shaderCache;
	const auto type = a_shader.shaderType.get();
	const uint32_t variantBit = GetVariantBit(type);
	// Pixel descriptors keep Skinned only with model space normals; without it Lighting.hlsl has no SOFT_BODY
	// pixel shader code. A draw-time variant such as Detail Maps keeps its own shader.
	const auto& lightingVariant = state->lightingVariant;
	const bool switchPixel = state->customPixelShader && type == RE::BSShader::Type::Lighting &&
	                         (state->modifiedPixelDescriptor & static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::Skinned)) != 0 &&
	                         (!lightingVariant.bound || lightingVariant.bound == lightingVariant.full);
	const auto* vertexShader = state->customVertexShader ? shaderCache->GetVertexShader(a_shader, state->modifiedVertexDescriptor | variantBit) : nullptr;
	const auto* pixelShader = switchPixel ? shaderCache->GetPixelShader(a_shader, state->modifiedPixelDescriptor | variantBit) : nullptr;
	if (!vertexShader || (switchPixel && !pixelShader))
		slot.missed = frame;
	// Deformed only from the frame after one in which every pass of the shape had its variants, so the passes agree on depth
	if (frame - slot.missed <= 1)
		return;

	if (slot.lastDrawn != frame) {
		slot.resetMotion = !continued;
		slot.lastDrawn = frame;
	}
	const ShapeBufferData shapeData{
		shape.vertexCount,
		flags | (repeated || slot.resetMotion ? kSettled : 0),
		onCard ? shape.firstVertex : vertices.first.value_or(0),
		onCard ? shape.firstContact : contacts.first.value_or(0),
		surfaces.first.value_or(0)
	};
	if (!slot.shape || std::memcmp(&shapeData, &slot.shapeData, sizeof(shapeData)) != 0) {
		if (!slot.shape)
			slot.shape = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ShapeBufferData>(), "SoftBody::Shape");
		slot.shapeData = shapeData;
		slot.shape->Update(shapeData);
	}

	ID3D11ShaderResourceView* views[kKinds] = {
		onCard ? shape.vertexView.get() : (vertices.first ? pools[kVertices].buffer->srv.get() : nullptr),
		onCard ? shape.contactView.get() : (contacts.first ? pools[kContacts].buffer->srv.get() : nullptr),
		hasSurfaces ? pools[kSurfaces].buffer->srv.get() : nullptr
	};
	auto* context = globals::d3d::context;
	ID3D11Buffer* shapeBuffer = slot.shape->CB();
	context->VSSetShaderResources(kRecordSlot, kKinds, views);
	context->VSSetConstantBuffers(kShapeSlot, 1, &shapeBuffer);
	context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(vertexShader->shader), nullptr, 0);
	if (pixelShader)
		context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(pixelShader->shader), nullptr, 0);
	// Whatever looks shaders up during the draw (curved stages, other features) finds the variant
	state->modifiedVertexDescriptor |= variantBit;
	if (pixelShader)
		state->modifiedPixelDescriptor |= variantBit;
	variant = variantBit;
	pixelVariant = pixelShader != nullptr;
	bound = true;
	curvePending = curveStrength > 0.0f && hasSurfaces;
}

const SoftBody::FrameShape* SoftBody::FindShared(const RE::NiSkinInstance* a_skin, const void* a_skeleton)
{
	const auto* partition = a_skin->skinPartition.get();
	if (!a_skeleton || !partition || !partition->numPartitions || !partition->partitions[0].buffData)
		return nullptr;

	const void* buffer = partition->partitions[0].buffData->vertexBuffer;
	const auto vertexBuffer = [](const FrameShape* a_entry) { return a_entry->shape->vertexBuffer; };
	for (auto it = std::ranges::lower_bound(byVertexBuffer, buffer, std::less<const void*>{}, vertexBuffer);
		it != byVertexBuffer.end() && vertexBuffer(*it) == buffer; ++it) {
		if ((*it)->slot->skeleton == a_skeleton) {
			++sharedDraws;
			return *it;
		}
	}
	return nullptr;
}

const SoftBody::CurveStages& SoftBody::GetCurveStages(const RE::BSShader& a_shader, uint32_t a_descriptor)
{
	const auto type = a_shader.shaderType.get();
	const auto [it, added] = curveStages.try_emplace({ type, a_descriptor });
	if (added) {
		// Compiled on the shader cache's pool; the shape is drawn flat until both stages are in
		const wchar_t* path = type == RE::BSShader::Type::Lighting ? L"Data\\Shaders\\Lighting.hlsl" : L"Data\\Shaders\\Utility.hlsl";
		auto defines = SIE::ShaderCache::GetDefinePairs(a_shader, a_descriptor);
		curveShaders.Add(it->second.hull, path, defines);
		curveShaders.Add(it->second.domain, path, std::move(defines));
	}
	return it->second;
}

void SoftBody::PreDraw()
{
	if (curvePending && !globals::state->IsTessellating())
		BeginCurve(globals::features::furShells.GetBoundVertexFlags());
}

void SoftBody::SwitchCurve(uint32_t a_vertexFlags)
{
	if (!curvePending)
		return;
	globals::state->EndTessellation();
	BeginCurve(a_vertexFlags);
}

void SoftBody::BeginCurve(uint32_t a_vertexFlags)
{
	auto* state = globals::state;
	// The stages take the vertex shader's output, so the draw must be using this build's vertex shader
	const auto* shader = state->currentShader;
	if (!shader || !state->customVertexShader)
		return;
	const auto type = shader->shaderType.get();
	const uint32_t descriptor = state->modifiedVertexDescriptor | a_vertexFlags;
	const bool utility = type == RE::BSShader::Type::Utility;
	if (utility) {
		if (!CanCurveUtility(descriptor))
			return;
	} else if (type != RE::BSShader::Type::Lighting) {
		return;
	}

	const auto& stages = GetCurveStages(*shader, descriptor);
	if (!stages.hull || !stages.domain)
		return;

	if (!curveBuffer)
		curveBuffer = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CurveBufferData>(), "SoftBody::Curve");
	// Edges are cut by their length in pixels of the target being drawn, the screen or a shadow map, which the
	// engine's viewport for this draw gives. Passes into the same target get the same values, so they cut an
	// edge into the same pieces.
	UINT count = 1;
	D3D11_VIEWPORT viewport{};
	globals::d3d::context->RSGetViewports(&count, &viewport);
	const bool shadowMap = utility && (descriptor & kUtilityShadowMap) != 0;
	const CurveBufferData data{
		{ viewport.Width * 0.5f, viewport.Height * 0.5f },
		std::clamp(settings.CurvePixelsPerSegment, kMinPixelsPerSegment, kMaxPixelsPerSegment) * (shadowMap ? kShadowSegmentScale : 1.0f),
		kMaxSegments,
		curveStrength
	};
	if (std::memcmp(&data, &curveBufferData, sizeof(data)) != 0) {
		curveBufferData = data;
		curveBuffer->Update(&data, sizeof(data));
	}

	state->BeginTessellation(stages.hull.get(), stages.domain.get(), curveBuffer->CB());
}

void SoftBody::EndDraw()
{
	curvePending = false;
	globals::state->EndTessellation();
	auto* context = globals::d3d::context;
	if (bound) {
		ID3D11ShaderResourceView* views[kKinds] = {};
		ID3D11Buffer* shape = nullptr;
		context->VSSetShaderResources(kRecordSlot, kKinds, views);
		context->VSSetConstantBuffers(kShapeSlot, 1, &shape);
		bound = false;
	}
	if (variant) {
		// Back to the technique's own shaders, which the engine takes to be bound
		auto* state = globals::state;
		context->VSSetShader(reinterpret_cast<ID3D11VertexShader*>(state->customVertexShader->shader), nullptr, 0);
		state->modifiedVertexDescriptor &= ~variant;
		if (pixelVariant) {
			context->PSSetShader(reinterpret_cast<ID3D11PixelShader*>(state->customPixelShader->shader), nullptr, 0);
			state->modifiedPixelDescriptor &= ~variant;
		}
		variant = 0;
	}
}

#undef I18N_KEY_PREFIX
