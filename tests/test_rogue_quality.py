"""Check the independent quality slot against the serialized scene catalog and shipped layers."""

import json
import unittest

from tools.build_rogue_local import ROGUE_PACK_NAMES, ROGUE_QUALITY_PACK_NAMES

if __package__:
    from .test_rogue_native import PACK, SceneSettingChecks, leaves, read
    from .test_rogue_weather import LOOKS, look_settings, unique_object
else:
    from test_rogue_native import PACK, SceneSettingChecks, leaves, read
    from test_rogue_weather import LOOKS, look_settings, unique_object


TIERS = ("Performance", "Balanced", "Visuals", "Cinematic")
FEATURES = {"PostProcessing", "RadianceCascadesGI", "PhysicalSky", "ViewAtmosphere"}
EFFECTS = {"COD Bloom", "Local Exposure", "Lens Flare", "Physical Glare", "Physical Lens",
           "Depth of Field", "Motion Blur", "Sun Rays"}


def read_unique(path):
    return json.loads(path.read_text(encoding="utf-8"), object_pairs_hook=unique_object)


def scene_paths(pack):
    families = pack / "Weather/Families.json"
    controls = read(families)["controls"] if families.exists() else {}
    for control in controls.values():
        if isinstance(control, list):
            yield tuple(control)
        elif control.get("kind") == "opacAerosol":
            for key in ("aerosolScatter", "aerosolAbsorption"):
                for axis in "xyz":
                    yield "PhysicalSky", key, axis
            yield "PhysicalSky", "aerosolPhaseG"
        else:
            yield tuple(control["path"])
    for layer in ("InteriorOnly", "TimeOfDay", "Weather"):
        for file in (pack / layer).rglob("*.json"):
            if file.name != "Families.json":
                doc = read(file)
                for path, _ in leaves(doc, (doc["_feature"],)):
                    yield path


class RogueQualityTests(SceneSettingChecks):
    def test_pack_layout_and_manifests(self):
        self.assertEqual(ROGUE_QUALITY_PACK_NAMES, tuple(f"Rogue Quality - {tier}" for tier in TIERS))
        self.assertEqual({p.name for p in PACK.parent.glob("Rogue Quality - *")}, set(ROGUE_QUALITY_PACK_NAMES))
        for name in ROGUE_QUALITY_PACK_NAMES:
            with self.subTest(pack=name):
                pack = PACK.with_name(name)
                self.assertEqual({p.name for p in pack.iterdir()}, {f"{name}.json", "Baseline"})
                self.assertEqual({p.name for p in (pack / "Baseline").iterdir()}, {f"{f}.json" for f in FEATURES})
                manifest = read_unique(pack / f"{name}.json")
                self.assertEqual((manifest["name"], manifest["type"], manifest["slot"]), (name, "Baseline", "quality"))
                self.assertTrue(manifest["description"].strip())
                self.assertFalse(manifest.keys() & {"disableAtBoot", "requiredFeatures"})

    def test_catalog_and_ownership(self):
        looks = {path for look in LOOKS for path, _ in look_settings(look)}
        scenes = {path for name in ROGUE_PACK_NAMES for path in scene_paths(PACK.with_name(name))}
        types = {"Integer": int, "Boolean": bool, "Float": float}
        for name in ROGUE_QUALITY_PACK_NAMES:
            with self.subTest(pack=name):
                baseline = PACK.with_name(name) / "Baseline"
                data = {f: read_unique(baseline / f"{f}.json") for f in FEATURES}
                for feature, settings in data.items():
                    self.assertTrue(settings, feature)
                    self.assertFalse(settings.keys() & {"Enabled", "enabled", "overrideDirLight",
                                                        "enableVolumetricClouds", "enableVanillaClouds"}, feature)
                self.assertEqual(set(data["PostProcessing"]), EFFECTS)
                self.assertEqual(set(data["PostProcessing"]["COD Bloom"]), {"enabled"})
                self.assertEqual(set(data["PhysicalSky"]), {"marchStepScale", "cloudHalfResTrace",
                                                            "cloudCascadeShadows", "halfResApShadow"})
                self.assertFalse(data["RadianceCascadesGI"].keys() &
                                 {"GIStrength", "GISaturation", "SkyRadianceWeight", "InteriorFallbackWeight"})
                paths = dict(leaves(data))
                self.assertEqual(looks & paths.keys(), set())
                self.assertEqual(scenes & paths.keys(), set())
                for path, value in paths.items():
                    self.assertIn(path, self.catalog.keys(), f"Unknown quality setting {path}")
                    entry = self.catalog[path]
                    self.assertIn("Persisted", entry["flags"], path)
                    self.assertIs(type(value), types[entry["type"]], path)
                    if type(value) is not bool:
                        self.check_number(path, value)
                    if entry["choices"]:
                        self.assertIn(value, [choice[0] for choice in entry["choices"]], path)
                    # The FFT selector and dynamic grid limits have no static catalog bounds.
                    if path[-1] == "FFTResolution":
                        self.assertIn(value, (128, 256, 512, 1024), path)
                grid = data["ViewAtmosphere"]
                for key in ("middlePixelSize", "distantPixelSize"):
                    self.assertTrue(grid["nearPixelSize"] <= grid[key] <= 64, key)

    def test_cloud_steps(self):
        for name, scale in zip(ROGUE_QUALITY_PACK_NAMES, (1.5, 1.5, 1.0, 0.8), strict=True):
            sky = read(PACK.with_name(name) / "Baseline/PhysicalSky.json")
            self.assertEqual(sky["marchStepScale"], scale, name)
            self.assertIs(sky["cloudHalfResTrace"], name.endswith("Performance"))

    def test_effect_selections(self):
        balanced = {"COD Bloom", "Local Exposure"}
        visuals = balanced | {"Physical Glare", "Sun Rays"}
        expected = (set(), balanced, visuals | {"Lens Flare"}, visuals | {"Physical Lens", "Depth of Field"})
        for name, enabled in zip(ROGUE_QUALITY_PACK_NAMES, expected, strict=True):
            with self.subTest(pack=name):
                post = read(PACK.with_name(name) / "Baseline/PostProcessing.json")
                self.assertEqual({effect for effect, group in post.items() if group["enabled"]}, enabled)
                for effect in EFFECTS - enabled:
                    self.assertEqual(post[effect], {"enabled": False})


if __name__ == "__main__":
    unittest.main()
