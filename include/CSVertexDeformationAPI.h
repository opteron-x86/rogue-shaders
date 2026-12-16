/* SPDX-License-Identifier: GPL-3.0-only
 * Copyright (c) 2026 TwistedModding
 *
 * Vertex, contact and surface layouts originate in the MIT-licensed
 * Soft Body interface. See CSVertexDeformationRecords.LICENSE.
 *
 * In-process Skyrim SE/AE vertex deformation API. Resolve
 * CS_GetVertexDeformationAPI from the loaded renderer DLL with GetProcAddress. */
#ifndef CS_VERTEX_DEFORMATION_API_H
#define CS_VERTEX_DEFORMATION_API_H

#include <stdint.h>

#ifdef _MSC_VER
#define CS_VERTEX_DEFORMATION_CALL __cdecl
#else
#define CS_VERTEX_DEFORMATION_CALL
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ID3D11Buffer ID3D11Buffer;
typedef struct ID3D11DeviceContext ID3D11DeviceContext;

#define CS_VERTEX_DEFORMATION_VERSION 1u
#define CS_VERTEX_DEFORMATION_SHAPE_REST 0x1u
#define CS_VERTEX_DEFORMATION_ROTATION_ONE 32767

typedef uint64_t CSVertexDeformationProvider;
typedef uint32_t CSVertexDeformationResult;
enum {
	CS_VERTEX_DEFORMATION_OK = 0,
	CS_VERTEX_DEFORMATION_INVALID_ARGUMENT = 1,
	CS_VERTEX_DEFORMATION_UNKNOWN_PROVIDER = 2,
	CS_VERTEX_DEFORMATION_NOT_READY = 3,
	CS_VERTEX_DEFORMATION_STALE_SERIAL = 4,
	CS_VERTEX_DEFORMATION_IN_CALLBACK = 5,
	CS_VERTEX_DEFORMATION_ERROR = 6
};

#pragma pack(push, 8)

typedef struct CSVertexDeformationVertex {
	/* World-space offsets added after skinning. Previous offset is relative to the previous skinned position. */
	float offset[3];
	float previous_offset[3];
	/* World-space rotation of the skinned normal and tangent, as signed normalized
	 * 16-bit quaternion x, y, z, w. */
	int16_t rotation[4];
} CSVertexDeformationVertex;

typedef struct CSVertexDeformationContact {
	/* Pressure * 255 and (current area / rest area - 1) * 127, respectively. */
	uint8_t pressure;
	int8_t stretch;
} CSVertexDeformationContact;

typedef struct CSVertexDeformationSurface {
	/* The rest-pose normal in shape space, encoded as component * 127. */
	int8_t normal[3];
	/* The vertex's curvature weight, encoded as weight * 255. */
	uint8_t curve;
} CSVertexDeformationSurface;

/* Called at most once per render frame when the renderer is ready. The borrowed context belongs to
 * Skyrim's render thread. Preserve any pipeline state touched by the callback and unbind the
 * published UAVs before returning. The callback may call publish_frame and get_status. */
typedef void(CS_VERTEX_DEFORMATION_CALL* CSVertexDeformationRenderFrame)(
	CSVertexDeformationProvider provider, uint64_t render_frame, ID3D11DeviceContext* context, void* user_data);

typedef struct CSVertexDeformationProviderDesc {
	uint32_t struct_size;
	uint32_t reserved;
	CSVertexDeformationRenderFrame render_frame;
	void* user_data;
} CSVertexDeformationProviderDesc;

typedef struct CSVertexDeformationShape {
	uint32_t struct_size;
	uint32_t flags;
	/* A live Skyrim skinned geometry pointer and an optional, nullable Skyrim vertex buffer alias.
	 * Advance generation if the geometry identity or its vertex or surface layout is reused.
	 * Keep the keys valid through any render frame that can use the publication. */
	const void* geometry;
	const void* vertex_buffer;
	uint32_t generation;
	uint32_t vertex_count;
	const CSVertexDeformationVertex* vertices;
	const CSVertexDeformationContact* contacts;
	const CSVertexDeformationSurface* surfaces; /* Optional and immutable within a geometry generation. */
	/* GPU arrays are structured shader-readable buffers on the game's device. GPU contacts store
	 * pressure in bits 0–7 and signed stretch in bits 8–15 of each uint32_t record. Offsets are
	 * expressed in records and are zero for absent buffers. */
	ID3D11Buffer* gpu_vertices;
	ID3D11Buffer* gpu_contacts;
	uint32_t first_vertex;
	uint32_t first_contact;
} CSVertexDeformationShape;

/* Use either vertices with optional contacts, or gpu_vertices with optional gpu_contacts.
 * Surfaces are optional CPU data in both cases, including for REST. A REST shape has no
 * vertex or contact data. To preserve motion history before dropping GPU records, submit
 * a final non-REST sample with zero current offsets, then wait for its sampled_serial
 * before replacing it with REST. Carry the last rendered deformation in previous_offset.
 * Every non-null array contains one record per vertex in the original draw's vertex ID order. */
typedef struct CSVertexDeformationFrame {
	uint32_t struct_size;
	uint32_t shape_count;
	uint64_t serial;
	const CSVertexDeformationShape* shapes;
} CSVertexDeformationFrame;

typedef struct CSVertexDeformationStatus {
	uint32_t struct_size;
	uint32_t renderer_ready;
	/* A ready Skyrim device supports GPU input. Buffer and submission-thread checks still apply. */
	uint32_t gpu_available;
	uint32_t reserved;
	uint64_t published_serial;
	/* Latest serial taken into a render-frame snapshot. This is a CPU acknowledgement. */
	uint64_t sampled_serial;
} CSVertexDeformationStatus;

/* Initialize struct_size to sizeof the corresponding version 1 type on every input and on
 * the output status. Zero reserved fields.
 * The API can be called from any thread. Registering is allowed before renderer startup.
 * unregister_provider waits for an in-progress callback and cannot be called from a callback.
 * A callback must never wait for any unregister operation. After removal, another unregister
 * can return UNKNOWN_PROVIDER. Drain the provider's own calls and unregister before unloading
 * its code or callback data.
 *
 * Each successful publish replaces that provider's entire shape set. Supply a positive serial
 * greater than its last accepted serial. An empty frame withdraws all shapes. Repeated geometry
 * keys within one frame use the first entry. The earliest still-registered provider with a
 * published entry for a geometry owns that shape, including REST entries, until the entry is
 * withdrawn or the provider unregisters. The renderer samples the latest accepted frame, so
 * a queued sample can be replaced before rendering. Async providers should build previous_offset
 * from the last sampled serial instead of the last submitted serial. NOT_READY permits retrying
 * the same serial.
 * CPU arrays are copied synchronously. The renderer retains the GPU resources and requires
 * GPU writes to be ordered on Skyrim's immediate context before the frame draws, with the data
 * held stable across all passes. The render-frame callback supplies that submission point.
 * GPU submissions require a ready device. For a single-threaded D3D11 device, they must be
 * made on the rendering thread. CPU submissions can be staged before the renderer is ready. */
typedef struct CSVertexDeformationAPI {
	uint32_t struct_size;
	uint32_t version;
	CSVertexDeformationResult(CS_VERTEX_DEFORMATION_CALL* register_provider)(
		const CSVertexDeformationProviderDesc* desc, CSVertexDeformationProvider* provider);
	CSVertexDeformationResult(CS_VERTEX_DEFORMATION_CALL* publish_frame)(
		CSVertexDeformationProvider provider, const CSVertexDeformationFrame* frame);
	CSVertexDeformationResult(CS_VERTEX_DEFORMATION_CALL* get_status)(
		CSVertexDeformationProvider provider, CSVertexDeformationStatus* status);
	CSVertexDeformationResult(CS_VERTEX_DEFORMATION_CALL* unregister_provider)(CSVertexDeformationProvider provider);
} CSVertexDeformationAPI;

#pragma pack(pop)

typedef const CSVertexDeformationAPI*(CS_VERTEX_DEFORMATION_CALL* CSGetVertexDeformationAPI)(uint32_t requested_version);
#if defined(CS_VERTEX_DEFORMATION_EXPORT) && defined(_WIN32)
__declspec(dllexport)
#endif
const CSVertexDeformationAPI* CS_VERTEX_DEFORMATION_CALL CS_GetVertexDeformationAPI(uint32_t requested_version);

#ifdef __cplusplus
}
static_assert(sizeof(CSVertexDeformationVertex) == 32);
static_assert(sizeof(CSVertexDeformationContact) == 2);
static_assert(sizeof(CSVertexDeformationSurface) == 4);
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(CSVertexDeformationVertex) == 32, "CSVertexDeformationVertex");
_Static_assert(sizeof(CSVertexDeformationContact) == 2, "CSVertexDeformationContact");
_Static_assert(sizeof(CSVertexDeformationSurface) == 4, "CSVertexDeformationSurface");
#endif

#endif
