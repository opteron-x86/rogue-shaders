#pragma once

namespace GI
{
	enum class Backend
	{
		Off,
		ScreenSpace,
		RadianceCascades,
		RayTraced
	};

	// The existing Enabled fields are the only persisted preference. Old packs
	// can enable several backends, in which case Deferred's priority still wins.
	struct Selection
	{
		bool screenSpace;
		bool radianceCascades;
		bool rayTraced;

		/** @brief Resolves overlapping legacy flags using the renderer's priority. */
		constexpr Backend Preferred() const
		{
			if (rayTraced)
				return Backend::RayTraced;
			if (radianceCascades)
				return Backend::RadianceCascades;
			return screenSpace ? Backend::ScreenSpace : Backend::Off;
		}

		/** @brief Maps an explicit choice to the three existing Enabled flags. */
		static constexpr Selection Exclusive(Backend backend)
		{
			return { backend == Backend::ScreenSpace, backend == Backend::RadianceCascades, backend == Backend::RayTraced };
		}

		/** @brief Resolves the selected backend for this headset without changing the saved flags. */
		constexpr Backend Resolve(bool vr, bool screenSpaceLoaded) const
		{
			const auto selected = Preferred();
			if (vr && selected == Backend::RadianceCascades)
				return screenSpaceLoaded ? Backend::ScreenSpace : Backend::Off;
			return selected;
		}

		// A mono pack may explicitly disable SSGI. Keep its preference intact in VR.
		constexpr bool RequestScreenSpace(bool vr) const
		{
			return screenSpace || (vr && radianceCascades);
		}
	};

	/** @brief Whether a ready GI backend or the live preview consumes online predictions. */
	constexpr bool HasNRCConsumer(const auto& rayTraced, const auto& cascades, bool preview)
	{
		// Do not probe cascade shader readiness on the default, opted-out path.
		return preview || rayTraced.IsGIActive() || (cascades.settings.EnableNRCFallback && cascades.IsGIActive());
	}

	/** @brief Reads the enabled flags of installed, loaded GI backends. */
	Selection GetSelection();

	/** @brief Applies one exclusive preference to the existing per-feature settings. */
	void SelectBackend(Backend backend);
}
