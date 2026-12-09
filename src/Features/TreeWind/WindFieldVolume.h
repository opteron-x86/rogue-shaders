#pragma once

#include "Buffer.h"

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

/**
 * @brief Shared GPU constant buffer layout for the unified 3D wind field volume.
 *
 * Mirrors WindField::WindFieldCB (register b11) in package/Shaders/Common/WindField.hlsli.
 */
struct alignas(16) WindFieldCBData
{
	float4 OriginAndStrength{ 0.0f, 0.0f, 0.0f, 1.0f };        // xyz: snapped world-space min corner, w: overall field strength
	float4 InvExtentAndEnabled{ 0.0f, 0.0f, 0.0f, 0.0f };      // xyz: 1.0 / volumeWorldExtent, w: 1.0 when active
	float4 GlobalWind{ 0.0f, 0.0f, 0.0f, 0.0f };               // xyz: live global wind velocity (m/s), w: global gust intensity
	float4 ConsumerScales{ 1.0f, 1.0f, 1.0f, 0.0f };           // x: grassWindScale, y: particleWindScale, z: treeFieldWeight, w: time (sec)
	float4 PrevTimeAndParams{ 0.0f, 0.0f, 0.0f, 1.0f };        // x: prevTime (sec), y: storminess [0, 1], z: inInterior (0/1), w: impulseStrength
	float4 GrassWaveParams{ 0.0f, 1.0f, 0.0f, 0.0f };          // x: primaryWavePhase (rad), y: waveDir.x, z: waveDir.y, w: secondaryWavePhase (rad)
	float4 PrevOriginAndStrength{ 0.0f, 0.0f, 0.0f, 1.0f };    // xyz: prev frame snapped origin, w: prev overall field strength
	float4 PrevInvExtentAndEnabled{ 0.0f, 0.0f, 0.0f, 0.0f };  // xyz: prev frame 1.0 / extent, w: prev active (0/1)
	float4 PrevGlobalWind{ 0.0f, 0.0f, 0.0f, 0.0f };           // xyz: prev global wind velocity (m/s), w: prev global gust intensity
	float4 PrevGrassWaveParams{ 0.0f, 1.0f, 0.0f, 0.0f };      // x: prev primaryWavePhase (rad), y: prev waveDir.x, z: prev waveDir.y, w: prev secondaryWavePhase (rad)
	float4 PrevConsumerParams{ 1.0f, 0.0f, 0.0f, 0.0f };       // x: prev grassWindScale, y: prev inInterior (0/1), z: unused, w: unused
};
static_assert(sizeof(WindFieldCBData) == 176 && sizeof(WindFieldCBData) % 16 == 0);

/**
 * @brief Manages the camera-snapped 64x64x32 3D curl-noise wind field volume and dynamic impulse ring buffer.
 *
 * Updates once per frame via WindFieldUpdateCS.hlsl before shadow/depth/color passes so trees, grass,
 * particles, and external systems (SWE water, volumetrics) sample a coherent, world-locked wind vector field.
 */
// C4324: the aligned cbData member pads the class
#pragma warning(push)
#pragma warning(disable: 4324)
class WindFieldVolume
{
public:
	static constexpr uint32_t kDimX = 64;
	static constexpr uint32_t kDimY = 64;
	static constexpr uint32_t kDimZ = 32;
	static constexpr uint32_t kMaxImpulses = 16;

	static constexpr UINT kVSConstantBufferSlot = 11;
	static constexpr UINT kVSSRVSlot = 121;
	static constexpr UINT kVSPrevSRVSlot = 123;
	static constexpr UINT kVSSamplerSlot = 15;

	enum class ImpulseKind : uint32_t
	{
		RadialBlast = 0,
		DirectionalShout = 1,
		ActorWake = 2,
		WingbeatDownwash = 3
	};

	/** @brief Mirrors WindImpulse in features/Tree Wind/Shaders/TreeWind/WindFieldUpdateCS.hlsl. */
	struct alignas(16) WindImpulseGPU
	{
		float4 PosAndRadius{};    // xyz: world-space position, w: influence radius
		float4 DirAndStrength{};  // xyz: unit direction, w: peak velocity (m/s)
		float4 Params{};          // x: mode, y: ageNorm [0,1], z: waveFront/ringRadius, w: coneCosHalfAngle/ringWidth
	};
	static_assert(sizeof(WindImpulseGPU) == 48 && sizeof(WindImpulseGPU) % 16 == 0);

	/** @brief Mirrors WindFieldUpdateCB in features/Tree Wind/Shaders/TreeWind/WindFieldUpdateCS.hlsl. */
	struct alignas(16) UpdateCB
	{
		float4 VolumeOriginAndTime{};
		float4 VoxelSizeAndStrength{};
		float4 BaseWindAndStorminess{};
		float4 NoiseParams{};
		float4 ImpulseAndFlags{};
		uint32_t VolumeDims[4]{ kDimX, kDimY, kDimZ, 0 };
		float4 CurlAdvectAndWarp{};
		float4 GustPhasesAndDir{};
	};
	static_assert(sizeof(UpdateCB) == 128 && sizeof(UpdateCB) % 16 == 0);

	/** @brief CPU-side active impulse entry used for lifetime updates and debug inspection. */
	struct ActiveImpulse
	{
		ImpulseKind kind = ImpulseKind::RadialBlast;
		float3 position{};
		float3 direction{ 0.0f, 1.0f, 0.0f };
		float radius = 256.0f;
		float strength = 15.0f;
		float age = 0.0f;
		float lifetime = 1.0f;
		float waveSpeed = 0.0f;
		float coneOrWidth = 180.0f;
	};

	/** @brief Per-frame weather and setting inputs passed from TreeWind::Reset(). */
	struct FrameInput
	{
		bool enabled = true;
		bool paused = false;
		bool inMenu = false;
		bool inInterior = false;
		float deltaTime = 0.0f;
		float windSpeed = 0.0f;
		float windAngle = 0.0f;
		float storminess = 0.0f;
		float volumeExtentXY = 8192.0f;
		float curlTurbulence = 1.0f;
		float travellingGustStrength = 1.0f;
		float grassWindScale = 1.0f;
		float particleWindScale = 1.0f;
		float impulseStrength = 1.0f;
		float treeFieldWeight = 1.0f;
	};

	/** @brief Read-only diagnostic telemetry displayed in TreeWind::DrawDebugSection(). */
	struct DebugStats
	{
		bool active = false;
		bool shaderReady = false;
		bool inInterior = false;
		float3 snappedOriginWS{};
		float3 extentWS{ 8192.0f, 8192.0f, 2048.0f };
		float3 globalWindMPS{};
		float globalGust = 0.0f;
		float windAngleDeg = 0.0f;
		uint32_t activeImpulseCount = 0;
		std::array<ActiveImpulse, kMaxImpulses> activeImpulses{};
	};

	/** @brief Allocates the 3D wind texture, debug slice, impulse buffer, constant buffers, sampler, and CS. */
	void SetupResources();

	/** @brief Releases and recompiles WindFieldUpdateCS.hlsl on shader cache clear / hot reload. */
	void ClearShaderCache();

	/** @brief Clears transient impulse history on save load or new game. */
	void GameReset();

	/** @brief Advances simulation time, gathers actor/event impulses, and dispatches WindFieldUpdateCS. */
	void Update(const FrameInput& a_input);

	/** @brief Binds the shared WindField CB (b11), current/prev 3D SRVs (t121/t123), and linear clamp sampler (s15) on VS. */
	void BindVS(ID3D11DeviceContext* a_context) const;

	/** @brief Thread-safe queue of a directional shout or spell gust from game-thread event hooks. */
	void QueueShoutImpulse(const float3& a_position, const float3& a_direction, float a_strength, float a_radius, float a_lifetime = 1.25f);

	/** @brief Thread-safe queue of a radial explosion or impact blast from game-thread event hooks. */
	void QueueExplosionImpulse(const float3& a_position, float a_radius, float a_strength, float a_lifetime = 0.85f);

	/** @brief Injects a test shout-style wind gust directly ahead of the camera for debug verification. */
	void InjectTestGust();

	/** @brief Requests that the next compute dispatch populate the 2D debug slice at the given Z index. */
	void RequestDebugSlice(int a_sliceZ);

	/** @brief Returns the active 3D wind field ShaderResourceView, or nullptr if not allocated. */
	[[nodiscard]] ID3D11ShaderResourceView* GetSRV() const { return volumeTex[currentVolumeIdx] ? volumeTex[currentVolumeIdx]->srv.get() : nullptr; }

	/** @brief Returns the latest GPU WindFieldCBData snapshot for external consumers. */
	[[nodiscard]] WindFieldCBData GetCBData() const { return cbData; }

	/** @brief Returns the live global wind velocity vector in m/s (zero when disabled or indoors). */
	[[nodiscard]] float3 SampleGlobalWindVelocity() const { return globalWindVelocity; }

	/** @brief Returns the 2D Z-slice debug texture wrapper for BUFFER_VIEWER_NODE display. */
	[[nodiscard]] Texture2D* GetDebugSliceTexture() const { return debugSliceTex.get(); }

	/** @brief Returns the latest diagnostic snapshot for TreeWind::DrawDebugSection(). */
	[[nodiscard]] const DebugStats& GetDebugStats() const { return debugStats; }

private:
	void CompileShaders();
	void DrainPendingImpulses();
	void AdvancePersistentImpulses(float a_dt);
	void GatherActorImpulses(const float3& a_cameraPos, float a_halfExtentXY, float a_dt, std::vector<ActiveImpulse>& a_outTransient);
	bool IsDragonRace(RE::TESRace* a_race);
	void UploadImpulses(ID3D11DeviceContext* a_context, const std::vector<ActiveImpulse>& a_combined);
	void DispatchUpdate(ID3D11DeviceContext* a_context, const UpdateCB& a_updateCB, bool a_writeDebugSlice);

	// Double-buffered 3D wind volumes: currentVolumeIdx is written this frame while boundPrevVolumeIdx holds last frame verbatim for exact motion vectors.
	std::array<std::unique_ptr<Texture3D>, 2> volumeTex;
	uint32_t currentVolumeIdx = 0;
	uint32_t boundPrevVolumeIdx = 0;
	bool hasValidPrevVolume = false;
	bool prevInInterior = false;
	bool hasPrevCameraPos = false;
	float3 prevCameraPos{};

	std::unique_ptr<Texture2D> debugSliceTex;
	std::unique_ptr<Buffer> impulseBuffer;
	std::unique_ptr<ConstantBuffer> updateCB;
	std::unique_ptr<ConstantBuffer> windFieldCB;
	winrt::com_ptr<ID3D11SamplerState> linearClampSampler;
	winrt::com_ptr<ID3D11ComputeShader> updateCS;

	bool resourcesReady = false;
	bool shaderCompileFailed = false;

	WindFieldCBData cbData{};
	float3 globalWindVelocity{};

	double simTime = 0.0;
	double prevSimTime = 0.0;

	// Exponentially smoothed weather & settings state (prevents pops on weather transitions / slider drags)
	bool hasSmoothedWeather = false;
	float smoothedWindSpeed = 0.0f;
	float smoothedStorminess = 0.0f;
	float2 smoothedWindDir{ 1.0f, 0.0f };
	float smoothedCurlScale = 1.0f;
	float smoothedGustStrength = 1.0f;
	float smoothedGrassScale = 1.0f;

	// Continuously integrated curl advection & wave phases (eliminates raw time * varFreq phase drift / jitter)
	double curlAdvectX = 0.0;
	double curlAdvectY = 0.0;
	double curlAdvectZ = 0.0;
	double frontWarpPhase = 0.0;
	double gustPhasePrimary = 0.0;
	double gustPhaseSecondary = 0.0;
	double grassWavePhasePrimary = 0.0;
	double grassWavePhaseSecondary = 0.0;

	// Persistent event impulses (shouts, explosions, debug test gusts)
	std::vector<ActiveImpulse> persistentImpulses;
	std::mutex pendingMutex;
	std::vector<ActiveImpulse> pendingImpulses;

	// Lightweight per-actor velocity and dragon-race tracking (render thread only)
	std::unordered_map<RE::FormID, float3> actorPrevPositions;
	std::unordered_map<RE::FormID, float3> actorSmoothedVel;
	std::unordered_map<RE::FormID, bool> dragonRaceCache;
	bool hasPrevPlayerPos = false;
	float3 prevPlayerPos{};
	float3 smoothedPlayerVel{};
	float prevPlayerVoiceTimer = 0.0f;
	double lastShoutEventTime = -10.0;

	bool debugSliceRequested = false;
	int debugSliceZ = static_cast<int>(kDimZ / 2);
	DebugStats debugStats{};
};
#pragma warning(pop)
