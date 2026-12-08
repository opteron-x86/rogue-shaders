#pragma once

#include <d3d11.h>
#include <string_view>
#include <winrt/base.h>

#include "Features/NeuralTextureCompression.h"
#include "Globals.h"
#include "NTC/NTCCodec.h"

namespace streamlod::adapter
{
	/**
	 * @brief Optional zero-overhead hook allowing StreamLOD texture uploads to resolve sibling .rntc/.ntc archives.
	 *
	 * Must be called on the D3D11 render thread. Returns nullptr immediately when NeuralTextureCompression
	 * or its StreamLOD hook is disabled, or when no neural archive exists for the requested texture path.
	 */
	inline winrt::com_ptr<ID3D11ShaderResourceView> TryAcquireStreamLodNeuralTexture(
		std::string_view a_texturePath,
		ntc::MapSemantic a_semantic)
	{
		const auto& ntcFeature = globals::features::neuralTextureCompression;
		if (!ntcFeature.IsStreamLODHookActive() || a_texturePath.empty()) [[likely]] {
			return nullptr;
		}

		auto* codec = ntc::NTCCodec::GetSingleton();
		if (!codec) {
			return nullptr;
		}

		const auto decoded = codec->ResolveAndDecodeForTexturePath(
			a_texturePath,
			ntcFeature.settings.PreferLibNTC,
			ntcFeature.settings.PreferDX12Compute);
		if (!decoded) {
			return nullptr;
		}

		const auto* map = decoded->FindMap(a_semantic);
		if (!map || !map->IsValid()) {
			return nullptr;
		}

		codec->RecordStreamLODInterceptHit();
		return map->texture->srv;
	}
}  // namespace streamlod::adapter
