#include "InteriorSun.h"
#include "InteriorSunOpenings.h"
#include "InteriorSun/WindowColor.h"
#include "ShadowOptimizations.h"

#include "Buffer.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/ExternalEmittance.h"
#include "Utils/FileSystem.h"
#include "Utils/Game.h"

#define I18N_KEY_PREFIX "feature.interior_sun."

namespace
{
	constexpr UINT kReceiverSlot = 47;
	constexpr UINT kCasterSlot = 69;
	constexpr size_t kCascadeCount = 3;
	constexpr wchar_t kShader[] = L"Data\\Shaders\\InteriorSun\\WindowShadow.hlsl";
	constexpr wchar_t kUtilityShader[] = L"Data\\Shaders\\Utility.hlsl";
	constexpr auto kRescanInterval = std::chrono::seconds(2);

	struct Pane
	{
		RE::NiPointer<RE::BSGeometry> geometry;
		RE::NiSourceTexturePtr mask;
		bool transmitOnly{};
		RE::NiSourceTexturePtr diffuse;
		bool mapped{};
		std::optional<bool> colored;
	};

	struct LoadedReference
	{
		RE::NiPointer<RE::NiAVObject> root;
		std::vector<Pane> panes;
		std::vector<RE::NiPointer<RE::BSGeometry>> shell;
		bool seen{};
	};

	struct WindowTextureRule : InteriorSunWindows::Rule
	{
		RE::NiSourceTexturePtr mask;
	};

	struct PaneConstants
	{
		float alphaReference;
		uint32_t transmitOnly;
		float saturation;
		uint32_t mapped;
		DirectX::XMFLOAT4X4 worldViewProj;
		float4 uvTransform;
		float4 materialColor;
	};
	static_assert(sizeof(PaneConstants) == 112);

	struct Cascade
	{
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		UINT width{}, height{};
		bool written{};
		bool detectOpenings{};
		InteriorSunOpenings::Projection openings;
	};

	struct Pipeline
	{
		winrt::com_ptr<ID3DBlob> bytecode;
		winrt::com_ptr<ID3D11VertexShader> paneVS, fullscreenVS;
		winrt::com_ptr<ID3D11PixelShader> panePS, initializePS, opaquePS;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		winrt::com_ptr<ID3D11BlendState> furthestPane;
		winrt::com_ptr<ID3D11DepthStencilState> writeDepth;
		std::array<winrt::com_ptr<ID3D11SamplerState>, 4> samplers;
		std::unique_ptr<ConstantBuffer> constants;
		std::unordered_map<UINT, winrt::com_ptr<ID3D11InputLayout>> layouts;
		std::array<std::unordered_map<uint32_t, winrt::com_ptr<ID3D11PixelShader>>, 2> utilityCasters;

		bool Initialize();
		ID3D11InputLayout* Layout(UINT uvOffset);
		ID3D11PixelShader* UtilityCaster(uint32_t descriptor, bool opaque);
	};

	struct WindowState
	{
		std::unordered_map<std::string, WindowTextureRule> masks;
		std::vector<Pane> panes;
		std::vector<Pane> candidates;
		std::vector<Pane> colored;
		std::unordered_set<const RE::BSGeometry*> translucent;
		InteriorSunWindows::ColorClassifier classifier;
		InteriorSunWindows::ColorMap colorMap;
		bool colorFailed{}, colorPending{}, colorBound{}, colorCamera{};
		bool collectColor{};
		std::unordered_map<RE::FormID, LoadedReference> references;
		std::unordered_set<const RE::BSGeometry*> geometries;
		std::array<Cascade, kCascadeCount> cascades;
		Cascade volumetricCasterEntry;
		Cascade mergedEntry;
		InteriorSunOpenings::Detector detector;
		float3 shellMin{}, shellMax{};
		std::unique_ptr<InteriorSunOpenings::ShadowMapPreview> preview;
		RE::TESObjectCELL* cell{};
		std::chrono::steady_clock::time_point nextScan{};
		Pipeline pipeline;
		bool collectingShell{}, detectionFailed{};
		bool failed{}, receiverBound{}, casterBound{};
		UINT target{}, slice{};
		Cascade* current{};
		winrt::com_ptr<ID3D11PixelShader> savedPS;
		winrt::com_ptr<ID3D11ShaderResourceView> savedCasterSlot;
		ID3D11PixelShader* overridePS{};
	};
	WindowState windows;
	thread_local bool shadowPhase = false;

	void RefreshCascades()
	{
		auto& cache = globals::features::shadowOptimizations;
		if (cache.loaded)
			cache.ForceRefreshCascades(ShadowOptimizations::InvalidationReason::SettingsChanged);
	}

	const WindowTextureRule* FindTextureRule(const char* path)
	{
		if (!path || !*path)
			return nullptr;
		thread_local std::map<std::string, const WindowTextureRule*, std::less<>> cache;
		if (const auto cached = cache.find(path); cached != cache.end())
			return cached->second;
		const auto it = InteriorSunWindows::FindRule(windows.masks, path);
		const auto* rule = it != windows.masks.end() ? &it->second : nullptr;
		cache.emplace(path, rule);
		return rule;
	}

	const WindowTextureRule* FindWindowTexture(RE::BSShaderMaterial* material, RE::NiSourceTexture*& diffuse)
	{
		const char* path{};
		if (material->GetType() == RE::BSShaderMaterial::Type::kLighting) {
			auto lighting = static_cast<RE::BSLightingShaderMaterialBase*>(material);
			diffuse = lighting->diffuseTexture.get();
			path = lighting->textureSet ? lighting->textureSet->GetTexturePath(RE::BSTextureSet::Texture::kDiffuse) : nullptr;
		} else if (material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
			auto effect = static_cast<RE::BSEffectShaderMaterial*>(material);
			diffuse = effect->sourceTexture.get();
			path = effect->sourceTexturePath.c_str();
		}
		if (windows.masks.empty())
			return nullptr;
		for (const char* candidate : { diffuse ? diffuse->name.c_str() : nullptr, path }) {
			if (const auto* rule = FindTextureRule(candidate)) {
				return rule;
			}
		}
		return nullptr;
	}

	std::string MeshPath(RE::TESObjectREFR* ref)
	{
		auto* base = ref ? ref->GetBaseObject() : nullptr;
		auto* model = base ? base->As<RE::TESModel>() : nullptr;
		const auto* path = model ? model->GetModel() : nullptr;
		return path ? InteriorSunWindows::NormalizePath(path, "meshes/") : std::string{};
	}

	struct BSLightingShaderProperty_SetupGeometry
	{
		static bool thunk(RE::BSLightingShaderProperty* property, RE::BSGeometry* geometry)
		{
			ExternalEmittance::RecordOwnEmit(*property, geometry);
			return func(property, geometry);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void CollectPanes(RE::TESObjectCELL* cell, bool detectOpenings, bool collectColor, bool interior)
	{
		std::vector<Pane> panes;
		std::vector<InteriorSunOpenings::ShellShape> shell;
		float3 shellMin{ FLT_MAX }, shellMax{ -FLT_MAX };
		std::unordered_set<const RE::BSGeometry*> geometries;
		windows.candidates.clear();
		windows.colorPending = collectColor;
		const bool rebuild = windows.cell != cell || windows.collectingShell != detectOpenings || windows.collectColor != collectColor;
		windows.collectColor = collectColor;
		if (rebuild) {
			windows.references.clear();
			windows.collectingShell = detectOpenings;
			windows.detectionFailed = false;
			if (!detectOpenings)
				windows.detector = {};
		}
		cell->ForEachReference([&](RE::TESObjectREFR* ref) {
			auto* base = ref->GetBaseObject();
			const bool isStatic = base && base->Is(RE::FormType::Static, RE::FormType::StaticCollection);
			if (!interior && !isStatic)
				return RE::BSContainer::ForEachResult::kContinue;
			auto root = ref->Get3D();
			if (!root || ref->IsDisabled())
				return RE::BSContainer::ForEachResult::kContinue;
			auto& reference = windows.references[ref->GetFormID()];
			reference.seen = true;
			if (reference.root.get() != root) {
				reference.root.reset(root);
				reference.panes.clear();
				reference.shell.clear();
				const bool structural = detectOpenings && isStatic;
				std::optional<std::string> meshPath;
				RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* geometry) {
					auto& data = geometry->GetGeometryRuntimeData();
					auto property = data.shaderProperty.get();
					if (data.skinInstance || !geometry->AsTriShape() || !property || !property->material)
						return RE::BSVisit::BSVisitControl::kContinue;
					if ((!windows.masks.empty() || (collectColor && isStatic)) && data.vertexDesc.HasFlag(RE::BSGraphics::Vertex::VF_UV)) {
						RE::NiSourceTexture* diffuse{};
						const auto* rule = FindWindowTexture(property->material, diffuse);
						if (rule && !meshPath)
							meshPath = MeshPath(ref);
						const bool mapped = rule && rule->Matches(*meshPath);
						if (mapped && interior) {
							auto* mask = rule->maskFile.empty() ? diffuse : rule->mask.get();
							if (mask)
								reference.panes.push_back({ RE::NiPointer<RE::BSGeometry>(geometry), RE::NiSourceTexturePtr(mask),
									rule->transmitOnly, RE::NiSourceTexturePtr(diffuse), true, rule->colored });
						} else if (collectColor && diffuse && (!rule || mapped) && isStatic) {
							// Unmapped translucent casters never initialize the interior
							// opening mask, which would close the rest of the cell.
							const bool blended = data.alphaProperty && data.alphaProperty->GetAlphaBlending();
							const bool caster = property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows);
							const auto* path = diffuse->name.c_str();
							const auto name = InteriorSunWindows::NormalizePath(path ? path : "", "");
							const bool glass = name.contains("stglass") || ((blended || name.contains("stained")) &&
								(name.contains("glass") || name.contains("window")));
							if (mapped || glass || (blended && caster))
								reference.panes.push_back({ RE::NiPointer<RE::BSGeometry>(geometry), RE::NiSourceTexturePtr(diffuse),
									true, RE::NiSourceTexturePtr(diffuse), false, mapped ? rule->colored : std::nullopt });
						}
					}
					if (structural && property->material->GetType() == RE::BSShaderMaterial::Type::kLighting &&
						property->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kCastShadows) && geometry->worldBound.radius > 0 &&
						(!data.alphaProperty || !data.alphaProperty->GetAlphaBlending() || data.alphaProperty->GetAlphaTesting()))
						reference.shell.emplace_back(geometry);
					return RE::BSVisit::BSVisitControl::kContinue;
				});
			}
			for (const auto& geometry : reference.shell)
				if (geometry->GetGeometryRuntimeData().rendererData && !geometry->GetAppCulled()) {
					shell.push_back({ geometry, geometry->world });
					const auto& bound = geometry->worldBound;
					const float3 center{ bound.center.x, bound.center.y, bound.center.z };
					shellMin = float3::Min(shellMin, center - float3(bound.radius));
					shellMax = float3::Max(shellMax, center + float3(bound.radius));
				}
			for (const auto& pane : reference.panes) {
				if (pane.mapped) {
					if (!geometries.insert(pane.geometry.get()).second)
						continue;
					panes.push_back(pane);
				}
				if (collectColor && pane.diffuse && pane.colored.value_or(true) && !pane.geometry->GetAppCulled())
					windows.candidates.push_back(pane);
			}
			return RE::BSContainer::ForEachResult::kContinue;
		});
		std::erase_if(windows.references, [](const auto& pair) { return !pair.second.seen; });
		for (auto& [id, reference] : windows.references)
			reference.seen = false;
		if ((rebuild && interior) || geometries != windows.geometries) {
			RefreshCascades();
			logger::info("[Interior Sun] Cell {:08X}: {} mapped window shapes", cell->GetFormID(), panes.size());
		}
		windows.shellMin = shellMin;
		windows.shellMax = shellMax;
		windows.detector.SetShell(std::move(shell));
		windows.cell = cell;
		windows.panes = std::move(panes);
		windows.geometries = std::move(geometries);
		windows.nextScan = std::chrono::steady_clock::now() + kRescanInterval;
	}

	void DisableColor(const std::exception& error)
	{
		logger::warn("[Interior Sun] Colored transmittance unavailable: {}", error.what());
		windows.colorFailed = true;
		windows.colorMap = {};
		windows.classifier = {};
		windows.translucent.clear();
		windows.colored.clear();
		RefreshCascades();
	}

	void PrepareColor()
	{
		try {
			windows.colorPending = false;
			windows.colored.clear();
			std::unordered_set<const RE::BSGeometry*> translucent;
			for (const auto& pane : windows.candidates) {
				auto* texture = pane.diffuse->rendererTexture;
				if (!texture || !texture->resourceView || !pane.geometry->GetGeometryRuntimeData().rendererData)
					continue;
				auto colored = pane.colored;
				const auto* property = pane.geometry->GetGeometryRuntimeData().shaderProperty.get();
				if (!property || !property->material)
					continue;
				if (!colored.has_value() && property->material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
					const auto& c = static_cast<RE::BSEffectShaderMaterial*>(property->material)->baseColor;
					if (std::max({ c.red, c.green, c.blue }) - std::min({ c.red, c.green, c.blue }) > 0.06f)
						colored = true;
				}
				if (!colored.has_value())
					colored = windows.classifier.Check(texture->resourceView);
				if (!colored.has_value()) {
					windows.colorPending = true;
					continue;
				}
				if (*colored && (pane.mapped || translucent.insert(pane.geometry.get()).second))
					windows.colored.push_back(pane);
			}
			if (translucent != windows.translucent) {
				windows.translucent = std::move(translucent);
				RefreshCascades();
			}
			if (windows.colored.empty())
				windows.colorMap = {};
			else if (!windows.colorMap.texture && !windows.colorMap.Initialize(kShader))
				throw std::runtime_error("TransmittancePS unavailable");
		} catch (const std::exception& error) {
			DisableColor(error);
		}
	}

	bool Pipeline::Initialize()
	{
		auto device = globals::d3d::device;
		bytecode = Util::PrecompileShader(kShader, {}, "vs_5_0", "PaneVS");
		if (!bytecode)
			return false;
		DX::ThrowIfFailed(device->CreateVertexShader(bytecode->GetBufferPointer(), bytecode->GetBufferSize(), nullptr, paneVS.put()));
		Util::SetResourceName(paneVS.get(), "InteriorSun::Pane VS");
		fullscreenVS.attach(static_cast<ID3D11VertexShader*>(Util::CompileShader(kShader, {}, "vs_5_0", "FullscreenVS")));
		const std::vector<std::pair<const char*, const char*>> paneDefines{
			{ "INTERIOR_WINDOW_PANE", "1" }, { "RENDER_SHADOWMAP", "1" }, { "TEXTURE", "1" }, { "ALPHA_TEST", "1" },
			{ "SHADOWFILTER", "0" }, { "SHADOWSPLITCOUNT", "3" }
		};
		panePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kUtilityShader, paneDefines, "ps_5_0")));
		initializePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kShader, {}, "ps_5_0", "InitializeDepthPS")));
		opaquePS.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kShader, { { "RENDER_SHADOWMAP", "1" } }, "ps_5_0", "OpaqueCasterPS")));
		if (!fullscreenVS || !panePS || !initializePS || !opaquePS)
			return false;
		Util::SetResourceName(fullscreenVS.get(), "InteriorSun::Fullscreen VS");
		Util::SetResourceName(panePS.get(), "InteriorSun::Pane PS");
		Util::SetResourceName(initializePS.get(), "InteriorSun::InitializeDepth PS");
		Util::SetResourceName(opaquePS.get(), "InteriorSun::OpaqueCaster PS");

		D3D11_RASTERIZER_DESC rs{};
		rs.FillMode = D3D11_FILL_SOLID;
		// Only the sun-facing side admits light into the room.
		rs.CullMode = D3D11_CULL_BACK;
		rs.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rs, raster.put()));
		Util::SetResourceName(raster.get(), "InteriorSun::WindowRaster");
		D3D11_BLEND_DESC blend{};
		auto& rt = blend.RenderTarget[0];
		rt.BlendEnable = true;
		rt.SrcBlend = rt.DestBlend = rt.SrcBlendAlpha = rt.DestBlendAlpha = D3D11_BLEND_ONE;
		rt.BlendOp = rt.BlendOpAlpha = D3D11_BLEND_OP_MAX;
		rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED;
		DX::ThrowIfFailed(device->CreateBlendState(&blend, furthestPane.put()));
		Util::SetResourceName(furthestPane.get(), "InteriorSun::FurthestPane");
		D3D11_DEPTH_STENCIL_DESC depth{};
		depth.DepthEnable = true;
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
		depth.DepthFunc = D3D11_COMPARISON_ALWAYS;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&depth, writeDepth.put()));
		Util::SetResourceName(writeDepth.get(), "InteriorSun::WriteWindowDepth");
		D3D11_SAMPLER_DESC sampling{};
		sampling.Filter = D3D11_FILTER_ANISOTROPIC;
		sampling.MaxAnisotropy = D3D11_MAX_MAXANISOTROPY;
		sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sampling.MaxLOD = D3D11_FLOAT32_MAX;
		for (UINT mode = 0; mode < samplers.size(); ++mode) {
			sampling.AddressU = (mode & 2) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			sampling.AddressV = (mode & 1) ? D3D11_TEXTURE_ADDRESS_WRAP : D3D11_TEXTURE_ADDRESS_CLAMP;
			DX::ThrowIfFailed(device->CreateSamplerState(&sampling, samplers[mode].put()));
			Util::SetResourceName(samplers[mode].get(), "InteriorSun::WindowSampler %u", mode);
		}
		constants = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PaneConstants>(), "InteriorSun::PaneConstants");
		return true;
	}

	ID3D11InputLayout* Pipeline::Layout(UINT uvOffset)
	{
		auto [it, inserted] = layouts.try_emplace(uvOffset);
		if (inserted) {
			D3D11_INPUT_ELEMENT_DESC elements[]{
				{ "POSITION", 0, uvOffset < 16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
				{ "TEXCOORD", 0, DXGI_FORMAT_R16G16_FLOAT, 0, uvOffset, D3D11_INPUT_PER_VERTEX_DATA, 0 }
			};
			DX::ThrowIfFailed(globals::d3d::device->CreateInputLayout(elements, ARRAYSIZE(elements), bytecode->GetBufferPointer(), bytecode->GetBufferSize(), it->second.put()));
			Util::SetResourceName(it->second.get(), "InteriorSun::WindowLayout");
		}
		return it->second.get();
	}

	ID3D11PixelShader* Pipeline::UtilityCaster(uint32_t descriptor, bool opaque)
	{
		auto [it, inserted] = utilityCasters[opaque].try_emplace(descriptor);
		if (inserted) {
			auto defines = SIE::ShaderCache::GetUtilityDefines(descriptor);
			defines.emplace_back("INTERIOR_WINDOW_CASTER", "1");
			try {
				it->second.attach(static_cast<ID3D11PixelShader*>(Util::CompileShader(kUtilityShader, defines, "ps_5_0", opaque ? "ClipWindowCaster" : "main")));
				Util::SetResourceName(it->second.get(), "InteriorSun::UtilityCaster %08X PS", descriptor);
			} catch (const std::exception& e) {
				logger::error("[Interior Sun] Could not create caster {:08X}: {}", descriptor, e.what());
			}
		}
		return it->second.get();
	}

	void SizeCascade(Cascade& cascade, UINT width, UINT height)
	{
		if (cascade.width == width && cascade.height == height && cascade.srv)
			return;
		auto device = globals::d3d::device;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = width;
		desc.Height = height;
		desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
		desc.Format = DXGI_FORMAT_R32_FLOAT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
		winrt::com_ptr<ID3D11Texture2D> texture;
		DX::ThrowIfFailed(device->CreateTexture2D(&desc, nullptr, texture.put()));
		Util::SetResourceName(texture.get(), "InteriorSun::WindowEntry");
		Cascade sized;
		DX::ThrowIfFailed(device->CreateRenderTargetView(texture.get(), nullptr, sized.rtv.put()));
		DX::ThrowIfFailed(device->CreateShaderResourceView(texture.get(), nullptr, sized.srv.put()));
		Util::SetResourceName(sized.rtv.get(), "InteriorSun::WindowEntry RTV");
		Util::SetResourceName(sized.srv.get(), "InteriorSun::WindowEntry SRV");
		sized.width = width;
		sized.height = height;
		cascade = std::move(sized);
	}

	bool DrawPane(const Pane& pane, const float4x4& viewProj, const RE::NiPoint3& adjust, bool colored = false)
	{
		auto geometry = pane.geometry.get();
		auto& data = geometry->GetGeometryRuntimeData();
		auto mesh = data.rendererData;
		auto source = pane.mask->rendererTexture;
		if (!mesh || !mesh->vertexBuffer || !mesh->indexBuffer || !source || !source->resourceView || !data.shaderProperty || !data.shaderProperty->material)
			return false;
		auto& pipeline = windows.pipeline;
		auto context = globals::d3d::context;
		const auto count = geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount * 3u;
		const auto uvOffset = data.vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
		const UINT stride = UINT(std::bit_cast<uint64_t>(data.vertexDesc) & 0xfu) * sizeof(float);
		if (!count || uvOffset < 8 || uvOffset + sizeof(uint32_t) > stride)
			return false;
		auto transform = geometry->world;
		transform.translate -= adjust;
		PaneConstants cb{};
		DirectX::XMStoreFloat4x4(&cb.worldViewProj, InteriorSunOpenings::WorldMatrix(transform) * DirectX::XMLoadFloat4x4(&viewProj));
		auto material = data.shaderProperty->material;
		cb.uvTransform = float4{ material->texCoordScale[0].x, material->texCoordScale[0].y, material->texCoordOffset[0].x, material->texCoordOffset[0].y };
		cb.alphaReference = data.alphaProperty && data.alphaProperty->GetAlphaTesting() ? data.alphaProperty->alphaThreshold / 255.0f : 0.5f;
		cb.transmitOnly = pane.transmitOnly;
		if (colored) {
			auto* diffuse = pane.diffuse->rendererTexture;
			if (!diffuse || !diffuse->resourceView)
				return false;
			context->PSSetShaderResources(1, 1, &diffuse->resourceView);
			cb.mapped = pane.mapped;
			cb.saturation = globals::features::interiorSun.settings.ColoredShadowSaturation;
			if (material->GetType() == RE::BSShaderMaterial::Type::kEffect) {
				const auto& c = static_cast<RE::BSEffectShaderMaterial*>(material)->baseColor;
				cb.materialColor = { c.red, c.green, c.blue, c.alpha };
			} else {
				cb.materialColor = { 1, 1, 1, static_cast<RE::BSLightingShaderMaterialBase*>(material)->materialAlpha };
			}
		}
		pipeline.constants->Update(cb);
		context->IASetInputLayout(pipeline.Layout(uvOffset));
		auto* vertices = reinterpret_cast<ID3D11Buffer*>(mesh->vertexBuffer);
		const UINT offset = 0;
		context->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
		context->IASetIndexBuffer(reinterpret_cast<ID3D11Buffer*>(mesh->indexBuffer), DXGI_FORMAT_R16_UINT, 0);
		auto mask = source->resourceView;
		const auto mode = material->GetType() == RE::BSShaderMaterial::Type::kEffect ?
		                      UINT(static_cast<RE::BSEffectShaderMaterial*>(material)->effectClampMode.get()) :
		                      UINT(static_cast<RE::BSLightingShaderMaterialBase*>(material)->textureClampMode);
		auto sampler = pipeline.samplers[mode & 3u].get();
		context->PSSetSamplers(0, 1, &sampler);
		context->PSSetShaderResources(0, 1, &mask);
		context->DrawIndexed(count, 0, 0);
		return true;
	}

	void UnbindReceivers()
	{
		if (std::exchange(windows.colorBound, false)) {
			ID3D11ShaderResourceView* none = nullptr;
			globals::d3d::context->PSSetShaderResources(46, 1, &none);
		}
		if (!windows.receiverBound)
			return;
		ID3D11ShaderResourceView* none[kCascadeCount]{};
		globals::d3d::context->PSSetShaderResources(kReceiverSlot, UINT(kCascadeCount), none);
		windows.receiverBound = false;
	}

	void UnbindCaster()
	{
		if (!windows.casterBound)
			return;
		auto context = globals::d3d::context;
		auto previous = windows.savedCasterSlot.get();
		context->PSSetShaderResources(kCasterSlot, 1, &previous);
		windows.savedCasterSlot = nullptr;
		winrt::com_ptr<ID3D11PixelShader> bound;
		context->PSGetShader(bound.put(), nullptr, nullptr);
		if (windows.overridePS && bound.get() == windows.overridePS)
			context->PSSetShader(windows.savedPS.get(), nullptr, 0);
		windows.overridePS = nullptr;
		windows.savedPS = nullptr;
		windows.casterBound = false;
	}

	bool IsCurrentTarget()
	{
		if (!windows.current && !windows.colorCamera)
			return false;
		const auto& state = globals::game::shadowState->GetRuntimeData();
		return state.depthStencil == windows.target && state.depthStencilSlice == windows.slice;
	}

	bool Rasterize(Cascade& cascade, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust, ID3D11DepthStencilView* dsv)
	{
		TracyD3D11Zone(globals::state->tracyCtx, "InteriorSun::WindowShadow");
		auto context = globals::d3d::context;
		auto& pipeline = windows.pipeline;
		InteriorSunOpenings::GraphicsScope scope(context);
		D3D11_VIEWPORT viewport{ eye.viewPort[0] * cascade.width, (1.0f - eye.viewPort[2]) * cascade.height,
			(eye.viewPort[1] - eye.viewPort[0]) * cascade.width, (eye.viewPort[2] - eye.viewPort[3]) * cascade.height, 0.0f, 1.0f };
		if (viewport.Width <= 0 || viewport.Height <= 0)
			return false;
		context->RSSetViewports(1, &viewport);
		context->RSSetState(pipeline.raster.get());
		context->GSSetShader(nullptr, nullptr, 0);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		const float clear[4]{};
		context->ClearRenderTargetView(cascade.rtv.get(), clear);
		auto rtv = cascade.rtv.get();
		context->OMSetRenderTargets(1, &rtv, nullptr);
		context->OMSetBlendState(pipeline.furthestPane.get(), nullptr, UINT_MAX);
		context->VSSetShader(pipeline.paneVS.get(), nullptr, 0);
		context->PSSetShader(pipeline.panePS.get(), nullptr, 0);
		auto cb = pipeline.constants->CB();
		context->VSSetConstantBuffers(0, 1, &cb);
		constexpr UINT alphaReferenceSlot = 11;
		context->PSSetConstantBuffers(alphaReferenceSlot, 1, &cb);
		bool drew = false;
		for (auto& pane : windows.panes)
			drew |= DrawPane(pane, eye.viewProjMat, adjust);
		// The volumetric pass intersects both depth maps, so only the main map should impose the pane's alpha.
		if (cascade.detectOpenings || !drew || !dsv)
			return drew || cascade.detectOpenings;

		context->OMSetRenderTargets(0, nullptr, dsv);
		context->OMSetDepthStencilState(pipeline.writeDepth.get(), 0);
		context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
		context->IASetInputLayout(nullptr);
		context->VSSetShader(pipeline.fullscreenVS.get(), nullptr, 0);
		context->PSSetShader(pipeline.initializePS.get(), nullptr, 0);
		auto entry = cascade.srv.get();
		context->PSSetShaderResources(0, 1, &entry);
		context->Draw(3, 0);
		return true;
	}

	bool DrawCascade(UINT index, UINT target, UINT slice, const RE::BSGraphics::ViewData& eye, const RE::NiPoint3& adjust)
	{
		auto& targets = globals::game::renderer->GetDepthStencilData().depthStencils;
		if (target >= RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL || slice >= std::size(targets[target].views) || !targets[target].texture)
			return false;
		winrt::com_ptr<ID3D11DepthStencilView> dsv;
		globals::d3d::context->OMGetRenderTargets(0, nullptr, dsv.put());
		if (!dsv || dsv.get() != targets[target].views[slice])
			return false;
		D3D11_TEXTURE2D_DESC desc;
		targets[target].texture->GetDesc(&desc);
		const bool auxiliary = target == RE::RENDER_TARGETS_DEPTHSTENCIL::kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM;
		if (auxiliary && windows.panes.empty())
			return false;
		auto& cascade = auxiliary ? windows.volumetricCasterEntry : windows.cascades[index];
		SizeCascade(cascade, desc.Width, desc.Height);
		const auto& settings = globals::features::interiorSun.settings;
		cascade.detectOpenings = !auxiliary && settings.DetectOpenings && !windows.detectionFailed &&
		                         windows.detector.Prepare(cascade.openings, target, slice, eye, adjust, settings.MinimumOpeningWidth, settings.MaximumOpeningWidth, settings.MinimumDepthDrop, settings.MinimumRimCoverage, settings.ForceDoubleSidedRendering, settings.TraceOpeningRims);
		if (windows.preview && !cascade.detectOpenings && !auxiliary) {
			cascade.openings.target = target;
			cascade.openings.slice = slice;
		}
		const bool written = windows.panes.empty() ? cascade.detectOpenings : Rasterize(cascade, eye, adjust, auxiliary ? nullptr : dsv.get());
		if (!written)
			return false;
		windows.current = &cascade;
		windows.target = target;
		windows.slice = slice;
		cascade.written = true;
		return true;
	}

	void BeginCamera(RE::NiCamera* camera)
	{
		UnbindCaster();
		windows.current = nullptr;
		windows.colorCamera = false;
		auto scene = globals::game::smState->shadowSceneNode[0];
		auto sun = scene ? scene->GetRuntimeData().sunShadowDirLight : nullptr;
		if (!sun)
			return;
		{
			auto& descriptors = sun->GetRuntimeData().shadowmapDescriptors;
			auto& state = globals::game::shadowState->GetRuntimeData();
			for (UINT i = 0; i < std::min({ sun->shadowMapCount, descriptors.size(), UINT(kCascadeCount) }); ++i) {
				auto& descriptor = descriptors[i];
				if (descriptor.camera.get() != camera)
					continue;
				if (i < 2 && windows.colorMap.texture && !windows.translucent.empty()) {
					windows.colorCamera = true;
					windows.target = descriptor.renderTarget;
					windows.slice = descriptor.shadowmapIndex;
				}
				if (!windows.panes.empty() || windows.collectingShell)
					DrawCascade(i, descriptor.renderTarget, descriptor.shadowmapIndex, state.cameraData.getEye(), state.posAdjust.getEye());
				return;
			}
		}
	}
}

float InteriorSun::WindowGlowMultiplier(const RE::BSRenderPass* pass) const
{
	if (!loaded || settings.WindowGlowMultiplier == 1.0f || !globals::game::tes || !globals::game::tes->interiorCell ||
		!pass || !ExternalEmittance::UsesOwnEmit(*pass) || !pass->shaderProperty->material || windows.masks.empty())
		return 1.0f;
	RE::NiSourceTexture* diffuse{};
	const auto* rule = FindWindowTexture(pass->shaderProperty->material, diffuse);
	if (!rule || ((rule->whitelist || !rule->blacklist.empty()) && !rule->Matches(MeshPath(pass->geometry->GetUserData()))))
		return 1.0f;
	return settings.WindowGlowMultiplier;
}

void InteriorSun::InstallWindowGlowHooks()
{
	stl::write_vfunc<0x27, BSLightingShaderProperty_SetupGeometry>(RE::VTABLE_BSLightingShaderProperty[0]);
}

void InteriorSun::LoadWindowTextures()
{
	auto path = Util::PathHelpers::GetCommunityShaderPath() / "InteriorSun" / "InteriorSunWindows.json";
	std::error_code ec;
	if (!std::filesystem::exists(path, ec))
		return;
	auto config = Util::FileHelpers::ReadJsonObject(path, "Interior Sun window textures");
	if (!config)
		return;
	for (const auto& [source, value] : config->items()) {
		auto key = InteriorSunWindows::NormalizePath(source, "textures/");
		auto original = std::filesystem::path(key);
		if (original.has_root_path() || std::ranges::find(original, "..") != original.end() || original.extension() != ".dds")
			continue;
		auto parsed = InteriorSunWindows::Rule::Parse(value);
		if (!parsed) {
			logger::warn("[Interior Sun] Invalid window mapping for {}", source);
			continue;
		}
		WindowTextureRule rule{ std::move(*parsed), {} };
		if (rule.maskFile.empty()) {
			windows.masks.emplace(key, std::move(rule));
			continue;
		}
		auto replacement = (original.parent_path() / rule.maskFile).make_preferred().string();
		RE::NiPointer<RE::NiTexture> texture;
		if (RE::BSResourceNiBinaryStream(replacement).good())
			RE::BSShaderManager::GetTexture(replacement.c_str(), true, texture, false);
		if (!texture || texture->GetRTTI() != globals::rtti::NiSourceTextureRTTI.get()) {
			logger::warn("[Interior Sun] Could not load window shadow texture {}", replacement);
		} else {
			rule.mask.reset(static_cast<RE::NiSourceTexture*>(texture.get()));
		}
		windows.masks.emplace(key, std::move(rule));
	}
	logger::info("[Interior Sun] Loaded {} window texture mappings", windows.masks.size());
}

void InteriorSun::ExtendOpeningDepth(RE::TESObjectCELL* cell, RE::BSShadowDirectionalLight& light)
{
	if (windows.cell != cell || windows.failed || windows.detectionFailed || windows.shellMin.x > windows.shellMax.x)
		return;
	auto& maps = light.GetRuntimeData().shadowmapDescriptors;
	const auto count = std::min({ light.shadowMapCount, maps.size(), UINT(kCascadeCount) });
	if (!count || !maps[0].camera || !globals::game::player)
		return;
	const auto& nearSplit = maps[0].camera->GetRuntimeData2().viewFrustum;
	const float receiverReach = (nearSplit.fFar - nearSplit.fNear) * 0.5f;
	const auto player = globals::game::player->GetPosition();
	for (UINT i = 0; i < count; ++i) {
		auto& map = maps[i];
		if (!map.camera)
			continue;
		auto& camera = *map.camera;
		auto& frustum = camera.GetRuntimeData2().viewFrustum;
		auto& depth = camera.GetRuntimeData().worldToCam[2];
		const float range = frustum.fFar - frustum.fNear;
		if (!frustum.bOrtho || !(range > 0))
			continue;
		// Looking up can push nearby receivers beyond the far plane, invalidating their roof openings.
		const float3 axis{ depth[0], depth[1], depth[2] };
		const float receiver = axis.Dot(float3{ player.x, player.y, player.z }) + depth[3] + receiverReach / range;
		const auto farCorner = float3::Max(axis * windows.shellMin, axis * windows.shellMax);
		const float shell = farCorner.x + farCorner.y + farCorner.z + depth[3];
		constexpr float maxRangeScale = 2.0f;  // Limit shadow depth precision loss to one bit.
		const float extent = std::min({ receiver, shell, maxRangeScale });
		if (!(extent > 1.0f))
			continue;
		frustum.fFar = frustum.fNear + range * extent;
		for (auto& value : depth)
			value /= extent;
	}
}

void InteriorSun::PreShadowMaps()
{
	UnbindReceivers();
	windows.colorCamera = false;
	windows.colorMap.written = 0;
	if (windowShadersChanged.exchange(false, std::memory_order_acquire)) {
		ClearWindowScene();
		windows.pipeline = {};
		windows.failed = false;
	}
	auto* cell = globals::game::tes ? globals::game::tes->interiorCell : nullptr;
	isInteriorWithSun = IsInteriorWithSun(cell);
	if (isInteriorWithSun)
		ApplyInteriorShadowDistance();
	const auto& shadows = globals::features::shadowOptimizations;
	const bool collectColor = settings.EnableColoredWindowShadows && shadows.loaded && shadows.settings.Enabled && !REL::Module::IsVR();
	const bool detectOpenings = isInteriorWithSun && settings.DetectOpenings;
	if (!cell && collectColor && globals::game::player)
		cell = globals::game::player->GetParentCell();
	if (!cell || (!isInteriorWithSun && (!collectColor || cell->IsInteriorCell())) ||
		(!collectColor && windows.masks.empty() && !detectOpenings) || !globals::shaderCache->IsEnabled() ||
		!globals::state->ShaderEnabled(RE::BSShader::Type::Utility) || globals::state->IsMainOrLoadingMenuOpen()) {
		if (windows.cell)
			ClearWindowScene();
		return;
	}
	if (windows.cell != cell || windows.collectColor != collectColor)
		ClearWindowScene();
	if (windows.cell != cell || windows.collectingShell != detectOpenings || std::chrono::steady_clock::now() >= windows.nextScan)
		CollectPanes(cell, detectOpenings, collectColor, isInteriorWithSun);
	if (windows.colorPending && !windows.colorFailed)
		PrepareColor();
	if ((windows.panes.empty() && !detectOpenings && !windows.colorMap.texture) || windows.failed)
		return;
	try {
		if (!windows.pipeline.constants && !windows.pipeline.Initialize()) {
			windows.failed = true;
			return;
		}
		shadowPhase = true;
		for (auto& cascade : windows.cascades)
			cascade.written = false;
	} catch (const std::exception& e) {
		logger::error("[Interior Sun] Could not initialize window shadows: {}", e.what());
		windows.failed = true;
	}
}

void InteriorSun::StartShadowCamera::thunk(RE::BSShaderAccumulator* accumulator, RE::NiCamera* camera)
{
	if (shadowPhase && !windows.failed && camera) {
		try {
			BeginCamera(camera);
		} catch (const std::exception& e) {
			logger::error("[Interior Sun] Could not draw window shadow map: {}", e.what());
			windows.failed = true;
		}
	}
	func(accumulator, camera);
}

void InteriorSun::OnDraw()
{
	if (!shadowPhase || windows.panes.empty())
		return;
	if (windows.failed || !windows.current || !IsCurrentTarget()) {
		UnbindCaster();
		return;
	}
	auto context = globals::d3d::context;
	if (!windows.casterBound) {
		context->PSGetShaderResources(kCasterSlot, 1, windows.savedCasterSlot.put());
		auto srv = windows.current->srv.get();
		context->PSSetShaderResources(kCasterSlot, 1, &srv);
		windows.casterBound = true;
	}
	winrt::com_ptr<ID3D11PixelShader> bound;
	context->PSGetShader(bound.put(), nullptr, nullptr);
	if (!windows.overridePS || bound.get() != windows.overridePS)
		windows.savedPS = bound;
	auto replacement = windows.pipeline.opaquePS.get();
	auto state = globals::state;
	// Only directional shadow-map vertex permutations export unclamped clip depth.
	using Flags = SIE::ShaderCache::UtilityShaderFlags;
	const auto directional = [](uint32_t descriptor) {
		return (descriptor & static_cast<uint32_t>(Flags::RenderShadowmap)) &&
		       !(descriptor & static_cast<uint32_t>(Flags::RenderShadowmapPb)) &&
		       !(descriptor & static_cast<uint32_t>(Flags::OpaqueEffect));
	};
	const auto descriptor = windows.savedPS ? state->modifiedPixelDescriptor : state->modifiedVertexDescriptor;
	if (state->customVertexShader && state->currentShader && state->currentShader->shaderType.get() == RE::BSShader::Type::Utility &&
		directional(state->modifiedVertexDescriptor) && directional(descriptor)) {
		replacement = windows.pipeline.UtilityCaster(descriptor, !windows.savedPS);
	} else if (windows.savedPS) {
		replacement = windows.savedPS.get();
	}
	if (!replacement) {
		windows.failed = true;
		UnbindCaster();
		return;
	}
	if (replacement != bound.get())
		context->PSSetShader(replacement, nullptr, 0);
	windows.overridePS = replacement;
}

bool InteriorSun::ShouldSkipRenderPass(const RE::BSRenderPass* pass) const
{
	return shadowPhase && !windows.failed && pass && IsCurrentTarget() &&
	       ((windows.current && windows.geometries.contains(pass->geometry)) ||
	           (windows.colorCamera && !windows.colorFailed && windows.translucent.contains(pass->geometry)));
}

void InteriorSun::DrawTransmittance(UINT cascade, const DirectX::XMFLOAT4X4& projection, ID3D11DeviceContext* context)
{
	auto& color = windows.colorMap;
	if (!shadowPhase || !color.texture || windows.failed || cascade >= color.targets.size() || (color.written & (1u << cascade)))
		return;

	try {
		TracyD3D11Zone(globals::state->tracyCtx, "InteriorSun::Transmittance");
		InteriorSunOpenings::GraphicsScope scope(context);
		auto& pipeline = windows.pipeline;
		const D3D11_VIEWPORT viewport{ 0, 0, float(color.size), float(color.size), 0, 1 };
		context->RSSetViewports(1, &viewport);
		context->RSSetState(color.raster.get());
		context->GSSetShader(nullptr, nullptr, 0);
		context->HSSetShader(nullptr, nullptr, 0);
		context->DSSetShader(nullptr, nullptr, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		auto* target = color.targets[cascade].get();
		context->ClearRenderTargetView(target, color.clear);
		context->OMSetRenderTargets(1, &target, nullptr);
		context->OMSetBlendState(color.multiply.get(), nullptr, UINT_MAX);
		context->VSSetShader(pipeline.paneVS.get(), nullptr, 0);
		context->PSSetShader(color.shader.get(), nullptr, 0);
		auto* cb = pipeline.constants->CB();
		context->VSSetConstantBuffers(0, 1, &cb);
		context->PSSetConstantBuffers(0, 1, &cb);

		// The final light transform maps absolute world to texture space.
		// Undo its UV bias for the rasterizer, including D3D's flipped Y.
		float4x4 viewProj;
		DirectX::XMStoreFloat4x4(&viewProj, DirectX::XMLoadFloat4x4(&projection) *
			DirectX::XMMatrixScaling(2, -2, 1) * DirectX::XMMatrixTranslation(-1, 1, 0));
		bool drew = false;
		for (const auto& pane : windows.colored)
			drew |= DrawPane(pane, viewProj, {}, true);
		if (drew)
			color.written |= 1u << cascade;
	} catch (const std::exception& error) {
		DisableColor(error);
	}
}

ID3D11ShaderResourceView* InteriorSun::GetTransmittance() const
{
	const auto& map = windows.colorMap;
	return loaded && settings.EnableColoredWindowShadows && !windows.failed && map.written && map.texture ? map.texture->srv.get() : nullptr;
}

void InteriorSun::PostShadowMaps()
{
	auto* preview = windows.preview.get();
	if (preview)
		for (auto& cascade : preview->cascades)
			cascade.drawn = false;
	if (!std::exchange(shadowPhase, false))
		return;
	UnbindCaster();
	windows.current = nullptr;
	ID3D11ShaderResourceView* entries[kCascadeCount]{};
	for (size_t i = 0; i < kCascadeCount; ++i) {
		auto& cascade = windows.cascades[i];
		if (cascade.written) {
			if (cascade.detectOpenings) {
				try {
					auto panes = windows.panes.empty() ? nullptr : cascade.srv.get();
					auto& merged = panes ? windows.mergedEntry : cascade;
					if (panes)
						SizeCascade(merged, cascade.width, cascade.height);
					auto& pipeline = windows.pipeline;
					windows.detector.Draw(cascade.openings, panes, merged.rtv.get(), merged.srv.get(),
						pipeline.fullscreenVS.get(), pipeline.raster.get(), pipeline.writeDepth.get(), pipeline.samplers, preview, i);
					if (panes) {
						std::swap(cascade.srv, merged.srv);
						std::swap(cascade.rtv, merged.rtv);
					}
				} catch (const std::exception& e) {
					logger::error("[Interior Sun] Could not combine physical openings: {}", e.what());
					windows.detectionFailed = true;
					cascade.detectOpenings = false;
					if (windows.panes.empty())
						continue;
				}
			}
			if (preview && !cascade.detectOpenings)
				preview->Draw(i, cascade.openings, cascade.srv.get(), windows.pipeline.fullscreenVS.get(), windows.pipeline.raster.get());
			entries[i] = cascade.srv.get();
			windows.receiverBound = true;
		}
	}
	globals::d3d::context->PSSetShaderResources(kReceiverSlot, UINT(kCascadeCount), entries);
	if (auto* map = GetTransmittance()) {
		// A skipped or missing cascade must never expose an old slice.
		auto& color = windows.colorMap;
		for (UINT i = 0; i < color.targets.size(); ++i)
			if (!(color.written & (1u << i)))
				globals::d3d::context->ClearRenderTargetView(color.targets[i].get(), color.clear);
		globals::d3d::context->PSSetShaderResources(46, 1, &map);
		windows.colorBound = true;
	}
}

void InteriorSun::ClearWindowScene()
{
	UnbindReceivers();
	if (!windows.geometries.empty() || !windows.translucent.empty() || windows.collectingShell)
		RefreshCascades();
	windows.preview.reset();
	windows.cell = nullptr;
	windows.references.clear();
	windows.candidates.clear();
	windows.colored.clear();
	windows.translucent.clear();
	windows.classifier = {};
	windows.colorMap = {};
	windows.colorPending = windows.colorFailed = false;
	windows.detector = {};
	windows.cascades = {};
	windows.mergedEntry = {};
	windows.volumetricCasterEntry = {};
	windows.detectionFailed = false;
	windows.panes.clear();
	windows.geometries.clear();
}

void InteriorSun::DrawDebugSection()
{
	Util::DebugSection section;
	if (!section)
		return;
	section.Hint(T(TKEY("shadow_map_legend"), "Gray shows shadow depth. Orange marks detected openings and open parts of mapped windows."));
	if (GetTransmittance()) {
		ImGui::TextUnformatted(T(TKEY("color_preview"), "Window Transmittance"));
		static int slice = 0;
		ImGui::SliderInt(T(TKEY("color_slice"), "Preview Cascade"), &slice, 0, 1, "%d", ImGuiSliderFlags_AlwaysClamp);
		const float size = std::clamp(ImGui::GetContentRegionAvail().x, 1.0f, float(windows.colorMap.size));
		ImGui::Image(windows.colorMap.Preview(slice), { size, size });
	}
	if (windows.receiverBound) {
		if (!windows.preview)
			windows.preview = std::make_unique<InteriorSunOpenings::ShadowMapPreview>(kCascadeCount);
		auto& preview = *windows.preview;
		preview.visibleThisFrame = true;
		const auto count = std::ranges::count(preview.cascades, true, &InteriorSunOpenings::ShadowMapPreview::Cascade::drawn);
		const float gap = 2.0f * ImGui::GetStyle().CellPadding.x;
		const float rowWidth = float(count) * preview.kPreviewSize + float(count - 1) * gap;
		if (count && ImGui::BeginTable("##ShadowMaps", int(count), ImGuiTableFlags_SizingStretchSame, { std::min(rowWidth, ImGui::GetContentRegionAvail().x), 0 })) {
			for (size_t i = 0; i < preview.cascades.size(); ++i) {
				const auto& cascade = preview.cascades[i];
				if (!cascade.drawn || !ImGui::TableNextColumn())
					continue;
				ImGui::Text(T(TKEY("shadow_cascade"), "Shadow Cascade %u"), unsigned(i));
				const float size = std::clamp(ImGui::GetContentRegionAvail().x, 1.0f, float(cascade.image->desc.Width));
				ImGui::Image(cascade.image->srv.get(), { size, size });
			}
			ImGui::EndTable();
		}
		if (count)
			return;
	}
	if (!GetTransmittance())
		ImGui::TextDisabled("%s", T(TKEY("shadow_map_unavailable"), "Waiting for an interior sun shadow map."));
}

void InteriorSun::Reset()
{
	if (windows.cell && globals::state->IsMainOrLoadingMenuOpen())
		ClearWindowScene();
	if (windows.preview && !std::exchange(windows.preview->visibleThisFrame, false))
		windows.preview.reset();
}

#undef I18N_KEY_PREFIX
