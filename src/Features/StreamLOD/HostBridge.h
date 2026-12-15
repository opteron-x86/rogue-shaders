#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#ifdef _WIN32
#	include <cstdint>
#	include <d3d11.h>  // The state guard saves D3D11_VIEWPORT values on the stack.
#	include <span>
#	include <unordered_map>
#	include <utility>
#	include <vector>

#	include "I18n/I18n.h"
#	include "SimpleMath.h"
#	include "streamlod/Types.h"

class HiZPyramid;
namespace RE
{
	class NiCamera;
}

namespace streamlod
{
	struct PluginSlot;
}

namespace streamlod::host
{
	struct HiZSnapshot
	{
		ID3D11ShaderResourceView* srv = nullptr;
		float width = 0.0f;
		float height = 0.0f;
		float texelPixels = 4.0f;
		float mipCount = 1.0f;
		float uvScaleX = 1.0f;
		float uvScaleY = 1.0f;
		bool valid = false;
	};

	struct WeatherFogSnapshot
	{
		float nearColor[3]{ 0.5f, 0.55f, 0.65f };
		float farColor[3]{ 0.6f, 0.65f, 0.75f };
		// Matches Lighting.hlsl FogParam layout:
		// x = fogNear / (fogFar - fogNear)
		// y = 1.0 / (fogFar - fogNear)
		// z = fogPower
		// w = fogMax (clamp)
		float fogParam[4]{ 0.0f, 0.0f, 1.0f, 1.0f };
		bool valid = false;
	};

	struct PerFrameValidation
	{
		bool valid = false;
		bool eyeMatch = false;
		bool orientMatch = false;
		bool fovMatch = false;
		bool perspective = false;
		bool reversed = false;
		float eyeDist = -1.0f;
		float fwdDot = 0.0f;
		float upDot = 0.0f;
		std::int32_t shadowDepthStencil = -1;
	};

	// Exact 720-byte layout matching `Common/FrameBuffer.hlsli` (`cbuffer PerFrame : register(b12)`)
	// and `globals::FrameBuffer`.
	struct alignas(16) FallbackPerFrameCB
	{
		DirectX::SimpleMath::Matrix CameraView{};
		DirectX::SimpleMath::Matrix CameraProj{};
		DirectX::SimpleMath::Matrix CameraViewProj{};
		DirectX::SimpleMath::Matrix CameraViewProjUnjittered{};
		DirectX::SimpleMath::Matrix CameraPreviousViewProjUnjittered{};
		DirectX::SimpleMath::Matrix CameraProjUnjittered{};
		DirectX::SimpleMath::Matrix CameraProjUnjitteredInverse{};
		DirectX::SimpleMath::Matrix CameraViewInverse{};
		DirectX::SimpleMath::Matrix CameraViewProjInverse{};
		DirectX::SimpleMath::Matrix CameraProjInverse{};
		DirectX::SimpleMath::Vector4 CameraPosAdjust{};
		DirectX::SimpleMath::Vector4 CameraPreviousPosAdjust{};
		DirectX::SimpleMath::Vector4 FrameParams{};
		DirectX::SimpleMath::Vector4 DynamicResolutionParams1{};
		DirectX::SimpleMath::Vector4 DynamicResolutionParams2{};
	};
	static_assert(sizeof(FallbackPerFrameCB) == 720);

	// Live 3D attach & BSFadeNode::currentFade readiness snapshot for a newly-attached border cell.
	struct CellLiveFadeReadiness
	{
		bool attached = false;
		std::uint32_t sampled = 0u;
		std::uint32_t with3D = 0u;
		std::uint32_t fadingIn = 0u;
		std::uint32_t solid3D = 0u;
	};

	// Tracks Skyrim's native `tll` (`ToggleLODLand`) console command & engine LOD visibility flags
	// so typing `tll` cleanly hides and restores Dynamic LOD alongside vanilla LOD.
	struct EngineLodVisibility
	{
		bool terrainHidden = false;
		bool objectsHidden = false;
		bool treesHidden = false;

		[[nodiscard]] bool AllHidden() const noexcept
		{
			return terrainHidden && objectsHidden && treesHidden;
		}
	};

	// Live local GPU memory telemetry queried via IDXGIAdapter3::QueryVideoMemoryInfo.
	struct GpuVramInfo
	{
		std::string adapterName;
		std::uint64_t dedicatedVramBytes = 0u;
		std::uint64_t budgetBytes = 0u;
		std::uint64_t currentUsageBytes = 0u;
		bool valid = false;
	};

	[[nodiscard]] bool IsReverseZActive() noexcept;
	[[nodiscard]] bool IsInReflectionPass() noexcept;
	[[nodiscard]] bool IsInSkylightingOcclusionPass() noexcept;
	[[nodiscard]] bool IsTerrainBlendingInMainDepthPass() noexcept;
	[[nodiscard]] int GetTerrainBlendingRenderDepthState() noexcept;
	[[nodiscard]] bool IsFullScreenOrLoadingMenuOpen() noexcept;
	[[nodiscard]] bool IsShadowStateProjectionReversed() noexcept;
	[[nodiscard]] PerFrameValidation ValidatePerFrameCamera(
		const RE::NiCamera& cam,
		bool expectReverseZ) noexcept;
	[[nodiscard]] bool IsShadowStateCameraReady(
		const RE::NiCamera& cam,
		bool expectReverseZ) noexcept;
	[[nodiscard]] bool BuildFallbackPerFrameBuffer(
		RE::NiCamera* cam,
		bool reverseZ,
		FallbackPerFrameCB& outCB) noexcept;

	/// Copy the host's last b12 upload before a secondary view can replace it.
	[[nodiscard]] FallbackPerFrameCB SnapshotCachedFrameBuffer() noexcept;

	[[nodiscard]] bool IsHostLinearLightingActive() noexcept;
	[[nodiscard]] bool HostAutoFlipsDepthStencilState() noexcept;
	[[nodiscard]] bool IsHostTerrainVariationLodEnabled() noexcept;
	void AppendHostShaderDefines(
		std::vector<std::pair<const char*, const char*>>& defines,
		bool deferredPass,
		bool reverseZ);
	void AppendGrassShaderDefines(
		std::vector<std::pair<const char*, const char*>>& defines, bool deferredPass, bool reverseZ);

	[[nodiscard]] ActiveCellGrid ReadActiveCellGrid();
	[[nodiscard]] CellLiveFadeReadiness QueryCellLiveFadeReadiness(
		std::int32_t cx,
		std::int32_t cy);
	[[nodiscard]] WeatherFogSnapshot ReadWeatherFogParams();
	[[nodiscard]] HiZSnapshot AcquireHiZPyramid(
		HiZPyramid& localHiZ,
		ID3D11Device* device,
		ID3D11DeviceContext* ctx);
	[[nodiscard]] WorldspaceId GetActiveWorldspaceId() noexcept;
	[[nodiscard]] std::vector<PluginSlot> ReadLiveLoadOrder(const std::filesystem::path& dataDir = "Data");
	[[nodiscard]] FrustumPlanes ComputeWorldCameraFrustum(
		const RE::NiCamera& cam,
		float edgePadding = 128.0f) noexcept;
	void BindDeferredGBufferTargets(ID3D11DeviceContext* ctx);
	bool BindMainDepthOnlyTarget(ID3D11DeviceContext* ctx);
	bool BindMainColorAndReadOnlyDepthTarget(ID3D11DeviceContext* ctx);
	[[nodiscard]] float ComputeSkyrimNightFactor() noexcept;
	[[nodiscard]] std::unordered_map<std::string, FormId> ResolveBosEditorIds(
		std::span<const std::string> editorIds);
	bool InstallToggleLodCommandHook();
	[[nodiscard]] EngineLodVisibility QueryEngineLodVisibility() noexcept;

	[[nodiscard]] std::string GetLandWorldspaceEditorId();
	[[nodiscard]] bool FeedTerrainShadowsLiveHeightmap(
		const std::string& worldspaceEditorId,
		ID3D11Texture2D* heightTexR16Unorm,
		float minX,
		float minY,
		float maxX,
		float maxY,
		float minZ,
		float maxZ,
		bool preferOverDisk = false);
	void ClearTerrainShadowsLiveHeightmap();
	[[nodiscard]] int QuerySkyrimCalendarMonth() noexcept;
	[[nodiscard]] float QueryActiveGrassFadeDistance() noexcept;
	[[nodiscard]] bool IsWorldMapPerspectiveActive(const RE::NiCamera* cam) noexcept;
	[[nodiscard]] GpuVramInfo QueryGpuVramInfo(ID3D11Device* device);
	[[nodiscard]] std::filesystem::path GetLegacyStreamLODDataDir();
	[[nodiscard]] std::filesystem::path BrowseForCacheFolder(const std::filesystem::path& initialDir);

	// RAII guard saving/restoring key D3D11 pipeline state so custom indirect passes
	// never corrupt Skyrim's RendererShadowState or downstream CS features.
	class ScopedD3D11StateGuard
	{
	public:
		static constexpr UINT kSavedCBSlots = 14u;
		static constexpr UINT kSavedSamplerSlots = 4u;
		static constexpr UINT kSavedSrvSlots = 16u;

		explicit ScopedD3D11StateGuard(ID3D11DeviceContext* ctx);
		~ScopedD3D11StateGuard();

		ScopedD3D11StateGuard(const ScopedD3D11StateGuard&) = delete;
		ScopedD3D11StateGuard& operator=(const ScopedD3D11StateGuard&) = delete;

	private:
		ID3D11DeviceContext* ctx_ = nullptr;
		ID3D11RenderTargetView* rtvs_[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
		ID3D11DepthStencilView* dsv_ = nullptr;
		ID3D11BlendState* blendState_ = nullptr;
		float blendFactor_[4]{};
		UINT sampleMask_ = 0xFFFFFFFFu;
		ID3D11DepthStencilState* depthStencilState_ = nullptr;
		UINT stencilRef_ = 0u;
		ID3D11RasterizerState* rasterState_ = nullptr;
		UINT numViewports_ = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_VIEWPORT viewports_[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
		ID3D11InputLayout* inputLayout_ = nullptr;
		D3D11_PRIMITIVE_TOPOLOGY topology_ = D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
		ID3D11Buffer* indexBuffer_ = nullptr;
		DXGI_FORMAT indexFormat_ = DXGI_FORMAT_UNKNOWN;
		UINT indexOffset_ = 0u;
		ID3D11VertexShader* vs_ = nullptr;
		ID3D11PixelShader* ps_ = nullptr;
		ID3D11GeometryShader* gs_ = nullptr;
		ID3D11HullShader* hs_ = nullptr;
		ID3D11DomainShader* ds_ = nullptr;
		ID3D11ComputeShader* cs_ = nullptr;
		ID3D11Buffer* vsCBs_[kSavedCBSlots]{};
		ID3D11Buffer* psCBs_[kSavedCBSlots]{};
		ID3D11Buffer* csCBs_[kSavedCBSlots]{};
		ID3D11SamplerState* vsSamplers_[kSavedSamplerSlots]{};
		ID3D11SamplerState* psSamplers_[kSavedSamplerSlots]{};
		ID3D11SamplerState* csSamplers_[kSavedSamplerSlots]{};
		ID3D11ShaderResourceView* vsSRVs_[kSavedSrvSlots]{};
		ID3D11ShaderResourceView* psSRVs_[kSavedSrvSlots]{};
	};

}  // namespace streamlod::host
#else
#	include <cstdio>
#endif

namespace streamlod::host
{
#ifndef _WIN32
	// Standalone cache tests supply their own translation and default-directory services.
	const char* T(const char* key, const char* fallback);
#endif
	[[nodiscard]] std::filesystem::path GetDefaultStreamLODCacheDir();

	namespace detail
	{
		enum class CacheProbeResult
		{
			Success,
			CreateFailed,
			DeleteFailed,
			WriteFailed
		};

#ifdef _WIN32
		[[nodiscard]] CacheProbeResult ProbeCacheFile(const std::filesystem::path& sentinel);
		void LogInvalidCacheDirectory(const std::filesystem::path& path, const std::string& error);
#else
		[[nodiscard]] inline CacheProbeResult ProbeCacheFile(const std::filesystem::path& sentinel)
		{
			std::FILE* file = std::fopen(sentinel.c_str(), "wbx");
			if (!file)
				return CacheProbeResult::CreateFailed;
			const bool written = std::fputc(0, file) != EOF;
			const bool closed = std::fclose(file) == 0;
			std::error_code ec;
			if (!std::filesystem::remove(sentinel, ec))
				return CacheProbeResult::DeleteFailed;
			return written && closed ? CacheProbeResult::Success : CacheProbeResult::WriteFailed;
		}
#endif
	}

	/// Normalize the configured location without turning an empty override into the current directory.
	[[nodiscard]] inline std::filesystem::path NormalizeCacheDirectory(const std::filesystem::path& path)
	{
		auto normalized = path.lexically_normal();
		if (normalized.has_relative_path() && !normalized.has_filename())
			normalized = normalized.parent_path();
		return normalized;
	}

	/// Require a real write and delete, including for drive roots or directories with inherited ACLs.
	[[nodiscard]] inline bool ValidateWritableCacheDir(const std::filesystem::path& path, std::string& outError)
	{
		outError.clear();
		if (path.empty() || !path.is_absolute() || path.native().find(std::filesystem::path::value_type{}) != std::filesystem::path::string_type::npos) {
			outError = T("feature.stream_lod.cache_path_absolute", "Enter an absolute path to a cache folder.");
			return false;
		}

		const auto directory = NormalizeCacheDirectory(path);
		std::error_code ec;
		std::filesystem::create_directories(directory, ec);
		if (ec || !std::filesystem::is_directory(directory, ec)) {
			outError = T("feature.stream_lod.cache_path_create", "Cannot create the cache folder. Check the path and folder permissions.");
			return false;
		}

		// Exclusive creation ensures a pre-existing file or symlink is never truncated or deleted.
		const auto sentinel = directory / ".streamlod_write_test";
		const auto result = detail::ProbeCacheFile(sentinel);
		if (result == detail::CacheProbeResult::CreateFailed) {
			outError = T("feature.stream_lod.cache_path_probe", "Cannot create a test file in this folder. Check write access and any existing .streamlod_write_test file.");
			return false;
		}
		if (result == detail::CacheProbeResult::DeleteFailed) {
			outError = T("feature.stream_lod.cache_path_delete", "Cannot remove the test file. Choose a folder with delete permission.");
			return false;
		}
		if (result == detail::CacheProbeResult::WriteFailed) {
			outError = T("feature.stream_lod.cache_path_write", "Writing to the cache folder failed. Check free disk space.");
			return false;
		}
		return true;
	}

	namespace detail
	{
		struct CacheDirectory
		{
			std::mutex mutex;
			std::filesystem::path configured;
			bool checked = false;
			bool usable = false;
		};

		inline CacheDirectory& GetEffectiveCacheDirectoryState()
		{
			static CacheDirectory state;
			return state;
		}
	}

	/// Publish a preference. Live switches have already verified access before pausing
	/// workers. Preferences from disk are checked on first use.
	inline void SetStreamLODCacheDirOverride(const std::filesystem::path& path, bool validated = false)
	{
		auto& state = detail::GetEffectiveCacheDirectoryState();
		std::scoped_lock lock(state.mutex);
		state.configured = NormalizeCacheDirectory(path);
		state.checked = validated || state.configured.empty();
		state.usable = validated && !state.configured.empty();
	}

	/// Return the normalized preference, including an unavailable path loaded from disk.
	[[nodiscard]] inline std::filesystem::path GetStreamLODCacheDirOverride()
	{
		auto& state = detail::GetEffectiveCacheDirectoryState();
		std::scoped_lock lock(state.mutex);
		return state.configured;
	}

	/// Return the effective path. No filesystem I/O is needed on the render thread after setup.
	[[nodiscard]] inline std::filesystem::path GetStreamLODCacheDir()
	{
		auto& state = detail::GetEffectiveCacheDirectoryState();
		std::scoped_lock lock(state.mutex);
		if (!state.checked && !state.configured.empty()) {
			std::string error;
			state.usable = ValidateWritableCacheDir(state.configured, error);
			state.checked = true;
#ifdef _WIN32
			if (!state.usable)
				detail::LogInvalidCacheDirectory(state.configured, error);
#endif
		}
		return state.usable ? state.configured : GetDefaultStreamLODCacheDir();
	}
}  // namespace streamlod::host
