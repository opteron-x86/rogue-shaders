#include "ShallowWaterSim.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "Globals.h"
#include "State.h"
#include "Util.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

namespace WaterEffectsSim
{
	namespace
	{
		constexpr float kWaveSpeedUnitsPerSec = 115.0f;
		constexpr float kMaxCFL = 0.42f;
		constexpr float kMaxFrameDt = 1.0f / 20.0f;
		constexpr uint32_t kMaxSubsteps = 4;
		constexpr float kMaxRainParticleDensity = 0.01f;

		uint32_t SanitizeGridResolution(uint32_t a_res)
		{
			return (a_res >= ShallowWaterSim::kHighGridRes) ? ShallowWaterSim::kHighGridRes : ShallowWaterSim::kDefaultGridRes;
		}

		float NextRand01(uint32_t& a_state)
		{
			a_state ^= a_state << 13;
			a_state ^= a_state >> 17;
			a_state ^= a_state << 5;
			return static_cast<float>(a_state & 0x00FFFFFFu) * (1.0f / 16777216.0f);
		}

		float LinearStep(float a_edge0, float a_edge1, float a_x)
		{
			if (a_edge1 <= a_edge0)
				return a_x >= a_edge1 ? 1.0f : 0.0f;
			return std::clamp((a_x - a_edge0) / (a_edge1 - a_edge0), 0.0f, 1.0f);
		}

		float GetWeatherRainParticleIntensity(const RE::NiPointer<RE::BSGeometry>& a_precipObj, const RE::TESWeather* a_weather)
		{
			if (!a_precipObj || !a_weather || !a_weather->precipitationData)
				return 0.0f;

			const auto& shaderProp = a_precipObj->GetGeometryRuntimeData().shaderProperty;
			if (!shaderProp)
				return 0.0f;

			const auto* particleProp = netimmerse_cast<RE::BSParticleShaderProperty*>(shaderProp.get());
			if (!particleProp || !particleProp->particleEmitter)
				return 0.0f;

			const auto* rain = static_cast<const RE::BSParticleShaderRainEmitter*>(particleProp->particleEmitter);
			if (!rain->emitterType.any(RE::BSParticleShaderEmitter::EMITTER_TYPE::kRain))
				return 0.0f;

			const float maxDensity = a_weather->precipitationData->GetSettingValue(RE::BGSShaderParticleGeometryData::DataID::kParticleDensity).f;
			return (maxDensity > 0.0f) ? std::min(1.0f, maxDensity / kMaxRainParticleDensity) : 0.0f;
		}
	}

	void ShallowWaterSim::SetupResources(uint32_t a_gridResolution)
	{
		EnsureGridTextures(SanitizeGridResolution(a_gridResolution));

		stepCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SWEStepCB>(), "WaterEffects::SWEStepCB");
		normalsCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SWENormalsCB>(), "WaterEffects::SWENormalsCB");

		{
			D3D11_BUFFER_DESC sbDesc{};
			sbDesc.Usage = D3D11_USAGE_DYNAMIC;
			sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			sbDesc.StructureByteStride = sizeof(SWEImpulse);
			sbDesc.ByteWidth = sizeof(SWEImpulse) * kMaxImpulses;

			impulseBuffer = std::make_unique<Buffer>(sbDesc, nullptr, "WaterEffects::SWEImpulses");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = kMaxImpulses;
			impulseBuffer->CreateSRV(srvDesc);
		}

		{
			D3D11_BUFFER_DESC sbDesc{};
			sbDesc.Usage = D3D11_USAGE_DYNAMIC;
			sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
			sbDesc.StructureByteStride = sizeof(SWEParamsGPU);
			sbDesc.ByteWidth = sizeof(SWEParamsGPU);

			SWEParamsGPU initParams{};
			D3D11_SUBRESOURCE_DATA initData{};
			initData.pSysMem = &initParams;

			paramsBuffer = std::make_unique<Buffer>(sbDesc, &initData, "WaterEffects::SWEParams");

			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_UNKNOWN;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			srvDesc.Buffer.FirstElement = 0;
			srvDesc.Buffer.NumElements = 1;
			paramsBuffer->CreateSRV(srvDesc);
		}

		pendingReset = true;
		hasPrevOrigin = false;
	}

	void ShallowWaterSim::EnsureGridTextures(uint32_t a_gridResolution)
	{
		const uint32_t targetRes = SanitizeGridResolution(a_gridResolution);
		if (allocatedResolution == targetRes && stateTex[0] && stateTex[1] && normalsTex)
			return;

		D3D11_TEXTURE2D_DESC texDesc{};
		texDesc.Width = targetRes;
		texDesc.Height = targetRes;
		texDesc.MipLevels = 1;
		texDesc.ArraySize = 1;
		texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		texDesc.SampleDesc.Count = 1;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uavDesc.Texture2D.MipSlice = 0;

		stateTex[0] = std::make_unique<Texture2D>(texDesc, "WaterEffects::SWEState0");
		stateTex[0]->CreateSRV(srvDesc);
		stateTex[0]->CreateUAV(uavDesc);

		stateTex[1] = std::make_unique<Texture2D>(texDesc, "WaterEffects::SWEState1");
		stateTex[1]->CreateSRV(srvDesc);
		stateTex[1]->CreateUAV(uavDesc);

		normalsTex = std::make_unique<Texture2D>(texDesc, "WaterEffects::SWENormals");
		normalsTex->CreateSRV(srvDesc);
		normalsTex->CreateUAV(uavDesc);

		allocatedResolution = targetRes;
		currentIndex = 0;
		pendingReset = true;
		hasPrevOrigin = false;
		ClearGridTextures();
	}

	bool ShallowWaterSim::EnsureShaders()
	{
		if (shadersReady && stepCS && normalsCS)
			return true;

		if (shaderCompileAttempted)
			return false;

		shaderCompileAttempted = true;
		stepCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\WaterEffects\\SWEStepCS.hlsl", {}, "cs_5_0")));
		normalsCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\WaterEffects\\SWENormalsCS.hlsl", {}, "cs_5_0")));

		if (stepCS)
			Util::SetResourceName(stepCS.get(), "WaterEffects::SWEStepCS");
		if (normalsCS)
			Util::SetResourceName(normalsCS.get(), "WaterEffects::SWENormalsCS");

		shadersReady = (stepCS != nullptr) && (normalsCS != nullptr);
		if (!shadersReady) {
			logger::error("[WaterEffects] Failed to compile SWE compute shaders; disabling SWE simulation cleanly.");
		}
		return shadersReady;
	}

	void ShallowWaterSim::ClearShaderCache()
	{
		stepCS = nullptr;
		normalsCS = nullptr;
		shaderCompileAttempted = false;
		shadersReady = false;
	}

	void ShallowWaterSim::RequestReset()
	{
		pendingReset = true;
		hasPrevOrigin = false;
		actorHistory.clear();
	}

	void ShallowWaterSim::QueueTestSplash(float a_strength, float a_radius)
	{
		pendingTestSplash = true;
		testSplashStrength = std::clamp(a_strength, 0.05f, 3.0f);
		testSplashRadius = std::clamp(a_radius, 8.0f, 256.0f);
	}

	void ShallowWaterSim::SetExternalWindField(const float2& a_windVelocity, float a_windTurbulence)
	{
		if (!std::isfinite(a_windVelocity.x) || !std::isfinite(a_windVelocity.y) || !std::isfinite(a_windTurbulence))
			return;
		externalWindVelocity = a_windVelocity;
		externalWindTurbulence = std::clamp(a_windTurbulence, 0.0f, 4.0f);
		externalWindFrame = globals::state ? globals::state->frameCount : 0u;
	}

	void ShallowWaterSim::ClearGridTextures()
	{
		auto* context = globals::d3d::context;
		if (!context)
			return;

		constexpr float clearZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		if (stateTex[0] && stateTex[0]->uav)
			context->ClearUnorderedAccessViewFloat(stateTex[0]->uav.get(), clearZero);
		if (stateTex[1] && stateTex[1]->uav)
			context->ClearUnorderedAccessViewFloat(stateTex[1]->uav.get(), clearZero);
		if (normalsTex && normalsTex->uav)
			context->ClearUnorderedAccessViewFloat(normalsTex->uav.get(), clearZero);
	}

	float ShallowWaterSim::QueryRainIntensity() const
	{
		if (Util::IsInterior())
			return 0.0f;

		auto* sky = globals::game::sky;
		if (!sky || sky->mode.get() != RE::Sky::Mode::kFull)
			return 0.0f;

		float currentRaining = 0.0f;
		float lastRaining = 0.0f;
		if (auto* precip = sky->precip) {
			if (precip->currentPrecip && sky->currentWeather)
				currentRaining = GetWeatherRainParticleIntensity(precip->currentPrecip, sky->currentWeather);
			if (precip->lastPrecip && sky->lastWeather)
				lastRaining = GetWeatherRainParticleIntensity(precip->lastPrecip, sky->lastWeather);
		}

		float currentWeight = 0.0f;
		if (sky->currentWeather && sky->currentWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
			const float fadeIn = static_cast<float>(sky->currentWeather->data.precipitationBeginFadeIn) * (1.0f / 255.0f);
			currentWeight = LinearStep(fadeIn, 1.0f, sky->currentWeatherPct);
			if (currentRaining <= 0.0f)
				currentRaining = 0.5f;
		}

		float lastWeight = 0.0f;
		if (sky->lastWeather && sky->lastWeather->data.flags.any(RE::TESWeather::WeatherDataFlag::kRainy)) {
			const float fadeOut = static_cast<float>(sky->lastWeather->data.precipitationEndFadeOut) * (1.0f / 255.0f);
			lastWeight = 1.0f - LinearStep(0.0f, fadeOut, sky->currentWeatherPct);
			if (lastRaining <= 0.0f)
				lastRaining = 0.5f;
		}

		return std::clamp(currentRaining * currentWeight + lastRaining * lastWeight, 0.0f, 1.0f);
	}

	void ShallowWaterSim::QuerySkyWind(float2& a_outVelocity, float& a_outTurbulence) const
	{
		const uint32_t frame = globals::state ? globals::state->frameCount : 0u;
		if (externalWindFrame != UINT32_MAX && (frame - externalWindFrame) <= 2u) {
			a_outVelocity = externalWindVelocity;
			a_outTurbulence = externalWindTurbulence;
			return;
		}

		if (Util::IsInterior()) {
			a_outVelocity = { 0.0f, 0.0f };
			a_outTurbulence = 0.0f;
			return;
		}

		if (auto* sky = globals::game::sky) {
			const float speed = std::clamp(sky->windSpeed, 0.0f, 2.0f);
			const float angle = sky->windAngle;
			a_outVelocity = { std::cos(angle) * speed, std::sin(angle) * speed };
			a_outTurbulence = speed * 0.45f;
			return;
		}

		a_outVelocity = { 0.0f, 0.0f };
		a_outTurbulence = 0.0f;
	}

	float ShallowWaterSim::QueryWaterHeightAtPoint(const RE::TESObjectREFR* a_ref, const RE::NiPoint3& a_pos) const
	{
		float waterHeight = -RE::NI_INFINITY;

		if (a_ref) {
			const float refWaterZ = a_ref->GetWaterHeight();
			if (std::isfinite(refWaterZ) && refWaterZ > -1.0e6f && refWaterZ < 1.0e6f)
				return refWaterZ;
		}

		if (const auto* waterManager = RE::TESWaterSystem::GetSingleton()) {
			for (const auto& waterObject : waterManager->waterObjects) {
				if (!waterObject)
					continue;
				for (const auto& bound : waterObject->multiBounds) {
					if (!bound)
						continue;
					const auto& size = bound->size;
					if (size.z > 64.0f)
						continue;
					const auto& center = bound->center;
					const auto boundMin = center - size;
					const auto boundMax = center + size;
					if (a_pos.x >= boundMin.x && a_pos.x <= boundMax.x && a_pos.y >= boundMin.y && a_pos.y <= boundMax.y) {
						if (std::isfinite(center.z) && center.z > waterHeight)
							waterHeight = center.z;
					}
				}
			}
		}

		if (waterHeight > -1.0e6f)
			return waterHeight;

		if (auto* tes = RE::TES::GetSingleton()) {
			if (auto* cell = tes->GetCell(a_pos)) {
				const float cellWaterZ = cell->GetExteriorWaterHeight();
				if (std::isfinite(cellWaterZ) && cellWaterZ > -1.0e6f && cellWaterZ < 1.0e6f)
					return cellWaterZ;
			}
		}

		return -RE::NI_INFINITY;
	}

	void ShallowWaterSim::PushImpulse(const SWEImpulse& a_impulse)
	{
		if (impulseCount >= kMaxImpulses)
			return;
		if (!std::isfinite(a_impulse.worldPosXY.x) || !std::isfinite(a_impulse.worldPosXY.y) ||
			!std::isfinite(a_impulse.radius) || !std::isfinite(a_impulse.strength))
			return;
		impulses[impulseCount++] = a_impulse;
	}

	void ShallowWaterSim::GatherImpulses(const SimConfig& a_config, const RE::NiPoint3& a_eyePos, float a_dt, float a_rainIntensity)
	{
		impulseCount = 0;
		stats.actorImpulses = 0;
		stats.rainImpulses = 0;

		const uint32_t currentFrame = globals::state ? globals::state->frameCount : 0u;
		const float maxActorRadius = a_config.worldExtent * 0.45f;
		const float maxActorSqDist = maxActorRadius * maxActorRadius;

		if (pendingTestSplash) {
			pendingTestSplash = false;
			RE::NiPoint3 splashPos = a_eyePos;
			if (auto* player = RE::PlayerCharacter::GetSingleton())
				splashPos = player->GetPosition();

			SWEImpulse imp{};
			imp.worldPosXY = { splashPos.x, splashPos.y };
			imp.radius = testSplashRadius;
			imp.strength = testSplashStrength;
			imp.foamAmount = 1.0f;
			imp.flags = ImpulseFlags::kRing;
			PushImpulse(imp);
		}

		auto processActor = [&](RE::Actor* a_actor) {
			if (!a_actor || !a_actor->Is3DLoaded() || a_actor->IsDisabled())
				return;

			const RE::NiPoint3 pos = a_actor->GetPosition();
			const float dxEye = pos.x - a_eyePos.x;
			const float dyEye = pos.y - a_eyePos.y;
			if ((dxEye * dxEye + dyEye * dyEye) > maxActorSqDist)
				return;

			const bool engineInWater = a_actor->IsInWater();
			const auto* actorState = a_actor->AsActorState();
			const bool isSwimming = actorState && actorState->IsSwimming();

			const float waterZ = QueryWaterHeightAtPoint(a_actor, pos);
			const bool hasWaterHeight = std::isfinite(waterZ) && waterZ > -1.0e6f && waterZ < 1.0e6f;
			if (!hasWaterHeight && !engineInWater && !isSwimming)
				return;

			const float scale = std::clamp(a_actor->GetScale(), 0.35f, 4.0f);
			const float approxHeight = 128.0f * scale;

			bool touchingSurface = isSwimming;
			if (hasWaterHeight) {
				// Gate tightly against dry-land walking: feet must be at/below water and head/body near the surface.
				const float depthBelowWater = waterZ - pos.z;
				const float minTouch = engineInWater ? -8.0f : 2.0f;
				const float maxTouch = approxHeight + 28.0f;
				touchingSurface = touchingSurface || (depthBelowWater >= minTouch && depthBelowWater <= maxTouch);
			} else if (engineInWater) {
				touchingSurface = true;
			}

			const RE::FormID formID = a_actor->GetFormID();
			auto [it, inserted] = actorHistory.try_emplace(formID);
			auto& history = it->second;
			history.lastSeenFrame = currentFrame;

			if (inserted) {
				history.lastPos = pos;
				history.wasInWater = touchingSurface;
				return;
			}

			const float invDt = (a_dt > 1e-4f) ? (1.0f / a_dt) : 0.0f;
			const float vx = (pos.x - history.lastPos.x) * invDt;
			const float vy = (pos.y - history.lastPos.y) * invDt;
			const float vz = (pos.z - history.lastPos.z) * invDt;
			const float speedXY = std::hypot(vx, vy);
			const bool enteredWater = touchingSurface && !history.wasInWater;

			history.lastPos = pos;
			history.wasInWater = touchingSurface;

			// Ignore teleport spikes (> 2500 units/sec).
			if (!touchingSurface || speedXY > 2500.0f || std::abs(vz) > 2500.0f)
				return;

			const uint32_t beforeCount = impulseCount;

			// Splash-down when entering water or jumping in.
			if (enteredWater || (vz < -90.0f && hasWaterHeight && std::abs(pos.z - waterZ) < 48.0f)) {
				SWEImpulse splash{};
				splash.worldPosXY = { pos.x, pos.y };
				splash.radius = std::clamp(28.0f * scale, 16.0f, 80.0f);
				splash.strength = std::clamp(0.45f + std::abs(vz) * 0.002f, 0.35f, 1.15f);
				splash.foamAmount = 0.85f;
				splash.flags = ImpulseFlags::kRing;
				PushImpulse(splash);
			}

			if (speedXY > 8.0f) {
				const float invSpeed = 1.0f / speedXY;
				const float2 dirXY = { vx * invSpeed, vy * invSpeed };
				const float speedNorm = std::clamp(speedXY / 320.0f, 0.08f, 1.5f);

				// Continuous bow wake for wading / swimming bodies.
				SWEImpulse wake{};
				wake.worldPosXY = { pos.x + dirXY.x * (10.0f * scale), pos.y + dirXY.y * (10.0f * scale) };
				wake.radius = std::clamp((isSwimming ? 30.0f : 22.0f) * scale, 14.0f, 72.0f);
				wake.strength = (isSwimming ? 0.32f : 0.24f) * speedNorm;
				wake.velocityXY = { dirXY.x * speedNorm, dirXY.y * speedNorm };
				wake.foamAmount = std::clamp(speedNorm * 0.45f, 0.05f, 0.75f);
				wake.flags = ImpulseFlags::kDirectionalWake;
				PushImpulse(wake);

				// Alternating lateral footstep ripples while wading.
				if (!isSwimming) {
					history.strideAccum += speedXY * a_dt;
					const float strideLength = 46.0f * scale;
					if (history.strideAccum >= strideLength) {
						history.strideAccum = std::fmod(history.strideAccum, strideLength);
						history.nextFootRight = !history.nextFootRight;
						const float sideSign = history.nextFootRight ? 1.0f : -1.0f;
						const float2 perpXY = { -dirXY.y * sideSign, dirXY.x * sideSign };

						SWEImpulse stepImp{};
						stepImp.worldPosXY = { pos.x + perpXY.x * (13.0f * scale), pos.y + perpXY.y * (13.0f * scale) };
						stepImp.radius = std::clamp(18.0f * scale, 12.0f, 48.0f);
						stepImp.strength = 0.28f * speedNorm;
						stepImp.foamAmount = 0.35f * speedNorm;
						stepImp.flags = ImpulseFlags::kRing;
						PushImpulse(stepImp);
					}
				}
			} else if (isSwimming && !a_actor->IsDead()) {
				// Gentle treading-water ripples for stationary swimmers.
				const float treadPhase = std::sin(static_cast<float>(simTime) * 3.2f + static_cast<float>(formID & 0xFFu));
				if (treadPhase > 0.85f) {
					SWEImpulse tread{};
					tread.worldPosXY = { pos.x, pos.y };
					tread.radius = std::clamp(22.0f * scale, 14.0f, 52.0f);
					tread.strength = 0.08f;
					tread.foamAmount = 0.08f;
					tread.flags = ImpulseFlags::kRing;
					PushImpulse(tread);
				}
			}

			stats.actorImpulses += (impulseCount - beforeCount);
		};

		if (auto* player = RE::PlayerCharacter::GetSingleton())
			processActor(player);

		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			for (const auto& actorHandle : processLists->highActorHandles) {
				if (impulseCount >= kMaxImpulses - 12)
					break;
				if (auto actorPtr = actorHandle.get())
					processActor(actorPtr.get());
			}
		}

		// Periodically prune actors no longer in range so the map stays small.
		if (actorHistory.size() > 256) {
			std::erase_if(actorHistory, [currentFrame](const auto& a_entry) {
				return (currentFrame - a_entry.second.lastSeenFrame) > 120u;
			});
		}

		// Procedural raindrop impulses distributed across the active inner grid when raining.
		if (a_config.enableRainRipples && a_rainIntensity > 0.01f && a_dt > 0.0f) {
			const float dropsPerSec = 18.0f + 140.0f * a_rainIntensity;
			rainDropRemainder += dropsPerSec * a_dt;
			const uint32_t desiredDrops = static_cast<uint32_t>(std::floor(rainDropRemainder));
			rainDropRemainder -= static_cast<float>(desiredDrops);

			const uint32_t remainingSlots = (impulseCount < kMaxImpulses) ? (kMaxImpulses - impulseCount) : 0u;
			const uint32_t dropsToSpawn = std::min({ desiredDrops, remainingSlots, 12u });
			const float spawnHalfExtent = a_config.worldExtent * 0.40f;

			for (uint32_t i = 0; i < dropsToSpawn; ++i) {
				const float rx = (NextRand01(rainRngState) * 2.0f - 1.0f) * spawnHalfExtent;
				const float ry = (NextRand01(rainRngState) * 2.0f - 1.0f) * spawnHalfExtent;
				const float sizeJitter = 0.75f + 0.5f * NextRand01(rainRngState);

				SWEImpulse drop{};
				drop.worldPosXY = { a_eyePos.x + rx, a_eyePos.y + ry };
				drop.radius = std::max(a_config.worldExtent / static_cast<float>(allocatedResolution) * 1.45f, 10.0f) * sizeJitter;
				drop.strength = -(0.075f + 0.075f * a_rainIntensity) * sizeJitter;
				drop.foamAmount = 0.0f;
				drop.flags = ImpulseFlags::kRing;
				PushImpulse(drop);
				stats.rainImpulses++;
			}
		}

		stats.activeImpulses = impulseCount;
	}

	void ShallowWaterSim::Simulate(const SimConfig& a_config)
	{
		ZoneScoped;

		auto* context = globals::d3d::context;
		if (!context || !paramsBuffer || !stepCB || !normalsCB || !impulseBuffer)
			return;

		const uint32_t targetRes = SanitizeGridResolution(a_config.gridResolution);
		EnsureGridTextures(targetRes);

		const bool inInterior = Util::IsInterior();
		const RE::NiPoint3 eyePos = Util::GetEyePosition();

		// Gate underwater caustic projection on Skyrim's authoritative TESWaterSystem underwater flags
		// so dry valleys/under-bridge terrain below cell water height never receive false underwater caustics.
		float cameraWaterRelZ = -FLT_MAX;
		bool cameraUnderwater = false;
		if (const auto* waterSystem = RE::TESWaterSystem::GetSingleton(); waterSystem && (waterSystem->playerUnderwater || waterSystem->partiallyUnderwater)) {
			cameraUnderwater = true;
			float cameraWaterAbsZ = waterSystem->underwaterHeight;
			if (!std::isfinite(cameraWaterAbsZ) || cameraWaterAbsZ <= -1.0e6f || cameraWaterAbsZ >= 1.0e6f) {
				cameraWaterAbsZ = QueryWaterHeightAtPoint(nullptr, eyePos);
			}
			if (std::isfinite(cameraWaterAbsZ) && cameraWaterAbsZ > -1.0e6f && cameraWaterAbsZ < 1.0e6f) {
				cameraWaterRelZ = cameraWaterAbsZ - eyePos.z;
			}
		}

		float2 windVel = { 0.0f, 0.0f };
		float windTurb = 0.0f;
		QuerySkyWind(windVel, windTurb);
		const float windMag = std::hypot(windVel.x, windVel.y);
		const float2 windDir = (windMag > 1e-4f) ? float2{ windVel.x / windMag, windVel.y / windMag } : float2{ 1.0f, 0.0f };

		const float rainIntensity = QueryRainIntensity();

		const bool paused = (globals::game::ui && globals::game::ui->GameIsPaused()) || (globals::state && globals::state->isMapMenuOpen);
		const float rawDt = paused ? 0.0f : std::clamp(RE::GetSecondsSinceLastFrame(), 0.0f, kMaxFrameDt);
		if (!paused) {
			simTime += static_cast<double>(rawDt);
			if (simTime > 100000.0)
				simTime = std::fmod(simTime, 100000.0);
		}

		const float worldExtent = std::clamp(a_config.worldExtent, 1024.0f, 4096.0f);
		const float cellSize = worldExtent / static_cast<float>(allocatedResolution);
		const float invCellSize = 1.0f / cellSize;

		const int64_t centerTexelX = static_cast<int64_t>(std::floor(static_cast<double>(eyePos.x) / static_cast<double>(cellSize)));
		const int64_t centerTexelY = static_cast<int64_t>(std::floor(static_cast<double>(eyePos.y) / static_cast<double>(cellSize)));
		const int64_t originTexelX = centerTexelX - static_cast<int64_t>(allocatedResolution / 2u);
		const int64_t originTexelY = centerTexelY - static_cast<int64_t>(allocatedResolution / 2u);
		const float2 worldOriginXY = {
			static_cast<float>(static_cast<double>(originTexelX) * static_cast<double>(cellSize)),
			static_cast<float>(static_cast<double>(originTexelY) * static_cast<double>(cellSize))
		};

		int32_t texelShiftX = 0;
		int32_t texelShiftY = 0;
		bool clearState = pendingReset || !hasPrevOrigin;
		if (!clearState) {
			const int64_t dxTex = originTexelX - prevOriginTexelX;
			const int64_t dyTex = originTexelY - prevOriginTexelY;
			if (std::abs(dxTex) >= static_cast<int64_t>(allocatedResolution) || std::abs(dyTex) >= static_cast<int64_t>(allocatedResolution)) {
				clearState = true;
			} else {
				texelShiftX = static_cast<int32_t>(dxTex);
				texelShiftY = static_cast<int32_t>(dyTex);
			}
		}

		const bool sweActive = a_config.enableSWE && EnsureShaders();

		if (sweActive) {
			if (clearState) {
				ClearGridTextures();
				pendingReset = false;
			}

			if (rawDt > 0.0f || clearState) {
				GatherImpulses(a_config, eyePos, rawDt, rainIntensity);

				if (impulseCount > 0) {
					D3D11_MAPPED_SUBRESOURCE mapped{};
					if (SUCCEEDED(context->Map(impulseBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
						std::memcpy(mapped.pData, impulses.data(), sizeof(SWEImpulse) * impulseCount);
						context->Unmap(impulseBuffer->resource.get(), 0);
					}
				}

				const float fullCFL = (kWaveSpeedUnitsPerSec * rawDt) * invCellSize;
				const uint32_t substeps = (rawDt <= 0.0f) ? 1u : std::clamp(static_cast<uint32_t>(std::ceil(fullCFL / kMaxCFL)), 1u, kMaxSubsteps);
				const float subDt = rawDt / static_cast<float>(substeps);
				const float cfl = std::clamp((kWaveSpeedUnitsPerSec * subDt) * invCellSize, 0.0f, kMaxCFL);

				// Convert 60 Hz damping setting into framerate-independent exponential decay per substep.
				const float clampedDamp = std::clamp(a_config.damping, 0.85f, 0.999f);
				const float decayRatePerSec = -std::log(clampedDamp) * 60.0f;
				const float subDamping = (subDt > 0.0f) ? std::exp(-decayRatePerSec * subDt) : 1.0f;

				const uint32_t groups = (allocatedResolution + 7u) / 8u;

				for (uint32_t s = 0; s < substeps; ++s) {
					const uint32_t srcIndex = currentIndex;
					const uint32_t dstIndex = 1u - currentIndex;

					SWEStepCB cb{};
					cb.texelShiftX = (s == 0) ? texelShiftX : 0;
					cb.texelShiftY = (s == 0) ? texelShiftY : 0;
					cb.gridResolution = allocatedResolution;
					cb.impulseCount = (s == 0) ? impulseCount : 0u;
					cb.worldOriginXY = worldOriginXY;
					cb.cellSize = cellSize;
					cb.invCellSize = invCellSize;
					cb.dt = subDt;
					cb.waveSpeed = kWaveSpeedUnitsPerSec;
					cb.damping = subDamping;
					cb.simTime = static_cast<float>(simTime);
					cb.windVelocity = windVel;
					cb.windTurbulence = windTurb;
					cb.rainIntensity = a_config.enableRainRipples ? rainIntensity : 0.0f;
					cb.clearState = (s == 0 && clearState) ? 1u : 0u;
					cb.cflAlpha = cfl;
					cb.cflBeta = cfl;
					cb.rippleStrength = std::clamp(a_config.rippleStrength, 0.0f, 3.0f);
					stepCB->Update(cb);

					ID3D11Buffer* cbs[1] = { stepCB->CB() };
					ID3D11ShaderResourceView* srvs[2] = { stateTex[srcIndex]->srv.get(), impulseBuffer->srv.get() };
					ID3D11UnorderedAccessView* uavs[1] = { stateTex[dstIndex]->uav.get() };

					context->CSSetShader(stepCS.get(), nullptr, 0);
					context->CSSetConstantBuffers(0, 1, cbs);
					context->CSSetShaderResources(0, 2, srvs);
					context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);

					globals::profiler->BeginPass("WaterEffects::SWEStep");
					context->Dispatch(groups, groups, 1);
					globals::profiler->EndPass();

					ID3D11UnorderedAccessView* nullUAV[1] = { nullptr };
					ID3D11ShaderResourceView* nullSRVs[2] = { nullptr, nullptr };
					context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
					context->CSSetShaderResources(0, 2, nullSRVs);

					currentIndex = dstIndex;
				}

				// Derive world-space wave normals + height + curl/foam mask.
				SWENormalsCB ncb{};
				ncb.gridResolution = allocatedResolution;
				ncb.invCellSize = invCellSize;
				ncb.normalScale = 4.5f * std::clamp(a_config.rippleStrength, 0.0f, 3.0f);
				ncb.foamScale = 1.0f;
				normalsCB->Update(ncb);

				ID3D11Buffer* nCbs[1] = { normalsCB->CB() };
				ID3D11ShaderResourceView* nSrvs[1] = { stateTex[currentIndex]->srv.get() };
				ID3D11UnorderedAccessView* nUavs[1] = { normalsTex->uav.get() };

				context->CSSetShader(normalsCS.get(), nullptr, 0);
				context->CSSetConstantBuffers(0, 1, nCbs);
				context->CSSetShaderResources(0, 1, nSrvs);
				context->CSSetUnorderedAccessViews(0, 1, nUavs, nullptr);

				globals::profiler->BeginPass("WaterEffects::SWENormals");
				context->Dispatch(groups, groups, 1);
				globals::profiler->EndPass();

				ID3D11UnorderedAccessView* nullUAV[1] = { nullptr };
				ID3D11ShaderResourceView* nullSRV[1] = { nullptr };
				ID3D11Buffer* nullCB[1] = { nullptr };
				context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
				context->CSSetShaderResources(0, 1, nullSRV);
				context->CSSetConstantBuffers(0, 1, nullCB);
				context->CSSetShader(nullptr, nullptr, 0);

				stats.substeps = substeps;
			} else {
				stats.substeps = 0;
			}

			prevOriginTexelX = originTexelX;
			prevOriginTexelY = originTexelY;
			hasPrevOrigin = true;
		} else {
			if (pendingReset) {
				ClearGridTextures();
				pendingReset = false;
			}
			stats.substeps = 0;
			stats.activeImpulses = 0;
			stats.actorImpulses = 0;
			stats.rainImpulses = 0;
		}

		// Upload shared SWE & caustics parameter block (t59) for Water.hlsl, Lighting.hlsl, RunGrass.hlsl, and DeferredCompositeCS.hlsl.
		SWEParamsGPU gpuParams{};
		gpuParams.worldOriginXY = worldOriginXY;
		gpuParams.invWorldExtent = 1.0f / worldExtent;
		gpuParams.gridResolution = static_cast<float>(allocatedResolution);
		gpuParams.rippleStrength = std::clamp(a_config.rippleStrength, 0.0f, 3.0f);
		gpuParams.causticsIntensity = std::clamp(a_config.causticsIntensity, 0.0f, 3.0f);
		gpuParams.causticsDispersion = std::clamp(a_config.causticsDispersion, 0.0f, 3.0f);
		gpuParams.causticsMaxDepth = std::clamp(a_config.causticsMaxDepth, 64.0f, 4096.0f);
		gpuParams.waterHeightCameraRel = cameraWaterRelZ;
		gpuParams.simTime = static_cast<float>(simTime);

		uint32_t flags = 0;
		if (sweActive)
			flags |= SWEFlags::kSWEEnabled;
		if (a_config.enableCaustics)
			flags |= SWEFlags::kCausticsEnabled;
		if (cameraUnderwater)
			flags |= SWEFlags::kCameraUnderwater;
		if (inInterior)
			flags |= SWEFlags::kInInterior;
		if (a_config.enableWaterOptics)
			flags |= SWEFlags::kWaterOptics;
		if (a_config.enableCurrentDetail)
			flags |= SWEFlags::kCurrentDetail;
		gpuParams.flags = flags;
		gpuParams.windSpeed = windMag;
		gpuParams.windDirXY = windDir;
		gpuParams.rainIntensity = rainIntensity;
		gpuParams.waterClarity = a_config.waterClarity;

		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (SUCCEEDED(context->Map(paramsBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, &gpuParams, sizeof(SWEParamsGPU));
			context->Unmap(paramsBuffer->resource.get(), 0);
		}

		const uint32_t frame = globals::state ? globals::state->frameCount : 0u;
		stats.gridResolution = allocatedResolution;
		stats.worldOriginXY = worldOriginXY;
		stats.rainIntensity = rainIntensity;
		stats.windVelocity = windVel;
		stats.windTurbulence = windTurb;
		stats.cameraWaterHeightRel = cameraWaterRelZ;
		stats.cameraUnderwater = cameraUnderwater;
		stats.externalWindActive = (externalWindFrame != UINT32_MAX && (frame - externalWindFrame) <= 2u);
		stats.shadersValid = shadersReady;
	}
}
