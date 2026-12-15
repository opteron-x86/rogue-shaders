// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I src tests/LandscapeSeams.cpp -o /tmp/test_seams
#include "Features/LandscapeSeamsMath.h"

#include <cassert>
#include <iostream>
#include <random>

namespace
{
	using namespace LandscapeSeamsMath;

	// Independent transcription of the original Heal(false), including its
	// unrestricted selection pass. Fixture IDs stand in for LTEX pointers.
	constexpr size_t MaxFieldTextures = 56;
	constexpr float MinDelta = 6.0f / 255.0f;
	constexpr float MinLayerWeight = 4.0f / 255.0f;

	bool IsPBR(Texture a_texture) { return a_texture.setID % 3 == 0; }

	struct ReferenceResult
	{
		bool active = false;
		bool pbr = false;
		uint32_t extraCount = 0;
		std::array<Texture, MaxExtraLayers> extras{};
		Weights weights{};
		std::array<Field, MaxLayers> fields{};
	};

	constexpr int RefPerimeter(int a_x, int a_y)
	{
		if (a_y == 0)
			return a_x;
		if (a_y == GridMax)
			return 17 + a_x;
		if (a_x == 0)
			return 33 + a_y;
		return 48 + a_y;
	}

	constexpr int RefVertex(int a_x, int a_y)
	{
		return a_y * static_cast<int>(GridSize) + a_x;
	}

	struct FieldTexture
	{
		Texture texture{};
		int slot = -1;
		std::array<float, PerimeterVertices> delta{};
	};

	struct FieldTextures
	{
		std::array<FieldTexture, MaxFieldTextures> entries;
		size_t count = 0;

		int FindOrAdd(Texture a_texture)
		{
			for (size_t i = 0; i < count; ++i) {
				if (entries[i].texture == a_texture)
					return static_cast<int>(i);
			}
			if (count == MaxFieldTextures)
				return -1;
			entries[count].texture = a_texture;
			return static_cast<int>(count++);
		}
	};

	// Keep the reference at standard C++ floating-point semantics even when
	// stress-testing the production header with release fast-math flags.
#if defined(_MSC_VER) || defined(__clang__)
#	pragma float_control(precise, on, push)
#elif defined(__GNUC__)
#	pragma GCC push_options
#	pragma GCC optimize("no-fast-math", "fp-contract=off")
#endif

	void Reference(const Neighbourhood& neighbours, const WeightGrid& grid, uint32_t blendRadius, uint32_t extraLayers, ReferenceResult& a_out)
	{
		a_out.active = false;
		a_out.extraCount = 0;

		const auto& a_quad = *neighbours.edges[4];

		FieldTextures textures;
		std::array<int, EngineLayers> slotTexture{};
		for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
			slotTexture[slot] = -1;
			if (!a_quad.slots[slot].id)
				continue;
			const int index = textures.FindOrAdd(a_quad.slots[slot]);
			slotTexture[slot] = index;
			if (index >= 0 && textures.entries[index].slot < 0)
				textures.entries[index].slot = static_cast<int>(slot);
		}

		std::array<int, MaxFieldTextures> layerOf{};
		layerOf.fill(-1);

		const auto computeDeltas = [&](bool a_restrict) {
			float maxDelta = 0.0f;
			for (int y = 0; y <= GridMax; ++y) {
				for (int x = 0; x <= GridMax; ++x) {
					if (x != 0 && x != GridMax && y != 0 && y != GridMax)
						continue;

					const int perimeter = RefPerimeter(x, y);
					const int vertex = RefVertex(x, y);

					std::array<float, MaxFieldTextures> own{};
					std::array<float, MaxFieldTextures> sum{};
					std::array<const Selection*, 3> sharers{};
					uint32_t sharerCount = 0;

					float ownTotal = 0.0f;
					for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
						if (slotTexture[slot] >= 0)
							ownTotal += grid[slot][vertex];
					}
					if (ownTotal <= 0.0f)
						continue;
					for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
						if (slotTexture[slot] >= 0)
							own[slotTexture[slot]] += grid[slot][vertex] / ownTotal;
					}
					sum = own;

					int sharing = 1;
					const int dxMin = x == 0 ? -1 : 0;
					const int dxMax = x == GridMax ? 1 : 0;
					const int dyMin = y == 0 ? -1 : 0;
					const int dyMax = y == GridMax ? 1 : 0;
					for (int dy = dyMin; dy <= dyMax; ++dy) {
						for (int dx = dxMin; dx <= dxMax; ++dx) {
							if (dx == 0 && dy == 0)
								continue;

							const int n = (dy + 1) * 3 + (dx + 1);
							if (!neighbours.edges[n])
								continue;
							const auto& neighbour = *neighbours.edges[n];

							const int neighbourX = dx < 0 ? GridMax : (dx > 0 ? 0 : x);
							const int neighbourY = dy < 0 ? GridMax : (dy > 0 ? 0 : y);
							const int neighbourPerimeter = RefPerimeter(neighbourX, neighbourY);

							float neighbourTotal = 0.0f;
							for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
								if (neighbour.slots[slot].id)
									neighbourTotal += neighbour.border[slot][neighbourPerimeter];
							}
							if (neighbourTotal <= 0.0f)
								continue;

							bool complete = true;
							std::array<float, MaxFieldTextures> contribution{};
							for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
								const auto weight = neighbour.border[slot][neighbourPerimeter];
								if (!neighbour.slots[slot].id || weight == 0)
									continue;
								const int index = textures.FindOrAdd(neighbour.slots[slot]);
								if (index < 0) {
									complete = false;
									break;
								}
								contribution[index] += weight / neighbourTotal;
							}
							if (!complete)
								continue;

							for (size_t i = 0; i < textures.count; ++i) {
								sum[i] += contribution[i];
							}
							++sharing;
							if (neighbours.live[n])
								sharers[sharerCount++] = neighbours.live[n];
						}
					}

					std::array<bool, MaxFieldTextures> allowed{};
					float allowedTotal = 0.0f;
					if (a_restrict) {
						for (size_t i = 0; i < textures.count; ++i) {
							allowed[i] = layerOf[i] >= 0;
							for (uint32_t sharer = 0; sharer < sharerCount && allowed[i]; ++sharer) {
								const auto& renderable = sharers[sharer]->renderable;
								allowed[i] = std::find(renderable.begin(), renderable.end(), textures.entries[i].texture) != renderable.end();
							}
							if (allowed[i])
								allowedTotal += sum[i];
						}
					}

					const float inverse = 1.0f / static_cast<float>(sharing);
					for (size_t i = 0; i < textures.count; ++i) {
						const float target = allowedTotal > 0.0f ? (allowed[i] ? sum[i] / allowedTotal : 0.0f) : sum[i] * inverse;
						const float delta = target - own[i];
						textures.entries[i].delta[perimeter] = delta;
						maxDelta = std::max(maxDelta, std::abs(delta));
					}
				}
			}
			return maxDelta;
		};

		if (computeDeltas(false) < MinDelta)
			return;

		const float radius = static_cast<float>(std::clamp(blendRadius, 1u, MaxBlendRadius));
		std::array<float, GridSize> falloff{};
		for (int distance = 0; distance <= GridMax; ++distance) {
			const float t = std::min(1.0f, static_cast<float>(distance) / radius);
			falloff[distance] = 1.0f - t * t * (3.0f - 2.0f * t);
		}

		std::vector<std::array<float, GridVertices>> fields(textures.count);
		std::array<float, MaxFieldTextures> fieldSum{};
		std::array<float, MaxFieldTextures> fieldMax{};

		const auto buildFields = [&] {
			fieldSum.fill(0.0f);
			fieldMax.fill(0.0f);
			for (size_t i = 0; i < textures.count; ++i) {
				const auto& delta = textures.entries[i].delta;
				const float corner00 = delta[RefPerimeter(0, 0)];
				const float corner10 = delta[RefPerimeter(GridMax, 0)];
				const float corner01 = delta[RefPerimeter(0, GridMax)];
				const float corner11 = delta[RefPerimeter(GridMax, GridMax)];

				auto& field = fields[i];
				for (int y = 0; y <= GridMax; ++y) {
					const float fy0 = falloff[y];
					const float fy1 = falloff[GridMax - y];
					const float west = delta[RefPerimeter(0, y)];
					const float east = delta[RefPerimeter(GridMax, y)];
					for (int x = 0; x <= GridMax; ++x) {
						const float fx0 = falloff[x];
						const float fx1 = falloff[GridMax - x];
						const int vertex = RefVertex(x, y);

						float raw = 0.0f;
						float rawTotal = 0.0f;
						for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
							if (slotTexture[slot] < 0)
								continue;
							rawTotal += grid[slot][vertex];
							if (slotTexture[slot] == static_cast<int>(i))
								raw += grid[slot][vertex];
						}
						raw = rawTotal > 0.0f ? raw / rawTotal : 0.0f;

						float value = fx0 * west + fx1 * east + fy0 * delta[RefPerimeter(x, 0)] + fy1 * delta[RefPerimeter(x, GridMax)];
						value -= fx0 * fy0 * corner00 + fx1 * fy0 * corner10 + fx0 * fy1 * corner01 + fx1 * fy1 * corner11;
						value = std::max(0.0f, raw + value);

						field[vertex] = value;
						fieldSum[i] += value;
						fieldMax[i] = std::max(fieldMax[i], value);
					}
				}
			}
		};
		buildFields();

		std::array<int, MaxFieldTextures> candidates{};
		size_t candidateCount = 0;
		for (size_t i = 0; i < textures.count; ++i) {
			const auto& entry = textures.entries[i];
			if (entry.slot >= 0) {
				layerOf[i] = entry.slot;
			} else if (fieldMax[i] >= MinLayerWeight && entry.texture.setID) {
				if (!a_out.pbr && IsPBR(entry.texture))
					continue;
				candidates[candidateCount++] = static_cast<int>(i);
			}
		}
		std::sort(candidates.begin(), candidates.begin() + candidateCount, [&](int a_left, int a_right) { return fieldSum[a_left] > fieldSum[a_right]; });

		const uint32_t allowedExtras = std::min(extraLayers, MaxExtraLayers);
		for (size_t i = 0; i < candidateCount && a_out.extraCount < allowedExtras; ++i) {
			layerOf[candidates[i]] = static_cast<int>(EngineLayers + a_out.extraCount);
			a_out.extras[a_out.extraCount++] = textures.entries[candidates[i]].texture;
		}

		computeDeltas(true);
		buildFields();

		for (size_t i = 0; i < textures.count; ++i)
			if (layerOf[i] >= 0)
				a_out.fields[layerOf[i]] = fields[i];

		for (auto& layer : a_out.weights) {
			layer.fill(0);
		}

		for (uint32_t vertex = 0; vertex < GridVertices; ++vertex) {
			float total = 0.0f;
			for (size_t i = 0; i < textures.count; ++i) {
				if (layerOf[i] >= 0)
					total += fields[i][vertex];
			}
			if (total <= 0.0f) {
				a_out.weights[0][vertex] = 255;
				continue;
			}
			for (size_t i = 0; i < textures.count; ++i) {
				if (layerOf[i] >= 0)
					a_out.weights[layerOf[i]][vertex] = static_cast<uint8_t>(std::lround(fields[i][vertex] / total * 255.0f));
			}
		}

		a_out.active = true;
	}

#if defined(_MSC_VER) || defined(__clang__)
#	pragma float_control(pop)
#elif defined(__GNUC__)
#	pragma GCC pop_options
#endif

	Texture MakeTexture(uint32_t id)
	{
		return { id, id % 11 ? (id + 1) / 2 : 0, static_cast<uint8_t>(id), id % 2 != 0 };
	}

	void CheckFlags(const ReferenceResult& reference, const Selection& selection)
	{
		uint32_t expected = reference.active ? 1u << 31 : 0;
		uint32_t actual = selection.active ? FlagValid : 0;
		for (uint32_t i = 0; i < reference.extraCount; ++i) {
			const auto texture = reference.extras[i];
			const bool displacement = (texture.id & 1) != 0;
			const bool glint = (texture.id & 2) != 0;
			if (reference.pbr && IsPBR(texture)) {
				expected |= 1u << i;
				if (displacement)
					expected |= 1u << (4 + i);
				if (glint)
					expected |= 1u << (8 + i);
			} else if (!reference.pbr && displacement) {
				expected |= 1u << (12 + i);
			}
			const bool pbr = reference.pbr && IsPBR(selection.renderable[EngineLayers + i]);
			actual |= LayerFlags(i, pbr, pbr && displacement, pbr && glint, !reference.pbr && displacement);
		}
		assert(expected == actual);
	}

	// Sample the original three-slice shader and the active-slice path at
	// identical points. Cell 15 uses vertex 16 even at the clamped upper edge.
	float Sample(const Weights& weights, uint32_t layer, float gx, float gy)
	{
		gx = std::clamp(gx, 0.0f, 16.0f);
		gy = std::clamp(gy, 0.0f, 16.0f);
		const int x = std::min(15, static_cast<int>(gx));
		const int y = std::min(15, static_cast<int>(gy));
		assert(x == std::min(15.0f, std::floor(gx)));
		assert(y == std::min(15.0f, std::floor(gy)));
		const float u = gx - x;
		const float v = gy - y;
		std::array<float, 4> corners;
		if (((x ^ y) & 1) == 0)
			corners = u >= v ? std::array{ 1 - u, u - v, 0.0f, v } : std::array{ 1 - v, 0.0f, v - u, u };
		else
			corners = u + v <= 1 ? std::array{ 1 - u - v, u, v, 0.0f } : std::array{ 0.0f, 1 - v, 1 - u, u + v - 1 };
		float sum = 0;
		for (int i = 0; i < 4; ++i)
			sum += weights[layer][RefVertex(x + i % 2, y + i / 2)] / 255.0f * corners[i];
		return sum;
	}

	void Parity()
	{
		std::mt19937 rng(0x5ea5);
		constexpr unsigned cases = 10016;
		std::array<unsigned, 5> counts{};
		unsigned inactive = 0;
		float maxDiff = 0;
		Plan plan;
		Scratch scratch;
		Weights weights;
		for (unsigned trial = 0; trial < cases; ++trial) {
			std::array<Edge, 9> edges{};
			std::array<Selection, 9> neighbours{};
			Neighbourhood input;
			WeightGrid grid{};
			const auto randomByte = [&]() { return static_cast<uint8_t>(rng() % 5 ? rng() % 256 : 0); };
			const bool uniform = trial == 0;
			const bool distinct = trial == 1;
			const bool threshold = trial >= 2 && trial <= 5;
			const bool ties = trial == 6;
			const uint32_t pool = 2 + rng() % 40;
			for (uint32_t n = 0; n < 9; ++n) {
				auto& edge = edges[n];
				if (n != 4 && ((threshold && n != 5) || (trial > 6 && rng() % 5 == 0)))
					continue;
				input.edges[n] = &edge;
				for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
					uint32_t id = rng() % pool;
					if (uniform)
						id = 1;
					if (distinct || ties)
						id = n * EngineLayers + slot + 1;
					if (threshold)
						id = slot < 2 ? slot + 1 : 0;
					edge.slots[slot] = MakeTexture(id);
					for (auto& value : edge.border[slot])
						value = ties ? 64 : (distinct ? static_cast<uint8_t>(slot + 1) : randomByte());
					if (threshold) {
						const unsigned amount = n == 5 ? 9 + trial : 0;
						edge.border[slot].fill(static_cast<uint8_t>(slot == 0 ? 255 - amount : amount));
					}
				}
				if (n != 4 && rng() % 4 != 0) {
					auto& live = neighbours[n];
					input.live[n] = &live;
					std::copy(edge.slots.begin(), edge.slots.end(), live.renderable.begin());
					live.extraCount = rng() % 5;
					for (uint32_t i = 0; i < live.extraCount; ++i)
						live.renderable[EngineLayers + i] = MakeTexture(1 + rng() % pool);
				}
			}
			for (int y = 0; y <= GridMax; ++y) {
				for (int x = 0; x <= GridMax; ++x) {
					const bool border = !x || !y || x == GridMax || y == GridMax;
					for (uint32_t slot = 0; slot < EngineLayers; ++slot) {
						auto& value = grid[slot][RefVertex(x, y)];
						value = border ? edges[4].border[slot][RefPerimeter(x, y)] : randomByte();
						if (trial == 7 || (trial > 7 && (x + y) % 13 == 0))
							value = 0;
						if (border)
							edges[4].border[slot][RefPerimeter(x, y)] = value;
					}
				}
			}

			const uint32_t radius = trial % 11;
			const uint32_t limit = trial <= 6 ? 4 : trial % 6;
			ReferenceResult reference;
			reference.pbr = trial % 2 || ties;
			Reference(input, grid, radius, limit, reference);
			Prepare(input, radius, limit, [&](Texture texture) { return texture.setID && (reference.pbr || !IsPBR(texture)); }, plan, scratch);
			const auto& selection = plan.selection;
			assert(reference.active == selection.active);
			assert(reference.extraCount == selection.extraCount);
			for (uint32_t i = 0; i < MaxExtraLayers; ++i)
				assert(reference.extras[i] == selection.renderable[EngineLayers + i]);
			CheckFlags(reference, selection);
			Finish(plan, input, grid, scratch, weights);
			assert(weights == reference.weights);
			if (!selection.active) {
				++inactive;
				continue;
			}
			++counts[selection.extraCount];
			size_t field = 0;
			for (size_t i = 0; i < plan.count; ++i) {
				if (plan.layerOf[i] < 0)
					continue;
				const auto& expected = reference.fields[plan.layerOf[i]];
				for (uint32_t v = 0; v < GridVertices; ++v) {
					const float diff = std::abs(expected[v] - scratch.fields[field][v]);
					assert(diff <= 1e-6f);
					maxDiff = std::max(maxDiff, diff);
				}
				++field;
			}
			for (const auto& point : { std::array{ -1.0f, 17.0f }, std::array{ 16.0f, 16.0f }, std::array{ 0.2f, 0.8f },
					 std::array{ 0.9f, 0.3f }, std::array{ 1.1f, 0.3f }, std::array{ 1.8f, 0.7f } }) {
				for (uint32_t layer = 0; layer < MaxLayers; ++layer) {
					const float expected = Sample(reference.weights, layer, point[0], point[1]);
					const float actual = layer >= 8 && selection.extraCount <= 2 ? 0 : Sample(weights, layer, point[0], point[1]);
					assert(std::abs(expected - actual) <= 1e-6f);
				}
			}
		}
		assert(inactive > 0);
		for (auto count : counts)
			assert(count > 0);
		std::cout << cases << " parity cases, max_abs_diff=" << maxDiff << ", exact weights, slots and flags\n";
	}

	// Disjoint neighbourhoods force a stop mid-selection. Duplicate coordinates
	// in a departing world must not take priority over the new world.
	void Transition()
	{
		DirtySet pending{ { 7, 0, 0 }, { 8, 0, 0 }, { 8, 10, 0 }, { 8, 20, 0 } };
		DirtySet prepared;
		std::vector<QuadKey> batch;
		const auto drain = [&] {
			Drain(pending, 8, 0, 0, batch, [&](QuadKey key) { return !prepared.contains(key); }, [&](QuadKey key) { prepared.insert(key); }, [&](QuadKey key, size_t) {
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
							assert(prepared.contains(key.Offset(dx, dy))); });
		};
		drain();
		assert(prepared.size() == SelectionBudget);
		assert((batch == std::vector<QuadKey>{ { 8, 0, 0 }, { 8, 10, 0 } }));
		assert(pending.size() == 2);
		// Simulate another loader handoff between frames.
		pending.insert({ 8, 0, 0 });
		prepared.erase({ 8, 0, 0 });
		drain();
		assert((batch == std::vector<QuadKey>{ { 8, 0, 0 }, { 8, 20, 0 }, { 7, 0, 0 } }));
		assert(pending.empty());
	}

	void Crossing()
	{
		// A five-cell column enters the east edge of a 5x5 loaded grid.
		constexpr int side = 5;
		const auto live = [](QuadKey k) { return k.worldSpace == 1 && k.x >= -5 && k.x < 5 && k.y >= -5 && k.y < 5; };
		DirtySet pending;
		DirtySet expected;
		size_t synchronous = 0;
		for (int cell = 0; cell < side; ++cell) {
			const QuadKey origin{ 1, 3, cell * 2 - 5 };
			for (int y = 0; y < 2; ++y)
				for (int x = 0; x < 2; ++x)
					MarkAffected(origin.Offset(x, y), [&](QuadKey k, bool) {
						if (live(k))
							pending.insert(k);
					});
			for (int y = -2; y <= 3; ++y)
				for (int x = -2; x <= 3; ++x)
					if (live(origin.Offset(x, y))) {
						++synchronous;
						expected.insert(origin.Offset(x, y));
					}
		}
		assert(expected == pending && expected.size() == 40);
		DirtySet prepared;
		DirtySet completed;
		std::vector<QuadKey> batch;
		size_t frames = 0;
		while (!pending.empty()) {
			const float eyeX = frames % 2 ? 402.0f : 128.0f;
			const float eyeY = frames % 2 ? -1350.0f : 1200.0f;
			const auto distance = [&](QuadKey k) { return std::hypot((k.x + 0.5f) * QuadSize - eyeX, (k.y + 0.5f) * QuadSize - eyeY); };
			const size_t before = prepared.size();
			Drain(pending, 1, eyeX, eyeY, batch, [&](QuadKey k) { return live(k) && !prepared.contains(k); }, [&](QuadKey k) { assert(prepared.insert(k).second); }, [&](QuadKey k, size_t index) {
					assert(index < FrameBudget);
					for (auto other : pending)
						assert(distance(k) <= distance(other));
					for (int dy = -1; dy <= 1; ++dy)
						for (int dx = -1; dx <= 1; ++dx)
							assert(!live(k.Offset(dx, dy)) || prepared.contains(k.Offset(dx, dy)));
					assert(completed.insert(k).second); });
			assert(!batch.empty() && batch.size() <= FrameBudget);
			assert(prepared.size() - before <= SelectionBudget);
			++frames;
		}
		assert(expected == completed && completed.size() * 2 < synchronous);
		assert(frames > 1 && frames <= 5);
		std::cout << "5-cell crossing, " << synchronous << " -> " << completed.size() << " rebuilds in " << frames << " frames, zero dropped\n";
	}
}

int main()
{
	Parity();
	Crossing();
	Transition();
}
