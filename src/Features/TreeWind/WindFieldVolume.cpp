#include "WindFieldVolume.h"

#include "Globals.h"
#include "Profiler.h"
#include "State.h"
#include "Util.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace
{
	constexpr size_t kMaxPendingEvents = 32;
	constexpr size_t kMaxPersistentImpulses = 12;
	constexpr size_t kMaxActorsScanned = 64;
	constexpr float kTeleportThreshold = 600.0f;
	constexpr float kCameraTeleportThreshold = 2048.0f;

	// Wave spatial frequencies and angled cross-wave basis shared verbatim with
	// WindFieldUpdateCS.hlsl and WindField.hlsli for exact camera lever-arm compensation.
	constexpr double kTwoPi = 2.0 * std::numbers::pi;
	constexpr double kGustWarpWavenumber = 0.0011;
	constexpr double kGustPrimaryWavenumber = 0.0032;
	constexpr double kGustSecondaryWavenumber = 0.0046;
	constexpr double kGustAngledCos = 0.94385836;
	constexpr double kGustAngledSin = 0.33035042;
	constexpr double kGrassMainWavenumber = 0.0146;
	constexpr double kGrassCrossWavenumber = 0.0085;
	constexpr double kGrassCrossCos = 0.8480481;
	constexpr double kGrassCrossSin = 0.52991926;

	float3 SafeNormalize(const float3& a_v, const float3& a_fallback = { 0.0f, 1.0f, 0.0f })
	{
		const float lenSq = a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z;
		if (lenSq > 1e-6f) {
			const float invLen = 1.0f / std::sqrt(lenSq);
			return { a_v.x * invLen, a_v.y * invLen, a_v.z * invLen };
		}
		return a_fallback;
	}

	float ExpAlpha(float a_dt, float a_tau)
	{
		if (a_dt <= 0.0f || a_tau <= 1e-5f)
			return 0.0f;
		return 1.0f - std::exp(-a_dt / a_tau);
	}

	float Smoothstep(float a_edge0, float a_edge1, float a_x)
	{
		const float t = std::clamp((a_x - a_edge0) / std::max(a_edge1 - a_edge0, 1e-6f), 0.0f, 1.0f);
		return t * t * (3.0f - 2.0f * t);
	}

	double WrapTwoPi(double a_phase)
	{
		double wrapped = std::fmod(a_phase, kTwoPi);
		if (wrapped < 0.0)
			wrapped += kTwoPi;
		return wrapped;
	}

	float2 SmoothDirection(const float2& a_curr, const float2& a_target, float a_alpha)
	{
		const float dotVal = a_curr.x * a_target.x + a_curr.y * a_target.y;
		float2 blended{};
		if (dotVal < -0.995f) {
			// Anti-parallel reversal: nudge perpendicular so the vector rotates smoothly without collapsing to zero
			blended = { a_curr.x - a_curr.y * a_alpha, a_curr.y + a_curr.x * a_alpha };
		} else {
			blended = {
				std::lerp(a_curr.x, a_target.x, a_alpha),
				std::lerp(a_curr.y, a_target.y, a_alpha)
			};
		}
		const float len = std::hypot(blended.x, blended.y);
		return len > 1e-5f ? float2{ blended.x / len, blended.y / len } : a_target;
	}
}

void WindFieldVolume::SetupResources()
{
	auto device = globals::d3d::device;
	if (!device)
		return;

	resourcesReady = false;

	{
		D3D11_TEXTURE3D_DESC texDesc{};
		texDesc.Width = kDimX;
		texDesc.Height = kDimY;
		texDesc.Depth = kDimZ;
		texDesc.MipLevels = 1;
		texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		texDesc.Usage = D3D11_USAGE_DEFAULT;
		texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		srvDesc.Texture3D.MostDetailedMip = 0;
		srvDesc.Texture3D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
		uavDesc.Texture3D.MipSlice = 0;
		uavDesc.Texture3D.FirstWSlice = 0;
		uavDesc.Texture3D.WSize = kDimZ;

		constexpr const char* kVolumeNames[2] = { "TreeWind::WindFieldVolume0", "TreeWind::WindFieldVolume1" };
		for (size_t i = 0; i < volumeTex.size(); ++i) {
			volumeTex[i] = std::make_unique<Texture3D>(texDesc, kVolumeNames[i]);
			volumeTex[i]->CreateSRV(srvDesc);
			volumeTex[i]->CreateUAV(uavDesc);
		}
		currentVolumeIdx = 0;
		boundPrevVolumeIdx = 0;
		hasValidPrevVolume = false;
	}

	{
		D3D11_TEXTURE2D_DESC sliceDesc{};
		sliceDesc.Width = kDimX;
		sliceDesc.Height = kDimY;
		sliceDesc.MipLevels = 1;
		sliceDesc.ArraySize = 1;
		sliceDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
		sliceDesc.SampleDesc.Count = 1;
		sliceDesc.Usage = D3D11_USAGE_DEFAULT;
		sliceDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = sliceDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = sliceDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
		uavDesc.Texture2D.MipSlice = 0;

		debugSliceTex = std::make_unique<Texture2D>(sliceDesc, "TreeWind::WindFieldDebugSlice");
		debugSliceTex->CreateSRV(srvDesc);
		debugSliceTex->CreateUAV(uavDesc);
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(WindImpulseGPU);
		sbDesc.ByteWidth = sizeof(WindImpulseGPU) * kMaxImpulses;

		impulseBuffer = std::make_unique<Buffer>(sbDesc, nullptr, "TreeWind::WindImpulses");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = kMaxImpulses;
		impulseBuffer->CreateSRV(srvDesc);
	}

	updateCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<UpdateCB>(), "TreeWind::WindFieldUpdateCB");
	windFieldCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<WindFieldCBData>(), "TreeWind::WindFieldCB");

	{
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, linearClampSampler.put()));
		Util::SetResourceName(linearClampSampler.get(), "TreeWind::WindFieldLinearClampSampler");
	}

	CompileShaders();
	resourcesReady = volumeTex[0] && volumeTex[0]->srv && volumeTex[0]->uav &&
	                 volumeTex[1] && volumeTex[1]->srv && volumeTex[1]->uav &&
	                 debugSliceTex && debugSliceTex->srv && debugSliceTex->uav &&
	                 impulseBuffer && impulseBuffer->srv &&
	                 updateCB && windFieldCB && linearClampSampler;

	if (windFieldCB)
		windFieldCB->Update(cbData);

	if (auto* context = globals::d3d::context; context && resourcesReady) {
		constexpr float kZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		context->ClearUnorderedAccessViewFloat(volumeTex[0]->uav.get(), kZero);
		context->ClearUnorderedAccessViewFloat(volumeTex[1]->uav.get(), kZero);
		context->ClearUnorderedAccessViewFloat(debugSliceTex->uav.get(), kZero);
	}
}

void WindFieldVolume::CompileShaders()
{
	updateCS = nullptr;
	shaderCompileFailed = false;

	auto* rawCS = reinterpret_cast<ID3D11ComputeShader*>(
		Util::CompileShader(L"Data\\Shaders\\TreeWind\\WindFieldUpdateCS.hlsl", {}, "cs_5_0"));
	if (rawCS) {
		updateCS.attach(rawCS);
		Util::SetResourceName(updateCS.get(), "TreeWind::WindFieldUpdateCS");
	} else {
		shaderCompileFailed = true;
		logger::error("[Tree Wind] Failed to compile WindFieldUpdateCS.hlsl; 3D wind field disabled");
	}
}

void WindFieldVolume::ClearShaderCache()
{
	CompileShaders();
}

void WindFieldVolume::GameReset()
{
	{
		std::scoped_lock lock(pendingMutex);
		pendingImpulses.clear();
	}
	persistentImpulses.clear();
	actorPrevPositions.clear();
	actorSmoothedVel.clear();
	dragonRaceCache.clear();
	hasPrevPlayerPos = false;
	smoothedPlayerVel = {};
	prevPlayerVoiceTimer = 0.0f;
	lastShoutEventTime = -10.0;
	hasValidPrevVolume = false;
	hasSmoothedWeather = false;
	hasPrevCameraPos = false;
}

void WindFieldVolume::QueueShoutImpulse(const float3& a_position, const float3& a_direction, float a_strength, float a_radius, float a_lifetime)
{
	ActiveImpulse imp{};
	imp.kind = ImpulseKind::DirectionalShout;
	imp.position = a_position;
	imp.direction = SafeNormalize(a_direction);
	imp.radius = std::clamp(a_radius, 200.0f, 2400.0f);
	imp.strength = std::clamp(a_strength, 2.0f, 75.0f);
	imp.age = 0.0f;
	imp.lifetime = std::clamp(a_lifetime, 0.25f, 3.0f);
	imp.waveSpeed = imp.radius / std::max(imp.lifetime * 0.75f, 0.2f);
	imp.coneOrWidth = 0.84f;  // cos(~33 deg half-angle)

	std::scoped_lock lock(pendingMutex);
	if (pendingImpulses.size() >= kMaxPendingEvents)
		pendingImpulses.erase(pendingImpulses.begin());
	pendingImpulses.push_back(imp);
}

void WindFieldVolume::QueueExplosionImpulse(const float3& a_position, float a_radius, float a_strength, float a_lifetime)
{
	ActiveImpulse imp{};
	imp.kind = ImpulseKind::RadialBlast;
	imp.position = a_position;
	imp.direction = { 0.0f, 0.0f, 1.0f };
	imp.radius = std::clamp(a_radius, 180.0f, 2000.0f);
	imp.strength = std::clamp(a_strength, 2.0f, 70.0f);
	imp.age = 0.0f;
	imp.lifetime = std::clamp(a_lifetime, 0.2f, 2.5f);
	imp.waveSpeed = imp.radius / std::max(imp.lifetime * 0.7f, 0.15f);
	imp.coneOrWidth = std::clamp(imp.radius * 0.25f, 120.0f, 340.0f);

	std::scoped_lock lock(pendingMutex);
	if (pendingImpulses.size() >= kMaxPendingEvents)
		pendingImpulses.erase(pendingImpulses.begin());
	pendingImpulses.push_back(imp);
}

void WindFieldVolume::InjectTestGust()
{
	const RE::NiPoint3 eyePos = Util::GetEyePosition();
	float3 dir{ 0.0f, 1.0f, 0.0f };
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		const float yaw = player->GetAngleZ();
		const float pitch = player->GetAngleX();
		dir = SafeNormalize({ std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch) });
	}
	const float3 origin{ eyePos.x + dir.x * 48.0f, eyePos.y + dir.y * 48.0f, eyePos.z };
	QueueShoutImpulse(origin, dir, 48.0f, 1400.0f, 1.35f);
}

void WindFieldVolume::RequestDebugSlice(int a_sliceZ)
{
	debugSliceZ = std::clamp(a_sliceZ, 0, static_cast<int>(kDimZ) - 1);
	debugSliceRequested = true;
}

void WindFieldVolume::DrainPendingImpulses()
{
	std::vector<ActiveImpulse> incoming;
	{
		std::scoped_lock lock(pendingMutex);
		if (pendingImpulses.empty())
			return;
		incoming.swap(pendingImpulses);
	}

	for (const auto& imp : incoming) {
		if (imp.kind == ImpulseKind::DirectionalShout)
			lastShoutEventTime = simTime;
		if (persistentImpulses.size() >= kMaxPersistentImpulses)
			persistentImpulses.erase(persistentImpulses.begin());
		persistentImpulses.push_back(imp);
	}
}

void WindFieldVolume::AdvancePersistentImpulses(float a_dt)
{
	for (auto it = persistentImpulses.begin(); it != persistentImpulses.end();) {
		it->age += a_dt;
		if (it->age >= it->lifetime) {
			it = persistentImpulses.erase(it);
		} else {
			++it;
		}
	}
}

bool WindFieldVolume::IsDragonRace(RE::TESRace* a_race)
{
	if (!a_race)
		return false;

	const RE::FormID id = a_race->GetFormID();
	if (const auto it = dragonRaceCache.find(id); it != dragonRaceCache.end())
		return it->second;

	const bool isDragon = a_race->HasKeywordString("ActorTypeDragon");
	if (dragonRaceCache.size() < 512)
		dragonRaceCache.emplace(id, isDragon);
	return isDragon;
}

void WindFieldVolume::GatherActorImpulses(const float3& a_cameraPos, float a_halfExtentXY, float a_dt, std::vector<ActiveImpulse>& a_outTransient)
{
	const float invDt = a_dt > 1e-4f ? (1.0f / a_dt) : 0.0f;
	const float velAlpha = ExpAlpha(a_dt, 0.14f);

	// 1. Player movement wake (exponentially smoothed velocity + C1 ramp so wakes never pop at walk speed)
	// and shout cooldown fallback detection.
	if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded()) {
		const RE::NiPoint3 posNI = player->GetPosition();
		const float3 pos{ posNI.x, posNI.y, posNI.z };

		if (hasPrevPlayerPos && invDt > 0.0f) {
			const float3 delta{ pos.x - prevPlayerPos.x, pos.y - prevPlayerPos.y, pos.z - prevPlayerPos.z };
			const float distSq = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
			if (distSq < kTeleportThreshold * kTeleportThreshold) {
				const float3 instVel{ delta.x * invDt, delta.y * invDt, delta.z * invDt };
				smoothedPlayerVel = {
					std::lerp(smoothedPlayerVel.x, instVel.x, velAlpha),
					std::lerp(smoothedPlayerVel.y, instVel.y, velAlpha),
					std::lerp(smoothedPlayerVel.z, instVel.z, velAlpha)
				};
			} else {
				smoothedPlayerVel = {};
			}
		} else if (!hasPrevPlayerPos) {
			smoothedPlayerVel = {};
		}

		const float smoothedSpeed = std::sqrt(
			smoothedPlayerVel.x * smoothedPlayerVel.x +
			smoothedPlayerVel.y * smoothedPlayerVel.y +
			smoothedPlayerVel.z * smoothedPlayerVel.z);
		const float wakeWeight = Smoothstep(110.0f, 260.0f, smoothedSpeed);
		if (wakeWeight > 1e-3f) {
			ActiveImpulse wake{};
			wake.kind = ImpulseKind::ActorWake;
			wake.position = { pos.x, pos.y, pos.z + 55.0f };
			wake.direction = SafeNormalize(smoothedPlayerVel);
			wake.radius = std::clamp(170.0f + smoothedSpeed * 0.24f, 170.0f, 340.0f);
			wake.strength = wakeWeight * std::clamp(2.5f + (smoothedSpeed - 110.0f) * 0.028f, 2.5f, 13.0f);
			wake.age = 0.0f;
			wake.lifetime = 1.0f;
			a_outTransient.push_back(wake);
		}

		prevPlayerPos = pos;
		hasPrevPlayerPos = true;

		// Safe SE/AE/VR voice cooldown transition check (catches mod shouts that bypass TESSpellCastEvent)
		const float voiceTimer = player->GetActorRuntimeData().voiceTimer;
		if (voiceTimer > 0.5f && prevPlayerVoiceTimer <= 0.1f && (simTime - lastShoutEventTime) > 0.30) {
			const float yaw = player->GetAngleZ();
			const float pitch = player->GetAngleX();
			const float3 aimDir = SafeNormalize({ std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), -std::sin(pitch) });
			const float3 shoutOrigin{ pos.x + aimDir.x * 40.0f, pos.y + aimDir.y * 40.0f, pos.z + 96.0f };
			ActiveImpulse shout{};
			shout.kind = ImpulseKind::DirectionalShout;
			shout.position = shoutOrigin;
			shout.direction = aimDir;
			shout.radius = 1250.0f;
			shout.strength = 42.0f;
			shout.age = 0.0f;
			shout.lifetime = 1.2f;
			shout.waveSpeed = 1400.0f;
			shout.coneOrWidth = 0.84f;
			if (persistentImpulses.size() >= kMaxPersistentImpulses)
				persistentImpulses.erase(persistentImpulses.begin());
			persistentImpulses.push_back(shout);
			lastShoutEventTime = simTime;
		}
		prevPlayerVoiceTimer = voiceTimer;
	} else {
		hasPrevPlayerPos = false;
		smoothedPlayerVel = {};
		prevPlayerVoiceTimer = 0.0f;
	}

	// 2. Nearby flying dragons and large moving creatures via ProcessLists
	auto* processLists = RE::ProcessLists::GetSingleton();
	if (!processLists)
		return;

	const float maxDistSq = a_halfExtentXY * a_halfExtentXY;
	std::unordered_map<RE::FormID, float3> nextActorPositions;
	std::unordered_map<RE::FormID, float3> nextActorSmoothedVel;
	const size_t reserveCount = std::min<size_t>(processLists->highActorHandles.size(), kMaxActorsScanned);
	nextActorPositions.reserve(reserveCount);
	nextActorSmoothedVel.reserve(reserveCount);

	size_t scanned = 0;
	for (auto& handle : processLists->highActorHandles) {
		if (scanned >= kMaxActorsScanned)
			break;

		auto actor = handle.get();
		if (!actor || !actor->Is3DLoaded() || actor->IsDead() || actor->IsPlayerRef())
			continue;

		const RE::NiPoint3 posNI = actor->GetPosition();
		const float3 pos{ posNI.x, posNI.y, posNI.z };
		const float dx = pos.x - a_cameraPos.x;
		const float dy = pos.y - a_cameraPos.y;
		if (dx * dx + dy * dy > maxDistSq)
			continue;

		++scanned;
		const RE::FormID formID = actor->GetFormID();
		nextActorPositions.emplace(formID, pos);

		const auto* actorState = actor->AsActorState();
		const bool isFlying = actorState && actorState->GetFlyState() != RE::FLY_STATE::kNone;
		const bool isDragon = IsDragonRace(actor->GetRace());
		const float boundRadius = actor->GetBoundRadius();

		if (isFlying || isDragon) {
			const float seed = static_cast<float>(formID & 0xFFu) * 0.13f;
			const float s = 0.5f + 0.5f * std::sin(static_cast<float>(simTime) * 4.8f + seed);
			const float wingWave = 0.40f + 0.60f * (s * s);
			ActiveImpulse wing{};
			wing.kind = ImpulseKind::WingbeatDownwash;
			wing.position = { pos.x, pos.y, pos.z - 40.0f };
			wing.direction = { 0.0f, 0.0f, -1.0f };
			wing.radius = std::clamp(boundRadius * 5.0f, 750.0f, 1500.0f);
			wing.strength = (isFlying ? 34.0f : 14.0f) * wingWave;
			wing.age = 0.0f;
			wing.lifetime = 1.0f;
			a_outTransient.push_back(wing);
		} else if (boundRadius > 75.0f && invDt > 0.0f) {
			float3 smoothedVel{};
			if (const auto velIt = actorSmoothedVel.find(formID); velIt != actorSmoothedVel.end())
				smoothedVel = velIt->second;

			if (const auto it = actorPrevPositions.find(formID); it != actorPrevPositions.end()) {
				const float3 delta{ pos.x - it->second.x, pos.y - it->second.y, pos.z - it->second.z };
				const float distSq = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
				if (distSq < kTeleportThreshold * kTeleportThreshold) {
					const float3 instVel{ delta.x * invDt, delta.y * invDt, delta.z * invDt };
					smoothedVel = {
						std::lerp(smoothedVel.x, instVel.x, velAlpha),
						std::lerp(smoothedVel.y, instVel.y, velAlpha),
						std::lerp(smoothedVel.z, instVel.z, velAlpha)
					};
				} else {
					smoothedVel = {};
				}
			}
			nextActorSmoothedVel.emplace(formID, smoothedVel);

			const float speed = std::sqrt(smoothedVel.x * smoothedVel.x + smoothedVel.y * smoothedVel.y + smoothedVel.z * smoothedVel.z);
			const float wakeWeight = Smoothstep(90.0f, 220.0f, speed);
			if (wakeWeight > 1e-3f) {
				ActiveImpulse wake{};
				wake.kind = ImpulseKind::ActorWake;
				wake.position = { pos.x, pos.y, pos.z + boundRadius * 0.6f };
				wake.direction = SafeNormalize(smoothedVel);
				wake.radius = std::clamp(boundRadius * 3.0f, 220.0f, 520.0f);
				wake.strength = wakeWeight * std::clamp((2.0f + (speed - 90.0f) * 0.03f) * (boundRadius / 85.0f), 2.0f, 18.0f);
				wake.age = 0.0f;
				wake.lifetime = 1.0f;
				a_outTransient.push_back(wake);
			}
		}
	}

	actorPrevPositions.swap(nextActorPositions);
	actorSmoothedVel.swap(nextActorSmoothedVel);
}

void WindFieldVolume::UploadImpulses(ID3D11DeviceContext* a_context, const std::vector<ActiveImpulse>& a_combined)
{
	if (!a_context || !impulseBuffer)
		return;

	std::array<WindImpulseGPU, kMaxImpulses> gpuData{};
	const size_t count = std::min<size_t>(a_combined.size(), kMaxImpulses);
	for (size_t i = 0; i < count; ++i) {
		const auto& src = a_combined[i];
		auto& dst = gpuData[i];
		dst.PosAndRadius = { src.position.x, src.position.y, src.position.z, src.radius };
		dst.DirAndStrength = { src.direction.x, src.direction.y, src.direction.z, src.strength };
		const float ageNorm = src.lifetime > 1e-4f ? std::clamp(src.age / src.lifetime, 0.0f, 1.0f) : 0.0f;
		const float waveFront = src.waveSpeed * src.age;
		dst.Params = { static_cast<float>(src.kind), ageNorm, waveFront, src.coneOrWidth };
	}

	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (SUCCEEDED(a_context->Map(impulseBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
		std::memcpy(mapped.pData, gpuData.data(), sizeof(gpuData));
		a_context->Unmap(impulseBuffer->resource.get(), 0);
	}
}

void WindFieldVolume::DispatchUpdate(ID3D11DeviceContext* a_context, const UpdateCB& a_updateCB, bool a_writeDebugSlice)
{
	if (!a_context || !updateCS || !resourcesReady)
		return;

	// Prevent D3D11 SRV/UAV hazard: unbind both current (t121) and previous (t123) volume SRVs on VS
	// before binding volumeTex[currentVolumeIdx] as CS u0 (leaves t122 untouched for FurShells).
	ID3D11ShaderResourceView* nullVSSRV = nullptr;
	a_context->VSSetShaderResources(kVSSRVSlot, 1, &nullVSSRV);
	a_context->VSSetShaderResources(kVSPrevSRVSlot, 1, &nullVSSRV);

	updateCB->Update(a_updateCB);

	ID3D11Buffer* cbs[1] = { updateCB->CB() };
	ID3D11ShaderResourceView* srvs[1] = { impulseBuffer->srv.get() };
	ID3D11UnorderedAccessView* uavs[2] = {
		volumeTex[currentVolumeIdx]->uav.get(),
		a_writeDebugSlice ? debugSliceTex->uav.get() : nullptr
	};

	a_context->CSSetConstantBuffers(0, 1, cbs);
	a_context->CSSetShaderResources(0, 1, srvs);
	a_context->CSSetUnorderedAccessViews(0, a_writeDebugSlice ? 2u : 1u, uavs, nullptr);
	a_context->CSSetShader(updateCS.get(), nullptr, 0);

	if (globals::profiler)
		globals::profiler->BeginPass("TreeWind::WindFieldUpdate");
	a_context->Dispatch(kDimX / 8, kDimY / 8, kDimZ / 8);
	if (globals::profiler)
		globals::profiler->EndPass();

	a_context->CSSetShader(nullptr, nullptr, 0);
	ID3D11UnorderedAccessView* nullUAVs[2] = { nullptr, nullptr };
	a_context->CSSetUnorderedAccessViews(0, 2, nullUAVs, nullptr);
	ID3D11ShaderResourceView* nullCSSRVs[1] = { nullptr };
	a_context->CSSetShaderResources(0, 1, nullCSSRVs);
	ID3D11Buffer* nullCBs[1] = { nullptr };
	a_context->CSSetConstantBuffers(0, 1, nullCBs);
}

void WindFieldVolume::Update(const FrameInput& a_input)
{
	const float dt = a_input.paused ? 0.0f : std::clamp(a_input.deltaTime, 0.0f, 0.1f);
	prevSimTime = simTime;
	simTime += static_cast<double>(dt);
	// Wrap at a large period to preserve float32 shader precision without visible jumps
	constexpr double kTimeWrap = 36000.0;
	if (simTime > kTimeWrap) {
		simTime -= kTimeWrap;
		prevSimTime -= kTimeWrap;
	}

	const bool active = a_input.enabled && !a_input.inMenu && resourcesReady && updateCS && !shaderCompileFailed;

	const float extentXY = std::clamp(a_input.volumeExtentXY, 2048.0f, 16384.0f);
	const float extentZ = std::clamp(extentXY * 0.25f, 1024.0f, 4096.0f);
	const float3 extentWS{ extentXY, extentXY, extentZ };
	const float3 voxelSizeWS{ extentWS.x / static_cast<float>(kDimX), extentWS.y / static_cast<float>(kDimY), extentWS.z / static_cast<float>(kDimZ) };

	const RE::NiPoint3 eyePosNI = Util::GetEyePosition();
	const float3 cameraPos{ eyePosNI.x, eyePosNI.y, eyePosNI.z };

	bool cameraTeleported = false;
	if (hasPrevCameraPos) {
		const float dx = cameraPos.x - prevCameraPos.x;
		const float dy = cameraPos.y - prevCameraPos.y;
		const float dz = cameraPos.z - prevCameraPos.z;
		cameraTeleported = (dx * dx + dy * dy + dz * dz) > (kCameraTeleportThreshold * kCameraTeleportThreshold);
	}

	const float targetWind = std::isfinite(a_input.windSpeed) ? std::clamp(a_input.windSpeed, 0.0f, 1.0f) : 0.0f;
	const float targetStorm = std::isfinite(a_input.storminess) ? std::clamp(a_input.storminess, 0.0f, 1.0f) : 0.0f;
	const float safeWindAngle = std::isfinite(a_input.windAngle) ? a_input.windAngle : 0.0f;
	const float2 targetWindDir{ std::cos(safeWindAngle), std::sin(safeWindAngle) };
	const float targetCurl = std::max(a_input.curlTurbulence, 0.0f);
	const float targetGust = std::max(a_input.travellingGustStrength, 0.0f);
	const float targetGrassScale = std::max(a_input.grassWindScale, 0.0f);

	const float2 prevSmoothedDir = smoothedWindDir;
	const bool resetWeather = !hasSmoothedWeather || cameraTeleported || (a_input.inInterior != prevInInterior);
	if (resetWeather) {
		smoothedWindSpeed = targetWind;
		smoothedStorminess = targetStorm;
		smoothedWindDir = targetWindDir;
		smoothedCurlScale = targetCurl;
		smoothedGustStrength = targetGust;
		smoothedGrassScale = targetGrassScale;
		hasSmoothedWeather = true;
	} else if (dt > 0.0f) {
		const float alphaWind = ExpAlpha(dt, 1.5f);
		const float alphaStorm = ExpAlpha(dt, 2.0f);
		const float alphaDir = ExpAlpha(dt, 3.5f);
		const float alphaSettings = ExpAlpha(dt, 0.35f);

		smoothedWindSpeed = std::lerp(smoothedWindSpeed, targetWind, alphaWind);
		smoothedStorminess = std::lerp(smoothedStorminess, targetStorm, alphaStorm);
		smoothedWindDir = SmoothDirection(smoothedWindDir, targetWindDir, alphaDir);
		smoothedCurlScale = std::lerp(smoothedCurlScale, targetCurl, alphaSettings);
		smoothedGustStrength = std::lerp(smoothedGustStrength, targetGust, alphaSettings);
		smoothedGrassScale = std::lerp(smoothedGrassScale, targetGrassScale, alphaSettings);
	}

	// Combined meteorological wind activity in [0, 1] so dead-calm clear weather stays peaceful and serene
	// while breezy, cloudy, rainy, snowy, and stormy weathers ramp smoothly into rich rolling waves.
	const float windActivity = std::clamp(0.62f * smoothedWindSpeed + 0.55f * smoothedStorminess, 0.0f, 1.0f);
	const float smoothedWindAngle = std::atan2(smoothedWindDir.y, smoothedWindDir.x);

	// Global meteorological wind vector (m/s): 0.25 m/s serene calm whisper up to ~18 m/s storm gale
	const float windSpeedMPS = (a_input.enabled && !a_input.inMenu && !a_input.inInterior) ?
	                               (0.25f + 9.25f * smoothedWindSpeed + 8.5f * smoothedStorminess) :
	                               0.0f;
	globalWindVelocity = {
		smoothedWindDir.x * windSpeedMPS,
		smoothedWindDir.y * windSpeedMPS,
		0.0f
	};
	// Matches the spatial average (0.375) of the squared travelling wave envelopes in WindFieldUpdateCS
	const float globalGust = (a_input.enabled && !a_input.inMenu && !a_input.inInterior) ?
	                             std::clamp(0.375f * smoothedGustStrength * (0.04f + 0.55f * windActivity + 0.65f * smoothedStorminess), 0.0f, 2.0f) :
	                             0.0f;

	// Continuously integrate curl advection and wave phases in double precision so frequency NEVER drifts
	// with session uptime, and cancel the world-origin lever arm when smoothedWindDir rotates smoothly.
	if (dt > 0.0f && !a_input.inInterior) {
		const double ddt = static_cast<double>(dt);
		const double advectSpeed = 0.04 + 0.14 * static_cast<double>(windActivity) + 0.08 * static_cast<double>(smoothedStorminess);
		curlAdvectX += static_cast<double>(smoothedWindDir.x) * advectSpeed * ddt;
		curlAdvectY += static_cast<double>(smoothedWindDir.y) * advectSpeed * ddt;
		curlAdvectZ += 0.02 * ddt;

		const double dirX = static_cast<double>(smoothedWindDir.x);
		const double dirY = static_cast<double>(smoothedWindDir.y);
		const double perpX = -dirY;
		const double perpY = dirX;

		double dDirX = 0.0;
		double dDirY = 0.0;
		double dPerpX = 0.0;
		double dPerpY = 0.0;
		if (!resetWeather) {
			const double prevDirX = static_cast<double>(prevSmoothedDir.x);
			const double prevDirY = static_cast<double>(prevSmoothedDir.y);
			dDirX = dirX - prevDirX;
			dDirY = dirY - prevDirY;
			dPerpX = perpX - (-prevDirY);
			dPerpY = perpY - prevDirX;
		}

		const double camX = static_cast<double>(cameraPos.x);
		const double camY = static_cast<double>(cameraPos.y);
		const double leverDir = camX * dDirX + camY * dDirY;
		const double leverPerp = camX * dPerpX + camY * dPerpY;
		const double leverGustAngled = kGustAngledCos * leverDir + kGustAngledSin * leverPerp;
		const double leverGrassCross = kGrassCrossCos * leverDir + kGrassCrossSin * leverPerp;

		// Synoptic travelling gust fronts (world units/sec): gentle 140 u/s calm swell -> 560 u/s storm gusts
		const double gustWaveSpeed = 140.0 + 260.0 * static_cast<double>(windActivity) + 160.0 * static_cast<double>(smoothedStorminess);
		frontWarpPhase = WrapTwoPi(frontWarpPhase + 0.16 * ddt + kGustWarpWavenumber * leverPerp);
		gustPhasePrimary = WrapTwoPi(gustPhasePrimary + gustWaveSpeed * kGustPrimaryWavenumber * ddt + kGustPrimaryWavenumber * leverDir);
		gustPhaseSecondary = WrapTwoPi(gustPhaseSecondary + (gustWaveSpeed * 1.18) * kGustSecondaryWavenumber * ddt + kGustSecondaryWavenumber * leverGustAngled);

		// Coherent meadow grass rolling waves: 0.14 Hz serene calm breathing -> 0.51 Hz storm waves
		const double grassRatePrimary = 0.90 + 1.55 * static_cast<double>(windActivity) + 0.75 * static_cast<double>(smoothedStorminess);
		const double grassRateSecondary = grassRatePrimary * 0.67;
		grassWavePhasePrimary = WrapTwoPi(grassWavePhasePrimary + grassRatePrimary * ddt + kGrassMainWavenumber * leverDir);
		grassWavePhaseSecondary = WrapTwoPi(grassWavePhaseSecondary + grassRateSecondary * ddt + kGrassCrossWavenumber * leverGrassCross);
	}

	// Snap volume center to integer voxel lattice coordinates so the field never swims as the camera moves
	const float3 snappedCenter{
		std::floor(cameraPos.x / voxelSizeWS.x + 0.5f) * voxelSizeWS.x,
		std::floor(cameraPos.y / voxelSizeWS.y + 0.5f) * voxelSizeWS.y,
		std::floor(cameraPos.z / voxelSizeWS.z + 0.5f) * voxelSizeWS.z
	};
	const float3 originWS{
		snappedCenter.x - 0.5f * extentWS.x,
		snappedCenter.y - 0.5f * extentWS.y,
		snappedCenter.z - 0.5f * extentWS.z
	};

	const WindFieldCBData prevFrameCB = cbData;
	const uint32_t prevFrameVolumeIdx = currentVolumeIdx;
	const bool resetHistory = !hasValidPrevVolume || cameraTeleported || (a_input.inInterior != prevInInterior);

	cbData.OriginAndStrength = { originWS.x, originWS.y, originWS.z, 1.0f };
	cbData.InvExtentAndEnabled = { 1.0f / extentWS.x, 1.0f / extentWS.y, 1.0f / extentWS.z, active ? 1.0f : 0.0f };
	cbData.GlobalWind = { globalWindVelocity.x, globalWindVelocity.y, globalWindVelocity.z, globalGust };
	cbData.ConsumerScales = {
		smoothedGrassScale,
		std::max(a_input.particleWindScale, 0.0f),
		std::clamp(a_input.treeFieldWeight, 0.0f, 2.0f),
		static_cast<float>(simTime)
	};
	cbData.PrevTimeAndParams = {
		static_cast<float>(prevSimTime),
		smoothedStorminess,
		a_input.inInterior ? 1.0f : 0.0f,
		std::max(a_input.impulseStrength, 0.0f)
	};
	cbData.GrassWaveParams = {
		static_cast<float>(grassWavePhasePrimary),
		smoothedWindDir.x,
		smoothedWindDir.y,
		static_cast<float>(grassWavePhaseSecondary)
	};

	std::vector<ActiveImpulse> combinedImpulses;
	if (active) {
		auto* context = globals::d3d::context;
		if (context && !resetHistory) {
			currentVolumeIdx = 1u - currentVolumeIdx;
		}
		boundPrevVolumeIdx = resetHistory ? currentVolumeIdx : prevFrameVolumeIdx;

		if (resetHistory) {
			cbData.PrevOriginAndStrength = cbData.OriginAndStrength;
			cbData.PrevInvExtentAndEnabled = cbData.InvExtentAndEnabled;
			cbData.PrevGlobalWind = cbData.GlobalWind;
			cbData.PrevGrassWaveParams = cbData.GrassWaveParams;
			cbData.PrevConsumerParams = { cbData.ConsumerScales.x, cbData.PrevTimeAndParams.z, 0.0f, 0.0f };
		} else {
			cbData.PrevOriginAndStrength = prevFrameCB.OriginAndStrength;
			cbData.PrevInvExtentAndEnabled = prevFrameCB.InvExtentAndEnabled;
			cbData.PrevGlobalWind = prevFrameCB.GlobalWind;
			cbData.PrevGrassWaveParams = prevFrameCB.GrassWaveParams;
			cbData.PrevConsumerParams = { prevFrameCB.ConsumerScales.x, prevFrameCB.PrevTimeAndParams.z, 0.0f, 0.0f };
		}

		if (windFieldCB)
			windFieldCB->Update(cbData);

		DrainPendingImpulses();
		if (dt > 0.0f)
			AdvancePersistentImpulses(dt);

		combinedImpulses.reserve(kMaxImpulses);
		for (const auto& imp : persistentImpulses) {
			if (combinedImpulses.size() < kMaxImpulses)
				combinedImpulses.push_back(imp);
		}

		if (a_input.impulseStrength > 1e-4f && !a_input.paused) {
			std::vector<ActiveImpulse> transient;
			GatherActorImpulses(cameraPos, extentXY * 0.5f, dt, transient);

			// Prioritize strongest impulses (flying dragons > large wakes > player wake) if slots are tight
			std::sort(transient.begin(), transient.end(), [](const ActiveImpulse& a, const ActiveImpulse& b) {
				return a.strength > b.strength;
			});

			for (const auto& imp : transient) {
				if (combinedImpulses.size() >= kMaxImpulses)
					break;
				combinedImpulses.push_back(imp);
			}
		}

		if (context) {
			UploadImpulses(context, combinedImpulses);

			const bool writeSlice = std::exchange(debugSliceRequested, false);
			UpdateCB csData{};
			csData.VolumeOriginAndTime = { originWS.x, originWS.y, originWS.z, static_cast<float>(simTime) };
			csData.VoxelSizeAndStrength = { voxelSizeWS.x, voxelSizeWS.y, voxelSizeWS.z, 1.0f };
			csData.BaseWindAndStorminess = { globalWindVelocity.x, globalWindVelocity.y, globalWindVelocity.z, smoothedStorminess };
			csData.NoiseParams = {
				smoothedCurlScale,
				smoothedGustStrength,
				windActivity,
				smoothedWindAngle
			};
			csData.ImpulseAndFlags = {
				std::max(a_input.impulseStrength, 0.0f),
				a_input.inInterior ? 1.0f : 0.0f,
				static_cast<float>(combinedImpulses.size()),
				writeSlice ? static_cast<float>(debugSliceZ) : -1.0f
			};
			csData.VolumeDims[0] = kDimX;
			csData.VolumeDims[1] = kDimY;
			csData.VolumeDims[2] = kDimZ;
			csData.VolumeDims[3] = static_cast<uint32_t>(combinedImpulses.size());
			csData.CurlAdvectAndWarp = {
				static_cast<float>(curlAdvectX),
				static_cast<float>(curlAdvectY),
				static_cast<float>(curlAdvectZ),
				static_cast<float>(frontWarpPhase)
			};
			csData.GustPhasesAndDir = {
				static_cast<float>(gustPhasePrimary),
				static_cast<float>(gustPhaseSecondary),
				smoothedWindDir.x,
				smoothedWindDir.y
			};

			DispatchUpdate(context, csData, writeSlice);
			hasValidPrevVolume = true;
		}
	} else {
		cbData.PrevOriginAndStrength = cbData.OriginAndStrength;
		cbData.PrevInvExtentAndEnabled = { cbData.InvExtentAndEnabled.x, cbData.InvExtentAndEnabled.y, cbData.InvExtentAndEnabled.z, 0.0f };
		cbData.PrevGlobalWind = cbData.GlobalWind;
		cbData.PrevGrassWaveParams = cbData.GrassWaveParams;
		cbData.PrevConsumerParams = { cbData.ConsumerScales.x, cbData.PrevTimeAndParams.z, 0.0f, 0.0f };
		if (windFieldCB)
			windFieldCB->Update(cbData);
		hasValidPrevVolume = false;
		debugSliceRequested = false;
	}

	prevInInterior = a_input.inInterior;
	prevCameraPos = cameraPos;
	hasPrevCameraPos = true;

	debugStats.active = active;
	debugStats.shaderReady = static_cast<bool>(updateCS) && !shaderCompileFailed;
	debugStats.inInterior = a_input.inInterior;
	debugStats.snappedOriginWS = originWS;
	debugStats.extentWS = extentWS;
	debugStats.globalWindMPS = globalWindVelocity;
	debugStats.globalGust = globalGust;
	debugStats.windAngleDeg = Util::Units::NormalizeDegrees0To360(Util::Units::RadiansToDegrees(smoothedWindAngle));
	debugStats.activeImpulseCount = static_cast<uint32_t>(std::min<size_t>(combinedImpulses.size(), kMaxImpulses));
	for (uint32_t i = 0; i < debugStats.activeImpulseCount; ++i)
		debugStats.activeImpulses[i] = combinedImpulses[i];
}

void WindFieldVolume::BindVS(ID3D11DeviceContext* a_context) const
{
	if (!a_context || !windFieldCB)
		return;

	ID3D11Buffer* cb = windFieldCB->CB();
	a_context->VSSetConstantBuffers(kVSConstantBufferSlot, 1, &cb);

	auto* currTex = volumeTex[currentVolumeIdx].get();
	auto* prevTex = volumeTex[boundPrevVolumeIdx].get();
	if (cbData.InvExtentAndEnabled.w > 0.5f && currTex && currTex->srv && prevTex && prevTex->srv && linearClampSampler) {
		ID3D11ShaderResourceView* currSRV = currTex->srv.get();
		ID3D11ShaderResourceView* prevSRV = prevTex->srv.get();
		ID3D11SamplerState* sampler = linearClampSampler.get();
		a_context->VSSetShaderResources(kVSSRVSlot, 1, &currSRV);
		a_context->VSSetShaderResources(kVSPrevSRVSlot, 1, &prevSRV);
		a_context->VSSetSamplers(kVSSamplerSlot, 1, &sampler);
	} else {
		ID3D11ShaderResourceView* nullSRV = nullptr;
		a_context->VSSetShaderResources(kVSSRVSlot, 1, &nullSRV);
		a_context->VSSetShaderResources(kVSPrevSRVSlot, 1, &nullSRV);
	}
}
