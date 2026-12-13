#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <unordered_map>

#include <d3d11.h>
#include <winrt/base.h>

#include "Buffer.h"

namespace WaterEffectsSim
{
	/** @brief Configuration snapshot passed from WaterEffects::Settings to the SWE simulator. */
	struct SimConfig
	{
		bool enableSWE = true;
		uint32_t gridResolution = 256;
		float worldExtent = 2048.0f;
		float rippleStrength = 1.0f;
		float damping = 0.985f;
		bool enableRainRipples = true;
		bool enableCaustics = true;
		float causticsIntensity = 1.0f;
		float causticsDispersion = 1.0f;
		float causticsMaxDepth = 512.0f;
		bool enableWaterOptics = false;
		float waterClarity = 5.0f;
		bool enableCurrentDetail = false;
	};

	/** @brief Live runtime telemetry exposed in WaterEffects::DrawDebugSection(). */
	struct SimStats
	{
		uint32_t activeImpulses = 0;
		uint32_t actorImpulses = 0;
		uint32_t rainImpulses = 0;
		uint32_t substeps = 0;
		uint32_t gridResolution = 256;
		float2 worldOriginXY = { 0.0f, 0.0f };
		float rainIntensity = 0.0f;
		float2 windVelocity = { 0.0f, 0.0f };
		float windTurbulence = 0.0f;
		float cameraWaterHeightRel = -FLT_MAX;
		bool cameraUnderwater = false;
		bool externalWindActive = false;
		bool shadersValid = false;
	};

	/** @brief GPU-side impulse descriptor (32 bytes, 16-byte aligned). Mirrors SWEImpulse in SWEStepCS.hlsl. */
	struct alignas(16) SWEImpulse
	{
		float2 worldPosXY = { 0.0f, 0.0f };
		float radius = 24.0f;
		float strength = 0.0f;

		float2 velocityXY = { 0.0f, 0.0f };
		float foamAmount = 0.0f;
		uint32_t flags = 0;
	};
	STATIC_ASSERT_ALIGNAS_16(SWEImpulse);
	static_assert(sizeof(SWEImpulse) == 32);

	/** @brief GPU-side shared SWE & caustics parameter block (64 bytes, bound at t59). Mirrors WaterEffects::SWEParams in WaterCaustics.hlsli. */
	struct alignas(16) SWEParamsGPU
	{
		float2 worldOriginXY = { 0.0f, 0.0f };
		float invWorldExtent = 1.0f / 2048.0f;
		float gridResolution = 256.0f;

		float rippleStrength = 1.0f;
		float causticsIntensity = 1.0f;
		float causticsDispersion = 1.0f;
		float causticsMaxDepth = 512.0f;

		float waterHeightCameraRel = -FLT_MAX;
		float simTime = 0.0f;
		uint32_t flags = 0;
		float windSpeed = 0.0f;

		float2 windDirXY = { 1.0f, 0.0f };
		float rainIntensity = 0.0f;
		float waterClarity = 5.0f;
	};
	STATIC_ASSERT_ALIGNAS_16(SWEParamsGPU);
	static_assert(sizeof(SWEParamsGPU) == 64);

	/** @brief Bit flags stored in SWEParamsGPU::flags. Mirrors WaterEffects::SWEFlags in WaterCaustics.hlsli. */
	namespace SWEFlags
	{
		static constexpr uint32_t kSWEEnabled = 1u << 0;
		static constexpr uint32_t kCausticsEnabled = 1u << 1;
		static constexpr uint32_t kCameraUnderwater = 1u << 2;
		static constexpr uint32_t kInInterior = 1u << 3;
		static constexpr uint32_t kWaterOptics = 1u << 4;
		static constexpr uint32_t kCurrentDetail = 1u << 5;
	}

	/** @brief Bit flags stored in SWEImpulse::flags. Mirrors SWEStepCS.hlsl. */
	namespace ImpulseFlags
	{
		static constexpr uint32_t kRing = 1u << 0;
		static constexpr uint32_t kDirectionalWake = 1u << 1;
	}

	/**
	 * @brief Real-time camera-snapped 2D Shallow Water Equations (SWE) compute simulation.
	 *
	 * Maintains ping-pong R16G16B16A16_FLOAT staggered height/velocity grids snapped to world texel
	 * boundaries so camera motion scrolls waves without smearing. Collects impulses from wading and
	 * swimming actors, rain precipitation, and optional wind-field excitation.
	 */
	// C4324: the aligned impulses array member pads the class
#ifdef _MSC_VER
#	pragma warning(push)
#	pragma warning(disable: 4324)
#endif
	class ShallowWaterSim
	{
	public:
		static constexpr uint32_t kMaxImpulses = 64;
		static constexpr uint32_t kDefaultGridRes = 256;
		static constexpr uint32_t kHighGridRes = 512;

		/** @brief Allocates ping-pong state textures, normal map, and compute buffers. */
		void SetupResources(uint32_t a_gridResolution);

		/** @brief Releases compiled compute shaders so they recompile on next dispatch. */
		void ClearShaderCache();

		/** @brief Marks the simulation state to be cleared to calm water on the next step. */
		void RequestReset();

		/** @brief Queues a manual test splash impulse near the camera/player for debugging. */
		void QueueTestSplash(float a_strength = 0.85f, float a_radius = 48.0f);

		/**
		 * @brief Supplies an optional external wind vector and gust turbulence (e.g. from TreeWind).
		 * @param a_windVelocity Horizontal world-space wind velocity vector.
		 * @param a_windTurbulence Normalized turbulence/gust excitation scalar.
		 */
		void SetExternalWindField(const float2& a_windVelocity, float a_windTurbulence);

		/** @brief Advances the SWE simulation for the current frame and updates GPU params at t59. */
		void Simulate(const SimConfig& a_config);

		/** @brief Returns the derived SWE wave normal + height + curl/foam SRV (bound at t58). */
		ID3D11ShaderResourceView* GetNormalsSRV() const { return normalsTex ? normalsTex->srv.get() : nullptr; }

		/** @brief Returns the single-element SWEParamsGPU structured buffer SRV (bound at t59). */
		ID3D11ShaderResourceView* GetParamsSRV() const { return paramsBuffer ? paramsBuffer->srv.get() : nullptr; }

		/** @brief Returns the active ping-pong height/velocity Texture2D for debug buffer viewer inspection. */
		Texture2D* GetStateTexture() const { return stateTex[currentIndex].get(); }

		/** @brief Returns the derived wave normals Texture2D for debug buffer viewer inspection. */
		Texture2D* GetNormalsTexture() const { return normalsTex.get(); }

		/** @brief Returns whether the simulation resources and shaders are active and valid. */
		bool IsReady() const { return normalsTex && paramsBuffer && shadersReady; }

		/** @brief Returns the most recent simulation telemetry snapshot. */
		const SimStats& GetStats() const { return stats; }

	private:
		struct alignas(16) SWEStepCB
		{
			int32_t texelShiftX;
			int32_t texelShiftY;
			uint32_t gridResolution;
			uint32_t impulseCount;

			float2 worldOriginXY;
			float cellSize;
			float invCellSize;

			float dt;
			float waveSpeed;
			float damping;
			float simTime;

			float2 windVelocity;
			float windTurbulence;
			float rainIntensity;

			uint32_t clearState;
			float cflAlpha;
			float cflBeta;
			float rippleStrength;
		};
		STATIC_ASSERT_ALIGNAS_16(SWEStepCB);
		static_assert(sizeof(SWEStepCB) == 80);

		struct alignas(16) SWENormalsCB
		{
			uint32_t gridResolution;
			float invCellSize;
			float normalScale;
			float foamScale;
		};
		STATIC_ASSERT_ALIGNAS_16(SWENormalsCB);
		static_assert(sizeof(SWENormalsCB) == 16);

		struct ActorMotionState
		{
			RE::NiPoint3 lastPos{};
			float strideAccum = 0.0f;
			uint32_t lastSeenFrame = 0;
			bool wasInWater = false;
			bool nextFootRight = false;
		};

		void EnsureGridTextures(uint32_t a_gridResolution);
		bool EnsureShaders();
		void ClearGridTextures();

		float QueryRainIntensity() const;
		void QuerySkyWind(float2& a_outVelocity, float& a_outTurbulence) const;
		float QueryWaterHeightAtPoint(const RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_pos) const;
		void GatherImpulses(const SimConfig& a_config, const RE::NiPoint3& a_eyePos, float a_dt, float a_rainIntensity);
		void PushImpulse(const SWEImpulse& a_impulse);

		std::unique_ptr<Texture2D> stateTex[2];
		std::unique_ptr<Texture2D> normalsTex;
		std::unique_ptr<ConstantBuffer> stepCB;
		std::unique_ptr<ConstantBuffer> normalsCB;
		std::unique_ptr<Buffer> impulseBuffer;
		std::unique_ptr<Buffer> paramsBuffer;

		winrt::com_ptr<ID3D11ComputeShader> stepCS;
		winrt::com_ptr<ID3D11ComputeShader> normalsCS;
		bool shaderCompileAttempted = false;
		bool shadersReady = false;

		uint32_t allocatedResolution = 0;
		uint32_t currentIndex = 0;
		int64_t prevOriginTexelX = 0;
		int64_t prevOriginTexelY = 0;
		bool hasPrevOrigin = false;
		bool pendingReset = true;

		double simTime = 0.0;
		uint32_t rainRngState = 0x5EED1234u;
		float rainDropRemainder = 0.0f;

		bool pendingTestSplash = false;
		float testSplashStrength = 0.85f;
		float testSplashRadius = 48.0f;

		float2 externalWindVelocity = { 0.0f, 0.0f };
		float externalWindTurbulence = 0.0f;
		uint32_t externalWindFrame = UINT32_MAX;

		std::array<SWEImpulse, kMaxImpulses> impulses{};
		uint32_t impulseCount = 0;
		std::unordered_map<RE::FormID, ActorMotionState> actorHistory;

		SimStats stats{};
	};
#ifdef _MSC_VER
#	pragma warning(pop)
#endif
}
