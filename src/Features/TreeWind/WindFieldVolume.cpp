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

	float3 SafeNormalize(const float3& a_v, const float3& a_fallback = { 0.0f, 1.0f, 0.0f })
	{
		const float lenSq = a_v.x * a_v.x + a_v.y * a_v.y + a_v.z * a_v.z;
		if (lenSq > 1e-6f) {
			const float invLen = 1.0f / std::sqrt(lenSq);
			return { a_v.x * invLen, a_v.y * invLen, a_v.z * invLen };
		}
		return a_fallback;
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

		volumeTex = std::make_unique<Texture3D>(texDesc, "TreeWind::WindFieldVolume");
		volumeTex->CreateSRV(srvDesc);
		volumeTex->CreateUAV(uavDesc);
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
	resourcesReady = volumeTex && volumeTex->srv && volumeTex->uav &&
	                 debugSliceTex && debugSliceTex->srv && debugSliceTex->uav &&
	                 impulseBuffer && impulseBuffer->srv &&
	                 updateCB && windFieldCB && linearClampSampler;

	if (windFieldCB)
		windFieldCB->Update(cbData);

	if (auto* context = globals::d3d::context; context && resourcesReady) {
		constexpr float kZero[4]{ 0.0f, 0.0f, 0.0f, 0.0f };
		context->ClearUnorderedAccessViewFloat(volumeTex->uav.get(), kZero);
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
	dragonRaceCache.clear();
	hasPrevPlayerPos = false;
	prevPlayerVoiceTimer = 0.0f;
	lastShoutEventTime = -10.0;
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

	// 1. Player movement wake and shout cooldown fallback detection
	if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Is3DLoaded()) {
		const RE::NiPoint3 posNI = player->GetPosition();
		const float3 pos{ posNI.x, posNI.y, posNI.z };

		if (hasPrevPlayerPos && invDt > 0.0f) {
			const float3 delta{ pos.x - prevPlayerPos.x, pos.y - prevPlayerPos.y, pos.z - prevPlayerPos.z };
			const float distSq = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
			if (distSq > 1.0f && distSq < kTeleportThreshold * kTeleportThreshold) {
				const float speed = std::sqrt(distSq) * invDt;
				if (speed > 150.0f) {
					ActiveImpulse wake{};
					wake.kind = ImpulseKind::ActorWake;
					wake.position = { pos.x, pos.y, pos.z + 55.0f };
					wake.direction = SafeNormalize(delta);
					wake.radius = std::clamp(170.0f + speed * 0.24f, 170.0f, 340.0f);
					wake.strength = std::clamp((speed - 110.0f) * 0.026f, 1.5f, 15.0f);
					wake.age = 0.0f;
					wake.lifetime = 1.0f;
					a_outTransient.push_back(wake);
				}
			}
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
		prevPlayerVoiceTimer = 0.0f;
	}

	// 2. Nearby flying dragons and large moving creatures via ProcessLists
	auto* processLists = RE::ProcessLists::GetSingleton();
	if (!processLists)
		return;

	const float maxDistSq = a_halfExtentXY * a_halfExtentXY;
	std::unordered_map<RE::FormID, float3> nextActorPositions;
	nextActorPositions.reserve(std::min<size_t>(processLists->highActorHandles.size(), kMaxActorsScanned));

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
			const float wingWave = 0.45f + 0.55f * std::max(0.0f, std::sin(static_cast<float>(simTime) * 5.2f + seed));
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
			if (const auto it = actorPrevPositions.find(formID); it != actorPrevPositions.end()) {
				const float3 delta{ pos.x - it->second.x, pos.y - it->second.y, pos.z - it->second.z };
				const float distSq = delta.x * delta.x + delta.y * delta.y + delta.z * delta.z;
				if (distSq > 4.0f && distSq < kTeleportThreshold * kTeleportThreshold) {
					const float speed = std::sqrt(distSq) * invDt;
					if (speed > 110.0f) {
						ActiveImpulse wake{};
						wake.kind = ImpulseKind::ActorWake;
						wake.position = { pos.x, pos.y, pos.z + boundRadius * 0.6f };
						wake.direction = SafeNormalize(delta);
						wake.radius = std::clamp(boundRadius * 3.0f, 220.0f, 520.0f);
						wake.strength = std::clamp((speed - 80.0f) * 0.03f * (boundRadius / 85.0f), 2.0f, 20.0f);
						wake.age = 0.0f;
						wake.lifetime = 1.0f;
						a_outTransient.push_back(wake);
					}
				}
			}
		}
	}

	actorPrevPositions.swap(nextActorPositions);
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

	// Prevent D3D11 SRV/UAV hazard if the 3D volume remained bound on VS t121 from the previous frame.
	ID3D11ShaderResourceView* nullVSSRV = nullptr;
	a_context->VSSetShaderResources(kVSSRVSlot, 1, &nullVSSRV);

	updateCB->Update(a_updateCB);

	ID3D11Buffer* cbs[1] = { updateCB->CB() };
	ID3D11ShaderResourceView* srvs[1] = { impulseBuffer->srv.get() };
	ID3D11UnorderedAccessView* uavs[2] = {
		volumeTex->uav.get(),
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
	const float clampedWind = std::clamp(a_input.windSpeed, 0.0f, 1.0f);
	const float clampedStorm = std::clamp(a_input.storminess, 0.0f, 1.0f);

	// Global meteorological wind vector (m/s): 1.5 m/s gentle calm breeze up to ~20 m/s storm gale
	const float windSpeedMPS = (a_input.enabled && !a_input.inMenu && !a_input.inInterior) ?
	                               (1.5f + 10.0f * clampedWind + 8.5f * clampedStorm) :
	                               0.0f;
	globalWindVelocity = {
		std::cos(a_input.windAngle) * windSpeedMPS,
		std::sin(a_input.windAngle) * windSpeedMPS,
		0.0f
	};
	const float globalGust = (a_input.enabled && !a_input.inMenu && !a_input.inInterior) ?
	                             std::clamp((0.25f + 0.55f * clampedWind + 0.65f * clampedStorm) * a_input.travellingGustStrength * 0.5f, 0.0f, 2.0f) :
	                             0.0f;

	const float dt = a_input.paused ? 0.0f : std::clamp(a_input.deltaTime, 0.0f, 0.25f);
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

	cbData.OriginAndStrength = { originWS.x, originWS.y, originWS.z, 1.0f };
	cbData.InvExtentAndEnabled = { 1.0f / extentWS.x, 1.0f / extentWS.y, 1.0f / extentWS.z, active ? 1.0f : 0.0f };
	cbData.GlobalWind = { globalWindVelocity.x, globalWindVelocity.y, globalWindVelocity.z, globalGust };
	cbData.ConsumerScales = {
		std::max(a_input.grassWindScale, 0.0f),
		std::max(a_input.particleWindScale, 0.0f),
		std::clamp(a_input.treeFieldWeight, 0.0f, 2.0f),
		static_cast<float>(simTime)
	};
	cbData.PrevTimeAndParams = {
		static_cast<float>(prevSimTime),
		clampedStorm,
		a_input.inInterior ? 1.0f : 0.0f,
		std::max(a_input.impulseStrength, 0.0f)
	};

	if (windFieldCB)
		windFieldCB->Update(cbData);

	std::vector<ActiveImpulse> combinedImpulses;
	if (active) {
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

		auto* context = globals::d3d::context;
		if (context) {
			UploadImpulses(context, combinedImpulses);

			const bool writeSlice = std::exchange(debugSliceRequested, false);
			UpdateCB csData{};
			csData.VolumeOriginAndTime = { originWS.x, originWS.y, originWS.z, static_cast<float>(simTime) };
			csData.VoxelSizeAndStrength = { voxelSizeWS.x, voxelSizeWS.y, voxelSizeWS.z, 1.0f };
			csData.BaseWindAndStorminess = { globalWindVelocity.x, globalWindVelocity.y, globalWindVelocity.z, clampedStorm };
			csData.NoiseParams = {
				std::max(a_input.curlTurbulence, 0.0f),
				std::max(a_input.travellingGustStrength, 0.0f),
				clampedWind,
				a_input.windAngle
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

			DispatchUpdate(context, csData, writeSlice);
		}
	} else {
		debugSliceRequested = false;
	}

	debugStats.active = active;
	debugStats.shaderReady = static_cast<bool>(updateCS) && !shaderCompileFailed;
	debugStats.inInterior = a_input.inInterior;
	debugStats.snappedOriginWS = originWS;
	debugStats.extentWS = extentWS;
	debugStats.globalWindMPS = globalWindVelocity;
	debugStats.globalGust = globalGust;
	debugStats.windAngleDeg = Util::Units::NormalizeDegrees0To360(Util::Units::RadiansToDegrees(a_input.windAngle));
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

	if (cbData.InvExtentAndEnabled.w > 0.5f && volumeTex && volumeTex->srv && linearClampSampler) {
		ID3D11ShaderResourceView* srv = volumeTex->srv.get();
		ID3D11SamplerState* sampler = linearClampSampler.get();
		a_context->VSSetShaderResources(kVSSRVSlot, 1, &srv);
		a_context->VSSetSamplers(kVSSamplerSlot, 1, &sampler);
	} else {
		ID3D11ShaderResourceView* nullSRV = nullptr;
		a_context->VSSetShaderResources(kVSSRVSlot, 1, &nullSRV);
	}
}
