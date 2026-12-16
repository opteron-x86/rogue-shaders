#include "SparseVolumetrics.h"

#include "CSEditor/SceneManager/SceneWidgetInterceptor.h"
#include "DX12/DX12Bridge.h"
#include "Deferred.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "Profiler.h"
#include "State.h"
#include "TreeWind.h"
#include "Util.h"
#include "Utils/D3D.h"
#include "Utils/DebugSection.h"
#include "Utils/UI.h"

#include <algorithm>
#include <array>
#include <cmath>

#define I18N_KEY_PREFIX "feature.sparse_volumetrics."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	SparseVolumetrics::Settings,
	FluidMode,
	CardBudget,
	SoftParticleDepthRange,
	EnableHeatShimmer,
	HeatShimmerStrength,
	Enabled,
	ReplaceHearths,
	ReplaceTorchFlames,
	ReplaceCandleFlames,
	HearthSmoke,
	PreferDX12AsyncCompute,
	BrickBudget,
	VoxelSize,
	FireIntensity,
	SmokeDensity,
	SelfShadowStrength,
	WindCoupling,
	SpriteReplacementMode,
	EnableDynamicSpells,
	EmitterScanRange,
	Buoyancy,
	Vorticity,
	DissipationRate,
	CoolingRate,
	JacobiIterations,
	CompositeDepthSigma)

namespace
{
	void ClampFloatSetting(float& a_value, float a_min, float a_max, float a_default)
	{
		a_value = std::isfinite(a_value) ? std::clamp(a_value, a_min, a_max) : a_default;
	}

	float3 ExtractAmbientL0Color(const SharedDataCB& a_shared)
	{
		// Evaluate spherical harmonic L0 band (Y00 = 0.282095 -> * pi ≈ 0.886227, scale gently for volumetric fill)
		constexpr float kL0Scale = 0.55f;
		const float r = std::clamp(std::isfinite(a_shared.AmbientSHR.w) ? a_shared.AmbientSHR.w : 0.15f, 0.02f, 4.0f);
		const float g = std::clamp(std::isfinite(a_shared.AmbientSHG.w) ? a_shared.AmbientSHG.w : 0.15f, 0.02f, 4.0f);
		const float b = std::clamp(std::isfinite(a_shared.AmbientSHB.w) ? a_shared.AmbientSHB.w : 0.18f, 0.02f, 4.0f);
		return { r * kL0Scale, g * kL0Scale, b * kL0Scale };
	}
}

void SparseVolumetrics::RestoreDefaultSettings()
{
	settings = Settings{};
	fluidGrid.ResetGrid();
}

void SparseVolumetrics::LoadSettings(json& o_json)
{
	const Settings defaults{};
	settings = o_json;
	if (settings.FluidMode > Settings::FluidMode::Ultra3D)
		settings.FluidMode = Settings::FluidMode::FluidCards;
	settings.CardBudget = settings.CardBudget <= 16 ? 16 : 32;
	ClampFloatSetting(settings.SoftParticleDepthRange, .25f, 32.f, defaults.SoftParticleDepthRange);
	ClampFloatSetting(settings.HeatShimmerStrength, 0.f, 2.f, defaults.HeatShimmerStrength);

	settings.BrickBudget = SparseFluidGrid::QuantizeBrickBudget(settings.BrickBudget);
	settings.SpriteReplacementMode = std::min(settings.SpriteReplacementMode, 2u);
	settings.JacobiIterations = std::clamp(settings.JacobiIterations, 4u, 8u);

	ClampFloatSetting(settings.VoxelSize, 6.0f, 20.0f, defaults.VoxelSize);
	ClampFloatSetting(settings.FireIntensity, 0.0f, 3.5f, defaults.FireIntensity);
	ClampFloatSetting(settings.SmokeDensity, 0.0f, 3.5f, defaults.SmokeDensity);
	ClampFloatSetting(settings.SelfShadowStrength, 0.0f, 2.0f, defaults.SelfShadowStrength);
	ClampFloatSetting(settings.WindCoupling, 0.0f, 2.5f, defaults.WindCoupling);
	ClampFloatSetting(settings.EmitterScanRange, 512.0f, 5120.0f, defaults.EmitterScanRange);
	ClampFloatSetting(settings.Buoyancy, 20.0f, 360.0f, defaults.Buoyancy);
	ClampFloatSetting(settings.Vorticity, 0.0f, 6.0f, defaults.Vorticity);
	ClampFloatSetting(settings.DissipationRate, 0.1f, 2.5f, defaults.DissipationRate);
	ClampFloatSetting(settings.CoolingRate, 0.4f, 5.0f, defaults.CoolingRate);
	ClampFloatSetting(settings.CompositeDepthSigma, 4.0f, 64.0f, defaults.CompositeDepthSigma);

	fluidGrid.ResetGrid();
}

void SparseVolumetrics::SaveSettings(json& o_json)
{
	o_json = settings;
}

void SparseVolumetrics::SetupResources()
{
	if (!globals::d3d::device)
		return;
	hearths.Setup();
	if (settings.Enabled && UsesFluidGrid())
		SetupFluidResources();
	emitterCatalog.LoadCatalog();
}

void SparseVolumetrics::SetupFluidResources()
{
	auto* device = globals::d3d::device;
	if (!device || compositeCB)
		return;

	compositeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<FluidCompositeCB>(), "SparseVolumetrics::FluidCompositeCB");

	D3D11_SAMPLER_DESC sDesc{};
	sDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	sDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sDesc.MaxAnisotropy = 1u;
	sDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&sDesc, pointClampSampler.put()));
	Util::SetResourceName(pointClampSampler.get(), "SparseVolumetrics::CompositePointSampler");

	sDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	DX::ThrowIfFailed(device->CreateSamplerState(&sDesc, linearClampSampler.put()));
	Util::SetResourceName(linearClampSampler.get(), "SparseVolumetrics::CompositeLinearSampler");

	fluidGrid.SetupResources();
	CompileCompositeShader();
}

void SparseVolumetrics::CompileCompositeShader()
{
	compositeCS = nullptr;
	compositeCompileError.clear();
	constexpr const wchar_t* kCompositePath = L"Data\\Shaders\\SparseVolumetrics\\FluidCompositeCS.hlsl";
	if (auto* raw = reinterpret_cast<ID3D11ComputeShader*>(Util::CompileShader(kCompositePath, {}, "cs_5_0"))) {
		compositeCS.attach(raw);
		Util::SetResourceName(compositeCS.get(), "SparseVolumetrics::FluidCompositeCS");
	} else {
		compositeCompileError = SparseFluidGrid::DescribeDX11CompileFailure(kCompositePath, {});
		logger::error("[SparseVolumetrics] Failed to compile {}", compositeCompileError);
	}
}

void SparseVolumetrics::DataLoaded()
{
	emitterCatalog.LoadCatalog();
	emitterCatalog.RegisterEventSinks();
}

void SparseVolumetrics::GameReset()
{
	hearths.Reset();
	emitterCatalog.GameReset();
	fluidGrid.ResetGrid();
	hasPrevTimer = false;
	lastRenderedFrame = UINT32_MAX;
	plumeIdleTime = 0.f;
	hearthSpace = 0;
}

void SparseVolumetrics::ClearShaderCache()
{
	hearths.Compile();
	if (compositeCB) {
		fluidGrid.ClearShaderCache();
		CompileCompositeShader();
	}
}

bool SparseVolumetrics::ShadersOK() const
{
	if (!Ultra())
		return hearths.Ready();
	return fluidGrid.ShadersOK() && compositeCS != nullptr;
}

std::string SparseVolumetrics::GetShaderCompileError() const
{
	if (!Ultra() && !hearths.Ready())
		return "HearthCS.hlsl";
	const auto gridTelemetry = fluidGrid.GetTelemetry();
	if (!gridTelemetry.dx11CompileError.empty() && !compositeCompileError.empty())
		return gridTelemetry.dx11CompileError + " | " + compositeCompileError;
	if (!gridTelemetry.dx11CompileError.empty())
		return gridTelemetry.dx11CompileError;
	return compositeCompileError;
}

void SparseVolumetrics::SetExternalWindField(ID3D11ShaderResourceView* a_windSRV, const WindFieldParams& a_params)
{
	fluidGrid.SetExternalWindField(a_windSRV, a_params);
	externalWindProvidedThisFrame = true;
}

void SparseVolumetrics::RefreshWindBindingFromTreeWindIfUnset()
{
	if (externalWindProvidedThisFrame) {
		externalWindProvidedThisFrame = false;
		return;
	}

	auto& treeWind = globals::features::treeWind;
	if (treeWind.loaded && treeWind.settings.EnableWindField) {
		const auto windCB = treeWind.GetWindFieldCBData();
		WindFieldParams params{};
		params.originAndStrength = windCB.OriginAndStrength;
		params.invExtentAndEnabled = windCB.InvExtentAndEnabled;
		params.globalWind = windCB.GlobalWind;
		fluidGrid.SetExternalWindField(treeWind.GetWindFieldSRV(), params);
	} else {
		WindFieldParams params{};
		if (const auto* sky = globals::game::sky; !Ultra() && sky && std::isfinite(sky->windAngle) && std::isfinite(sky->windSpeed)) {
			const float speed = 9.25f * std::clamp(sky->windSpeed, 0.0f, 1.0f);
			params.globalWind = { std::cos(sky->windAngle) * speed, std::sin(sky->windAngle) * speed, 0.f, 0.f };
		}
		fluidGrid.SetExternalWindField(nullptr, params);
	}
}

void SparseVolumetrics::UpdateGpuTimingTelemetry()
{
	if (!globals::profiler)
		return;

	float totalMs = 0.0f;
	for (const auto& res : globals::profiler->GetResults()) {
		if (res.valid && res.name.starts_with("SparseVolumetrics::"))
			totalMs += res.gpuTimeMs;
	}
	lastGpuMs = totalMs;
}

void SparseVolumetrics::ReloadEmitterCatalog()
{
	emitterCatalog.ReloadCatalog();
}

void SparseVolumetrics::InjectTestBonfire()
{
	emitterCatalog.InjectTestBonfire();
}

void SparseVolumetrics::ResetFluidGrid()
{
	emitterCatalog.ClearTestBonfire();
	hearths.Reset();
	emitterCatalog.InvalidateTrackedReferences();
	fluidGrid.ResetGrid();
}

bool SparseVolumetrics::IsFluidCardsActive() const
{
	return loaded && settings.Enabled && settings.FluidMode == Settings::FluidMode::FluidCards && hearths.cards.Ready();
}

float SparseVolumetrics::GetCoupledFlickerMultiplier(RE::FormID a_refID, const RE::NiPoint3& a_pos, float a_fallback) const
{
	return hearths.cards.Multiplier(a_refID, a_pos, a_fallback);
}

bool SparseVolumetrics::ShouldSuppressEffectPass(RE::BSRenderPass* a_pass)
{
	if (!loaded || !settings.Enabled)
		return false;
	if (!Ultra())
		return settings.ReplaceHearths && !REL::Module::IsVR() && hearths.Observe(a_pass, settings.ReplaceTorchFlames, settings.ReplaceCandleFlames);
	if (settings.SpriteReplacementMode == 0u || !ShadersOK())
		return false;

	return emitterCatalog.ShouldSuppressEffectPass(a_pass, static_cast<SpriteReplacementMode>(settings.SpriteReplacementMode));
}

void SparseVolumetrics::Render()
{
	const bool hearthMode = !Ultra();
	const bool cards = IsFluidCardsActive();
	const bool enabled = loaded && settings.Enabled && !(hearthMode && REL::Module::IsVR());
	emitterCatalog.SetSpellBurstsActive(enabled && (cards || Ultra()) && settings.EnableDynamicSpells);
	const uint32_t mode = enabled ? static_cast<uint32_t>(settings.FluidMode) : UINT32_MAX;
	if (previousMode != mode) {
		if (enabled && UsesFluidGrid() && fluidGrid.GetTelemetry().brickCapacity)
			fluidGrid.ResetGrid();
		hearths.Reset();
		emitterCatalog.InvalidateTrackedReferences();
		if (!cards || !enabled)
			hearths.cards.Release();
		previousMode = mode;
	}
	if ((!enabled || !UsesFluidGrid()) && fluidGrid.GetTelemetry().brickCapacity)
		fluidGrid.ReleaseGPUResources();
	if (!enabled)
		return;

	if (!globals::state)
		return;

	const uint32_t frame = globals::state->frameCount;
	if (frame == lastRenderedFrame)
		return;
	lastRenderedFrame = frame;

	RefreshWindBindingFromTreeWindIfUnset();

	// Only Ultra 3D and explicit volumetric smoke initialize the brick solver.
	// Initialize the solver on the render thread on first opt-in.
	if (UsesFluidGrid() && !compositeCB)
		SetupFluidResources();
	if (!ShadersOK() || !globals::d3d::context || !globals::game::renderer)
		return;

	if (globals::state->isLoadingMenuOpen) {
		hearths.Reset();
		emitterCatalog.InvalidateTrackedReferences();
		return;
	}
	if (globals::state->IsFlatWorldMapOpen()) {
		hearths.Reset();
		return;
	}

	auto* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	auto& rts = renderer->GetRuntimeData().renderTargets;
	auto& mainTarget = rts[RE::RENDER_TARGETS::kMAIN];
	if (!mainTarget.texture || !mainTarget.UAV)
		return;

	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);
	if (!depthSRV)
		return;

	D3D11_TEXTURE2D_DESC mainDesc{};
	mainTarget.texture->GetDesc(&mainDesc);
	const float2 texDim{ static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) };
	float2 dynDim = Util::ConvertToDynamic(texDim);
	const uint32_t activeW = static_cast<uint32_t>(std::clamp(std::floor(dynDim.x), 1.0f, texDim.x));
	const uint32_t activeH = static_cast<uint32_t>(std::clamp(std::floor(dynDim.y), 1.0f, texDim.y));

	const float timerNow = globals::state->timer;
	float dt = 1.0f / 60.0f;
	if (hasPrevTimer) {
		const float rawDt = timerNow - prevTimerSec;
		dt = (std::isfinite(rawDt) && rawDt >= 0.0f) ? std::clamp(rawDt, 0.0f, 0.05f) : (1.0f / 60.0f);
	}
	prevTimerSec = timerNow;
	hasPrevTimer = true;

	auto* ui = globals::game::ui;
	const bool paused = (ui && ui->GameIsPaused()) || (dt <= 1e-6f);

	const RE::NiPoint3 eyePos = Util::GetEyePosition();
	RE::NiPoint3 anchorPos = eyePos;
	if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded())
		anchorPos = player->GetPosition();

	ZoneScoped;
	TracyD3D11Zone(globals::state->tracyCtx, "SparseVolumetrics");
	if (globals::state->frameAnnotations)
		globals::state->BeginPerfEvent("SparseVolumetrics");

	// The card solver consumes spells and debug fires from the catalog. Its
	// stationary and carried flames come from verified effect passes.
	if (!hearthMode || cards)
		emitterCatalog.UpdateFrame(anchorPos, paused ? 0.0f : dt, settings.EmitterScanRange, settings.EnableDynamicSpells, frame, cards);

	// Both renderers use the same wind, timing, camera and HDR exposure.
	const SharedDataCB& sharedData = globals::state->GetSharedData();

	SparseFluidGrid::SimParams simParams{};
	simParams.brickBudget = SparseFluidGrid::QuantizeBrickBudget(settings.BrickBudget);
	simParams.voxelSize = settings.VoxelSize;
	simParams.fireIntensity = settings.FireIntensity;
	simParams.smokeDensity = settings.SmokeDensity;
	simParams.selfShadowStrength = settings.SelfShadowStrength;
	simParams.windCoupling = settings.WindCoupling;
	simParams.buoyancy = settings.Buoyancy;
	simParams.vorticity = settings.Vorticity;
	simParams.dissipationRate = settings.DissipationRate;
	simParams.coolingRate = settings.CoolingRate;
	simParams.jacobiIterations = settings.JacobiIterations;
	simParams.preferDX12AsyncCompute = settings.PreferDX12AsyncCompute;

	SparseFluidGrid::RenderFrameInputs frameInputs{};
	frameInputs.depthSRV = depthSRV;
	frameInputs.fullWidth = mainDesc.Width;
	frameInputs.fullHeight = mainDesc.Height;
	frameInputs.activeWidth = activeW;
	frameInputs.activeHeight = activeH;
	frameInputs.eyePosWS = { eyePos.x, eyePos.y, eyePos.z };
	frameInputs.cameraViewProjInverse = globals::game::frameBufferCached.GetCameraViewProjInverse();
	frameInputs.cameraData = sharedData.CameraData;
	frameInputs.dirLightDirWS = { sharedData.DirLightDirection.x, sharedData.DirLightDirection.y, sharedData.DirLightDirection.z };
	frameInputs.dirLightColor = { sharedData.DirLightColor.x, sharedData.DirLightColor.y, sharedData.DirLightColor.z };
	frameInputs.ambientColor = ExtractAmbientL0Color(sharedData);
	frameInputs.preExposure = sharedData.PreExposure;
	frameInputs.deltaTime = dt;
	frameInputs.frameIndex = frame;
	frameInputs.inInterior = (sharedData.InInterior != 0u);
	frameInputs.paused = paused;

	bool hasVolumetricOutput = false;
	if (hearthMode) {
		if (frameInputs.inInterior) {
			// A closed room should not inherit the last exterior weather.
			simParams.windCoupling = 0.0f;
		}
		auto* tes = RE::TES::GetSingleton();
		auto* player = RE::PlayerCharacter::GetSingleton();
		auto* world = player ? player->GetWorldspace() : nullptr;
		const uint32_t space = tes && tes->interiorCell ? tes->interiorCell->GetFormID() : (world ? world->GetFormID() : 0u);
		if (hearthSpace != space) {
			hearths.Reset();
			fluidGrid.ResetGrid();
			plumeIdleTime = 0.f;
			hearthSpace = space;
		}
		simParams.hearthSmoke = UsesFluidGrid() && fluidGrid.ShadersOK() && compositeCS;
		const FluidCardAtlas::Options options{ cards ? settings.CardBudget : 0u, settings.SoftParticleDepthRange,
			settings.EnableHeatShimmer ? settings.HeatShimmerStrength : 0.f,
			settings.ReplaceHearths && settings.ReplaceTorchFlames, settings.ReplaceHearths && settings.ReplaceCandleFlames };
		hearths.Draw(frameInputs, simParams, fluidGrid, mainTarget.UAV, settings.ReplaceHearths ? settings.EmitterScanRange : 0.f,
			options, emitterCatalog.GetActiveEmitters());
		const bool visible = !hearths.Plumes().empty();
		plumeIdleTime = visible ? 0.f : (plumeIdleTime + (paused ? 0.f : dt));
		// Briefly advect residual wisps above an off-screen source. Keep
		// the atlas warm across camera turns, then give its memory back.
		const bool tail = !cards && plumeIdleTime < 1.5f && fluidGrid.GetTelemetry().activeBrickCount > 0u;
		if (simParams.hearthSmoke && (visible || tail)) {
			// Keep detailed reaction fronts separate from the coarser grid.
			simParams.fireIntensity = 0.f;
			hasVolumetricOutput = fluidGrid.StepAndRaymarch(simParams, frameInputs, hearths.Plumes(), {});
		} else if (fluidGrid.GetTelemetry().brickCapacity > 0u) {
			if (plumeIdleTime >= 12.f || !simParams.hearthSmoke)
				fluidGrid.ReleaseGPUResources();
			else if (fluidGrid.GetTelemetry().activeBrickCount > 0u)
				fluidGrid.ResetGrid();
		}
	} else {
		hasVolumetricOutput = fluidGrid.StepAndRaymarch(simParams, frameInputs,
			emitterCatalog.GetActiveEmitters(), emitterCatalog.GetActiveColliders());
	}

	// 3. Depth-aware bilateral upsample and energy-conserving composite onto kMAIN
	if (hasVolumetricOutput && fluidGrid.GetVolumetricOutputSRV() && fluidGrid.GetHalfDepthSRV()) {
		globals::profiler->BeginPass("SparseVolumetrics::Composite");

		const uint32_t halfW = std::max(1u, (activeW + 1u) / 2u);
		const uint32_t halfH = std::max(1u, (activeH + 1u) / 2u);

		FluidCompositeCB compCB{};
		compCB.halfDimAndFullDim = {
			static_cast<float>(halfW),
			static_cast<float>(halfH),
			static_cast<float>(activeW),
			static_cast<float>(activeH)
		};
		compCB.invHalfDimAndInvFullDim = {
			1.0f / static_cast<float>(halfW),
			1.0f / static_cast<float>(halfH),
			1.0f / static_cast<float>(activeW),
			1.0f / static_cast<float>(activeH)
		};
		compCB.cameraData = sharedData.CameraData;
		compCB.compositeParams = { settings.CompositeDepthSigma, 1.0f, (sharedData.InMapMenu != 0u) ? 0.0f : 1.0f, 0.0f };
		compositeCB->Update(compCB);

		ID3D11Buffer* cb0 = compositeCB->CB();
		context->CSSetConstantBuffers(0u, 1u, &cb0);

		std::array<ID3D11ShaderResourceView*, 3> srvs = {
			fluidGrid.GetVolumetricOutputSRV(),
			fluidGrid.GetHalfDepthSRV(),
			depthSRV
		};
		std::array<ID3D11SamplerState*, 2> samplers = {
			pointClampSampler.get(),
			linearClampSampler.get()
		};
		ID3D11UnorderedAccessView* mainUav = mainTarget.UAV;

		context->CSSetShaderResources(0u, static_cast<UINT>(srvs.size()), srvs.data());
		context->CSSetSamplers(0u, static_cast<UINT>(samplers.size()), samplers.data());
		context->CSSetUnorderedAccessViews(0u, 1u, &mainUav, nullptr);
		context->CSSetShader(compositeCS.get(), nullptr, 0u);

		context->Dispatch((activeW + 7u) / 8u, (activeH + 7u) / 8u, 1u);

		// Restore compute state cleanly
		ID3D11UnorderedAccessView* nullUav = nullptr;
		std::array<ID3D11ShaderResourceView*, 3> nullSrvs{};
		std::array<ID3D11SamplerState*, 2> nullSamplers{};
		ID3D11Buffer* nullCb = nullptr;

		context->CSSetUnorderedAccessViews(0u, 1u, &nullUav, nullptr);
		context->CSSetShaderResources(0u, static_cast<UINT>(nullSrvs.size()), nullSrvs.data());
		context->CSSetSamplers(0u, static_cast<UINT>(nullSamplers.size()), nullSamplers.data());
		context->CSSetConstantBuffers(0u, 1u, &nullCb);
		context->CSSetShader(nullptr, nullptr, 0u);

		globals::profiler->EndPass();
		if (hearthMode)
			hearths.PublishSmoke(fluidGrid);
	}

	UpdateGpuTimingTelemetry();

	if (globals::state->frameAnnotations)
		globals::state->EndPerfEvent();
}

void SparseVolumetrics::DrawSettings()
{
	static bool showAdvanced = false;

	if (!ShadersOK()) {
		Util::Text::Error("%s", T(TKEY("shader_compile_error"), "Sparse Volumetrics compute shaders failed to compile!"));
		if (const std::string err = GetShaderCompileError(); !err.empty()) {
			ImGui::TextWrapped("%s", err.c_str());
		}
	}

	const auto gridTelemetry = fluidGrid.GetTelemetry();
	const auto catStats = emitterCatalog.GetStats();

	ImGui::SeparatorText(T(TKEY("general"), "General"));
	const char* modes[] = { T(TKEY("fluid_cards"), "Fluid Cards"), T(TKEY("analytic"), "Procedural Analytic"), T(TKEY("ultra"), "Ultra 3D") };
	int mode = static_cast<int>(settings.FluidMode);
	if (ImGui::Combo(T(TKEY("fluid_mode"), "Simulation mode"), &mode, modes, 3))
		settings.FluidMode = static_cast<decltype(settings.FluidMode)>(mode);
	if (settings.FluidMode == Settings::FluidMode::FluidCards) {
		auto cardGuard = Util::DisableGuard(!settings.Enabled);
		if (!hearths.cards.Ready())
			Util::Text::Error("%s", T(TKEY("card_error"), "Fluid card shaders unavailable. Using procedural flames."));
		const char* budgets[] = { T(TKEY("cards_16"), "16 tiles"), T(TKEY("cards_32"), "32 tiles") };
		int quality = settings.CardBudget == 16 ? 0 : 1;
		if (ImGui::Combo(T(TKEY("card_budget"), "Fluid card budget"), &quality, budgets, 2))
			settings.CardBudget = quality == 0 ? 16 : 32;
		ImGui::SliderFloat(T(TKEY("soft_depth"), "Soft particle depth range"), &settings.SoftParticleDepthRange, .25f, 32.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::Checkbox(T(TKEY("heat_shimmer"), "Heat shimmer"), &settings.EnableHeatShimmer);
		auto heatGuard = Util::DisableGuard(!settings.EnableHeatShimmer);
		ImGui::SliderFloat(T(TKEY("shimmer_strength"), "Heat shimmer strength"), &settings.HeatShimmerStrength, 0.f, 2.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (settings.EnableHeatShimmer && !hearths.cards.ShimmerReady())
			Util::Text::Error("%s", T(TKEY("shimmer_error"), "Heat shimmer shader unavailable."));
	}

	if (ImGui::BeginTable("##SparseVolumetricsToggles", 3)) {
		ImGui::TableNextColumn();
		if (ImGui::Checkbox(T(TKEY("enabled"), "Enable Sparse Volumetrics"), &settings.Enabled)) {
			fluidGrid.ResetGrid();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("enabled_tooltip"), "Enable the selected fire and smoke renderer."));
		}

		ImGui::TableNextColumn();
		{
			auto dx12Guard = Util::DisableGuard(!settings.Enabled || !UsesFluidGrid() || REL::Module::IsVR());
			if (ImGui::Checkbox(T(TKEY("prefer_dx12_async"), "Prefer DX12 Async Compute (SM 6.6)"), &settings.PreferDX12AsyncCompute)) {
				fluidGrid.ResetGrid();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("prefer_dx12_async_tooltip"), "Runs the sparse 3D fluid solver and DDA raymarcher on DX12Bridge's Async Compute Queue (SM 6.6) when available, falling back automatically to DX11 SM 5.0."));
			}
		}

		ImGui::TableNextColumn();
		{
			auto dynGuard = Util::DisableGuard(!settings.Enabled || settings.FluidMode == Settings::FluidMode::ProceduralAnalytic);
			ImGui::Checkbox(T(TKEY("enable_dynamic_spells"), "Dynamic Spells & Torches"), &settings.EnableDynamicSpells);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("enable_dynamic_spells_tooltip"), "Add fluid cards to fire spells and projectiles. Ultra 3D also tracks torches, frost spells and shouts."));
			}
		}

		ImGui::EndTable();
	}

	{
		auto guard = Util::DisableGuard(!settings.Enabled || Ultra() || REL::Module::IsVR());
		ImGui::Checkbox(T(TKEY("replace_hearths"), "Replace wood fires and braziers"), &settings.ReplaceHearths);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("replace_hearths_help"), "Uses wind-driven flames on recognized hearths, braziers, campfires and forges. Requires Light Limit Fix."));
		}
		auto flameGuard = Util::DisableGuard(!settings.ReplaceHearths);
		ImGui::Checkbox(T(TKEY("replace_torch_flames"), "Replace carried and mounted torch flames"), &settings.ReplaceTorchFlames);
		ImGui::Checkbox(T(TKEY("replace_candle_flames"), "Replace candle flames"), &settings.ReplaceCandleFlames);
		ImGui::Checkbox(T(TKEY("hearth_smoke"), "Add 3D hearth smoke"), &settings.HearthSmoke);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("hearth_smoke_help"), "Add a sparse 3D plume above the flame. Fluid cards already simulate soot within each tile."));
		}
	}
	// Live status telemetry
	if (IsFluidCardsActive()) {
		ImGui::Text(T(TKEY("card_stats"), "DX11 fluid cards: %u / %u | GPU: %.2f ms"), hearths.cards.Count(), settings.CardBudget, lastGpuMs);
	} else if (settings.Enabled && UsesFluidGrid()) {
		const char* backendLabel = gridTelemetry.dx12AsyncActive ?
		                               (gridTelemetry.dx12ComputeQueueUsed ?
											   T(TKEY("backend_dx12_async"), "DX12 SM 6.6 (Async Compute)") :
											   T(TKEY("backend_dx12_direct"), "DX12 SM 6.6 (Direct Compute)")) :
		                               T(TKEY("backend_dx11"), "DX11 SM 5.0 (Compute)");

		ImGui::Text(T(TKEY("telemetry_line"), "Backend: %s | Active Bricks: %u / %u | Emitters: %u | GPU: %.2f ms"),
			backendLabel,
			gridTelemetry.activeBrickCount,
			gridTelemetry.brickCapacity > 0u ? gridTelemetry.brickCapacity : settings.BrickBudget,
			!Ultra() ? hearths.Count() : catStats.activeEmitterCount,
			lastGpuMs);
	}

	ImGui::SeparatorText(T(TKEY("simulation_quality"), "Simulation & Visuals"));

	{
		auto simGuard = Util::DisableGuard(!settings.Enabled);

		if (UsesFluidGrid()) {
			int brickBudget = static_cast<int>(SparseFluidGrid::QuantizeBrickBudget(settings.BrickBudget));
			if (ImGui::SliderInt(T(TKEY("brick_budget"), "Active Brick Budget"), &brickBudget,
					static_cast<int>(SparseFluidGrid::kMinBrickBudget),
					static_cast<int>(SparseFluidGrid::kMaxBrickBudget),
					"%d", ImGuiSliderFlags_AlwaysClamp)) {
				settings.BrickBudget = SparseFluidGrid::QuantizeBrickBudget(static_cast<uint32_t>(brickBudget));
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("brick_budget_tooltip"), "Maximum simultaneous active 16x16x16 voxel bricks (quantized in steps of 64). Empty air uses zero bricks."));
			}

			ImGui::SliderFloat(T(TKEY("voxel_size"), "Voxel Size"), &settings.VoxelSize, 6.0f, 20.0f, "%.1f units", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("voxel_size_tooltip"), "World-space size of each fluid voxel. Smaller values sharpen campfire curls; larger values extend total plume reach."));
			}
		}
		ImGui::SliderFloat(T(TKEY("fire_intensity"), "Fire / Combustion Intensity"), &settings.FireIntensity, 0.0f, 3.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("fire_intensity_tooltip"), "Controls blackbody flame emission brightness and warm firelight scatter inside rising smoke."));
		}

		ImGui::SliderFloat(T(TKEY("smoke_density"), "Smoke & Mist Density"), &settings.SmokeDensity, 0.0f, 3.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("smoke_density_tooltip"), "Optical thickness of simulated wood smoke, Dwemer steam jets, hot springs, and waterfall mist."));
		}

		if (UsesFluidGrid()) {
			ImGui::SliderFloat(T(TKEY("self_shadow_strength"), "Self-Shadowing Strength"), &settings.SelfShadowStrength, 0.0f, 2.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("%s", T(TKEY("self_shadow_strength_tooltip"), "Directional volumetric self-shadowing through thick smoke and steam plumes."));
			}
		}

		ImGui::SliderFloat(T(TKEY("wind_coupling"), "3D Wind Coupling Strength"), &settings.WindCoupling, 0.0f, 2.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("wind_coupling_tooltip"), "Couples fluid smoke and flames to the unified 3D Wind Field so weather gusts and shouts bend plumes dynamically."));
		}
	}

	ImGui::SeparatorText(T(TKEY("emitters_and_sprites"), "Vanilla Sprite Replacement & Catalog"));

	{
		auto catGuard = Util::DisableGuard(!settings.Enabled || !Ultra());

		const std::array<const char*, 3> modeLabels = {
			T(TKEY("sprite_mode_augment"), "Augment Vanilla (Default)"),
			T(TKEY("sprite_mode_replace_smoke"), "Replace Smoke & Mist Sprites"),
			T(TKEY("sprite_mode_replace_all"), "Replace Fire, Smoke & Mist Sprites")
		};
		const uint32_t currentMode = std::min(settings.SpriteReplacementMode, 2u);
		if (ImGui::BeginCombo(T(TKEY("sprite_replacement_mode"), "Sprite Replacement Mode"), modeLabels[currentMode])) {
			for (uint32_t i = 0u; i < modeLabels.size(); ++i) {
				const bool selected = (i == currentMode);
				if (ImGui::Selectable(modeLabels[i], selected))
					settings.SpriteReplacementMode = i;
				if (selected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("sprite_replacement_mode_tooltip"), "Choose whether volumetric plumes augment vanilla billboards or replace matched smoke, mist, and fire sprites near active emitters. Quest, UI, ward, and water effects are never suppressed."));
		}

		if (Util::Button(T(TKEY("reload_catalog"), "Reload Emitter Catalog"))) {
			ReloadEmitterCatalog();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", T(TKEY("reload_catalog_tooltip"), "Reloads JSON emitter definitions from Data/SKSE/Plugins/CommunityShaders/VolumetricEmitters/*.json."));
		}
		ImGui::SameLine();
		ImGui::Text(T(TKEY("catalog_rules_count"), "Catalog Rules: %u"), catStats.catalogRuleCount);
	}

	ImGui::Checkbox(T(TKEY("show_advanced"), "Show Advanced Fluid Tuning"), &showAdvanced);
	if (showAdvanced) {
		auto advGuard = Util::DisableGuard(!settings.Enabled);
		ImGui::SliderFloat(T(TKEY("scan_range"), "Emitter Scan Range"), &settings.EmitterScanRange, 512.0f, 5120.0f, "%.0f units", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("buoyancy"), "Thermal Buoyancy"), &settings.Buoyancy, 20.0f, 360.0f, "%.0f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("vorticity"), "Vorticity Confinement"), &settings.Vorticity, 0.0f, 6.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("dissipation"), "Smoke Dissipation Rate"), &settings.DissipationRate, 0.1f, 2.5f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		ImGui::SliderFloat(T(TKEY("cooling"), "Combustion Cooling Rate"), &settings.CoolingRate, 0.4f, 5.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		auto gridGuard = Util::DisableGuard(!UsesFluidGrid());
		int jacobiIters = static_cast<int>(settings.JacobiIterations);
		if (ImGui::SliderInt(T(TKEY("jacobi_iters"), "Jacobi Pressure Iterations"), &jacobiIters, 4, 8, "%d", ImGuiSliderFlags_AlwaysClamp))
			settings.JacobiIterations = static_cast<uint32_t>(jacobiIters);
		ImGui::SliderFloat(T(TKEY("composite_depth_sigma"), "Composite Depth Edge Sigma"), &settings.CompositeDepthSigma, 4.0f, 64.0f, "%.1f", ImGuiSliderFlags_AlwaysClamp);
	}
}

void SparseVolumetrics::DrawDebugSection()
{
	if (SceneWidgetInterceptor::IsArmed())
		return;

	Util::DebugSection section;
	if (!section)
		return;

	section.Hint(T(TKEY("debug_hint"), "Inspect the combustion atlas or 3D raymarch output, reset the simulation, or spawn a test bonfire."));

	if (settings.Enabled && !Ultra() && settings.ReplaceHearths) {
		const auto stats = hearths.GetStats();
		ImGui::Text(T(TKEY("debug_hearth_stats"), "Hearths: %u | Torches: %u | Candles: %u | Skipped torch passes: %u"),
			stats.hearths, stats.torches, stats.candles, stats.skippedTorchPasses);
	}

	if (settings.Enabled && lastRenderedFrame == UINT32_MAX && !externalWindProvidedThisFrame) {
		RefreshWindBindingFromTreeWindIfUnset();
	}

	const auto gridTelemetry = fluidGrid.GetTelemetry();
	const auto catStats = emitterCatalog.GetStats();

	if (!ShadersOK()) {
		const std::string err = GetShaderCompileError();
		Util::Text::Error(T(TKEY("debug_shader_error"), "Shader Compile Error: %s"),
			err.empty() ? T(TKEY("shader_compile_error"), "Sparse Volumetrics compute shaders failed to compile!") : err.c_str());
	}

	if (Util::Button(T(TKEY("debug_inject_bonfire"), "Inject Test Bonfire"))) {
		InjectTestBonfire();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("debug_inject_bonfire_tooltip"), "Spawns a roaring interactive campfire and swirling smoke plume right in front of the player so you can walk through it and test immediately."));
	}

	ImGui::SameLine();
	if (Util::Button(T(TKEY("debug_reset_grid"), "Reset Fluid Grid"))) {
		ResetFluidGrid();
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("%s", T(TKEY("debug_reset_grid_tooltip"), "Clear the card atlas, 3D grid, velocities and test bonfire."));
	}

	if (catStats.testBonfireActive) {
		ImGui::SameLine();
		ImGui::Text("%s", T(TKEY("debug_bonfire_active"), "Test Bonfire Active"));
	}

	const char* backendLabel = gridTelemetry.dx12AsyncActive ?
	                               (gridTelemetry.dx12ComputeQueueUsed ?
										   T(TKEY("backend_dx12_async"), "DX12 SM 6.6 (Async Compute)") :
										   T(TKEY("backend_dx12_direct"), "DX12 SM 6.6 (Direct Compute)")) :
	                               T(TKEY("backend_dx11"), "DX11 SM 5.0 (Compute)");

	ImGui::Text(T(TKEY("debug_backend_info"), "Active Backend: %s | External 3D Wind: %s | GPU: %.2f ms"),
		backendLabel,
		gridTelemetry.externalWindBound ? T(TKEY("state_connected"), "Connected") : T(TKEY("state_disconnected"), "Disconnected"),
		lastGpuMs);

	if (!gridTelemetry.dx12StatusDetail.empty()) {
		ImGui::Text(T(TKEY("debug_dx12_status"), "DX12 Status: %s"), gridTelemetry.dx12StatusDetail.c_str());
	}

	ImGui::Text(T(TKEY("debug_brick_stats"), "Bricks: %u active / %u pool (cleared: %u, LRU evicted: %u) | Brick Size: %.0f units"),
		gridTelemetry.activeBrickCount,
		gridTelemetry.brickCapacity,
		gridTelemetry.newlyClearedCount,
		gridTelemetry.evictedCount,
		gridTelemetry.brickWorldSize);

	ImGui::Text(T(TKEY("debug_emitter_stats"), "Emitters: %u active (%u dynamic, %u tracked static) | Colliders: %u | Suppressed Sprites: %u"),
		catStats.activeEmitterCount,
		catStats.activeDynamicCount,
		catStats.trackedStaticCount,
		catStats.activeColliderCount,
		catStats.suppressedPassCount);

	ImGui::Text("Static Ref Filter: %u rejected on scan | %u evicted live",  // i18n-ignore: developer diagnostic counters
		catStats.rejectedStaticCount,
		catStats.evictedStaticCount);

	ImGui::Text(T(TKEY("debug_grid_origin"), "Grid Origin WS: (%.0f, %.0f, %.0f) | Raymarch Target: %ux%u"),
		gridTelemetry.gridOriginWS.x,
		gridTelemetry.gridOriginWS.y,
		gridTelemetry.gridOriginWS.z,
		gridTelemetry.halfWidth,
		gridTelemetry.halfHeight);

	static float previewScale = 0.45f;
	ImGui::SliderFloat(T(TKEY("debug_preview_scale"), "Preview Scale"), &previewScale, 0.1f, 1.0f, "%.2f");

	if (auto* atlas = hearths.cards.Preview()) {
		BUFFER_VIEWER_NODE_TITLE(atlas, T(TKEY("debug_card_atlas"), "2D Fluid Card Atlas"), previewScale);
	}
	if (auto* previewTex = fluidGrid.GetPreviewTexture()) {
		BUFFER_VIEWER_NODE_TITLE(previewTex, T(TKEY("debug_volumetric_output"), "Sparse Volumetrics Half-Res Raymarch Output"), previewScale);
	}
}

#undef I18N_KEY_PREFIX
