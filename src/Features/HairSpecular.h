#pragma once

struct HairSpecular : Feature
{
private:
	static constexpr std::string_view MOD_ID = "149011";

public:
	virtual inline std::string GetName() override { return "Hair Specular"; }
	virtual std::string GetDisplayName() override { return T("feature.hair_specular.name", "Hair"); }
	virtual inline std::string GetShortName() override { return "HairSpecular"; }
	virtual inline std::string_view GetShaderDefineName() override { return "CS_HAIR"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.hair_specular.description", "Controls the highlights on hair and the glow of light passing through the strands."),
			{ T("feature.hair_specular.key_feature_1", "Realistic hair specular highlights"),
				T("feature.hair_specular.key_feature_2", "Enhanced hair glossiness and saturation controls"),
				T("feature.hair_specular.key_feature_3", "Separate specular and diffuse lighting multipliers"),
				T("feature.hair_specular.key_feature_4", "Tangent shift texture support for varied hair highlights"),
				T("feature.hair_specular.key_feature_5", "Backlighting tinted by hair color and adjusted for ambient light") } };
	};

	/** @brief Returns true only for Lighting shader type. */
	virtual bool HasShaderDefine(RE::BSShader::Type shaderType) override { return shaderType == RE::BSShader::Type::Lighting; };

	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }

	/** @brief Binds the tangent shift texture as a pixel shader resource. */
	virtual void Prepass() override;

	/** @brief Loads the tangent shift DDS texture from disk and creates its SRV. */
	virtual void SetupResources() override;

	struct alignas(16) Settings
	{
		uint Enabled = true;
		float HairGlossiness = 70.0f;
		float SpecularMult = 1.0f;
		float DiffuseMult = 1.0f;
		uint EnableTangentShift = true;
		float PrimaryTangentShift = 0.5f;
		float SecondaryTangentShift = -0.25f;
		float HairSaturation = 1.0f;
		float SpecularIndirectMult = 1.0f;
		float DiffuseIndirectMult = 1.0f;
		float BaseColorMult = 1.5f;
		float Transmission = 1.0f;
		uint EnableSelfShadow = true;
		float SelfShadowStrength = 1.0f;
		float SelfShadowExponent = 0.1f;
		float SelfShadowScale = 2.5f;
		uint HairMode = 1;  // 0: Kajiya-Kay, 1: Marschner

		uint EnableBacklighting = 1;
		float Strength = 2.0f;
		float ScatterWidth = 0.5f;
		float EdgeFalloff = 3.2f;
		float InteriorGlow = 0.0f;
		float Absorption = 0.9f;
		float DarkBoost = 4.0f;
		float DarkThreshold = 0.4f;
		float HeadOcclusion = 1.0f;
		uint pad[2]{};
	};
	STATIC_ASSERT_ALIGNAS_16(Settings);
	static_assert(sizeof(Settings) == 112);
	static_assert(offsetof(Settings, EnableBacklighting) == 68);
	static_assert(offsetof(Settings, HeadOcclusion) == 100);

	Settings settings;

	eastl::unique_ptr<Texture2D> texTangentShift = nullptr;

	/** @brief Draws the ImGui settings UI for hair shading model, specular, self-shadow, and backlighting options. */
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
};
