#ifndef __STOCHASTIC_ALPHA_HLSLI__
#define __STOCHASTIC_ALPHA_HLSLI__

// Shared spatio-temporal blue-noise stochastic transparency utilities.
// Consumed by Lighting (Hair/Foliage), RunGrass, FurShells, and StreamLOD Gaussian Surfels.
// SM 5.0+ compliant, zero extra texture bindings, NaN-safe.

namespace StochasticAlpha
{
	// Bitmask mirrors ExtendedTranslucency::StochasticAlphaFlag in src/Features/ExtendedTranslucency.h.
	namespace Flags
	{
		static const uint HairFoliage = (1u << 0);
		static const uint Grass = (1u << 1);
		static const uint FurShells = (1u << 2);
		static const uint TemporalJitter = (1u << 3);
	}

	/**
	 * @brief Spatio-temporal R2-offset Jorge Jimenez (2014) Interleaved Gradient Noise in [0, 1).
	 *
	 * Uses a Martin Roberts R2 plastic-constant 2D spatial shift scaled so the per-frame IGN phase
	 * advances by the golden ratio (0.618034), preserving IGN's high-frequency 2D blue-noise
	 * spectrum on every frame while maximizing temporal convergence under TAA/DLSS/FSR.
	 * Pass frameIndex = 0u for static spatial blue noise without temporal jitter.
	 */
	float InterleavedGradientNoise(float2 pixelPos, uint frameIndex)
	{
		// R2 vector (1/g, 1/g^2) scaled by k = 28.61803398875 / (52.9829189 * dot(R2, IGN_magic))
		// so every frame translates the 2D lattice along R2 with golden-ratio phase progression.
		static const float2 kR2TemporalStep = float2(7.5528395f, 5.7014697f);
		static const float2 kIgnGrad = float2(0.06711056f, 0.00583715f);
		static const float kIgnScale = 52.9829189f;

		const float temporalStep = float(frameIndex & 63u);
		const float2 p = floor(pixelPos) + temporalStep * kR2TemporalStep;
		const float ign = frac(kIgnScale * frac(dot(p, kIgnGrad)));
		return (ign >= 0.0f && ign < 1.0f) ? ign : 0.0f;
	}

	/**
	 * @brief Salted spatio-temporal blue-noise threshold in [0, 1).
	 *
	 * Decorrelates stacked layers or overlapping alpha cards (e.g. FurShells shellIndex,
	 * front/back hair cards, or layered Gaussian surfels) using orthogonal 2D axis swaps/flips,
	 * R2 wavevector perturbation strictly inside IGN's blue-noise frequency band, and golden-ratio
	 * temporal/phase stepping so adjacent layers never share correlated dither masks.
	 */
	float SampleBlueNoise(float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		if (salt == 0u) {
			return StochasticAlpha::InterleavedGradientNoise(pixelPos, frameIndex);
		}

		static const float2 kIgnGrad = float2(0.06711056f, 0.00583715f);
		static const float kIgnScale = 52.9829189f;
		static const float kInvIgnScale = 1.0f / 52.9829189f;
		static const float kGoldenRatio = 0.61803398875f;
		static const float kGoldenConjugate = 0.38196601125f;
		static const float2 kR2Vec = float2(0.7548776662467f, 0.5698402909980f);

		const uint s = salt & 255u;
		const float sf = float(s);
		const float tf = float(frameIndex & 63u);

		float2 p = floor(pixelPos);
		if ((s & 1u) != 0u) {
			p = p.yx;
		}
		if ((s & 2u) != 0u) {
			p.x = -p.x;
		}

		// Perturb the 2D IGN wavevector within the high-pass blue-noise band so distinct salts
		// occupy orthogonal 2D spatial Fourier modes while keeping strong nearest-neighbor anti-correlation.
		const float2 r2Salt = frac(sf * kR2Vec) - 0.5f;
		const float2 grad = kIgnGrad + (r2Salt * float2(0.24f, 0.18f)) * kInvIgnScale;
		const float innerPhase = frac(sf * kGoldenConjugate);
		const float spatialNoise = frac(kIgnScale * frac(dot(p, grad) + innerPhase));
		const float result = frac(spatialNoise + tf * kGoldenRatio + frac(sf * kGoldenRatio));
		return (result >= 0.0f && result < 1.0f) ? result : 0.0f;
	}

	/**
	 * @brief Stochastic opacity keep/discard predicate.
	 *
	 * Preserves exact solid (alpha >= 0.999) and invisible (alpha <= 0.001) pixels without holes
	 * or stray fireflies, and compares intermediate alpha against salted spatio-temporal blue noise.
	 * NaN and negative alpha values return false cleanly.
	 */
	bool ShouldKeep(float alpha, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		if (alpha >= 0.999f) {
			return true;
		}
		if (!(alpha > 0.001f)) {
			return false;
		}
		return alpha > StochasticAlpha::SampleBlueNoise(pixelPos, frameIndex, salt);
	}

#if !defined(VSHADER) && !defined(CSHADER) && !defined(GSHADER) && !defined(HSHADER) && !defined(DSHADER)
	/**
	 * @brief Discards the current pixel when !ShouldKeep(alpha, pixelPos, frameIndex, salt).
	 */
	void ClipStochastic(float alpha, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		if (!StochasticAlpha::ShouldKeep(alpha, pixelPos, frameIndex, salt)) {
			discard;
		}
	}
#endif

	/**
	 * @brief 4-sample stratified stochastic sub-pixel coverage mask in [0, 15] for MSAA / SV_Coverage.
	 *
	 * Uses a single blue-noise draw to stratify the sample count (unbiased expectation == alpha,
	 * minimum variance) and selects balanced diagonal sample subsets rotated per pixel/frame/salt.
	 */
	uint CoverageMask4x(float alpha, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		if (alpha >= 0.999f) {
			return 0xFu;
		}
		if (!(alpha > 0.001f)) {
			return 0u;
		}

		const float noise = StochasticAlpha::SampleBlueNoise(pixelPos, frameIndex, salt);
		const uint count = min(uint(floor(alpha * 4.0f + noise)), 4u);
		if (count == 0u) {
			return 0u;
		}
		if (count >= 4u) {
			return 0xFu;
		}

		// Four balanced diagonal-first orderings of D3D11 4x MSAA sample indices {0, 1, 2, 3}.
		// For count == 2 this always produces a balanced diagonal pair (0+3 = 0x9 or 1+2 = 0x6).
		static const uint4 kSampleOrder[4] = {
			uint4(0u, 3u, 1u, 2u),
			uint4(1u, 2u, 0u, 3u),
			uint4(3u, 0u, 2u, 1u),
			uint4(2u, 1u, 3u, 0u)
		};

		const uint2 px = uint2(abs(floor(pixelPos)));
		const uint rot = (px.x + (px.y << 1u) + (frameIndex & 3u) + (salt & 3u)) & 3u;
		const uint4 order = kSampleOrder[rot];

		uint mask = 0u;
		mask |= (count >= 1u) ? (1u << order.x) : 0u;
		mask |= (count >= 2u) ? (1u << order.y) : 0u;
		mask |= (count >= 3u) ? (1u << order.z) : 0u;
		return mask;
	}

	/**
	 * @brief Smooth distance/MIP-aware stochastic alpha-to-coverage with tunable edge softness.
	 *
	 * Computes screen-space alpha derivatives unconditionally (uniform-flow safe in pixel shaders)
	 * to build a symmetric Hermite transition band centered at `cutoff` (preserving the 50% contour
	 * so foliage does not thin or bloat with distance). Solid interiors above `cutoff + halfWidth`
	 * evaluate to 1.0 (preventing solid-object holes), transparent margins below `cutoff - halfWidth`
	 * evaluate to 0.0, and edge pixels stochastically resolve to 0.0 or 1.0 for TAA/DLSS/FSR.
	 */
	float AlphaToStochasticCoverageSoft(float alpha, float cutoff, float edgeSoftness, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
#if !defined(VSHADER) && !defined(CSHADER) && !defined(GSHADER) && !defined(HSHADER) && !defined(DSHADER)
		const float rawDeriv = fwidth(alpha);
#else
		const float rawDeriv = 0.0f;
#endif
		// NaN-safe sanitization
		const float safeAlpha = (alpha > 0.0f) ? min(alpha, 1.0f) : 0.0f;
		const float safeDeriv = (rawDeriv > 0.0f) ? min(rawDeriv, 1.0f) : 0.0f;
		const float safeSoftness = (edgeSoftness > 0.0f) ? clamp(edgeSoftness, 0.25f, 2.0f) : 1.0f;

		if (safeAlpha >= 0.999f) {
			return 1.0f;
		}
		if (safeAlpha <= 0.001f) {
			return 0.0f;
		}

		float coverage = safeAlpha;
		if (cutoff > 0.001f) {
			const float c = min(cutoff, 0.999f);
			// Bound half-width symmetrically inside [0, 1] so background texels never leak and solids stay opaque.
			const float maxHalfWidth = min(c, 1.0f - c);
			const float baseHalfWidth = 0.08f * safeSoftness;
			const float derivHalfWidth = safeDeriv * (0.75f * safeSoftness);
			const float halfWidth = min(max(baseHalfWidth, derivHalfWidth), min(0.35f * safeSoftness, maxHalfWidth));

			const float linearCov = saturate((safeAlpha - c) / max(2.0f * halfWidth, 1e-4f) + 0.5f);
			// Cubic Hermite S-curve keeps linearCov == 0.5 -> 0.5 while tightening near-solid/near-empty tails.
			coverage = linearCov * linearCov * (3.0f - 2.0f * linearCov);
		}

		return StochasticAlpha::ShouldKeep(coverage, pixelPos, frameIndex, salt) ? 1.0f : 0.0f;
	}

	/**
	 * @brief Smooth distance/MIP-aware foliage & hair alpha transition (default softness = 1.0).
	 */
	float AlphaToStochasticCoverage(float alpha, float cutoff, float2 pixelPos, uint frameIndex, uint salt = 0u)
	{
		return StochasticAlpha::AlphaToStochasticCoverageSoft(alpha, cutoff, 1.0f, pixelPos, frameIndex, salt);
	}
}

#endif  // __STOCHASTIC_ALPHA_HLSLI__
