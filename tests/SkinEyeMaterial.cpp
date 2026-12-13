// Standalone C++20 checks for the stock FaceGen eye convention.
#include "Features/Skin/Runtime/EyeMaterial.h"

using SkinSurfaces::MatchesEyeMaterial;

constexpr auto brown = R"(Textures\Actors\Character\Eyes\EyeBrown.dds)";
static_assert(MatchesEyeMaterial("MaleEyesHumanBrown", brown));
static_assert(MatchesEyeMaterial("FemaleEyesHumanAmber", "textures/actors/character/eyes/eyeAmber.DDS"));
static_assert(MatchesEyeMaterial("ChildEyes", brown));
static_assert(!MatchesEyeMaterial("MaleMouthOrc1", brown));
static_assert(!MatchesEyeMaterial("EyeLashes", brown));
static_assert(!MatchesEyeMaterial("FemaleEyesHumanAmber", R"(textures\clutter\EyeAmber.dds)"));
static_assert(!MatchesEyeMaterial("FemaleEyesHumanAmber", R"(textures\actors\character\eyes\Eyes\lash.dds)"));
static_assert(!MatchesEyeMaterial("MaleEyesOrc", "textures/actors/character/eyes/cornea.dds"));
static_assert(!MatchesEyeMaterial("MaleEyesOrc", "textures/actors/character/eyes/eye.bmp"));
static_assert(!MatchesEyeMaterial("MaleEyesOrc", "textures/actors/character/eyes/"));
static_assert(!MatchesEyeMaterial({}, {}));

int main() {}
