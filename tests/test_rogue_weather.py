"""Verify the exterior overrides and rendering defaults of Rogue Default PS."""

import unittest

if __package__:
    from .test_rogue_native import PACK, ROOT, read
else:
    from test_rogue_native import PACK, ROOT, read


SKY = ROOT / "features/Physical Sky/SKSE/Plugins/CommunityShaders/Presets/Default Physical Sky"


class DefaultPhysicalSkyTests(unittest.TestCase):
    def test_default_ps_hybrid(self):
        pack = PACK
        manifest = read(pack / f"{pack.name}.json")
        self.assertEqual((manifest["name"], manifest["author"], manifest["version"], manifest["type"]),
                         (pack.name, "Rogue Shaders", "1.0.0", "CS"))
        self.assertEqual(manifest["backends"], {"effects11": False})
        self.assertFalse(manifest.get("requiredPlugins"))
        self.assertIn("tuned for balanced performance", manifest["description"])
        features = manifest["requiredFeatures"]
        self.assertCountEqual(features, ["LightLimitFix", "LinearLighting", "PostProcessing", "SkySync", "SceneManager",
                                         "RadianceCascadesGI", "CloudShadows", "WetnessEffects", "Skylighting",
                                         "VolumetricLighting", "PhysicalSky", "ExponentialHeightFog"])
        boot = dict.fromkeys(features + ["RainRefraction", "ImageBasedLighting"], False)
        self.assertEqual(manifest["disableAtBoot"], dict(boot, RayTracedGI=True))
        cover = (pack / "cover.png").read_bytes()
        self.assertTrue(cover.startswith(bytes.fromhex("89504e470d0a1a0a")))
        baseline = pack / "Baseline"
        copied = {"PhysicalSky", "ViewAtmosphere", "ExponentialHeightFog", "ImageBasedLighting",
                  "LinearLighting", "Skylighting", "SkySync", "RainRefraction"}
        self.assertEqual({p.stem for p in baseline.iterdir()}, copied | {
            "LightLimitFix", "PostProcessing", "VolumetricLighting", "RadianceCascadesGI", "ScreenSpaceGI"})
        for key in copied:
            self.assertEqual((baseline / f"{key}.json").read_bytes(), (SKY / "Baseline" / f"{key}.json").read_bytes())
        self.assertEqual(read(baseline / "PhysicalSky.json")["marchStepScale"], 1.5)
        self.assertAlmostEqual(read(baseline / "Skylighting.json")["MinDiffuseVisibility"], 0.01)
        self.assertEqual(read(baseline / "VolumetricLighting.json"), {"ExteriorEnabled": False, "InteriorEnabled": True})
        gi = read(baseline / "RadianceCascadesGI.json")
        self.assertIs(gi["PreferDX12Compute"], True)
        self.assertEqual(
            (gi["CascadeCount"], gi["NearFieldCascades"], gi["RaySteps"], gi["InteriorFallbackWeight"]),
            (4, 2, 8, 0.21),
        )
        self.assertIs(gi["EnableSpecularGI"], False)
        self.assertIs(gi["EnableInteriorCache"], True)
        self.assertIs(gi["EnableNRCFallback"], False)
        pp = read(baseline / "PostProcessing.json")
        sky_pp = read(SKY / "Baseline" / "PostProcessing.json")
        for effect in ("Lens Flare", "Vignette"):
            self.assertIs(pp[effect]["enabled"], False)
            sky_pp[effect]["enabled"] = False
        self.assertNotIn("Composite", pp)
        sky_pp.pop("Composite", None)
        self.assertEqual(pp, sky_pp)
        grid = read(baseline / "ViewAtmosphere.json")
        self.assertEqual((grid["nearPixelSize"], grid["nearSlices"]), (16, 64))
        self.assertEqual((grid["distantPixelSize"], grid["distantSlices"]), (32, 64))

    def test_weather_and_location_overrides(self):
        pack = PACK
        for folder, pattern, count in (("Weather", "0x*/*.json", 82), ("TimeOfDay", "*/*.json", 6),
                                       ("Locations", "0x*/*.json", 14)):
            paths = list((pack / folder).glob(pattern))
            self.assertEqual(len(paths), count)
            for path in paths:
                self.assertEqual(path.stem, f"{pack.name}_{read(path)['_feature']}")
                original = SKY / folder / path.parent.name / path.name.replace(pack.name, SKY.name)
                self.assertEqual(path.read_bytes(), original.read_bytes())
        self.assertFalse((pack / "Weather/Families.json").exists())
        self.assertEqual(len(list((pack / "InteriorOnly").glob("*.json"))), 5)
        for feature in ("ImageBasedLighting", "ExponentialHeightFog"):
            path = pack / "InteriorOnly" / f"{pack.name}_{feature}.json"
            self.assertEqual(path.read_bytes(), (SKY / "InteriorOnly" / f"{SKY.name}_{feature}.json").read_bytes())
        self.assertEqual(read("InteriorOnly/Rogue Default PS_ExponentialHeightFog.json")["enabled"], 0)


if __name__ == "__main__":
    unittest.main()
