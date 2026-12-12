// Standalone host test. Compile with C++20, src and nlohmann/json.hpp on the include path.
#include "Features/PostProcessing/LutBlend.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <limits>

namespace
{
	using json = nlohmann::json;

	json Look(unsigned index, float weight = 1.f)
	{
		return SceneBlend{ json::array({ { { "value", { { "path", std::to_string(index) } } }, { "weight", weight } } }) };
	}

	json Weather(float time, float weather, unsigned base = 0)
	{
		const auto clear = SceneBlend::Interpolate(Look(base), Look(base + 1), time);
		const auto storm = SceneBlend::Interpolate(Look(base + 2), Look(base + 3), time);
		return SceneBlend::Interpolate(clear, storm, weather);
	}

	std::array<float, 8> Resolve(const json& blend)
	{
		assert(SceneBlend::IsValid(blend));
		std::array<float, 8> weights{};
		for (const auto& state : LutBlend::Resolve(blend.get<SceneBlend>())) {
			const auto index = std::stoul(state.path);
			assert(weights.at(index) == 0.f);
			weights[index] = state.weight;
		}
		return weights;
	}

	// Blue channel at neutral RGB 0.5 in Nordic, Amber, Frost and Identity respectively.
	float Crossover(float weather)
	{
		constexpr std::array blue{ 0.504523f, 0.346270f, 0.614234f, 0.5f };
		const auto weights = Resolve(Weather(0.4f, weather));
		float result = 0.5f;
		for (unsigned i = 0; i < blue.size(); ++i)
			result += 0.25f * weights[i] * (blue[i] - 0.5f);
		return result;
	}

	float Overflow(float change)
	{
		SceneBlend scene;
		for (unsigned i = 0; i < 9; ++i) {
			const float weight = i < 7 ? 0.12f : 0.08f + (i == 7 ? change : -change);
			scene.states.push_back(Look(i, weight)["states"][0]);
		}
		const auto paths = LutBlend::Resolve(scene);
		assert(paths.size() <= LutBlend::kMaxSlots);
		float value = 0.f;
		for (const auto& path : paths)
			value += (path.path == "7" ? 1.f : -1.f) * path.weight;
		return value;
	}
}

int main()
{
	const auto merged = Resolve(SceneBlend::Interpolate(Look(3), Look(3, 0.5f), 0.5f));
	assert(merged[3] == 0.75f);
	const auto fade = Resolve(SceneBlend::Interpolate(json(SceneBlend{}), Look(2), 0.25f));
	assert(fade[2] == 0.25f);

	SceneBlend invalid;
	for (float weight : { 0.f, -1.f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN() })
		invalid.states.push_back(Look(0, weight)["states"][0]);
	invalid.states.push_back({ { "value", { { "path", "" } } }, { "weight", 1.f } });
	invalid.states.push_back({ { "value", { { "unrelated", true } } }, { "weight", 1.f } });
	assert(LutBlend::Resolve(invalid).empty());

	unsigned samples = 0;
	for (float location : { 0.f, 0.35f, 1.f }) {
		for (float time : { 0.f, 0.4f, 1.f }) {
			for (unsigned tick = 0; tick <= 1000; ++tick) {
				const float storm = tick / 1000.f;
				const auto weights = Resolve(SceneBlend::Interpolate(Weather(time, storm), Weather(time, storm, 4), location));
				for (unsigned i = 0; i < 8; ++i) {
					const float expected = (i & 1 ? time : 1.f - time) * (i & 2 ? storm : 1.f - storm) * (i & 4 ? location : 1.f - location);
					assert(std::abs(weights[i] - expected) < 1e-6f);
				}
				++samples;
			}
		}
	}
	const float difference = Crossover(0.401f) - Crossover(0.399f);
	assert(difference > 0.f && difference < 0.000065f);
	assert(std::abs(Overflow(-0.00001f) - Overflow(0.00001f)) < 1e-6f);
	std::printf("%u time/weather/location blends passed. Blue crossover delta %.8f\n", samples, difference);
}
