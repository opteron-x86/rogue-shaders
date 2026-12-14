#include "Composite.h"

#include "CODBloom.h"
#include "ColorGrading.h"
#include "Features/LinearLighting.h"
#include "Features/PostProcessing.h"
#include "HistogramAutoExposure.h"
#include "LensFlare.h"
#include "LocalExposure.h"
#include "PhysicalGlare.h"
#include "PhysicalLens.h"

#include "RasterPass.h"

#include "ShaderCache.h"
#include "State.h"
#include "Util.h"

uint Composite::ConfiguredFlags() const
{
	if (!owner)
		return NONE;

	auto* bloom = owner->GetPipelineFeature<CODBloom>(PostProcessing::FeaturePipelineIndex::CODBloom);
	auto* flare = owner->GetPipelineFeature<LensFlare>(PostProcessing::FeaturePipelineIndex::LensFlare);
	auto* physicalLens = owner->GetPipelineFeature<PhysicalLens>(PostProcessing::FeaturePipelineIndex::PhysicalLens);
	auto* glare = owner->GetPipelineFeature<PhysicalGlare>(PostProcessing::FeaturePipelineIndex::PhysicalGlare);
	auto* exposure = owner->GetPipelineFeature<HistogramAutoExposure>(PostProcessing::FeaturePipelineIndex::AutoExposure);
	auto* localExposure = owner->GetPipelineFeature<LocalExposure>(PostProcessing::FeaturePipelineIndex::LocalExposure);

	return ((bloom && bloom->enabled) ? BLOOM : NONE) |
	       ((flare && flare->enabled) ? FLARE : NONE) |
	       ((glare && glare->enabled) ? GLARE : NONE) |
	       ((physicalLens && physicalLens->enabled) ? PHYSICAL_LENS : NONE) |
	       ((exposure && exposure->IsActive()) ? EXPOSURE : NONE) |
	       ((localExposure && localExposure->enabled) ? LOCAL_EXPOSURE : NONE);
}

void Composite::UpdateAutoEnabled()
{
	if (owner)
		enabled = globals::state->preExposure != 1.0f || ConfiguredFlags() != NONE;
}

void Composite::WarmConfiguredShaders(const ColorGrading* grading)
{
	const uint flags = ConfiguredFlags();
	if (flags == NONE && globals::state->preExposure == 1.0f)
		return;
	if (flags & PHYSICAL_LENS)
		CompileRasterShaders(flags, flags + 1);
	if (!globals::features::linearLighting.IsLinearLightingActive())
		return;
	if (!grading || !grading->IsActive())
		CompileRasterShaders(flags, flags + 1, Output::Converted);
	else if (!grading->settings.skipLUT)
		CompileRasterShaders(flags, flags + 1, Output::Graded);
}

void Composite::SetupResources()
{
	compositeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CompositeCB>(), "Composite Parameters");

	D3D11_SAMPLER_DESC samplerDesc = {
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.MaxAnisotropy = 1,
		.MinLOD = 0,
		.MaxLOD = D3D11_FLOAT32_MAX
	};
	DX::ThrowIfFailed(globals::d3d::device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
	Util::SetResourceName(linearClampSampler.get(), "Composite::LinearClampSampler");

	CompileRasterShaders();
}

void Composite::ClearShaderCache()
{
	BumpShaderGeneration();
	{
		std::lock_guard lock(shaderMutex);
		shaderRequested.fill(false);
		for (auto& shader : compositeShaders) {
			if (shader) {
				shader->Release();
				shader.detach();
			}
		}
	}

	CompileRasterShaders();
}

void Composite::CompileRasterShaders(uint firstFlags, uint endFlags, Output output)
{
	std::vector<PixelShaderCompileInfo> shaderInfos;

	for (uint flags = firstFlags; flags < endFlags; flags++) {
		const uint index = ShaderIndex(flags, output);
		{
			std::lock_guard lock(shaderMutex);
			if (shaderRequested[index])
				continue;
			shaderRequested[index] = true;
		}
		std::vector<std::pair<const char*, const char*>> defines;
		if (flags & BLOOM)
			defines.push_back({ "HAS_BLOOM", "" });
		if (flags & FLARE)
			defines.push_back({ "HAS_LENS_FLARE", "" });
		if (flags & GLARE)
			defines.push_back({ "HAS_GLARE", "" });
		if (flags & EXPOSURE)
			defines.push_back({ "HAS_EXPOSURE", "" });
		if (flags & LOCAL_EXPOSURE)
			defines.push_back({ "HAS_LOCAL_EXPOSURE", "" });
		if (flags & PHYSICAL_LENS)
			defines.push_back({ "HAS_PHYSICAL_LENS", "" });
		if (output == Output::Graded)
			defines.push_back({ "COMPOSITE_APPLY_LUT", "" });
		if (output == Output::Converted)
			defines.push_back({ "COMPOSITE_CONVERT_OUTPUT", "" });

		shaderInfos.push_back({ &compositeShaders[index], "composite.ps.hlsl", std::move(defines), "PSComposite" });
	}

	if (!shaderInfos.empty())
		CompileRasterShadersAsync(L"Data\\Shaders\\PostProcessing\\Composite", {}, shaderInfos);
}

void Composite::Draw(TextureInfo& inout_tex)
{
	Draw(inout_tex, nullptr, {});
}

Composite::Output Composite::Draw(TextureInfo& inout_tex, ColorGrading* grading, ConversionTarget conversion)
{
	if (!owner)
		return Output::Composite;

	auto* bloom = owner->GetPipelineFeature<CODBloom>(PostProcessing::FeaturePipelineIndex::CODBloom);
	auto* flare = owner->GetPipelineFeature<LensFlare>(PostProcessing::FeaturePipelineIndex::LensFlare);
	auto* physicalLens = owner->GetPipelineFeature<PhysicalLens>(PostProcessing::FeaturePipelineIndex::PhysicalLens);
	auto* glare = owner->GetPipelineFeature<PhysicalGlare>(PostProcessing::FeaturePipelineIndex::PhysicalGlare);
	auto* exposure = owner->GetPipelineFeature<HistogramAutoExposure>(PostProcessing::FeaturePipelineIndex::AutoExposure);
	auto* localExposure = owner->GetPipelineFeature<LocalExposure>(PostProcessing::FeaturePipelineIndex::LocalExposure);

	bool hasBloom = bloom && bloom->enabled && bloom->GetBloomOutput().srv;
	ID3D11ShaderResourceView* bloomDirtSRV = hasBloom ? bloom->GetDirtSRV() : nullptr;
	bool hasBloomDirt = bloomDirtSRV != nullptr && bloom->settings.DirtIntensity > 0.f;
	ID3D11ShaderResourceView* halationSRV = hasBloom ? bloom->GetHalationOutput().srv : nullptr;
	bool hasHalation = halationSRV != nullptr && bloom->settings.HalationStrength > 0.f;
	bool hasFlare = flare && flare->enabled && flare->GetGhostHaloOutput().srv;
	bool hasPhysicalFlare = physicalLens && physicalLens->enabled && physicalLens->GetOutput().srv;
	bool hasPhysicalLens = physicalLens && physicalLens->enabled && physicalLens->GetCameraMapSRV();
	bool hasPhysicalWave = physicalLens && physicalLens->enabled && physicalLens->GetDiffractionCB();
	bool hasGlare = glare && glare->enabled && glare->GetGlareOutput().srv;
	bool hasExposure = exposure && exposure->IsActive() && exposure->GetAdaptationSRV();
	bool hasLocalExposure = localExposure && localExposure->enabled &&
	                        localExposure->GetLogLuminanceSRV() &&
	                        localExposure->GetLuminanceGridSRV() &&
	                        localExposure->GetBlurredLuminanceSRV() &&
	                        localExposure->GetConstantBuffer();
	bool hasPhysical = hasPhysicalFlare || hasPhysicalLens || hasPhysicalWave;

	uint flags = (hasBloom ? BLOOM : 0) | (hasFlare ? FLARE : 0) | (hasGlare ? GLARE : 0) | (hasExposure ? EXPOSURE : 0) | (hasLocalExposure ? LOCAL_EXPOSURE : 0) | (hasPhysical ? PHYSICAL_LENS : 0);

	if (hasPhysical) {
		CompileRasterShaders(flags, flags + 1);
		if (!AllShadersReady({ &compositeShaders[flags] })) {
			// Keep established effects while the on-demand lens variant compiles.
			hasPhysicalFlare = hasPhysicalLens = hasPhysicalWave = hasPhysical = false;
			flags &= ~PHYSICAL_LENS;
		}
	}
	if (flags == NONE && globals::state->preExposure == 1.0f)
		return Output::Composite;
	if (!AllShadersReady({ &compositeShaders[flags] }))
		return Output::Composite;

	if (!owner->GetFullscreenVS())
		return Output::Composite;
	if (hasPhysical && !emptyWaveCB) {
		emptyWaveCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PhysicalLensImaging::DiffractionParameters>(), "Composite::InactiveDiffraction");
		emptyWaveCB->Update(PhysicalLensImaging::DiffractionParameters{});
	}

	// When the transforms run separately, preserve exposed HDR values in FP32.
	const bool linear = globals::features::linearLighting.IsLinearLightingActive();
	Output output = Output::Composite;
	Texture2D* target = nullptr;
	const char* passName = "PostProcessing::Composite";
	if (linear && grading && !grading->settings.skipLUT) {
		CompileRasterShaders(flags, flags + 1, Output::Graded);
		if (AllShadersReady({ &compositeShaders[ShaderIndex(flags, Output::Graded)] }) && grading->PrepareDraw()) {
			target = owner->GetColorTarget(inout_tex.tex, DXGI_FORMAT_R16G16B16A16_FLOAT);
			if (target) {
				output = Output::Graded;
				passName = "PostProcessing::CompositeAndColorGrading";
			}
		}
	} else if (linear && conversion.format != DXGI_FORMAT_UNKNOWN && conversion.constants) {
		CompileRasterShaders(flags, flags + 1, Output::Converted);
		if (AllShadersReady({ &compositeShaders[ShaderIndex(flags, Output::Converted)] })) {
			target = owner->GetColorTarget(inout_tex.tex, conversion.format);
			if (target) {
				output = Output::Converted;
				passName = "PostProcessing::CompositeAndConvertToTarget";
			}
		}
	}
	if (!target) {
		target = owner->GetColorTarget(inout_tex.tex, linear ? DXGI_FORMAT_R32G32B32A32_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT);
		if (!target)
			return Output::Composite;
	}

	const bool applyLUT = output == Output::Graded;
	const bool convertOutput = output == Output::Converted;
	auto state = globals::state;
	auto context = globals::d3d::context;

	globals::profiler->BeginPass(passName);
	state->BeginPerfEvent("Composite");
	if (applyLUT)
		grading->UpdateConstantsAndLUT();

	ID3D11PixelShader* shader = compositeShaders[ShaderIndex(flags, output)].get();

	// Bind resources:
	//   t0 = main color (inout_tex)
	//   t1 = accumulated bloom mip 1 (if available)
	//   t2 = half-resolution ghosts and halo (if available)
	//   t3 = glare texture (if available)
	//   t4 = adaptation buffer (if exposure enabled)
	//   t5 = original scene log luminance (if local exposure enabled)
	//   t6 = edge-aware luminance grid
	//   t7 = blurred luminance
	//   t8 = half-resolution physical lens ghosts (independent of t2)
	//   t9 = spectral image mapping and transmission
	//   t10-t14 = diffraction core, ownership, sources, tile masks, PSF
	//   t15/b0/s2 = fused color grading LUT, constants and sampler
	//   t16 = bloom lens dirt mask (saved/restored manually when bloom is active)
	//   t17 = reserved by SharedData::DepthTexture (left untouched)
	//   t18 = physical film halation (saved/restored manually when bloom is active)
	//   b0 = final output conversion constants on the conversion variant
	//   b4 = physical diffraction sampling (zeroed when inactive)
	//   rtv0 = output
	//   b1 = auto exposure constant buffer (if exposure enabled)
	//   b2 = local exposure constant buffer (if local exposure enabled)
	//   b3 = final bloom/flare sampling parameters
	//   s0 = linear clamp (local exposure, flare, physical lens, lens dirt), s1 = linear border (bloom & halation)
	std::array<ID3D11ShaderResourceView*, 16> srvs = {};
	const uint srvCount = applyLUT ? 16 : (hasPhysical ? 15 : 8);

	srvs[0] = inout_tex.srv;
	if (applyLUT)
		srvs[15] = grading->texLUT->srv.get();
	if (hasPhysicalWave || hasPhysicalFlare) {
		auto wave = physicalLens->GetDiffractionSRVs();
		std::copy(wave.begin(), wave.end(), srvs.begin() + 10);
	}
	if (hasPhysicalLens)
		srvs[9] = physicalLens->GetCameraMapSRV();
	if (hasPhysicalFlare)
		srvs[8] = physicalLens->GetOutput().srv;

	if (hasBloom) {
		auto bloomOutput = bloom->GetBloomOutput();
		srvs[1] = bloomOutput.srv;
	}
	if (hasFlare) {
		auto flareOutput = flare->GetGhostHaloOutput();
		srvs[2] = flareOutput.srv;
	}
	if (hasGlare) {
		auto glareOutput = glare->GetGlareOutput();
		srvs[3] = glareOutput.srv;
	}
	if (hasExposure) {
		srvs[4] = exposure->GetAdaptationSRV();
	}
	if (hasLocalExposure) {
		srvs[5] = localExposure->GetLogLuminanceSRV();
		srvs[6] = localExposure->GetLuminanceGridSRV();
		srvs[7] = localExposure->GetBlurredLuminanceSRV();
	}

	uint width = target->desc.Width;
	uint height = target->desc.Height;

	CompositeCB cbData = {};
	cbData.OutputSize[0] = (float)width;
	cbData.OutputSize[1] = (float)height;
	if (hasBloom) {
		cbData.BloomRadius = bloom->settings.UpsampleRadius;
		cbData.BloomIntensity = bloom->settings.BlendFactor;
		cbData.BloomTint[0] = bloom->settings.BloomTint.x;
		cbData.BloomTint[1] = bloom->settings.BloomTint.y;
		cbData.BloomTint[2] = bloom->settings.BloomTint.z;
		cbData.BloomSaturation = bloom->settings.BloomSaturation;
		cbData.BloomAnamorphicScaleX = 1.f / bloom->GetEffectiveAnamorphicSqueeze();
		cbData.BloomDirtIntensity = hasBloomDirt ? bloom->settings.DirtIntensity : 0.f;
		cbData.HasHalation = hasHalation ? 1.f : 0.f;
	}
	if (hasFlare) {
		cbData.FlareSize[0] = (float)flare->texGhostHalo->desc.Width;
		cbData.FlareSize[1] = (float)flare->texGhostHalo->desc.Height;
		std::copy(flare->settings.Tint.begin(), flare->settings.Tint.end(), cbData.FlareTint);
		cbData.FlareIntensity = flare->settings.Intensity;
	}
	cbData.HasPhysicalFlare = hasPhysicalFlare ? 1.f : 0.f;
	cbData.HasPhysicalLens = hasPhysicalLens ? 1.f : 0.f;
	compositeCB->Update(cbData);
	std::array<ID3D11SamplerState*, 2> samplers = {
		hasLocalExposure ? localExposure->linearSampler.get() : (hasFlare ? flare->colorSampler.get() : ((hasPhysicalFlare || hasPhysicalLens || hasPhysicalWave) ? physicalLens->sampler.get() : (hasBloomDirt ? linearClampSampler.get() : nullptr))),
		hasBloom ? bloom->colorSampler.get() : nullptr
	};

	{
		PostProcessingRaster::RasterPass pass(context, srvCount, applyLUT ? 3 : 2);
		winrt::com_ptr<ID3D11ShaderResourceView> savedDirtSRV;
		winrt::com_ptr<ID3D11ShaderResourceView> savedHalationSRV;

		if (hasExposure) {
			ID3D11Buffer* cb = exposure->GetConstantBuffer();
			context->PSSetConstantBuffers(1, 1, &cb);
		}
		if (hasLocalExposure) {
			ID3D11Buffer* cb = localExposure->GetConstantBuffer();
			context->PSSetConstantBuffers(2, 1, &cb);
		}
		ID3D11Buffer* cb = compositeCB->CB();
		context->PSSetConstantBuffers(3, 1, &cb);
		if (hasPhysical) {
			cb = hasPhysicalWave ? physicalLens->GetDiffractionCB() : emptyWaveCB->CB();
			context->PSSetConstantBuffers(4, 1, &cb);
		}
		context->PSSetSamplers(0, (uint)samplers.size(), samplers.data());
		if (applyLUT) {
			cb = grading->colorCB->CB();
			context->PSSetConstantBuffers(0, 1, &cb);
			ID3D11SamplerState* sampler = grading->linearSampler.get();
			context->PSSetSamplers(2, 1, &sampler);
		} else if (convertOutput) {
			context->PSSetConstantBuffers(0, 1, &conversion.constants);
		}
		context->PSSetShaderResources(0, srvCount, srvs.data());
		if (hasBloom) {
			// RasterPass preserves t0-t15; t17 belongs to SharedData::DepthTexture, so bind/restore t16 and t18 individually.
			context->PSGetShaderResources(16, 1, savedDirtSRV.put());
			context->PSGetShaderResources(18, 1, savedHalationSRV.put());
			ID3D11ShaderResourceView* dirtBind = hasBloomDirt ? bloomDirtSRV : nullptr;
			ID3D11ShaderResourceView* halationBind = hasHalation ? halationSRV : nullptr;
			context->PSSetShaderResources(16, 1, &dirtBind);
			context->PSSetShaderResources(18, 1, &halationBind);
		}
		pass.SetTargets({ target->rtv.get() }, (float)width, (float)height);
		pass.SetShaders(owner->GetFullscreenVS(), shader);
		pass.Draw();

		// cleanup
		srvs.fill(nullptr);
		context->PSSetShaderResources(0, srvCount, srvs.data());
		if (hasBloom) {
			ID3D11ShaderResourceView* restoreDirt = savedDirtSRV.get();
			ID3D11ShaderResourceView* restoreHalation = savedHalationSRV.get();
			context->PSSetShaderResources(16, 1, &restoreDirt);
			context->PSSetShaderResources(18, 1, &restoreHalation);
		}
	}

	inout_tex = { target->resource.get(), target->srv.get() };
	state->EndPerfEvent();
	globals::profiler->EndPass();
	if (applyLUT)
		grading->FinishDraw(*target);
	return output;
}
