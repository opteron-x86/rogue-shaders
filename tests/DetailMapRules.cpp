#include "Features/DetailMapRules.h"
#include <cassert>
#include <iostream>
#include <random>

using namespace DetailMapRules;

int main()
{
	const auto check = [](std::string path, std::string pattern) {
		const bool expected = WildcardMatch(path, pattern);
		assert(Path(path).MatchesAny({ Pattern(pattern) }) == expected);
	};
	assert(Path("bark.dds").MatchesAny({ Pattern(R"(**\*bark*)") }));
	assert(Path(R"(textures\a\b\wall.dds)").MatchesAny({ Pattern(R"(**\a\**\wall.??s)") }));
	assert(!Path(R"(textures\a\b\wall.dds)").MatchesAny({ Pattern(R"(**\a\wall.??s)") }));

	std::mt19937 rng(192);
	for (int i = 0; i < 100000; ++i) {
		std::string path, rule;
		const int n = rng() % 13;
		for (int j = 0; j < n; ++j) {
			const std::string part = rng() % 4 ? (rng() % 2 ? "door" : "arch") : "\\";
			path += part;
			switch (rng() % 10) {
			case 0:
				rule += "**";
				break;
			case 1:
				rule += "*";
				break;
			case 2:
				rule += "?" + part.substr(1);
				break;
			case 3:
				rule += "other";
				break;
			case 4:
				rule += "**\\" + part;
				break;
			default:
				rule += part;
				break;
			}
		}
		check(path, rule);
	}

	std::cout << "100000 path filters match wildcard evaluation\n";
}
