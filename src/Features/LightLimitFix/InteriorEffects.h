#pragma once

#include <cstdint>
#include <iterator>
#include <string_view>

// Match individual effect draws. A texture alone is ambiguous because
// different objects can share the same atlas.
namespace LLFInteriorEffects
{
	enum Layer : uint8_t
	{
		None = 0,
		Glow = 1,
		LowMist = 2,
		Beam = 4,
		FireDisc = 8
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

	inline constexpr std::string_view CandleGlowTexture = "textures/effects/candleglow01.dds";
	inline constexpr std::string_view EmbersGlowTexture = "textures/embershd/mx_lightglow05.dds";

	constexpr bool CandleGlow(std::string_view texture, std::string_view shape)
	{
		return PathEquals(texture, CandleGlowTexture) && PathEquals(shape, "candleglow01");
	}

	constexpr uint8_t TextureLayers(std::string_view a_path)
	{
		if (PathEquals(a_path, EmbersGlowTexture))
			return FireDisc;
		if (PathEquals(a_path, "textures/effects/glowsoft01.dds") || PathEquals(a_path, "textures/effects/glowslightflash.dds") ||
			PathEquals(a_path, CandleGlowTexture))
			return Glow;
		if (PathEquals(a_path, "textures/effects/cloudtile.dds"))
			return LowMist;
		// Beam dust models paint the shaft with the same texture as low mist.
		// Their separate DustTiny particle draw is never a candidate.
		if (PathEquals(a_path, "textures/effects/cloudtilelight.dds"))
			return LowMist | Beam;
		if (PathEquals(a_path, "textures/effects/cloudtilelight_dim.dds"))
			return Beam;
		if (PathEquals(a_path, "textures/effects/cloudtest.dds") || PathEquals(a_path, "textures/effects/dimfog.dds"))
			return Beam;
		return None;
	}

	// Embers XD replaces stock meshes and adds MSTT records of its own.
	// Match the originating plugin, local ID and model before testing
	// individual draws. A texture or the winning ESP alone is ambiguous.
	constexpr bool FireModel(std::string_view plugin, uint32_t localID, std::string_view model)
	{
		if (PathEquals(plugin, "skyrim.esm")) {
			if (localID == 0x35F49)
				return PathEquals(model, "clutter/woodfires/campfire01burning.nif");
			switch (localID) {
			case 0x33DA4:
			case 0x106112:
				return PathEquals(model, "effects/fxfirewithembers01.nif");
			case 0xCD823:
				return PathEquals(model, "effects/fxfirewithembers01_lite.nif");
			case 0xCD824:
				return PathEquals(model, "effects/fxfirewithembers01_cheap.nif");
			case 0x33DA9:
				return PathEquals(model, "effects/fxfirewithembers02.nif");
			case 0x4318B:
				return PathEquals(model, "effects/fxfirewithemberslogs01.nif");
			case 0x35F4A:
				return PathEquals(model, "clutter/woodfires/fireplacewood01burning.nif");
			default:
				return false;
			}
		}
		if (!PathEquals(plugin, "embers xd.esp"))
			return false;
		if (localID == 0x135210)
			return PathEquals(model, "effects/fxfirepit01.nif");
		switch (localID) {
		case 0x19F741:
			return PathEquals(model, "effects/fxfirewithembers01_brazier.nif");
		case 0x17C026:
			return PathEquals(model, "effects/fxfirewithembers02.nif");
		case 0x6A956:
			return PathEquals(model, "effects/fxfirewithembers04.nif");
		case 0x19F73F:
			return PathEquals(model, "effects/fxfirewithembers05.nif");
		case 0x982A3:
			return PathEquals(model, "effects/fxfirewithemberslogs02.nif");
		case 0xC5BB1:
			return PathEquals(model, "effects/fxfirewithemberslogs03.nif");
		case 0xE92FF:
			return PathEquals(model, "effects/fxfirewithemberslogs04.nif");
		default:
			return false;
		}
	}

	constexpr bool EmbersFireDisc(std::string_view plugin, uint32_t localID, std::string_view model,
		std::string_view parent, std::string_view shape)
	{
		if (!PathEquals(shape, "glow01:0") || !FireModel(plugin, localID, model))
			return false;
		if (localID == 0x35F49)
			return PathEquals(parent, "mx_glow01");
		if (localID == 0x135210)
			return PathEquals(parent, "glow01") || PathEquals(parent, "glow02") || PathEquals(parent, "glow03");
		return PathEquals(parent, "glow01");
	}

	// The soft disc on stock fires is one named shape inside the fire.
	// Require the original base, model, texture and geometry together.
	constexpr bool FireGlow(uint32_t id, std::string_view model, std::string_view shape)
	{
		switch (id) {
		case 0x33DA4:
		case 0x106112:
			return PathEquals(model, "effects/fxfirewithembers01.nif") && PathEquals(shape, "glow:0");
		case 0xCD823:
			return PathEquals(model, "effects/fxfirewithembers01_lite.nif") && PathEquals(shape, "glow04:0");
		case 0x33DA9:
			return PathEquals(model, "effects/fxfirewithembers02.nif") && PathEquals(shape, "glow02:0");
		case 0x4318B:
			return PathEquals(model, "effects/fxfirewithemberslogs01.nif") && PathEquals(shape, "glow03:0");
		default:
			return false;
		}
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
			if (a_baseID < 0xA6C3B) {
				// Normal, large, dim, and large dim. Each series has five meshes.
				constexpr uint32_t ids[][5]{
					{ 0x6ED53, 0x65121, 0x6512C, 0x65128, 0x6ED47 },
					{ 0x6ED5F, 0x6ED60, 0x6ED61, 0x6ED62, 0x6ED63 },
					{ 0xA6C1F, 0xA6C20, 0xA696F, 0xA6C25, 0xA6C26 },
					{ 0xA6C21, 0xA6C22, 0xA696E, 0xA6C23, 0xA6C24 }
				};
				constexpr std::string_view prefixes[]{
					"fxambbeamdust", "fxambbeamdustbig", "fxambbeamdust_dim", "fxambbeamdustbig_dim"
				};
				if (a_model.size() < 6)
					return false;
				const auto suffix = a_model.substr(a_model.size() - 6);
				if (suffix[0] != '0' || suffix[1] < '0' || suffix[1] > '4' || !PathEquals(suffix.substr(2), ".nif"))
					return false;
				for (size_t i = 0; i < std::size(prefixes); ++i) {
					if (ids[i][suffix[1] - '0'] == a_baseID)
						return PathEquals(a_model.substr(0, a_model.size() - 6), prefixes[i]);
				}
				return false;
			}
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

	constexpr bool IsStockEffect(uint8_t a_layers, uint32_t a_baseID, std::string_view a_model)
	{
		constexpr std::string_view folder = "effects/ambient/";
		if (!PathEquals(a_model.substr(0, folder.size()), folder))
			return false;
		const auto leaf = a_model.substr(folder.size());
		return ((a_layers & Glow) && Matches(Glow, a_baseID, leaf)) ||
		       ((a_layers & LowMist) && Matches(LowMist, a_baseID, leaf)) ||
		       ((a_layers & Beam) && Matches(Beam, a_baseID, leaf));
	}
}
