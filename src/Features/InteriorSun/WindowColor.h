#pragma once

#include "Buffer.h"

#include <array>
#include <optional>
#include <unordered_map>

namespace InteriorSunWindows
{
	/** @brief Cache asynchronous diffuse-color votes for the lifetime of a cell. */
	struct ColorClassifier
	{
		/** @brief Nullopt until the GPU has classified this diffuse texture. */
		std::optional<bool> Check(ID3D11ShaderResourceView* diffuse);

	private:
		struct Probe
		{
			winrt::com_ptr<ID3D11ShaderResourceView> source;
			winrt::com_ptr<ID3D11Buffer> readback;
			bool colored{};
		};
		std::unordered_map<ID3D11ShaderResourceView*, Probe> probes;
		winrt::com_ptr<ID3D11ComputeShader> shader;
		winrt::com_ptr<ID3D11Buffer> result;
		winrt::com_ptr<ID3D11UnorderedAccessView> output;
	};

	/** @brief Two low-resolution transmittance slices. White means unattenuated light. */
	struct ColorMap
	{
		static constexpr UINT size = 512;
		static constexpr float clear[4]{ 1, 1, 1, 0 };
		std::unique_ptr<Texture2D> texture;
		std::array<winrt::com_ptr<ID3D11RenderTargetView>, 2> targets;
		winrt::com_ptr<ID3D11PixelShader> shader;
		winrt::com_ptr<ID3D11BlendState> multiply;
		winrt::com_ptr<ID3D11RasterizerState> raster;
		std::unique_ptr<Texture2D> preview;
		uint32_t written{};

		/** @brief Allocate only after a caster has been classified as colored. */
		bool Initialize(const wchar_t* path);
		/** @brief ImGui samples 2D textures, so copy a single slice on demand. */
		ID3D11ShaderResourceView* Preview(UINT slice);
	};
}
