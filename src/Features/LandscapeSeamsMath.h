#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <unordered_set>
#include <vector>

namespace LandscapeSeamsMath
{
	inline constexpr uint32_t GridSize = 17;
	inline constexpr int GridMax = GridSize - 1;
	inline constexpr uint32_t GridVertices = GridSize * GridSize;
	inline constexpr uint32_t PerimeterVertices = GridMax * 4;
	inline constexpr uint32_t EngineLayers = 6;
	inline constexpr uint32_t MaxExtraLayers = 4;
	inline constexpr uint32_t MaxLayers = EngineLayers + MaxExtraLayers;
	inline constexpr uint32_t MaxBlendRadius = 8;
	inline constexpr float QuadSize = 2048.0f;
	inline constexpr uint32_t FlagValid = 1u << 31;

	/// Pack one extra layer into the four bit groups shared with the shader.
	constexpr uint32_t LayerFlags(uint32_t a_extra, bool a_pbr, bool a_displacement, bool a_glint, bool a_parallax)
	{
		const uint32_t flags = (a_pbr ? 1u : 0u) | (a_displacement ? 1u << 4 : 0u) |
		                       (a_glint ? 1u << 8 : 0u) | (a_parallax ? 1u << 12 : 0u);
		return flags << a_extra;
	}

	inline constexpr size_t MaxTextures = 9 * EngineLayers;

	struct QuadKey
	{
		uint32_t worldSpace = 0;
		int32_t x = 0;
		int32_t y = 0;

		bool operator==(const QuadKey&) const = default;

		/// Return a neighbour in the same worldspace.
		QuadKey Offset(int a_dx, int a_dy) const { return { worldSpace, x + a_dx, y + a_dy }; }
	};

	struct QuadKeyHash
	{
		size_t operator()(const QuadKey& a_key) const noexcept
		{
			uint64_t hash = a_key.worldSpace;
			hash = hash * 0x9E3779B97F4A7C15ull + static_cast<uint32_t>(a_key.x);
			hash = hash * 0x9E3779B97F4A7C15ull + static_cast<uint32_t>(a_key.y);
			return static_cast<size_t>(hash ^ (hash >> 32));
		}
	};

	inline constexpr size_t FrameBudget = 12;
	inline constexpr size_t SelectionBudget = 24;
	using DirtySet = std::unordered_set<QuadKey, QuadKeyHash>;

	/// One ring can change its extras. The next ring can change its restricted weights.
	template <class Mark>
	void MarkAffected(QuadKey a_key, Mark a_mark)
	{
		for (int dy = -2; dy <= 2; ++dy)
			for (int dx = -2; dx <= 2; ++dx)
				a_mark(a_key.Offset(dx, dy), std::abs(dx) <= 1 && std::abs(dy) <= 1);
	}

	/// Leave keys pending until their resources have actually been rebuilt.
	inline void Nearest(const DirtySet& a_pending, uint32_t a_world, float a_x, float a_y, std::vector<QuadKey>& a_batch)
	{
		a_batch.assign(a_pending.begin(), a_pending.end());
		const auto distance = [&](QuadKey a_key) {
			const float dx = (static_cast<float>(a_key.x) + 0.5f) * QuadSize - a_x;
			const float dy = (static_cast<float>(a_key.y) + 0.5f) * QuadSize - a_y;
			return dx * dx + dy * dy;
		};
		const size_t count = std::min(FrameBudget, a_batch.size());
		std::partial_sort(a_batch.begin(), a_batch.begin() + count, a_batch.end(),
			[&](QuadKey a_left, QuadKey a_right) {
				// Old geometry can outlive a world transition.
				if ((a_left.worldSpace == a_world) != (a_right.worldSpace == a_world))
					return a_left.worldSpace == a_world;
				return distance(a_left) < distance(a_right);
			});
		a_batch.resize(count);
	}

	/// Prepare the entire first ring before finishing a key. If the selection
	/// budget runs out, keep the partial work and resume on the next frame.
	template <class NeedsSelection, class PrepareOne, class FinishOne>
	void Drain(DirtySet& a_pending, uint32_t a_world, float a_x, float a_y, std::vector<QuadKey>& a_batch,
		NeedsSelection a_needsSelection, PrepareOne a_prepare, FinishOne a_finish)
	{
		Nearest(a_pending, a_world, a_x, a_y, a_batch);
		size_t remaining = SelectionBudget;
		size_t completed = 0;
		for (const auto& key : a_batch) {
			for (int dy = -1; dy <= 1; ++dy) {
				for (int dx = -1; dx <= 1; ++dx) {
					const auto neighbour = key.Offset(dx, dy);
					if (!a_needsSelection(neighbour))
						continue;
					if (!remaining) {
						a_batch.resize(completed);
						return;
					}
					a_prepare(neighbour);
					--remaining;
				}
			}
			a_finish(key, completed++);
			a_pending.erase(key);
		}
	}

	constexpr int PerimeterIndex(int a_x, int a_y)
	{
		if (a_y == 0)
			return a_x;
		if (a_y == GridMax)
			return 17 + a_x;
		return a_x == 0 ? 33 + a_y : 48 + a_y;
	}

	constexpr int VertexIndex(int a_x, int a_y) { return a_y * static_cast<int>(GridSize) + a_x; }

	using WeightGrid = std::array<std::array<uint8_t, GridVertices>, EngineLayers>;
	using Border = std::array<std::array<uint8_t, PerimeterVertices>, EngineLayers>;
	using Weights = std::array<std::array<uint8_t, GridVertices>, MaxLayers>;
	using Field = std::array<float, GridVertices>;
	using Deltas = std::array<float, PerimeterVertices>;

	// LTEX identity determines slot equality, even if two records share a TXST.
	struct Texture
	{
		uint32_t id = 0;
		uint32_t setID = 0;
		uint8_t specular = 0;
		bool snow = false;

		bool operator==(const Texture& a_other) const { return id == a_other.id; }
	};

	struct Edge
	{
		std::array<Texture, EngineLayers> slots{};
		Border border{};
	};

	struct Selection
	{
		bool active = false;
		uint32_t extraCount = 0;
		std::array<Texture, MaxLayers> renderable{};
	};

	// Neighbours are indexed in row-major order from (-1,-1) to (1,1).
	// An unloaded neighbour contributes its border but imposes no slot restrictions.
	struct Neighbourhood
	{
		std::array<const Edge*, 9> edges{};
		std::array<const Selection*, 9> live{};
	};

	struct Vertex
	{
		std::array<float, MaxTextures> sum{};
		std::array<float, EngineLayers> own{};
		uint32_t sharers = 0;
	};

	// Retain the ordered sums, including duplicate-slot rounding, between passes.
	struct Plan
	{
		std::array<Vertex, PerimeterVertices> vertices{};
		std::array<Texture, MaxTextures> textures{};
		std::array<int, MaxTextures> layerOf{};
		std::array<int, EngineLayers> slotTexture{};
		std::array<float, GridSize> falloff{};
		size_t count = 0;
		size_t ownCount = 0;
		Selection selection;

		/// At most six distinct textures per quad in a 3x3 neighbourhood.
		size_t FindOrAdd(Texture a_texture)
		{
			for (size_t i = 0; i < count; ++i)
				if (textures[i] == a_texture)
					return i;
			textures[count] = a_texture;
			return count++;
		}
	};

	struct Scratch
	{
		std::array<Deltas, MaxTextures> delta;
		std::array<Field, MaxLayers> fields;
	};

	// Reassociation under /fp:fast can move tied scores or a normalized
	// weight across a half-byte rounding boundary.
#if defined(_MSC_VER) || defined(__clang__)
#	pragma float_control(precise, on, push)
#elif defined(__GNUC__)
#	pragma GCC push_options
#	pragma GCC optimize("no-fast-math", "fp-contract=off")
#endif

	/// Evaluate one texture in the same vertex and arithmetic order for both passes.
	template <class Store>
	void Evaluate(const Deltas& a_delta, const std::array<float, GridSize>& a_falloff, Store a_store)
	{
		const float corner00 = a_delta[PerimeterIndex(0, 0)];
		const float corner10 = a_delta[PerimeterIndex(GridMax, 0)];
		const float corner01 = a_delta[PerimeterIndex(0, GridMax)];
		const float corner11 = a_delta[PerimeterIndex(GridMax, GridMax)];
		for (int y = 0; y <= GridMax; ++y) {
			const float fy0 = a_falloff[y];
			const float fy1 = a_falloff[GridMax - y];
			const float west = a_delta[PerimeterIndex(0, y)];
			const float east = a_delta[PerimeterIndex(GridMax, y)];
			for (int x = 0; x <= GridMax; ++x) {
				const float fx0 = a_falloff[x];
				const float fx1 = a_falloff[GridMax - x];
				float value = fx0 * west + fx1 * east + fy0 * a_delta[PerimeterIndex(x, 0)] + fy1 * a_delta[PerimeterIndex(x, GridMax)];
				value -= fx0 * fy0 * corner00 + fx1 * fy0 * corner10 + fx0 * fy1 * corner01 + fx1 * fy1 * corner11;
				a_store(VertexIndex(x, y), value);
			}
		}
	}

	/// Gather each border once. Only foreign textures need an unrestricted score.
	template <class Eligible>
	void Prepare(const Neighbourhood& a_neighbours, uint32_t a_radius, uint32_t a_limit, Eligible a_eligible, Plan& a_plan, Scratch& a_scratch)
	{
		const auto& center = *a_neighbours.edges[4];
		a_plan.count = 0;
		a_plan.layerOf.fill(-1);
		a_plan.slotTexture.fill(-1);
		auto& selection = a_plan.selection;
		selection = {};
		std::copy(center.slots.begin(), center.slots.end(), selection.renderable.begin());
		for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
			if (!center.slots[slot].id)
				continue;
			const auto index = a_plan.FindOrAdd(center.slots[slot]);
			a_plan.slotTexture[slot] = static_cast<int>(index);
			if (a_plan.layerOf[index] < 0)
				a_plan.layerOf[index] = static_cast<int>(slot);
		}
		a_plan.ownCount = a_plan.count;

		float maxDelta = 0.0f;
		a_scratch.delta = {};
		for (int y = 0; y <= GridMax; ++y) {
			for (int x = 0; x <= GridMax; ++x) {
				if (x != 0 && x != GridMax && y != 0 && y != GridMax)
					continue;
				const int perimeter = PerimeterIndex(x, y);
				auto& vertex = a_plan.vertices[perimeter];
				vertex = {};
				float total = 0.0f;
				for (uint32_t slot = 0; slot < EngineLayers; ++slot)
					if (a_plan.slotTexture[slot] >= 0)
						total += center.border[slot][perimeter];
				if (total <= 0.0f)
					continue;
				for (uint32_t slot = 0; slot < EngineLayers; ++slot)
					if (a_plan.slotTexture[slot] >= 0)
						vertex.own[a_plan.slotTexture[slot]] += center.border[slot][perimeter] / total;
				std::copy_n(vertex.own.begin(), a_plan.ownCount, vertex.sum.begin());

				int sharing = 1;
				for (int dy = y == 0 ? -1 : 0; dy <= (y == GridMax ? 1 : 0); ++dy) {
					for (int dx = x == 0 ? -1 : 0; dx <= (x == GridMax ? 1 : 0); ++dx) {
						const int n = 4 + dy * 3 + dx;
						const auto* edge = a_neighbours.edges[n];
						if (n == 4 || !edge)
							continue;
						const int other = PerimeterIndex(dx == 0 ? x : GridMax - x, dy == 0 ? y : GridMax - y);
						float otherTotal = 0.0f;
						for (uint32_t slot = 0; slot < EngineLayers; ++slot)
							if (edge->slots[slot].id)
								otherTotal += edge->border[slot][other];
						if (otherTotal <= 0.0f)
							continue;
						std::array<float, MaxTextures> contribution{};
						for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
							const auto weight = edge->border[slot][other];
							if (edge->slots[slot].id && weight)
								contribution[a_plan.FindOrAdd(edge->slots[slot])] += weight / otherTotal;
						}
						for (size_t i = 0; i < a_plan.count; ++i)
							vertex.sum[i] += contribution[i];
						++sharing;
						vertex.sharers |= 1u << n;
					}
				}
				const float inverse = 1.0f / static_cast<float>(sharing);
				for (size_t i = 0; i < a_plan.count; ++i) {
					const float delta = vertex.sum[i] * inverse - (i < a_plan.ownCount ? vertex.own[i] : 0.0f);
					a_scratch.delta[i][perimeter] = delta;
					maxDelta = std::max(maxDelta, std::abs(delta));
				}
			}
		}
		if (maxDelta < 6.0f / 255.0f)
			return;
		selection.active = true;
		const float radius = static_cast<float>(std::clamp(a_radius, 1u, MaxBlendRadius));
		for (int distance = 0; distance <= GridMax; ++distance) {
			const float t = std::min(1.0f, static_cast<float>(distance) / radius);
			a_plan.falloff[distance] = 1.0f - t * t * (3.0f - 2.0f * t);
		}
		if (!a_limit)
			return;

		std::array<float, MaxTextures> scores{};
		std::array<int, MaxTextures> candidates{};
		size_t count = 0;
		for (size_t i = a_plan.ownCount; i < a_plan.count; ++i) {
			float peak = 0.0f;
			Evaluate(a_scratch.delta[i], a_plan.falloff, [&](int, float a_value) {
				const float value = std::max(0.0f, a_value);
				scores[i] += value;
				peak = std::max(peak, value);
			});
			if (peak >= 4.0f / 255.0f && a_eligible(a_plan.textures[i]))
				candidates[count++] = static_cast<int>(i);
		}
		std::sort(candidates.begin(), candidates.begin() + count, [&](int a_left, int a_right) { return scores[a_left] > scores[a_right]; });
		selection.extraCount = std::min({ a_limit, MaxExtraLayers, static_cast<uint32_t>(count) });
		for (uint32_t i = 0; i < selection.extraCount; ++i) {
			a_plan.layerOf[candidates[i]] = static_cast<int>(EngineLayers + i);
			selection.renderable[EngineLayers + i] = a_plan.textures[candidates[i]];
		}
	}

	/// Use only selected layers, preserving discovery order for both reductions.
	inline void Finish(const Plan& a_plan, const Neighbourhood& a_neighbours, const WeightGrid& a_grid, Scratch& a_scratch, Weights& a_weights)
	{
		a_weights = {};
		if (!a_plan.selection.active)
			return;

		std::array<size_t, MaxLayers> selected{};
		std::array<uint32_t, MaxLayers> blocked{};
		size_t count = 0;
		for (size_t i = 0; i < a_plan.count; ++i) {
			if (a_plan.layerOf[i] < 0)
				continue;
			selected[count] = i;
			for (size_t n = 0; n < a_neighbours.live.size(); ++n) {
				if (n == 4 || !a_neighbours.live[n])
					continue;
				const auto& slots = a_neighbours.live[n]->renderable;
				if (std::find(slots.begin(), slots.end(), a_plan.textures[i]) == slots.end())
					blocked[count] |= 1u << n;
			}
			++count;
		}

		for (uint32_t p = 0; p < PerimeterVertices; ++p) {
			const auto& vertex = a_plan.vertices[p];
			float allowedTotal = 0.0f;
			for (size_t j = 0; j < count; ++j)
				if (!(blocked[j] & vertex.sharers))
					allowedTotal += vertex.sum[selected[j]];
			const float inverse = 1.0f / static_cast<float>(1 + std::popcount(vertex.sharers));
			for (size_t j = 0; j < count; ++j) {
				const auto i = selected[j];
				const float target = allowedTotal > 0.0f ? ((blocked[j] & vertex.sharers) ? 0.0f : vertex.sum[i] / allowedTotal) : vertex.sum[i] * inverse;
				a_scratch.delta[j][p] = target - (i < a_plan.ownCount ? vertex.own[i] : 0.0f);
			}
		}

		auto& fields = a_scratch.fields;
		for (uint32_t v = 0; v < GridVertices; ++v) {
			std::array<float, EngineLayers> raw{};
			float total = 0.0f;
			for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
				const int index = a_plan.slotTexture[slot];
				if (index >= 0) {
					total += a_grid[slot][v];
					raw[index] += a_grid[slot][v];
				}
			}
			for (size_t j = 0; j < a_plan.ownCount; ++j)
				fields[j][v] = total > 0.0f ? raw[j] / total : 0.0f;
		}
		for (size_t j = 0; j < count; ++j) {
			Evaluate(a_scratch.delta[j], a_plan.falloff, [&](int a_vertex, float a_value) {
				const float raw = j < a_plan.ownCount ? fields[j][a_vertex] : 0.0f;
				fields[j][a_vertex] = std::max(0.0f, raw + a_value);
			});
		}
		for (uint32_t v = 0; v < GridVertices; ++v) {
			float total = 0.0f;
			for (size_t j = 0; j < count; ++j)
				total += fields[j][v];
			if (total <= 0.0f) {
				a_weights[0][v] = 255;
				continue;
			}
			for (size_t j = 0; j < count; ++j)
				a_weights[a_plan.layerOf[selected[j]]][v] = static_cast<uint8_t>(std::lround(fields[j][v] / total * 255.0f));
		}
	}

#if defined(_MSC_VER) || defined(__clang__)
#	pragma float_control(pop)
#elif defined(__GNUC__)
#	pragma GCC pop_options
#endif
}
