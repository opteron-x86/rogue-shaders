#include "ENBEffectPostPass.h"

#include "../TextureManager.h"

namespace
{
	/** @brief Keeps TextureScratch matched to TextureSDRTemp's size and format so CopyResource stays valid across dynamic Float16/UNORM switches. */
	TextureManager::Texture* EnsureScratchTexture(
		std::unordered_map<std::string, TextureManager::Texture>& a_cache,
		const TextureManager::Texture* a_sdrTemp)
	{
		if (!a_sdrTemp || !a_sdrTemp->texture)
			return nullptr;

		D3D11_TEXTURE2D_DESC sdrDesc{};
		a_sdrTemp->texture->GetDesc(&sdrDesc);

		auto& scratch = a_cache["TextureScratch"];
		bool needsCreate = !scratch.texture || !scratch.rtv || !scratch.srv;
		if (!needsCreate) {
			D3D11_TEXTURE2D_DESC scratchDesc{};
			scratch.texture->GetDesc(&scratchDesc);
			needsCreate = scratchDesc.Width != sdrDesc.Width ||
			              scratchDesc.Height != sdrDesc.Height ||
			              scratchDesc.Format != sdrDesc.Format;
		}

		if (needsCreate)
			scratch = Effect::CreateTexture(sdrDesc.Width, sdrDesc.Height, sdrDesc.Format, "ENBEffectPostPass::TextureScratch");

		return scratch.texture ? &scratch : nullptr;
	}
}

void ENBEffectPostPass::Execute()
{
	auto& textureManager = TextureManager::GetSingleton();

	auto* textureSDRTemp = textureManager.GetCommonTexture("TextureSDRTemp");
	auto* textureSDRTemp2 = textureManager.GetCommonTexture("TextureSDRTemp2");
	auto* textureScratch = EnsureScratchTexture(effectTextureCache, textureSDRTemp);

	if (!textureSDRTemp || !textureSDRTemp2 || !textureScratch) {
		return;
	}

	auto [executed, inOutput, inTemp] = ExecuteTechniqueSequence(GetSelectedTechnique(), textureSDRTemp->srv.get(), *textureSDRTemp2, *textureScratch);

	if (executed && inOutput) {
		textureManager.SwapTextures("TextureSDRTemp", "TextureSDRTemp2");
	} else if (executed && inTemp) {
		globals::d3d::context->CopyResource(textureSDRTemp->texture.get(), textureScratch->texture.get());
	}
}

void ENBEffectPostPass::UpdateEffectVariables()
{
	auto* textureSDRTemp = TextureManager::GetSingleton().GetCommonTexture("TextureSDRTemp");
	SetShaderResourceVariable("TextureOriginal", textureSDRTemp ? textureSDRTemp->srv.get() : nullptr);
}

void ENBEffectPostPass::CreateEffectTextures()
{
	// Match TextureSDRTemp exactly, since Execute copies the scratch result into it with CopyResource
	EnsureScratchTexture(effectTextureCache, TextureManager::GetSingleton().GetCommonTexture("TextureSDRTemp"));
}
