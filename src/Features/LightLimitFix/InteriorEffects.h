#pragma once

#include <cstdint>
#include <iterator>
#include <string_view>

// These are separate placed effects, not the light or the fire in a fixture.
// A texture on its own is not an identifier. Other objects use the same atlases.
namespace LLFInteriorEffects
{
	enum Layer : uint8_t
	{
		None = 0,
		Glow = 1,
		LowMist = 2,
		Beam = 4
	};

	constexpr uint8_t Mask(bool a_glow, bool a_mist, bool a_beam)
	{
		return static_cast<uint8_t>((a_glow ? Glow : None) | (a_mist ? LowMist : None) | (a_beam ? Beam : None));
	}

	// Paths come from a BSFixedString or a TESModel. Avoid allocations in the draw hook.
	constexpr bool PathEquals(std::string_view a_path, std::string_view a_lower)
	{
		if (a_path.size() != a_lower.size())
			return false;
		for (size_t i = 0; i < a_path.size(); ++i) {
			char c = a_path[i];
			if (c == '\\')
				c = '/';
			else if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
			if (c != a_lower[i])
				return false;
		}
		return true;
	}

	constexpr Layer TextureLayer(std::string_view a_path)
	{
		if (PathEquals(a_path, "textures/effects/glowsoft01.dds"))
			return Glow;
		if (PathEquals(a_path, "textures/effects/cloudtile.dds") || PathEquals(a_path, "textures/effects/cloudtilelight.dds"))
			return LowMist;
		if (PathEquals(a_path, "textures/effects/cloudtest.dds") || PathEquals(a_path, "textures/effects/dimfog.dds"))
			return Beam;
		return None;
	}

	// Full Skyrim.esm base IDs. Never discard a mod index by masking to 24 bits.
	// Only the flat dry FXMistLow sheets are in scope. Keep smoke, swirls, wet
	// mist, falling dust, water spray and animated fire and spell particles.
	constexpr bool Matches(Layer a_layer, uint32_t a_baseID, std::string_view a_model)
	{
		if (a_layer == Glow) {
			constexpr std::string_view fill[]{
				"fxglowfillrndlitdim.nif", "fxglowfillrndlitmid.nif", "fxglowfillrndlitxbrt.nif",
				"fxglowfillrndlitxdim.nif", "fxglowfillrndlitbrt.nif"
			};
			constexpr std::string_view flat[]{
				"fxglowflatrndxdim.nif", "fxglowflatrnddim.nif", "fxglowflatrndmid.nif",
				"fxglowflatrndbrt.nif", "fxglowflatrndxbrt.nif"
			};
			if (a_baseID - 0x2EB0Du < std::size(fill))
				return PathEquals(a_model, fill[a_baseID - 0x2EB0Du]);
			if (a_baseID - 0x75DD8u < std::size(flat))
				return PathEquals(a_model, flat[a_baseID - 0x75DD8u]);
		} else if (a_layer == LowMist) {
			constexpr std::string_view sheets[]{
				"fxmistlow01longhalfvis.nif", "fxmistlow01long.nif", "fxmistlow02.nif",
				"fxmistlow02halfvis.nif", "fxmistlow01.nif", "fxmistlow01halfvis.nif"
			};
			constexpr std::string_view adjusted[]{
				"fxmistlow01halfvisadjust.nif", "fxmistlow02halfvisadjust.nif", "fxmistlow01longhalfvisadjust.nif",
				"fxmistlow01longadjust.nif", "fxmistlow01adjust.nif", "fxmistlow02adjust.nif"
			};
			if (a_baseID - 0x7776Eu < std::size(sheets))
				return PathEquals(a_model, sheets[a_baseID - 0x7776Eu]);
			if (a_baseID - 0x1643Du < std::size(adjusted))
				return PathEquals(a_model, adjusted[a_baseID - 0x1643Du]);
			return a_baseID == 0xAAEDA && PathEquals(a_model, "fxmistlow01long_inverted.nif");
		} else if (a_layer == Beam) {
			if (a_baseID == 0xAA8F5 || a_baseID == 0xAA8F6)
				return PathEquals(a_model, a_baseID == 0xAA8F5 ? "fxambbeamslowfogbrt02.nif" : "fxambbeamslowfogbrt01.nif");
			constexpr std::string_view series[]{
				"fxambbeamslowfog", "fxambbeamslowfogbig", "fxambbeamslowfog_dim", "fxambbeamslowfogbig_dim"
			};
			// Four consecutive Skyrim.esm series, each numbered 00 through 04.
			const uint32_t index = a_baseID - 0xA6C3Bu;
			if (index >= std::size(series) * 5)
				return false;
			const auto prefix = series[index / 5];
			return a_model.size() == prefix.size() + 6 && PathEquals(a_model.substr(0, prefix.size()), prefix) &&
			       a_model[prefix.size()] == '0' && a_model[prefix.size() + 1] == '0' + static_cast<int>(index % 5) &&
			       PathEquals(a_model.substr(prefix.size() + 2), ".nif");
		}
		return false;
	}

	constexpr bool IsStockEffect(Layer a_layer, uint32_t a_baseID, std::string_view a_model)
	{
		constexpr std::string_view folder = "effects/ambient/";
		return PathEquals(a_model.substr(0, folder.size()), folder) && Matches(a_layer, a_baseID, a_model.substr(folder.size()));
	}
}
