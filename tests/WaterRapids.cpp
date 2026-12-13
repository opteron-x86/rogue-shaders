// Standalone C++20 test of the exact stock rapids layers.
#include "Features/WaterEffects/Rapids.h"

using WaterEffectsSim::RiverSheet;

constexpr auto texture = R"(Textures\Effects\FXWhiteWater01.dds)";
static_assert(RiverSheet("FXRapids", "Plane07", texture));
static_assert(RiverSheet("FXRapids", "Plane08", texture));
static_assert(RiverSheet("FXRapids02", "Plane10", texture));
static_assert(RiverSheet("FXRapids02", "Plane11", texture));
static_assert(RiverSheet("FXrapidsBig01", "BIGwHITEWATER01", texture));
static_assert(RiverSheet("FXrapidsBig01", "BIGwHITEWATER03", "textures/effects/fxwhitewater01.dds"));

static_assert(!RiverSheet("FXrapidsRocks01", "BIGwHITEWATER", texture));
static_assert(!RiverSheet("FXrapidsFallsLine01", "FXrapidsFallsTop08", texture));
static_assert(!RiverSheet("FXrapidsFallsTop", "FXrapidsFallsTop01", texture));
static_assert(!RiverSheet("FXrapidsBig01", "BIGwHITEWATER02", texture));
static_assert(!RiverSheet("FXRapids", "Plane08", "textures/effects/fxwhitewater02.dds"));
static_assert(!RiverSheet("FXRapids", "Plane08", "textures/other/fxwhitewater01.dds"));
static_assert(!RiverSheet("FXRapids02", "Plane08", texture));
static_assert(!RiverSheet("FXRapids", "", texture));
static_assert(!RiverSheet("", "Plane08", texture));

int main() {}
