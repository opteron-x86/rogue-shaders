#include "LandscapeSeams.h"

#include "Features/TerrainHelper.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"
#include "Utils/UI.h"

#define I18N_KEY_PREFIX "feature.landscape_seams."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	LandscapeSeams::Settings,
	Enabled,
	BlendRadius,
	ExtraLayers)

namespace
{
	constexpr uint32_t LightingTechniqueStart = 0x4800002D;
	constexpr uint32_t SeamsFlag = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);

	namespace Math = LandscapeSeamsMath;
	using Math::GridMax;
	using Math::MaxBlendRadius;
	using Math::PerimeterIndex;
	using Math::QuadSize;
	using Math::VertexIndex;

	constexpr auto DiffuseTexture = static_cast<RE::BSTextureSet::Texture>(0);
	constexpr auto NormalTexture = static_cast<RE::BSTextureSet::Texture>(1);
	constexpr auto DisplacementTexture = static_cast<RE::BSTextureSet::Texture>(3);
	constexpr auto RmaosTexture = static_cast<RE::BSTextureSet::Texture>(5);

	Math::Texture ReadTexture(const RE::TESLandTexture* a_texture)
	{
		if (!a_texture)
			return {};
		return { a_texture->GetFormID(), a_texture->textureSet ? a_texture->textureSet->GetFormID() : 0u,
			static_cast<uint8_t>(a_texture->specularExponent), a_texture->shaderTextureIndex != 0 };
	}

	// TESDataHandler owns TXST forms. Borrow them only at use time and keep
	// their form IDs in deferred work so we never alter their Ni reference counts.
	RE::BGSTextureSet* ResolveTextureSet(uint32_t a_id)
	{
		if (!a_id)
			return nullptr;
		auto* textureSet = RE::TESForm::LookupByID<RE::BGSTextureSet>(a_id);
		return Util::GetSeasonalSwap(textureSet);
	}

	RE::BSGeometry* GetQuadGeometry(RE::TESObjectLAND* a_land, uint32_t a_quad)
	{
		auto* node = a_land->loadedData->mesh[a_quad];
		if (node == nullptr)
			return nullptr;
		const auto& children = node->GetChildren();
		return children.empty() ? nullptr : static_cast<RE::BSGeometry*>(children[0].get());
	}

	void ReadQuad(RE::TESObjectLAND* a_land, uint32_t a_quad, LandscapeSeams::Quad& a_out)
	{
		const auto& data = *a_land->loadedData;

		auto* base = data.defQuadTextures[a_quad];
		a_out.edge.slots[0] = ReadTexture(base != nullptr ? base : GetDefaultLandTexture());
		for (uint32_t layer = 0; layer + 1 < LandscapeSeams::EngineLayers; ++layer) {
			a_out.edge.slots[layer + 1] = ReadTexture(data.quadTextures[a_quad][layer]);
		}

		a_out.grid = std::make_unique<LandscapeSeams::WeightGrid>();
		auto& grid = *a_out.grid;
		for (uint32_t vertex = 0; vertex < LandscapeSeams::GridVertices; ++vertex) {
			int total = 0;
			for (uint32_t layer = 0; layer < LandscapeSeams::EngineLayers; ++layer) {
				total += static_cast<uint8_t>(data.percents[a_quad][vertex][layer]);
			}
			grid[0][vertex] = static_cast<uint8_t>(std::clamp(255 - total, 0, 255));
			for (uint32_t layer = 0; layer + 1 < LandscapeSeams::EngineLayers; ++layer) {
				grid[layer + 1][vertex] = a_out.edge.slots[layer + 1].id != 0 ? static_cast<uint8_t>(data.percents[a_quad][vertex][layer]) : uint8_t{ 0 };
			}
		}

		for (int y = 0; y <= GridMax; ++y) {
			for (int x = 0; x <= GridMax; ++x) {
				if (x != 0 && x != GridMax && y != 0 && y != GridMax)
					continue;
				for (uint32_t layer = 0; layer < LandscapeSeams::EngineLayers; ++layer) {
					a_out.edge.border[layer][PerimeterIndex(x, y)] = grid[layer][VertexIndex(x, y)];
				}
			}
		}
	}
}

void LandscapeSeams::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enabled"), "Enabled"), &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("enabled_tooltip"), "Blends landscape textures across quad borders. Turning this off restores the vanilla blend immediately."));

	int blendRadius = static_cast<int>(settings.BlendRadius);
	if (ImGui::SliderInt(T(TKEY("blend_radius"), "Blend Radius"), &blendRadius, 1, static_cast<int>(MaxBlendRadius), "%d", ImGuiSliderFlags_AlwaysClamp))
		settings.BlendRadius = static_cast<uint32_t>(blendRadius);
	if (ImGui::IsItemDeactivatedAfterEdit())
		rebuildRequested = true;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("blend_radius_tooltip"), "How far from a quad border the blend reaches, in landscape vertices (128 game units each)."));

	int extraLayers = static_cast<int>(settings.ExtraLayers);
	if (ImGui::SliderInt(T(TKEY("extra_layers"), "Extra Texture Layers"), &extraLayers, 0, static_cast<int>(MaxExtraLayers), "%d", ImGuiSliderFlags_AlwaysClamp))
		settings.ExtraLayers = static_cast<uint32_t>(extraLayers);
	if (ImGui::IsItemDeactivatedAfterEdit())
		rebuildRequested = true;
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextWrapped("%s", T(TKEY("extra_layers_tooltip"), "Textures a quad may borrow from its neighbours on top of its own six. Zero keeps the vanilla limit and only blends textures both quads already share."));

	uint32_t loadedCount = 0;
	uint32_t blendedCount = 0;
	uint32_t extraCount = 0;
	{
		const std::shared_lock lock(mutex);
		loadedCount = static_cast<uint32_t>(loadedQuads.size());
		for (const auto& entry : loadedQuads) {
			if (entry.second) {
				++blendedCount;
				if (entry.second->extras[0][0] != nullptr)
					++extraCount;
			}
		}
	}
	ImGui::Text("%s: %u", T(TKEY("loaded_quads"), "Loaded quads"), loadedCount);
	ImGui::Text("%s: %u", T(TKEY("blended_quads"), "Blended quads"), blendedCount);
	ImGui::Text("%s: %u", T(TKEY("extra_layer_quads"), "Quads using extra layers"), extraCount);
}

#undef I18N_KEY_PREFIX

void LandscapeSeams::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.BlendRadius = std::clamp(settings.BlendRadius, 1u, MaxBlendRadius);
	settings.ExtraLayers = std::min(settings.ExtraLayers, MaxExtraLayers);
	rebuildRequested = true;
}

void LandscapeSeams::SaveSettings(json& o_json)
{
	o_json = settings;
}

void LandscapeSeams::RestoreDefaultSettings()
{
	settings = {};
	rebuildRequested = true;
}

bool LandscapeSeams::IsBlended(RE::BSGeometry* a_geometry)
{
	if (!settings.Enabled)
		return false;

	const std::shared_lock lock(mutex);
	const auto loadedIt = loadedQuads.find(a_geometry);
	return loadedIt != loadedQuads.end() && loadedIt->second;
}

void LandscapeSeams::Bind(RE::BSGeometry* a_geometry)
{
	std::shared_ptr<Resources> resources;
	{
		const std::shared_lock lock(mutex);
		if (const auto loadedIt = loadedQuads.find(a_geometry); loadedIt != loadedQuads.end())
			resources = loadedIt->second;
	}

	std::array<ID3D11ShaderResourceView*, NumPSTextures> views{};
	if (resources) {
		views[0] = resources->weights.get();
		views[1] = resources->data.get();
		for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
			for (uint32_t texture = 0; texture < TexturesPerExtra; ++texture) {
				const auto& source = resources->extras[extra][texture];
				if (source != nullptr && source->rendererTexture != nullptr)
					views[2 + extra * TexturesPerExtra + texture] = source->rendererTexture->resourceView;
			}
		}
	}

	globals::d3d::context->PSSetShaderResources(FirstPSTexture, NumPSTextures, views.data());
}

std::shared_ptr<LandscapeSeams::Resources> LandscapeSeams::CreateResources(QuadKey a_key, const Quad& a_quad, const Math::Weights& a_weights) const
{
	const auto& selection = a_quad.plan->selection;
	auto resources = std::make_shared<Resources>();
	const auto& defaults = globals::game::graphicsState->GetRuntimeData();
	auto& truePBR = globals::features::truePBR;
	auto& terrainHelper = globals::features::terrainHelper;

	QuadData data{};
	data.Origin = { static_cast<float>(a_key.x) * QuadSize, static_cast<float>(a_key.y) * QuadSize };
	data.Flags = Math::FlagValid;
	data.ExtraCount = selection.extraCount;

	for (uint32_t extra = 0; extra < MaxExtraLayers; ++extra) {
		data.PBRParams[extra] = { 1.0f, 1.0f, 0.04f, 0.0f };
	}

	for (uint32_t extra = 0; extra < selection.extraCount; ++extra) {
		const auto& landTexture = selection.renderable[EngineLayers + extra];
		auto* textureSet = ResolveTextureSet(landTexture.setID);
		if (!textureSet)
			return nullptr;

		auto& layer = resources->extras[extra];
		textureSet->SetTexture(DiffuseTexture, layer[0]);
		textureSet->SetTexture(NormalTexture, layer[1]);

		if (a_quad.pbr) {
			if (const auto* pbrData = truePBR.GetPBRTextureSetData(textureSet)) {
				textureSet->SetTexture(RmaosTexture, layer[2]);
				textureSet->SetTexture(DisplacementTexture, layer[3]);

				const bool displacement = layer[3] != nullptr && layer[3] != defaults.defaultTextureBlack;
				data.Flags |= Math::LayerFlags(extra, true, displacement, pbrData->glintParameters.enabled, false);
				data.PBRParams[extra] = { pbrData->roughnessScale, pbrData->displacementScale, pbrData->specularLevel, 0.0f };
				data.GlintParams[extra] = {
					pbrData->glintParameters.screenSpaceScale,
					40.0f - pbrData->glintParameters.logMicrofacetDensity,
					pbrData->glintParameters.microfacetRoughness,
					pbrData->glintParameters.densityRandomization
				};
				if (layer[2] == nullptr)
					layer[2] = defaults.defaultTextureWhite;
			}
		} else {
			const float isSnow = landTexture.snow ? 1.0f : 0.0f;
			const float specPower = static_cast<float>(landTexture.specular);
			switch (extra) {
			case 0:
				data.IsSnow.x = isSnow;
				data.SpecPower.x = specPower;
				break;
			case 1:
				data.IsSnow.y = isSnow;
				data.SpecPower.y = specPower;
				break;
			case 2:
				data.IsSnow.z = isSnow;
				data.SpecPower.z = specPower;
				break;
			default:
				data.IsSnow.w = isSnow;
				data.SpecPower.w = specPower;
				break;
			}

			if (terrainHelper.loaded && terrainHelper.enabled && textureSet->GetTexturePath(DisplacementTexture) != nullptr) {
				textureSet->SetTexture(DisplacementTexture, layer[2]);
				if (layer[2] != nullptr && layer[2] != defaults.defaultTextureNormalMap)
					data.Flags |= Math::LayerFlags(extra, false, false, false, true);
			}
		}

		if (layer[0] == nullptr)
			layer[0] = defaults.defaultTextureBlack;
		if (layer[1] == nullptr)
			layer[1] = defaults.defaultTextureNormalMap;
	}

	constexpr uint32_t sliceCount = 3;
	constexpr uint32_t sliceBytes = GridVertices * 4;
	std::array<std::array<uint8_t, sliceBytes>, sliceCount> pixels{};
	for (uint32_t layer = 0; layer < MaxLayers; ++layer) {
		auto& slice = pixels[layer / 4];
		const uint32_t channel = layer % 4;
		for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
			slice[vertex * 4 + channel] = a_weights[layer][vertex];
		}
	}

	auto* device = globals::d3d::device;

	D3D11_TEXTURE2D_DESC textureDesc{};
	textureDesc.Width = GridSize;
	textureDesc.Height = GridSize;
	textureDesc.MipLevels = 1;
	textureDesc.ArraySize = sliceCount;
	textureDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	textureDesc.SampleDesc = { 1, 0 };
	textureDesc.Usage = D3D11_USAGE_IMMUTABLE;
	textureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

	std::array<D3D11_SUBRESOURCE_DATA, sliceCount> textureData{};
	for (uint32_t slice = 0; slice < sliceCount; ++slice) {
		textureData[slice].pSysMem = pixels[slice].data();
		textureData[slice].SysMemPitch = GridSize * 4;
	}

	winrt::com_ptr<ID3D11Texture2D> texture;
	if (FAILED(device->CreateTexture2D(&textureDesc, textureData.data(), texture.put())))
		return nullptr;
	Util::SetResourceName(texture.get(), "LandscapeSeams::Weights");

	D3D11_SHADER_RESOURCE_VIEW_DESC textureViewDesc{};
	textureViewDesc.Format = textureDesc.Format;
	textureViewDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
	textureViewDesc.Texture2DArray.MipLevels = 1;
	textureViewDesc.Texture2DArray.ArraySize = sliceCount;
	if (FAILED(device->CreateShaderResourceView(texture.get(), &textureViewDesc, resources->weights.put())))
		return nullptr;
	Util::SetResourceName(resources->weights.get(), "LandscapeSeams::Weights SRV");

	D3D11_BUFFER_DESC bufferDesc{};
	bufferDesc.ByteWidth = sizeof(QuadData);
	bufferDesc.Usage = D3D11_USAGE_IMMUTABLE;
	bufferDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	bufferDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	bufferDesc.StructureByteStride = sizeof(QuadData);

	D3D11_SUBRESOURCE_DATA bufferData{};
	bufferData.pSysMem = &data;

	winrt::com_ptr<ID3D11Buffer> buffer;
	if (FAILED(device->CreateBuffer(&bufferDesc, &bufferData, buffer.put())))
		return nullptr;
	Util::SetResourceName(buffer.get(), "LandscapeSeams::QuadData");

	D3D11_SHADER_RESOURCE_VIEW_DESC bufferViewDesc{};
	bufferViewDesc.Format = DXGI_FORMAT_UNKNOWN;
	bufferViewDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	bufferViewDesc.Buffer.NumElements = 1;
	if (FAILED(device->CreateShaderResourceView(buffer.get(), &bufferViewDesc, resources->data.put())))
		return nullptr;
	Util::SetResourceName(resources->data.get(), "LandscapeSeams::QuadData SRV");

	return resources;
}

void LandscapeSeams::TESObjectLAND_SetupMaterial(RE::TESObjectLAND* a_land)
{
	if (a_land == nullptr || a_land->loadedData == nullptr || a_land->parentCell == nullptr)
		return;

	auto* cell = a_land->parentCell;
	if (!cell->IsExteriorCell())
		return;

	const auto* coordinates = cell->GetCoordinates();
	const auto* worldSpace = cell->GetRuntimeData().worldSpace;
	if (coordinates == nullptr || worldSpace == nullptr)
		return;

	// The loader owns LAND and loadedData only for the duration of this hook.
	std::array<LoadedQuad, 4> loadedNow;
	size_t count = 0;
	const bool pbr = globals::features::truePBR.IsPBRLand(a_land);
	for (uint32_t quadIndex = 0; quadIndex < 4; ++quadIndex) {
		auto* geometry = GetQuadGeometry(a_land, quadIndex);
		if (!geometry)
			continue;
		auto& [key, quad] = loadedNow[count++];
		key = {
			worldSpace->GetFormID(),
			coordinates->cellX * 2 + static_cast<int32_t>(quadIndex & 1),
			coordinates->cellY * 2 + static_cast<int32_t>(quadIndex >> 1)
		};
		quad.geometry.reset(geometry);
		quad.pbr = pbr;
		ReadQuad(a_land, quadIndex, quad);
	}

	const std::lock_guard lock(incomingMutex);
	for (size_t i = 0; i < count; ++i)
		incoming.push_back(std::move(loadedNow[i]));
}

void LandscapeSeams::CollectChanges()
{
	{
		const std::lock_guard lock(incomingMutex);
		arrivals.swap(incoming);
	}
	if (arrivals.empty())
		return;

	// Swap out the old owners first. They stay alive until the corresponding
	// geometry entries have been removed, even for multiple loads of one key.
	for (auto& [key, quad] : arrivals)
		std::swap(quads[key], quad);

	std::vector<std::shared_ptr<Resources>> retired;
	retired.reserve(arrivals.size());
	{
		const std::unique_lock lock(mutex);
		for (const auto& [key, old] : arrivals) {
			if (old.geometry) {
				if (auto node = loadedQuads.extract(old.geometry.get()))
					retired.push_back(std::move(node.mapped()));
			}
			loadedQuads.try_emplace(quads.at(key).geometry.get());
		}
	}

	for (const auto& entry : arrivals) {
		Math::MarkAffected(entry.first, [&](QuadKey a_key, bool a_reselect) {
			const auto it = quads.find(a_key);
			if (it == quads.end() || !it->second.geometry)
				return;
			if (a_reselect)
				it->second.prepared = false;
			pending.insert(a_key);
		});
	}
	arrivals.clear();
}

Math::Neighbourhood LandscapeSeams::Neighbours(QuadKey a_key) const
{
	Math::Neighbourhood result;
	for (int dy = -1; dy <= 1; ++dy) {
		for (int dx = -1; dx <= 1; ++dx) {
			const auto it = quads.find(a_key.Offset(dx, dy));
			if (it == quads.end())
				continue;
			const auto& quad = it->second;
			const int index = 4 + dy * 3 + dx;
			result.edges[index] = &quad.edge;
			if (quad.prepared)
				result.live[index] = &quad.plan->selection;
		}
	}
	return result;
}

void LandscapeSeams::Sweep()
{
	std::vector<RE::NiPointer<RE::BSGeometry>> released;
	for (auto& [key, quad] : quads) {
		if (!quad.geometry || quad.geometry->GetRefCount() > 1)
			continue;

		released.push_back(std::move(quad.geometry));
		quad.grid.reset();
		quad.plan.reset();
		quad.prepared = false;
		pending.erase(key);
		// The border still contributes, but no longer restricts renderable slots.
		for (int dy = -1; dy <= 1; ++dy) {
			for (int dx = -1; dx <= 1; ++dx) {
				const auto it = quads.find(key.Offset(dx, dy));
				if (it != quads.end() && it->second.geometry)
					pending.insert(it->first);
			}
		}
	}
	if (released.empty())
		return;

	// Keep exactly the unloaded ring touching live geometry in each world.
	// The last unload in a world therefore removes that world's entire cache.
	for (auto it = quads.begin(); it != quads.end();) {
		if (!it->second.geometry) {
			bool touching = false;
			for (int dy = -1; dy <= 1 && !touching; ++dy) {
				for (int dx = -1; dx <= 1; ++dx) {
					const auto other = quads.find(it->first.Offset(dx, dy));
					if (other != quads.end() && other->second.geometry) {
						touching = true;
						break;
					}
				}
			}
			if (!touching) {
				it = quads.erase(it);
				continue;
			}
		}
		++it;
	}

	std::vector<std::shared_ptr<Resources>> retired;
	retired.reserve(released.size());
	const std::unique_lock lock(mutex);
	for (const auto& geometry : released) {
		if (auto node = loadedQuads.extract(geometry.get()))
			retired.push_back(std::move(node.mapped()));
	}
}

void LandscapeSeams::Prepass()
{
	static Util::FrameChecker frameChecker;
	if (!frameChecker.IsNewFrame())
		return;

	CollectChanges();
	if (rebuildRequested.exchange(false)) {
		for (auto& [key, quad] : quads) {
			if (quad.geometry) {
				quad.prepared = false;
				pending.insert(key);
			}
		}
	}
	if (pending.empty() || !settings.Enabled || !globals::d3d::device)
		return;

	const auto eye = Util::GetEyePosition();
	auto* player = RE::PlayerCharacter::GetSingleton();
	const auto* world = player ? player->GetWorldspace() : nullptr;
	std::array<std::shared_ptr<Resources>, Math::FrameBudget> built;
	const auto needsSelection = [&](QuadKey a_key) {
		const auto it = quads.find(a_key);
		return it != quads.end() && it->second.geometry && !it->second.prepared;
	};
	const auto prepare = [&](QuadKey a_key) {
		auto& quad = quads.at(a_key);
		if (!quad.plan)
			quad.plan = std::make_unique<Math::Plan>();
		const auto eligible = [&](Math::Texture a_texture) {
			const auto* set = ResolveTextureSet(a_texture.setID);
			return set && (quad.pbr || !globals::features::truePBR.IsPBRTextureSet(set));
		};
		Math::Prepare(Neighbours(a_key), settings.BlendRadius, settings.ExtraLayers, eligible, *quad.plan, scratch);
		quad.prepared = true;
	};
	const auto finish = [&](QuadKey a_key, size_t a_index) {
		const auto& quad = quads.at(a_key);
		if (quad.plan->selection.active) {
			Math::Weights weights;
			Math::Finish(*quad.plan, Neighbours(a_key), *quad.grid, scratch, weights);
			built[a_index] = CreateResources(a_key, quad, weights);
		}
	};
	Math::Drain(pending, world ? world->GetFormID() : 0u, eye.x, eye.y, batch, needsSelection, prepare, finish);

	// No producer can replace a quad mid-batch. Release old resources after
	// the single publication lock, including when a seam becomes inactive.
	const std::unique_lock lock(mutex);
	for (size_t i = 0; i < batch.size(); ++i) {
		const auto it = loadedQuads.find(quads.at(batch[i]).geometry.get());
		if (it != loadedQuads.end())
			it->second.swap(built[i]);
	}
}

void LandscapeSeams::Reset()
{
	CollectChanges();
	Sweep();
}

struct LandscapeSeams::Hooks
{
	struct TESObjectLAND_SetupMaterial
	{
		static bool thunk(RE::TESObjectLAND* a_land)
		{
			const bool result = func(a_land);
			if (result)
				globals::features::landscapeSeams.TESObjectLAND_SetupMaterial(a_land);
			return result;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShaderProperty_GetRenderPasses
	{
		static RE::BSShaderProperty::RenderPassArray* thunk(RE::BSLightingShaderProperty* a_property, RE::BSGeometry* a_geometry, std::uint32_t a_renderFlags, RE::BSShaderAccumulator* a_accumulator)
		{
			auto* renderPasses = func(a_property, a_geometry, a_renderFlags, a_accumulator);
			if (renderPasses == nullptr || !a_property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kMultiTextureLandscape))
				return renderPasses;

			const bool blended = globals::features::landscapeSeams.IsBlended(a_geometry);

			for (auto* pass = renderPasses->head; pass != nullptr; pass = pass->next) {
				if (pass->shader->shaderType.get() != RE::BSShader::Type::Lighting)
					continue;

				auto technique = pass->passEnum - LightingTechniqueStart;
				const auto type = static_cast<SIE::ShaderCache::LightingShaderTechniques>((technique >> 24) & 0x3F);
				if (type != SIE::ShaderCache::LightingShaderTechniques::MTLand && type != SIE::ShaderCache::LightingShaderTechniques::MTLandLODBlend)
					continue;

				if (blended)
					technique |= SeamsFlag;
				else
					technique &= ~SeamsFlag;
				pass->passEnum = technique + LightingTechniqueStart;
			}

			return renderPasses;
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSLightingShader_SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, uint32_t a_renderFlags)
		{
			if (a_pass != nullptr && ((a_pass->passEnum - LightingTechniqueStart) & SeamsFlag) != 0)
				globals::features::landscapeSeams.Bind(a_pass->geometry);
			func(a_shader, a_pass, a_renderFlags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	static void Install()
	{
		stl::detour_thunk<TESObjectLAND_SetupMaterial>(REL::RelocationID(18368, 18791));
		stl::write_vfunc<0x2A, BSLightingShaderProperty_GetRenderPasses>(RE::VTABLE_BSLightingShaderProperty[0]);
		stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
	}
};

void LandscapeSeams::PostPostLoad()
{
	if (!globals::features::truePBR.loaded) {
		loaded = false;
		failedLoadedMessage = "True PBR is not loaded, landscape seam blending is disabled.";
		logger::warn("[Landscape Seams] {}", failedLoadedMessage);
		return;
	}

	Hooks::Install();
	logger::info("[Landscape Seams] Installed hooks");
}

void LandscapeSeams::GenerateShaderPermutations(RE::BSShader* a_shader)
{
	if (!IsRenderable() || !globals::features::truePBR.loaded || a_shader->shaderType.get() != RE::BSShader::Type::Lighting)
		return;

	auto state = globals::state;
	auto shaderCache = globals::shaderCache;
	for (const auto& entry : a_shader->pixelShaders) {
		const auto type = SIE::ShaderCache::GetLightingTechnique(entry->id);
		if (type != SIE::ShaderCache::LightingShaderTechniques::MTLand && type != SIE::ShaderCache::LightingShaderTechniques::MTLandLODBlend)
			continue;

		auto vertexShaderDescriptor = entry->id;
		auto pixelShaderDescriptor = entry->id | SeamsFlag;
		state->ModifyShaderLookup(*a_shader, vertexShaderDescriptor, pixelShaderDescriptor);
		std::ignore = shaderCache->GetPixelShader(*a_shader, pixelShaderDescriptor, true);
		state->ModifyShaderLookup(*a_shader, vertexShaderDescriptor, pixelShaderDescriptor, true);
		std::ignore = shaderCache->GetPixelShader(*a_shader, pixelShaderDescriptor, true);
	}
}
