#pragma once

#include "Buffer.h"
#include "Feature.h"
#include "Utils/AsyncShaderSet.h"
#include "Utils/BufferRangeAllocator.h"

namespace SoftBodyProviders
{
	struct Publication;
	struct Shape;
}

/** @brief Draws skinned meshes using the frame's published per-vertex deformation records. */
struct SoftBody : Feature
{
	virtual inline std::string GetName() override { return "Soft Body"; }
	virtual inline std::string GetDisplayName() override { return T("feature.soft_body.name", "Soft Body"); }
	virtual inline std::string GetShortName() override { return "SoftBody"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SOFT_BODY"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.soft_body.description", "Draws the deformation a soft body plugin simulates for skinned meshes."),
			{ T("feature.soft_body.key_feature_1", "Lighting, motion vectors, depth and shadows all follow the deformed shape.") } };
	}

	/** @brief Opt-in at boot so users without a soft body provider pay no hook or shader cost. */
	bool IsDisabledByDefault() const override { return true; }

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void ClearShaderCache() override;

	/** @brief Installs the geometry hooks for deformation providers. */
	virtual void DataLoaded() override;

	/** @brief Binds the vertex records of a published shape and its SOFT_BODY shader variants for the draw that follows. */
	void BeginDraw(const RE::BSShader& a_shader, const RE::BSRenderPass* a_pass);
	/** @brief Once the engine has set its state for the draw: switches a shape with surface records to curved triangles. */
	void PreDraw();
	/** @brief Rebinds the curved stages of the current draw for a vertex shader built with more descriptor bits. */
	void SwitchCurve(uint32_t a_vertexFlags);
	void EndDraw();

	/** @brief Whether the Utility pass can draw curved triangles. */
	static bool CanCurveUtility(uint32_t a_descriptor);

	struct Settings
	{
		float PressureBlanch = 0.35f;
		bool Curved = true;
		float CurvePixelsPerSegment = 10.0f;
		float CurveStrength = 0.75f;
	} settings;

	/// Mirrored by SharedData::SoftBodySettings.
	struct alignas(16) CommonBufferData
	{
		float PressureBlanch;
		uint DebugView;
		float pad[2];
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);

	/** @brief The settings in the form the lighting shader reads. */
	CommonBufferData GetCommonBufferData() const;

	struct Hooks;

private:
	// The kinds of record, in the order of their slots from t90
	enum Kind : size_t
	{
		kVertices,
		kContacts,
		kSurfaces,
		kKinds
	};
	static constexpr size_t kDynamicKinds = kSurfaces;

	struct RecordPool
	{
		std::unique_ptr<Buffer> buffer;
		uint32_t capacity = 0;
		uint32_t epoch = 0;
	};

	struct RecordRange
	{
		std::optional<uint32_t> first;
		uint32_t epoch = 0;
		uint64_t uploaded = 0;
	};

	struct SurfaceRange
	{
		std::optional<uint32_t> first;
		bool uploaded = false;
	};

	/// Mirrored by SoftBody::Shape in SoftBody.hlsli.
	struct ShapeBufferData
	{
		uint32_t VertexCount = 0;
		uint32_t Flags = 0;
		uint32_t FirstVertex = 0;
		uint32_t FirstContact = 0;
		uint32_t FirstSurface = 0;
		uint32_t pad[3] = {};
	};
	STATIC_ASSERT_ALIGNAS_16(ShapeBufferData);

	struct Slot
	{
		uint64_t provider = 0;
		uint32_t vertexCount = 0;
		uint32_t generation = 0;

		std::array<RecordRange, kDynamicKinds> ranges;
		SurfaceRange surface;
		std::unique_ptr<ConstantBuffer> shape;
		ShapeBufferData shapeData{};
		const void* skeleton = nullptr;
		uint missed = 0;
		std::optional<uint> lastDrawn;
		bool resetMotion = false;
		uint seen = 0;
	};

	struct FrameShape
	{
		const SoftBodyProviders::Shape* shape;
		uint64_t provider;
		uint64_t serial;
		uint64_t previousSerial;
		Slot* slot = nullptr;
		std::array<std::optional<uint32_t>, kDynamicKinds> first{};
		// Index in shapes of the entry whose slot tracks the upload of each kind; another entry when the two share records
		std::array<uint32_t, kDynamicKinds> source{};
		bool settling = false;
	};

	// Hull and domain shader for one vertex shader variant; each null until its compile lands, or for good when it failed
	struct CurveStages
	{
		winrt::com_ptr<ID3D11HullShader> hull;
		winrt::com_ptr<ID3D11DomainShader> domain;
	};

	/// Mirrored by SoftBody::Tessellation in SoftBody.hlsli.
	struct CurveBufferData
	{
		float HalfScreenSize[2];
		float PixelsPerSegment;
		float MaxSegments;
		float CurveStrength;
		float pad[3] = {};
	};
	STATIC_ASSERT_ALIGNAS_16(CurveBufferData);

	/** @brief Samples each provider once and resolves the frame's geometry owners. */
	void BeginFrame();
	void AllocateSurfaceRanges();
	void FreeSurfaceRange(const Slot& a_slot);
	/** @brief Grows the pool for one kind of CPU record. */
	void GrowPool(Kind a_kind, uint32_t a_records);
	/** @brief Updates a range of a pool. */
	void Upload(Kind a_kind, uint32_t a_first, uint32_t a_count, const void* a_records);
	/** @brief Finds a published shape with the same vertex buffer and skeleton. */
	/// The CPU records of a kind a shape was published with; shapes of one publication given the same records share them.
	static const void* RecordsOf(const SoftBodyProviders::Shape& a_shape, size_t a_kind);
	const FrameShape* FindShared(const RE::NiSkinInstance* a_skin, const void* a_skeleton);
	/** @brief Binds the curved stages that match the bound vertex shader, once they are compiled. */
	void BeginCurve(uint32_t a_vertexFlags);
	const CurveStages& GetCurveStages(const RE::BSShader& a_shader, uint32_t a_descriptor);

	std::vector<std::shared_ptr<const SoftBodyProviders::Publication>> publications;
	std::vector<FrameShape> shapes;
	std::unordered_map<const void*, Slot> slots;
	std::vector<const FrameShape*> byVertexBuffer;
	std::vector<uint32_t> contactScratch;
	std::array<RecordPool, kKinds> pools;
	Util::BufferRangeAllocator surfaceRanges;
	ID3D11Device* resourceDevice = nullptr;
	uint32_t cardShapes = 0;
	uint32_t sharedDraws = 0;
	uint32_t sharedDrawsLastFrame = 0;
	uint frame = UINT_MAX;
	bool bound = false;
	uint32_t variant = 0;       // descriptor bit of the SOFT_BODY variants bound for this draw, 0 when none are
	bool pixelVariant = false;  // the pixel shader was switched too
	bool curvePending = false;  // the shape bound for this draw has surface records
	float curveStrength = 0.0f;
	std::map<std::pair<RE::BSShader::Type, uint32_t>, CurveStages> curveStages;  // nodes stay put while their compiles run
	Util::AsyncShaderSet curveShaders;
	std::unique_ptr<ConstantBuffer> curveBuffer;
	CurveBufferData curveBufferData{};  // what curveBuffer holds

	enum class DebugView : uint
	{
		Off,
		Pressure,
		Stretch,
		Curve
	};
	DebugView debugView = DebugView::Off;

	// Shown on the settings page
	bool publishing = false;
	uint32_t publishedShapes = 0;
};
