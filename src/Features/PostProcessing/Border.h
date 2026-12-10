#pragma once

#include "Buffer.h"
#include "PostProcessFeature.h"

struct Border : public PostProcessFeature
{
	virtual inline std::string GetType() const override { return "Border"; }
	virtual inline std::string GetDisplayName() const override { return T("feature.post_processing.border.name", "Border"); }
	virtual inline std::string GetDesc() const override { return T("feature.post_processing.border.description", "Add colored border, optionally with depth threshold."); }
	virtual inline bool DrawAfterColorGrading() const override { return true; }
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	struct Settings
	{
		float3 BorderColor = { 0.f, 0.f, 0.f };
		float DepthThreshold = 0.f;
		float4 Scale = { 0.f, 0.f, 0.f, 0.f };
	} settings;

	struct alignas(16) BorderCB
	{
		float4 BorderColor;
		float4 Scale;
		float4 BufferDim;
	};
	eastl::unique_ptr<ConstantBuffer> borderCB = nullptr;

	winrt::com_ptr<ID3D11ComputeShader> borderCS = nullptr;
	winrt::com_ptr<ID3D11ComputeShader> borderClearMVCS = nullptr;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	void CompileComputeShaders();

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json&) override;
	virtual void SaveSettings(json&) override;

	virtual void DrawSettings() override;

	virtual void Draw(TextureInfo&) override;

	/// @brief Returns true when any border edge has a positive scale.
	[[nodiscard]] bool HasActiveBorder() const
	{
		return settings.Scale.x > 0.f || settings.Scale.y > 0.f || settings.Scale.z > 0.f || settings.Scale.w > 0.f;
	}

	/// @brief Records whether Camera's finish pass already rendered this border for the current frame.
	void SetFusedInCamera(bool fused) { fusedInCamera = fused; }

	/// @brief Returns whether the border was fused into Camera for the current frame.
	[[nodiscard]] bool IsFusedInCamera() const { return fusedInCamera; }

	/// Clear the copied frame-generation vectors after the border color is committed.
	void ClearMotionVectorsForFrameGen();

private:
	bool fusedInCamera = false;
};
