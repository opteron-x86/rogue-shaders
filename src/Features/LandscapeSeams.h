#pragma once

#include "LandscapeSeamsMath.h"

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

struct LandscapeSeams : Feature
{
	virtual inline std::string GetName() override { return "Landscape Seams"; }
	virtual std::string GetDisplayName() override { return T("feature.landscape_seams.name", "Landscape Seam Blending"); }
	virtual inline std::string GetShortName() override { return "LandscapeSeams"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLandscapeAndTextures; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.landscape_seams.description", "Removes the hard lines where landscape textures stop at quad borders, by blending each quad's textures into its neighbours and lifting the six textures per quad limit."),
			{ T("feature.landscape_seams.key_feature_1", "Blends landscape textures across quad and cell borders"),
				T("feature.landscape_seams.key_feature_2", "Up to four extra texture layers per quad, ten in total"),
				T("feature.landscape_seams.key_feature_3", "Works with True PBR, Terrain Helper and terrain parallax"),
				T("feature.landscape_seams.key_feature_4", "No plugin edits, untouched quads render exactly as before") } };
	}

	static constexpr uint32_t GridSize = LandscapeSeamsMath::GridSize;
	static constexpr uint32_t GridVertices = LandscapeSeamsMath::GridVertices;
	static constexpr uint32_t EngineLayers = LandscapeSeamsMath::EngineLayers;
	static constexpr uint32_t MaxExtraLayers = LandscapeSeamsMath::MaxExtraLayers;
	static constexpr uint32_t MaxLayers = LandscapeSeamsMath::MaxLayers;
	static constexpr uint32_t TexturesPerExtra = 4;
	static constexpr uint32_t FirstPSTexture = 104;
	static constexpr uint32_t NumPSTextures = 2 + MaxExtraLayers * TexturesPerExtra;

	struct Settings
	{
		bool Enabled = true;
		uint32_t BlendRadius = 3;
		uint32_t ExtraLayers = MaxExtraLayers;
	} settings;

	virtual void DrawSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void PostPostLoad() override;
	virtual void GenerateShaderPermutations(RE::BSShader* a_shader) override;
	virtual void Prepass() override;
	virtual void Reset() override;

	using QuadKey = LandscapeSeamsMath::QuadKey;
	using WeightGrid = LandscapeSeamsMath::WeightGrid;

	struct alignas(16) QuadData
	{
		float2 Origin;
		uint32_t Flags;
		uint32_t ExtraCount;
		float4 IsSnow;
		float4 SpecPower;
		float4 PBRParams[MaxExtraLayers];
		float4 GlintParams[MaxExtraLayers];
	};
	static_assert(sizeof(QuadData) == 176);

	struct Resources
	{
		winrt::com_ptr<ID3D11ShaderResourceView> weights;
		winrt::com_ptr<ID3D11ShaderResourceView> data;
		std::array<std::array<RE::NiSourceTexturePtr, TexturesPerExtra>, MaxExtraLayers> extras;
	};

	struct Quad
	{
		LandscapeSeamsMath::Edge edge;
		std::unique_ptr<WeightGrid> grid;
		RE::NiPointer<RE::BSGeometry> geometry;
		std::unique_ptr<LandscapeSeamsMath::Plan> plan;
		bool prepared = false;
		bool pbr = false;
	};

	/// Reports whether the feature can use the seam shader permutation.
	bool IsRenderable() const { return loaded && settings.Enabled; }
	/// Check for published weights for this geometry.
	bool IsBlended(RE::BSGeometry* a_geometry);
	/// Bind a retained snapshot of the published shader resources.
	void Bind(RE::BSGeometry* a_geometry);
	/// Copy a cell's material inputs while the loader owns its LAND data.
	void TESObjectLAND_SetupMaterial(RE::TESObjectLAND* a_land);

private:
	struct Hooks;

	using LoadedQuad = std::pair<QuadKey, Quad>;
	std::shared_ptr<Resources> CreateResources(QuadKey a_key, const Quad& a_quad, const LandscapeSeamsMath::Weights& a_weights) const;
	LandscapeSeamsMath::Neighbourhood Neighbours(QuadKey a_key) const;
	void CollectChanges();
	void Sweep();

	// Producers hand off owning snapshots. Only the render thread touches quads,
	// pending and scratch, including when a new cell arrives mid-rebuild.
	std::mutex incomingMutex;
	std::vector<LoadedQuad> incoming;
	std::vector<LoadedQuad> arrivals;
	std::unordered_map<QuadKey, Quad, LandscapeSeamsMath::QuadKeyHash> quads;
	LandscapeSeamsMath::DirtySet pending;
	std::vector<QuadKey> batch;
	LandscapeSeamsMath::Scratch scratch;
	std::atomic_bool rebuildRequested = false;

	// Readers never wait on selection, healing, texture loading or COM releases.
	std::shared_mutex mutex;
	std::unordered_map<RE::BSGeometry*, std::shared_ptr<Resources>> loadedQuads;
};
