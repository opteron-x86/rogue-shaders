#ifndef __SOFT_BODY_HLSLI__
#define __SOFT_BODY_HLSLI__

#include "Common/Color.hlsli"

// Per-vertex deformation from a provider (include/CSVertexDeformationAPI.h). SOFT_BODY is defined only
// for the variants the Soft Body feature switches to for the Lighting, Utility and Effect draws of a
// published shape, with that shape's records bound. Only skinned shapes are published.
#if defined(SKINNED)
#	if defined(VSHADER)
#		define SOFT_BODY_VS
#	endif
#	if defined(HULLSHADER) || defined(DOMAINSHADER)
#		define SOFT_BODY_CURVE
#	endif

namespace SoftBody
{
	// What drawing a triangle as a curved surface needs at each corner. Part of the vertex output.
	struct CurvePoint
	{
		float4 Normal: TEXCOORD16;      // world space; w: how far the surface may leave the triangle here, 0 .. 1
		float4 ClipNormal: TEXCOORD17;  // the same normal carried to clip space
	};

#	if defined(VSHADER)
	// Mirrors CSVertexDeformationVertex
	struct Vertex
	{
		float3 Offset;
		float3 PreviousOffset;
		int2 Rotation;  // unit quaternion x, y, z, w as four int16
	};

	// The records of every published shape, one buffer for each kind, each shape's in a row
	StructuredBuffer<Vertex> Vertices : register(t90);
	StructuredBuffer<uint> Contacts : register(t91);  // Pressure and stretch in the low 16 bits
	StructuredBuffer<uint> Surfaces : register(t92);  // Rest normal and curve weight packed into four bytes

	// Where the rows of the shape being drawn begin. All zero for a draw of anything else.
	cbuffer Shape : register(b8)
	{
		uint VertexCount;
		uint Flags;
		uint FirstVertex;
		uint FirstContact;
		uint FirstSurface;
		uint3 pad;
	};

	// Flags: the kinds of record the shape has
	static const uint HasVertices = 1 << 0;
	static const uint HasContacts = 1 << 1;
	static const uint HasSurfaces = 1 << 2;
	// The same records were drawn in an earlier frame: nothing has moved, and the previous offsets are the offsets
	static const uint Settled = 1 << 3;
	// The shape came to rest this frame. Its vertex records are still those of the frame before, whose offsets
	// are the previous offsets.
	static const uint Settling = 1 << 4;

	struct Deformation
	{
		float3 Offset;
		float3 PreviousOffset;
		float3x3 Rotation;
		float Published;  // 1 when the vertex has a record
		float3 Contact;   // pressure 0 .. 1, stretch -1 .. 1, curve weight 0 .. 1
		float3 Normal;    // smooth surface normal at rest in the shape's own space; zero when unknown
	};

	Deformation Load(uint vertexID)
	{
		Deformation result;
		result.Offset = 0.0;
		result.PreviousOffset = 0.0;
		result.Rotation = float3x3(1, 0, 0, 0, 1, 0, 0, 0, 1);
		result.Published = 0.0;
		result.Contact = 0.0;
		result.Normal = 0.0;

		bool listed = vertexID < VertexCount;
		if (listed && (Flags & HasVertices) != 0) {
			Vertex vertex = Vertices[FirstVertex + vertexID];
			result.Offset = vertex.Offset;
			result.PreviousOffset = (Flags & Settled) != 0 ? vertex.Offset : vertex.PreviousOffset;
			result.Published = 1.0;

			float4 q = float4((vertex.Rotation.x << 16) >> 16, vertex.Rotation.x >> 16, (vertex.Rotation.y << 16) >> 16, vertex.Rotation.y >> 16);
			float lengthSq = dot(q, q);
			if (lengthSq > 0.0) {
				q *= rsqrt(lengthSq);
				float3 q2 = q.xyz + q.xyz;
				float3 w = q.w * q2;
				float3 x = q.x * q2;
				float2 y = q.y * q2.yz;
				float z = q.z * q2.z;
				result.Rotation = float3x3(
					1.0 - (y.x + z), x.y - w.z, x.z + w.y,
					x.y + w.z, 1.0 - (x.x + z), y.y - w.x,
					x.z - w.y, y.y + w.x, 1.0 - (x.x + y.x));
			}
		} else if (listed && (Flags & Settling) != 0) {
			result.PreviousOffset = Vertices[FirstVertex + vertexID].Offset;
		}

		if (listed && (Flags & HasContacts) != 0) {
			uint contact = Contacts[FirstContact + vertexID];
			int stretch = (int)(contact << 16) >> 24;
			result.Contact.xy = float2((contact & 0xFF) / 255.0, max(stretch / 127.0, -1.0));
		}
		if (listed && (Flags & HasSurfaces) != 0) {
			uint surface = Surfaces[FirstSurface + vertexID];
			result.Contact.z = (surface >> 24) / 255.0;
			result.Normal = (int3(surface << 24, surface << 16, surface << 8) >> 24) / 127.0;
		}
		return result;
	}

	// boneRSMatrix already carries the deformation's rotation. Lighting and the depth pass must get
	// the same bits out of this, or the two passes land on different depths.
	CurvePoint GetCurvePoint(Deformation deformation, float3x3 boneRSMatrix, float4x4 viewProj)
	{
		precise float3 normal = mul(boneRSMatrix, deformation.Normal);
		precise float lengthSq = dot(normal, normal);
		normal = lengthSq > 0.0 ? normal * rsqrt(lengthSq) : 0.0;

		CurvePoint curvePoint;
		curvePoint.Normal = float4(normal, lengthSq > 0.0 ? deformation.Contact.z : 0.0);
		curvePoint.ClipNormal = mul(viewProj, float4(normal, 0.0));
		return curvePoint;
	}
#	endif  // VSHADER

#	if defined(SOFT_BODY_CURVE)
	cbuffer Tessellation : register(b0)
	{
		float2 HalfScreenSize;   // pixels
		float PixelsPerSegment;  // an edge is cut into pieces about this long
		float MaxSegments;
		float CurveStrength;  // 0 flat .. 1 fully on the curved surface
		float3 pad;
	};

	struct PatchConstants
	{
		float Edge[3] : SV_TessFactor;
		float Inside: SV_InsideTessFactor;
	};

	// Depends on the two ends only, so both triangles at an edge cut it the same way. An edge whose
	// ends may not curve stays whole: it borders a shape that is drawn flat.
	float GetEdgeSegments(float4 clipA, float4 clipB, float curveA, float curveB)
	{
		if (max(curveA, curveB) <= 0.0)
			return 1.0;
		if (min(clipA.w, clipB.w) <= 0.0)
			return MaxSegments;
		float pixels = length((clipA.xy / clipA.w - clipB.xy / clipB.w) * HalfScreenSize);
		return clamp(ceil(pixels / PixelsPerSegment), 1.0, MaxSegments);
	}

	// Whether no part of the curved patch can reach the screen. The curve moves a point along the corner
	// normals, by less than the longest edge.
	bool IsOffScreen(CurvePoint a, CurvePoint b, CurvePoint c, float4 clipA, float4 clipB, float4 clipC,
		float3 worldA, float3 worldB, float3 worldC)
	{
		// How far inside the left, bottom, right and top planes the corner nearest to each one is
		float4 inside = max(clipA.w + float4(clipA.xy, -clipA.xy), max(clipB.w + float4(clipB.xy, -clipB.xy), clipC.w + float4(clipC.xy, -clipC.xy)));
		float front = max(clipA.w, max(clipB.w, clipC.w));
		bool offScreen = false;
		// A curve can only expand the patch bounds.
		[branch] if (any(inside < 0.0) || front < 0.0) {
			float3 ab = worldB - worldA;
			float3 bc = worldC - worldB;
			float3 ca = worldA - worldC;
			float reach = CurveStrength * max(a.Normal.w, max(b.Normal.w, c.Normal.w)) * sqrt(max(dot(ab, ab), max(dot(bc, bc), dot(ca, ca))));
			float4 margin = reach * max(abs(a.ClipNormal), max(abs(b.ClipNormal), abs(c.ClipNormal)));
			offScreen = any(inside < -(margin.xyxy + margin.w)) || front < -margin.w;
		}
		return offScreen;
	}

	// All zero for a patch that is off screen, which drops it
	PatchConstants GetPatchConstants(CurvePoint a, CurvePoint b, CurvePoint c, float4 clipA, float4 clipB, float4 clipC,
		float3 worldA, float3 worldB, float3 worldC)
	{
		PatchConstants constants = (PatchConstants)0;
		[branch] if (!IsOffScreen(a, b, c, clipA, clipB, clipC, worldA, worldB, worldC)) {
			constants.Edge[0] = GetEdgeSegments(clipB, clipC, b.Normal.w, c.Normal.w);
			constants.Edge[1] = GetEdgeSegments(clipC, clipA, c.Normal.w, a.Normal.w);
			constants.Edge[2] = GetEdgeSegments(clipA, clipB, a.Normal.w, b.Normal.w);
			constants.Inside = max(constants.Edge[0], max(constants.Edge[1], constants.Edge[2]));
		}
		return constants;
	}

#		define SOFT_BODY_BLEND(member) vsout.member = uvw.x * patch[0].member + uvw.y * patch[1].member + uvw.z * patch[2].member

	struct Bulge
	{
		float4 Clip;
		float3 World;
	};

	// Phong tessellation: the point on the flat triangle is pulled toward its projections onto the
	// three corners' tangent planes. How far it moves along each corner's normal, with the corners at
	// positionA, positionB and positionC.
	float3 GetAlong(CurvePoint a, CurvePoint b, CurvePoint c, float3 positionA, float3 positionB, float3 positionC, float3 uvw)
	{
		precise float3 onTriangle = uvw.x * positionA + uvw.y * positionB + uvw.z * positionC;
		precise float strength = CurveStrength * (uvw.x * a.Normal.w + uvw.y * b.Normal.w + uvw.z * c.Normal.w);
		precise float3 along = -strength * uvw * float3(dot(onTriangle - positionA, a.Normal.xyz), dot(onTriangle - positionB, b.Normal.xyz), dot(onTriangle - positionC, c.Normal.xyz));
		return along;
	}

	// How far the curve moves the point, in world and in clip space
	Bulge GetBulge(CurvePoint a, CurvePoint b, CurvePoint c, float3 worldA, float3 worldB, float3 worldC, float3 uvw)
	{
		precise float3 along = GetAlong(a, b, c, worldA, worldB, worldC, uvw);

		Bulge bulge;
		bulge.World = along.x * a.Normal.xyz + along.y * b.Normal.xyz + along.z * c.Normal.xyz;
		bulge.Clip = along.x * a.ClipNormal + along.y * b.ClipNormal + along.z * c.ClipNormal;
		return bulge;
	}

	// How far the curve moved the point in the previous frame, in world space, from the corners' previous
	// positions. The corners' previous normals are not known, so this frame's stand in for them.
	float3 GetPreviousBulge(CurvePoint a, CurvePoint b, CurvePoint c, float3 previousA, float3 previousB, float3 previousC, float3 uvw)
	{
		float3 along = GetAlong(a, b, c, previousA, previousB, previousC, uvw);
		return along.x * a.Normal.xyz + along.y * b.Normal.xyz + along.z * c.Normal.xyz;
	}
#	endif  // SOFT_BODY_CURVE

#	if defined(PSHADER)
	// Shades skin by what the plugin says presses on it. contact.xyz as in the vertex stage; w is 1 on a
	// shape the plugin publishes. skin: 0 .. 1, how much of the pixel is skin. The debug views show every
	// published shape.
	void ShadeContact(inout float3 baseColor, float4 contact, float skin)
	{
		if (contact.w < 0.5)
			return;

		uint view = SharedData::softBodySettings.DebugView;
		if (view == 1)
			baseColor = float3(contact.x, 0.05, 0.05);
		else if (view == 2)
			baseColor = float3(max(contact.y, 0.0), 0.05, max(-contact.y, 0.0));
		else if (view == 3)
			baseColor = contact.z;
		if (view != 0)
			return;

		// Pressing pushes the blood out of skin: paler and less saturated
		float pale = Color::RGBToLuminance(baseColor);
		baseColor = lerp(baseColor, lerp(baseColor, pale, 0.6) * 1.15, contact.x * skin * SharedData::softBodySettings.PressureBlanch);
	}
#	endif  // PSHADER
}
#endif  // SKINNED

#endif  // __SOFT_BODY_HLSLI__
