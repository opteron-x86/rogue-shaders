#include "ShaderWarmup.h"

#include <atomic>
#include <cstring>
#include <unordered_set>

#include "Feature.h"
#include "Features/ReverseZ.h"
#include "Globals.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Format.h"

namespace Util
{
	void WarmFirstFrameShaders()
	{
		if (!globals::shaderCache->IsEnabled() || !globals::shaderCache->IsAsync() ||
			!globals::state->enableContentStore.load(std::memory_order_relaxed))
			return;

		// Workers prepare bytecode for expensive first uses. The consumer
		// still checks sources, defines, entry point and compiler options.
		std::unordered_set<std::string> loaded;
		for (auto* feature : Feature::GetFeatureList()) {
			if (feature->loaded)
				loaded.emplace(feature->GetShortName());
		}

		using Defines = ShaderWarmup::Defines;
		// Path, entries and defines below have static storage. Leave priority
		// to the required world composites, which take longer than these jobs.
		const auto queue = [](const wchar_t* path, Defines defines = {}, const char* profile = "cs_5_0", const char* entry = "main") {
			globals::shaderCache->EnqueueShaderWork([path, defines = std::move(defines), profile, entry]() {
				try {
					if (std::filesystem::exists(path))
						PrefetchShader(path, defines, profile, entry);
				} catch (...) {
					logger::warn("Could not precompile {}:{}", WStringToString(path), entry);
				}
			});
		};

		const auto terrain = loaded.contains("TerrainBlending") ? Defines{ { "TERRAIN_BLENDING", nullptr } } : Defines{};
		if (loaded.contains("PostProcessing")) {
			queue(L"Data\\Shaders\\PostProcessing\\fullscreen.hlsli", {}, "vs_5_0", "FullscreenTriangleVS");
			queue(L"Data\\Shaders\\PostProcessing\\copy.ps.hlsl", {}, "ps_5_0");
		}
		if (loaded.contains("ProceduralLightning")) {
			queue(L"Data\\Shaders\\ProceduralLightning\\BoltVS.hlsl", {}, "vs_5_0");
			queue(L"Data\\Shaders\\ProceduralLightning\\BoltPS.hlsl", terrain, "ps_5_0");
		}
		if (loaded.contains("SparseVolumetrics")) {
			constexpr auto flame = L"Data\\Shaders\\SparseVolumetrics\\AttachedFlame.hlsl";
			queue(flame, {}, "vs_5_0", "FlameVS");
			queue(flame, {}, "ps_5_0", "FlamePS");
			queue(L"Data\\Shaders\\SparseVolumetrics\\HearthCS.hlsl");
		}
		if (loaded.contains("ImageBasedLighting"))
			queue(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl", loaded.contains("DynamicCubemaps") ? Defines{ { "DYNAMIC_CUBEMAPS", nullptr } } : Defines{});
		if (loaded.contains("DynamicCubemaps")) {
			queue(L"Data\\Shaders\\DynamicCubemaps\\DetectCaptureLightingCS.hlsl");
			for (auto path : { L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl" }) {
				queue(path);
				queue(path, { { "REFLECTIONS", "" } });
				queue(path, { { "FAKEREFLECTIONS", "" } });
			}
			queue(L"Data\\Shaders\\DynamicCubemaps\\SpecularIrradianceCS.hlsl");
			queue(L"Data\\Shaders\\DynamicCubemaps\\BC6HEncodeCS.hlsl");
		}

		queue(L"Data\\Shaders\\Common\\HiZ\\SPD.hlsl");
		queue(L"Data\\Shaders\\Common\\HiZ\\GrassHiZCS.hlsl");
		if (loaded.contains("TruePBR"))
			queue(L"Data\\Shaders\\Common\\Glints\\noisegen.cs.hlsl");
		if (loaded.contains("TreeWind"))
			queue(L"Data\\Shaders\\TreeWind\\WindFieldUpdateCS.hlsl");
		if (loaded.contains("GrassOptimizations")) {
			queue(L"Data\\Shaders\\GrassOptimizations\\GrassCullingCS.hlsl");
			queue(L"Data\\Shaders\\GrassOptimizations\\DetectComplexCS.hlsl");
		}
		if (loaded.contains("GrassCollision"))
			queue(L"Data\\Shaders\\GrassCollision\\CollisionUpdateCS.hlsl");
		if (loaded.contains("LightLimitFix")) {
			queue(L"Data\\Shaders\\LightLimitFix\\ClusterBuildingCS.hlsl");
			queue(L"Data\\Shaders\\LightLimitFix\\ClusterCullingCS.hlsl");
		}
		if (loaded.contains("TerrainBlending")) {
			queue(L"Data\\Shaders\\Utility.hlsl", { { "RENDER_DEPTH", "" } }, "vs_5_0");
			queue(L"Data\\Shaders\\Utility.hlsl", { { "RENDER_DEPTH", "" }, { "OFFSET_DEPTH", "" } }, "vs_5_0");
			queue(L"Data\\Shaders\\TerrainBlending\\DepthBlend.hlsl",
				globals::features::reverseZ.IsActive() ? Defines{ { "NO_DEPTH16", "" } } : Defines{});
		}
		if (loaded.contains("TerrainShadows"))
			queue(L"Data\\Shaders\\TerrainShadows\\ShadowUpdate.cs.hlsl");
		if (loaded.contains("Skylighting"))
			queue(L"Data\\Shaders\\Skylighting\\UpdateProbesCS.hlsl");
		if (loaded.contains("WaterEffects")) {
			queue(L"Data\\Shaders\\WaterEffects\\SWEStepCS.hlsl");
			queue(L"Data\\Shaders\\WaterEffects\\SWENormalsCS.hlsl");
		}
		if (loaded.contains("VolumetricShadows")) {
			for (auto mip : { "DOWNSAMPLE_SHADOW_MIP0", "DOWNSAMPLE_SHADOW_MIP1" })
				queue(L"Data\\Shaders\\VolumetricShadows\\DownsampleShadowCS.hlsl", { { mip, nullptr } });
			for (auto axis : { "BLUR_HORIZONTAL", "BLUR_VERTICAL" })
				queue(L"Data\\Shaders\\VolumetricShadows\\BlurShadowCS.hlsl", { { axis, nullptr } });
		}
		if (loaded.contains("HDRDisplay")) {
			queue(L"Data\\Shaders\\HDRDisplay\\HDROutputCS.hlsl");
			queue(L"Data\\Shaders\\HDRDisplay\\UIBrightnessCS.hlsl");
		}
		if (loaded.contains("CapsuleShadows"))
			queue(L"Data\\Shaders\\CapsuleShadows\\CapsuleShadowsCS.hlsl", terrain);
		if (loaded.contains("SubsurfaceScattering")) {
			for (auto path : { L"Data\\Shaders\\SubsurfaceScattering\\DiffuseExtractionCS.hlsl", L"Data\\Shaders\\SubsurfaceScattering\\SeparableSSSCS.hlsl" }) {
				queue(path);
				queue(path, { { "BURLEY", "" } });
			}
			queue(L"Data\\Shaders\\SubsurfaceScattering\\SeparableSSSCS.hlsl", { { "HORIZONTAL", "" } });
		}

		constexpr auto filter = L"Data\\Shaders\\Menu\\BackgroundBlurDualFilter.hlsl";
		queue(filter, {}, "vs_5_0", "VS_Main");
		for (auto entry : { "PS_Downsample", "PS_Down", "PS_Up" })
			queue(filter, {}, "ps_5_0", entry);
		for (auto entry : { "PS_Main", "PS_Clear" })
			queue(L"Data\\Shaders\\Menu\\BackgroundBlurComposite.hlsl", {}, "ps_5_0", entry);
	}

	struct ShaderWarmup::Request
	{
		std::wstring path;
		Defines defines;
		std::string profile;
		std::once_flag started;
		bool beforeDevice = false;
		std::once_flag created;
		// Either the bytecode or the D3D device can become available first.
		// The second notification starts device creation, without tying up
		// a worker waiting for the other prerequisite.
		static constexpr unsigned kBytecode = 1;
		static constexpr unsigned kDevice = 2;
		std::atomic_uint ready{};
		std::atomic_bool published{};
		winrt::com_ptr<ID3DBlob> bytecode;
		winrt::com_ptr<ID3D11DeviceChild> shader;

		void Compile()
		{
			// The caller may already hold the last available pool slot.
			// Never wait for a job that has not started.
			std::call_once(started, [this]() {
				try {
					if (beforeDevice)
						bytecode = Util::PrecompileShader(path.c_str(), defines, profile.c_str());
					else if (globals::d3d::device && globals::state)
						shader.attach(Util::CompileShader(path.c_str(), defines, profile.c_str()));
				} catch (...) {
					logger::error("Could not create {} shader {}", profile, Util::WStringToString(path));
				}
				if (!beforeDevice && shader)
					published.store(true, std::memory_order_release);
			});
		}

		void Create()
		{
			Compile();
			if (!beforeDevice)
				return;

			std::call_once(created, [this]() {
				try {
					if (bytecode) {
						shader.attach(Util::CreatePreparedShader(path.c_str(), profile.c_str(), bytecode.get()));
						bytecode = nullptr;
					}
					if (!shader)
						shader.attach(Util::CompileShader(path.c_str(), defines, profile.c_str()));
				} catch (...) {
					logger::error("Could not create prepared shader {}", Util::WStringToString(path));
				}
				if (shader)
					published.store(true, std::memory_order_release);
			});
		}
	};

	ShaderWarmup::Request* ShaderWarmup::Find(const wchar_t* a_path, const Defines& a_defines, const char* a_profile) const
	{
		const auto sameString = [](const char* lhs, const char* rhs) {
			return lhs == rhs || (lhs && rhs && std::strcmp(lhs, rhs) == 0);
		};
		const auto sameDefine = [&](const auto& lhs, const auto& rhs) {
			return sameString(lhs.first, rhs.first) && sameString(lhs.second, rhs.second);
		};
		for (const auto& request : requests) {
			if (request->path == a_path && request->profile == a_profile &&
				std::ranges::equal(request->defines, a_defines, sameDefine))
				return request.get();
		}
		return nullptr;
	}

	void ShaderWarmup::Queue(const wchar_t* a_path, Defines a_defines, const char* a_profile, bool a_critical)
	{
		if (Find(a_path, a_defines, a_profile))
			return;
		auto request = std::make_shared<Request>();
		request->path = a_path;
		request->defines = std::move(a_defines);
		request->profile = a_profile;
		request->beforeDevice = a_critical && !globals::d3d::device;
		requests.push_back(request);
		// A reload drops the last owner of queued requests. In-flight results
		// stay in their old generation and are released when the worker exits.
		globals::shaderCache->EnqueueShaderWork([weak = std::weak_ptr{ request }] {
			if (auto job = weak.lock()) {
				job->Compile();
				if (job->beforeDevice && job->ready.fetch_or(Request::kBytecode) == Request::kDevice)
					job->Create();
			}
		},
			a_critical);
	}

	void ShaderWarmup::DeviceReady()
	{
		if (!globals::d3d::device)
			return;
		for (const auto& request : requests) {
			if (request->beforeDevice && request->ready.fetch_or(Request::kDevice) == Request::kBytecode) {
				globals::shaderCache->EnqueueShaderWork([weak = std::weak_ptr{ request }] {
					if (auto job = weak.lock())
						job->Create();
				}, true);
			}
		}
	}

	ID3D11DeviceChild* ShaderWarmup::TryGet(const wchar_t* a_path, const Defines& a_defines, const char* a_profile)
	{
		auto* request = Find(a_path, a_defines, a_profile);
		if (!request) {
			Queue(a_path, a_defines, a_profile);
			return nullptr;
		}
		if (!request->published.load(std::memory_order_acquire))
			return nullptr;
		ID3D11DeviceChild* shader = nullptr;
		request->shader.copy_to(&shader);
		return shader;
	}

	ID3D11DeviceChild* ShaderWarmup::Require(const wchar_t* a_path, const Defines& a_defines, const char* a_profile)
	{
		auto* request = Find(a_path, a_defines, a_profile);
		if (!request)
			return Util::CompileShader(a_path, a_defines, a_profile);

		request->Create();
		ID3D11DeviceChild* shader = nullptr;
		request->shader.copy_to(&shader);
		return shader;
	}
}
