#include "Features/ProceduralLightning.h"

#include "Features/PhysicalSky.h"
#include "Util.h"

#include <numbers>

namespace
{
	// The engine's SkySound is a sound handle followed by its weather and SNAM data.
	// AE 1.6.1170 layout; the play entry is resolved for both SE and AE.
	struct WeatherSound
	{
		RE::BSSoundHandle handle;
		uint32_t padding;
		RE::TESWeather* weather;
		uint32_t type;
		RE::FormID descriptor;
		uint32_t nextTick, flags;
	};
	static_assert(offsetof(WeatherSound, type) == 0x18 && sizeof(WeatherSound) == 0x28);

	struct PlayWeatherSound
	{
		static void thunk(WeatherSound* sound, float volume)
		{
			if (sound && sound->type == 3 && globals::features::proceduralLightning.OwnsWeather()) {
				if (sound->handle.IsPlaying())
					sound->handle.Stop();
				return;
			}
			func(sound, volume);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
}

void ProceduralLightning::InstallWeatherHook()
{
	stl::detour_thunk<PlayWeatherSound>(REL::RelocationID(25674, 26217));
}

void ProceduralLightning::SetupCloudResources()
{
	candidates = eastl::make_unique<Buffer>(StructuredBufferDesc<float4>(kCandidates, true, false), nullptr, "PhysicalSky::LightningCandidates");
	D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
	view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	view.Buffer.NumElements = kCandidates;
	candidates->CreateUAV(view);
	cloudSegments = eastl::make_unique<StructuredBuffer>(StructuredBufferDesc<CloudSegment>(kMaxCloudSegments, false, true), kMaxCloudSegments, "PhysicalSky::LightningSegments");
	cloudSegments->CreateSRV();
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = sizeof(float4) * kCandidates;
	desc.Usage = D3D11_USAGE_STAGING;
	desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	readback = nullptr;
	DX::ThrowIfFailed(globals::d3d::device->CreateBuffer(&desc, nullptr, readback.put()));
	Util::SetResourceName(readback.get(), "PhysicalSky::LightningCandidateReadback");
	Cancel();
	channel.clear();
	sourceHeight = 0.f;
	radius = 0.f;
}

float ProceduralLightning::Random()
{
	randomState ^= randomState << 13;
	randomState ^= randomState >> 17;
	randomState ^= randomState << 5;
	return (randomState >> 8) * (1.f / 16777216.f);
}

void ProceduralLightning::Cancel()
{
	for (auto& sound : thunder)
		if (sound.played && sound.sound.IsValid())
			sound.sound.Stop();
	thunder.clear();
	phase = Phase::Idle;
	pendingPhase = Phase::Idle;
	pendingPositionRadius = {};
	pendingFrames = 0;
	lastPulse = 0;
	preparedFrames = 0;
	replay = false;
	nextEvent = stormTime;
	eventHazard = 0;
	targetHazard = -std::log(std::max(1.0 - Random(), 1.0e-7));
}

void ProceduralLightning::Replay()
{
	Cancel();
	replay = true;
	nextEvent = stormTime;
	if (!channel.empty() && sourceHeight > 0.f && OwnsWeather()) {
		++generation;
		phase = Phase::Preparing;
	}
}

void ProceduralLightning::Trigger()
{
	Cancel();
	eventSeed = 0;
	replay = true;
	nextEvent = stormTime;
}

void ProceduralLightning::SuppressVanilla(RE::Sky* sky) const
{
	if (!OwnsWeather() || !sky)
		return;
	sky->flash = 0.f;
	if (sky->skySoundList)
		for (auto* entry : *sky->skySoundList) {
			auto* sound = reinterpret_cast<WeatherSound*>(entry);
			if (sound && sound->type == 3 && sound->handle.IsPlaying())
				sound->handle.Stop();
		}
}

void ProceduralLightning::QuerySource(ID3D11ComputeShader* shader)
{
	if (!OwnsWeather() || pendingPhase != Phase::Query || !shader)
		return;
	auto* context = globals::d3d::context;
	auto* output = candidates->uav.get();
	context->CSSetUnorderedAccessViews(4, 1, &output, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch(1, 1, 1);
	output = nullptr;
	context->CSSetUnorderedAccessViews(4, 1, &output, nullptr);
	context->CopyResource(readback.get(), candidates->resource.get());
	pendingPhase = Phase::Readback;
	queryStart = stormTime;
}

void ProceduralLightning::ReadSource(PhysicalSky& sky)
{
	D3D11_MAPPED_SUBRESOURCE mapped{};
	auto* context = globals::d3d::context;
	const HRESULT result = context->Map(readback.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
	if (result == DXGI_ERROR_WAS_STILL_DRAWING)
		return;
	if (FAILED(result)) {
		pendingPhase = Phase::Idle;
		nextEvent = stormTime + 0.1;
		return;
	}
	const auto* positions = static_cast<const float4*>(mapped.pData);
	float4 selected{};
	for (uint32_t i = 0; i < kCandidates; ++i)
		if (positions[i].w > 0.f) {
			selected = positions[i];
			break;
		}
	context->Unmap(readback.get(), 0);
	if (selected.w <= 0.f) {
		pendingPhase = Phase::Idle;
		nextEvent = stormTime + std::clamp(60.0 / std::max(sky.settings.lightning.rate, 1.f), 0.1, 3.0);
		return;
	}
	pendingPositionRadius.x = selected.x;
	pendingPositionRadius.y = selected.y;
	pendingPositionRadius.z = selected.z + sky.cbData.zBottom;
	pendingHeight = selected.w;
	pendingFrames = 0;
	pendingPhase = Phase::Preparing;
}

void ProceduralLightning::PromoteSource(PhysicalSky& sky)
{
	source = { pendingPositionRadius.x, pendingPositionRadius.y, pendingPositionRadius.z };
	radius = pendingPositionRadius.w;
	sourceHeight = pendingHeight;
	channelRadius = pendingChannelRadius;
	grounded = pendingGrounded;
	cloudBase = pendingCloudBase;
	eventSeed = pendingSeed;
	randomState = eventSeed;
	BuildCloudChannel(sky.cbData.zBottom);
	std::array<CloudSegment, kMaxCloudSegments> upload{};
	std::copy(channel.begin(), channel.end(), upload.begin());
	cloudSegments->Update(upload.data(), sizeof(upload));
	activeLane ^= 1u;
	preparedFrames = pendingFrames;
	pendingPhase = Phase::Idle;
	pendingPositionRadius = {};
	pendingFrames = 0;
	phase = Phase::Preparing;
}

void ProceduralLightning::BuildCloudChannel(float bottomZ)
{
	const float units = 1.f / Util::Units::GAME_UNIT_TO_M;
	ground = source;
	ground.z = std::max(bottomZ, source.z - sourceHeight * 0.6f * units);
	if (grounded) {
		grounded = false;
		if (auto* tes = RE::TES::GetSingleton()) {
			for (uint32_t attempt = 0; attempt < 8 && !grounded; ++attempt) {
				ground.x = source.x + (Random() - 0.5f) * radius;
				ground.y = source.y + (Random() - 0.5f) * radius;
				RE::bhkPickData pick{};
				const float havok = RE::bhkWorld::GetWorldScale();
				pick.rayInput.from = RE::hkVector4(ground.x * havok, ground.y * havok, source.z * havok, 0.f);
				pick.rayInput.to = RE::hkVector4(ground.x * havok, ground.y * havok, (bottomZ - 500.f * units) * havok, 0.f);
				tes->Pick(pick);
				float terrainHeight = 0.f;
				if (pick.rayOutput.rootCollidable) {
					ground.z = std::lerp(source.z, bottomZ - 500.f * units, pick.rayOutput.hitFraction);
					grounded = true;
				} else if (tes->GetLandHeight({ ground.x, ground.y, source.z }, terrainHeight) && std::isfinite(terrainHeight) && terrainHeight < source.z) {
					ground.z = terrainHeight;
					grounded = true;
				}
			}
		}
	}
	if (!grounded) {
		const float angle = Random() * 2.f * std::numbers::pi_v<float>;
		ground = source + float3(std::cos(angle), std::sin(angle), (Random() - 0.5f) * 0.2f) * radius * 1.8f;
	}
	// Both renderers use the same bounded branching tree. Cloud channels have a tighter
	// angular spread and a fixed segment budget for pixel and reflection ray tests.
	auto config = GetBoltConfig();
	config.MaxDepth = std::min(config.MaxDepth, 6u);
	config.MaxBranchDepth = std::min(config.MaxBranchDepth, 1u);
	config.Beta *= std::min(0.25f, radius * 0.2f / std::max((ground - source).Length(), 1.f));
	std::mt19937 eventRng(eventSeed);
	generated.clear();
	Lightning::GenerateBolt(source, ground, config, kMaxCloudSegments, eventRng, generated);

	channel.clear();
	float3 emitterCenter{};
	float projectedArea = 0.f;
	for (const auto& bolt : generated) {
		float3 start = bolt.Start.Position;
		float3 end = bolt.End.Position;
		if (grounded) {
			start.z = std::max(start.z, ground.z);
			end.z = std::max(end.z, ground.z);
		}
		const bool branch = bolt.BranchDepth != 0u;
		const float width = channelRadius * units * (branch ? 0.5f : 1.f);
		const float energy = branch ? 0.35f * std::max(bolt.Start.Energy, bolt.End.Energy) : 1.f;
		channel.push_back({ { start.x, start.y, start.z, width }, { end.x, end.y, end.z, energy } });
		if (!branch) {
			// Use only the projected area of the main channel for scene illumination.
			const float area = 2.f * channelRadius * (end - start).Length() * Util::Units::GAME_UNIT_TO_M;
			emitterCenter += (start + end) * (0.5f * area);
			projectedArea += area;
		}
	}
	const auto center = projectedArea > 0.f ? emitterCenter / projectedArea : source;
	channelEmitter = { center.x, center.y, center.z, std::sqrt(projectedArea / std::numbers::pi_v<float>) * units };
}

void ProceduralLightning::StartFlash(const PhysicalSky& physicalSky)
{
	const auto& weather = physicalSky.settings;
	pulseParameters = { static_cast<unsigned>(weather.lightning.strokeCount), weather.lightning.strokeDuration * 0.001,
		weather.lightning.strokeInterval * 0.001, weather.lightning.strokeDecay };
	flashStart = stormTime;
	phase = Phase::Flashing;
	replay = false;
	eventHazard = 0;
	targetHazard = -std::log(std::max(1.0 - Random(), 1.0e-7));
	Thunder sound;
	// Reuse the generic thunder descriptor without consulting vanilla weather.
	sound.descriptor = 0xE7522u;
	const float3 point = grounded ? ground : source;
	sound.position = { point.x, point.y, point.z };
	const auto eye = globals::game::frameBufferCached.GetCameraPosAdjust();
	const float distance = (point - float3(eye.x, eye.y, eye.z)).Length() * Util::Units::GAME_UNIT_TO_M;
	sound.time = stormTime + distance / 343.0;
	sound.volume = std::clamp(std::sqrt(weather.lightningIntensity), 0.f, 1.f);
	thunder.push_back(sound);
}

void ProceduralLightning::CloudFrameComplete(bool historyValid)
{
	if (HasSource())
		preparedFrames = historyValid ? preparedFrames + 1u : 1u;
	if (pendingPhase == Phase::Preparing)
		pendingFrames = historyValid ? pendingFrames + 1u : 1u;
}

void ProceduralLightning::UpdateCloudWeather(PhysicalSky& physicalSky, const std::string& currentWorldspace, bool available)
{
	physicalSky.settings.SanitizeLightning();
	const auto& weather = physicalSky.settings;
	const float intensity = weather.lightningIntensity;
	// Only one producer can own a storm. While cloud lighting is unavailable, keep
	// Skyrim's own flash and thunder together and let the billboard renderer follow them.
	available = available && intensity > 0.f && physicalSky.VolumetricCloudsEnabled() &&
	            candidates && cloudSegments && readback && PlayWeatherSound::func.address() != 0;
	if (available && !OwnsWeather()) {
		ClearStrikes();
		testStrikeQueued = false;
	}
	if ((!available && OwnsWeather()) || worldspace != currentWorldspace) {
		Cancel();
		channel.clear();
		sourceHeight = 0.f;
		radius = 0.f;
		worldspace = currentWorldspace;
	}
	ownsWeather.store(available, std::memory_order_relaxed);
	auto& data = physicalSky.cbData;
	data.lightningPositionRadius = {};
	data.lightningEndPosition = {};
	data.lightningColorIntensity = {};
	data.lightningChannelEmitter = {};
	data.lightningPreparationPositionRadius = {};
	data.lightningPreparationControl = { 0.f, 0.f, static_cast<float>(activeLane), 0.f };
	data.lightningPhotometry = { weather.lightning.cloudLuminance, weather.lightning.channelLuminance, channelRadius, cloudBase ? 1.f : 0.f };
	data.lightningPlacement = { pendingDistanceRange.x, pendingDistanceRange.y, static_cast<float>(generation), pendingCloudBase ? 1.f : 0.f };
	data.lightningControl = { static_cast<float>(generation), 0.f, 0.f, available ? 1.f : 0.f };
	if (!available)
		return;
	previousTime = stormTime;
	if (auto* ui = globals::game::ui; ui && !ui->GameIsPaused()) {
		const double elapsed = RE::GetSecondsSinceLastFrame();
		if (std::isfinite(elapsed))
			stormTime += std::clamp(elapsed, 0.0, 0.25);
	}
	const auto& stormColor = weather.lightning.color;
	if (pendingPhase == Phase::Readback) {
		ReadSource(physicalSky);
		if (pendingPhase == Phase::Readback && stormTime - queryStart > 2.0) {
			pendingPhase = Phase::Idle;
			nextEvent = stormTime + 3.0;
		}
	}
	// Count storm activity during a discharge too, so high rates can run back to back.
	if (stormTime >= nextEvent)
		eventHazard += (stormTime - previousTime) * weather.lightning.rate / 60.0;
	// Estimate the mask lead time from the current frame interval. Preparing only
	// near the end of a long burst avoids holding a source while its cloud moves away.
	const double leadTime = std::clamp((stormTime - previousTime) * 22.0, 0.1, 5.5);
	const double remaining = phase == Phase::Flashing ? std::max(0.0, LightningPulse::Duration(pulseParameters) - (stormTime - flashStart)) : 0.0;
	const double rate = weather.lightning.rate / 60.0;
	const bool automatic = weather.lightning.rate > 0.f;
	if (!automatic && !replay) {
		pendingPhase = Phase::Idle;
		pendingPositionRadius = {};
		pendingFrames = 0;
	}
	if (stormTime > previousTime && pendingPhase == Phase::Idle && stormTime >= nextEvent &&
		(phase == Phase::Idle || phase == Phase::Flashing) && remaining <= leadTime &&
		(replay || (automatic && eventHazard + rate * leadTime >= targetHazard))) {
		const float kind = Random() * 100.f;
		pendingGrounded = kind < weather.lightning.groundChance;
		pendingCloudBase = kind < weather.lightning.groundChance + weather.lightning.cloudBaseChance;
		pendingPositionRadius = { 0.f, 0.f, 0.f, weather.lightning.radius / Util::Units::GAME_UNIT_TO_M };
		pendingChannelRadius = weather.lightning.channelRadius;
		pendingDistanceRange = weather.lightning.distanceRange / Util::Units::GAME_UNIT_TO_KM;
		pendingSeed = randomState;
		pendingFrames = 0;
		++generation;
		pendingPhase = Phase::Query;
	}
	if (stormTime > previousTime && phase == Phase::Idle && pendingPhase == Phase::Preparing && pendingFrames >= 20u &&
		(replay || (automatic && eventHazard >= targetHazard)))
		PromoteSource(physicalSky);
	if (stormTime > previousTime && phase == Phase::Preparing && preparedFrames >= 20u)
		StartFlash(physicalSky);
	float pulse = 0.f;
	if (phase == Phase::Flashing) {
		if (stormTime > previousTime)
			lastPulse = LightningPulse::Average(previousTime - flashStart, stormTime - flashStart, pulseParameters);
		pulse = lastPulse * intensity;
		if (stormTime - flashStart >= LightningPulse::Duration(pulseParameters) && lastPulse <= 0.f) {
			phase = Phase::Idle;
			replay = false;
		}
	}
	for (auto& sound : thunder) {
		if (!sound.played && stormTime >= sound.time) {
			if (auto* descriptor = RE::TESForm::LookupByID<RE::BGSSoundDescriptorForm>(sound.descriptor))
				if (auto* audio = RE::BSAudioManager::GetSingleton(); audio && audio->GetSoundHandle(sound.sound, descriptor)) {
					sound.sound.SetPosition(sound.position);
					sound.sound.SetVolume(sound.volume);
					sound.sound.Play();
				}
			sound.played = true;
		}
	}
	std::erase_if(thunder, [&](const auto& sound) { return sound.played && stormTime - sound.time > 1.0 && !sound.sound.IsPlaying(); });
	data.lightningControl = { static_cast<float>(generation), preparedFrames > 0u ? 1.f : 0.f, HasSource() ? static_cast<float>(channel.size()) : 0.f, 1.f };
	const bool preparing = pendingPhase == Phase::Preparing;
	data.lightningPreparationPositionRadius = preparing ? pendingPositionRadius : float4{};
	data.lightningPreparationControl = { pendingCloudBase ? 1.f : 0.f, pendingFrames > 0u ? 1.f : 0.f, static_cast<float>(activeLane), preparing ? 1.f : 0.f };
	data.lightningPhotometry = { weather.lightning.cloudLuminance, weather.lightning.channelLuminance, channelRadius, cloudBase ? 1.f : 0.f };
	data.lightningPlacement = { pendingDistanceRange.x, pendingDistanceRange.y, static_cast<float>(generation), pendingCloudBase ? 1.f : 0.f };
	if (HasSource()) {
		data.lightningPositionRadius = { source.x, source.y, source.z, radius };
		data.lightningEndPosition = { ground.x, ground.y, ground.z, 0.f };
		data.lightningChannelEmitter = channelEmitter;
	}
	data.lightningColorIntensity = { stormColor.x, stormColor.y, stormColor.z, pulse };
}
