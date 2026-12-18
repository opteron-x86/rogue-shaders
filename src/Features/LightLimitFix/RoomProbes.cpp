#include "Features/DynamicCubemaps.h"
#include "Features/LightLimitFix.h"
#include "State.h"
#include "Utils/Game.h"

#include <RE/B/BSMultiBoundAABB.h>
#include <RE/B/BSMultiBoundOBB.h>
#include <RE/B/BSMultiBoundRoom.h>
#include <RE/B/BSPortalGraph.h>

namespace
{
	using RoomBox = LightLimitFix::RoomBox;
	constexpr uint32_t kRoomProbeScanInterval = 15;

	bool ReadBounds(RE::BSMultiBoundRoom& a_node, RoomBox& a_room)
	{
		const auto& bound = a_node.GetRuntimeData().multiBound;
		if (!bound || !bound->data)
			return false;
		auto* shape = bound->data.get();
		const auto type = shape->GetType();
		if (type != 1 && type != 2)
			return false;
		const auto* box = static_cast<RE::BSMultiBoundAABB*>(shape);
		const float size[3]{ box->size.x, box->size.y, box->size.z };
		for (float extent : size) {
			if (!std::isfinite(extent) || extent < 4.0f || extent > 131072.0f)
				return false;
		}
		a_room.center = box->center;
		if (!std::isfinite(a_room.center.SqrLength()) || !shape->GetWithinPoint(a_room.center))
			return false;
		const RE::NiMatrix3 rotation = type == 2 ? static_cast<RE::BSMultiBoundOBB*>(shape)->rotation : RE::NiMatrix3{};
		// Validate the transform against the engine's own containment test. This also handles
		// transposed OBB bases and bounds expressed as full dimensions instead of half extents.
		for (int transpose = 0; transpose < (type == 2 ? 2 : 1); ++transpose) {
			for (float scale : { 1.0f, 0.5f }) {
				bool valid = true;
				for (int i = 0; i < 3; ++i) {
					const auto& m = rotation.entry;
					auto axis = transpose ? RE::NiPoint3{ m[i][0], m[i][1], m[i][2] } : RE::NiPoint3{ m[0][i], m[1][i], m[2][i] };
					const float extent = size[i] * scale;
					if (!(std::abs(axis.SqrLength() - 1.0f) < 0.01f) ||
						!shape->GetWithinPoint(a_room.center + axis * (0.98f * extent)) ||
						shape->GetWithinPoint(a_room.center + axis * (1.02f * extent))) {
						valid = false;
						break;
					}
					axis.Unitize();
					a_room.axes[i] = axis;
					a_room.invExtents[i] = 1.0f / extent;
				}
				if (valid)
					return true;
			}
		}
		return false;
	}

	void GetRooms(std::vector<RoomBox>& a_probes)
	{
		a_probes.clear();
		const auto* sm = globals::game::smState;
		auto* scene = sm ? sm->shadowSceneNode[0] : nullptr;
		const auto* graph = scene ? scene->GetRuntimeData().portalGraph : nullptr;
		if (!graph)
			return;
		a_probes.reserve(graph->rooms.size());
		for (const auto& node : graph->rooms) {
			RoomBox room{};
			if (node && ReadBounds(*node, room))
				a_probes.push_back(room);
		}
	}
}

uint32_t LightLimitFix::GetActiveRoomProbes(RoomProbes& a_out) const
{
	std::scoped_lock lock(probeMutex);
	std::copy_n(activeRoomProbes.begin(), activeProbeCount, a_out.begin());
	return activeProbeCount;
}

void LightLimitFix::RefreshRoomProbes()
{
	const auto& cubes = globals::features::dynamicCubemaps;
	const auto* tes = RE::TES::GetSingleton();
	const auto* cell = tes ? tes->interiorCell : nullptr;
	if (!cell || !cubes.loaded || !cubes.settings.EnableParallaxCorrectedCubemaps ||
		cubes.settings.ParallaxCorrectionStrength <= 0.f || globals::state->isLoadingMenuOpen) {
		if (probeCell) {
			probeCell = 0;
			probeRooms.clear();
			std::scoped_lock lock(probeMutex);
			activeProbeCount = 0;
		}
		return;
	}

	const auto frame = globals::state->frameCount;
	if (cell->GetFormID() != probeCell || frame - probeScanFrame >= kRoomProbeScanInterval) {
		GetRooms(probeRooms);
		probeCell = cell->GetFormID();
		probeScanFrame = frame;
	}

	const auto eye = Util::GetEyePosition();
	RoomProbes nearest{};
	const auto end = std::partial_sort_copy(probeRooms.begin(), probeRooms.end(), nearest.begin(), nearest.end(),
		[&eye](const RoomBox& a, const RoomBox& b) {
			return a.center.GetSquaredDistance(eye) < b.center.GetSquaredDistance(eye);
		});
	std::scoped_lock lock(probeMutex);
	activeProbeCount = static_cast<uint32_t>(end - nearest.begin());
	activeRoomProbes = nearest;
}
