"""Check Rogue Weather and its independent look slot against the generated scene catalog."""

import json
import math
import unittest

from tools.build_rogue_local import ROGUE_LOOK_PACK_NAMES

if __package__:
    from .test_rogue_native import PACK, ROOT, SceneSettingChecks, leaves, read
else:
    from test_rogue_native import PACK, ROOT, SceneSettingChecks, leaves, read


WEATHER = PACK.with_name("Rogue Weather")
SKY = ROOT / "features/Physical Sky/SKSE/Plugins/CommunityShaders/Presets/Default Physical Sky"
LOOKS = [PACK.with_name(name) for name in ROGUE_LOOK_PACK_NAMES]
GRADE = "Color Grading and Tone Mapping"
METERING = {"Histogram Auto Exposure", "Local Exposure", "COD Bloom"}
CREATIVE = {GRADE, "Camera", "Vignette", "LUT", "Physical Glare", "Physical Lens", "Depth of Field", "Motion Blur"}
EXPECTED_REGIONS = {
    "The Rift": {"0xC5857~Skyrim.esm", "0x1046CC~Skyrim.esm", "0x7042E~Skyrim.esm", "0x10FDC5~Skyrim.esm"},
    "Falkreath": {"0x2A72D~Skyrim.esm", "0x10474D~Skyrim.esm"},
    "The Reach": {"0xC5856~Skyrim.esm", "0x7042F~Skyrim.esm"},
    "Haafingar Coast": {"0xC5852~Skyrim.esm", "0x10FE79~Skyrim.esm", "0x7042A~Skyrim.esm"},
    "Hjaalmarch Marsh": {"0xC5855~Skyrim.esm", "0x1046C8~Skyrim.esm"},
    "Northern Snow": {"0xC5853~Skyrim.esm", "0x1046CA~Skyrim.esm", "0x703C2~Skyrim.esm", "0x10FDC6~Skyrim.esm"},
    "Solstheim Ashlands": {"0x18681~Dragonborn.esm", "0x1EF70~Dragonborn.esm", "0x374BC~Dragonborn.esm"},
}
SEVERITY = {"Clear": 0, "Alpine sun": 0, "Broken clouds": 1, "Alpine cloud": 1, "Valley mist": 2,
            "Solstheim haze": 2, "Rain": 3, "Snowfall": 3, "Thunder": 4, "Whiteout": 4, "Ash storm": 4}


def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError(f"Duplicate JSON key in {list(obj)}")
    return obj


def look_settings(look):
    """Translate serialized baseline vectors to the component addresses used in scenes."""
    for file in (look / "Baseline").glob("*.json"):
        for path, value in leaves(read(file), (file.stem,)):
            if isinstance(value, list):
                axes = "xyz" if path[-1] == "ChromaticAberration" else "xyzw"
                for axis, component in zip(axes, value, strict=True):
                    yield (*path, axis), component
            else:
                yield path, value


class RogueWeatherTests(SceneSettingChecks):
    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.data = json.loads((WEATHER / "Weather/Families.json").read_text(encoding="utf-8"),
                              object_pairs_hook=unique_object)

    def test_default_ps_hybrid(self):
        pack = PACK.with_name("Rogue Default PS")
        lux = PACK.with_name("Rogue Lux")
        manifest = read(pack / f"{pack.name}.json")
        self.assertEqual((manifest["name"], manifest["author"], manifest["version"], manifest["type"]),
                         (pack.name, "Rogue Shaders", "1.0.0", "CS"))
        self.assertEqual(manifest["backends"], {"effects11": False})
        self.assertFalse(manifest.get("requiredPlugins"))
        features = read(WEATHER / "Rogue Weather.json")["requiredFeatures"]
        self.assertEqual(manifest["requiredFeatures"], features)
        boot = dict.fromkeys(features + ["RainRefraction", "ImageBasedLighting"], False)
        self.assertEqual(manifest["disableAtBoot"], dict(boot, RayTracedGI=True))
        cover = (pack / "cover.png").read_bytes()
        self.assertTrue(cover.startswith(bytes.fromhex("89504e470d0a1a0a")))
        self.assertNotEqual(cover, (WEATHER / "cover.png").read_bytes())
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
        self.assertEqual(pp, sky_pp)
        for folder, pattern, count in (("Weather", "0x*/*.json", 82), ("TimeOfDay", "*/*.json", 6),
                                       ("Locations", "0x*/*.json", 14)):
            paths = list((pack / folder).glob(pattern))
            self.assertEqual(len(paths), count)
            for path in paths:
                self.assertEqual(path.stem, f"{pack.name}_{read(path)['_feature']}")
                original = SKY / folder / path.parent.name / path.name.replace(pack.name, SKY.name)
                self.assertEqual(path.read_bytes(), original.read_bytes())
        self.assertFalse((pack / "Weather/Families.json").exists())
        self.assertEqual((pack / "Locations/Rooms.json").read_bytes(), (lux / "Locations/Rooms.json").read_bytes())
        self.assertEqual(len(list((pack / "InteriorOnly").glob("*.json"))), 5)
        for feature in ("ImageBasedLighting", "ExponentialHeightFog", "LinearLighting", "PostProcessing", "RadianceCascadesGI"):
            source = SKY if feature in ("ImageBasedLighting", "ExponentialHeightFog") else lux
            path = pack / "InteriorOnly" / f"{pack.name}_{feature}.json"
            self.assertEqual(path.read_bytes(), (source / "InteriorOnly" / f"{source.name}_{feature}.json").read_bytes())
            self.assertEqual(read(path)["_feature"], feature)

    def test_manifest_and_atmosphere(self):
        manifest = read(WEATHER / "Rogue Weather.json")
        native = read("Rogue Native.json")
        self.assertEqual(manifest["name"], WEATHER.name)
        self.assertEqual(manifest["type"], "CS")
        self.assertEqual(manifest["backends"], {"effects11": False})
        self.assertEqual(manifest["requiredFeatures"], native["requiredFeatures"] + ["PhysicalSky", "ExponentialHeightFog"])
        self.assertEqual(manifest["disableAtBoot"], dict(native["disableAtBoot"], PhysicalSky=False,
                         ImageBasedLighting=False, ExponentialHeightFog=False, RainRefraction=False, CapsuleShadows=False))
        self.assertEqual(manifest["locationTransitionSeconds"], 2.5)
        self.assertEqual(manifest["weatherTransitionScale"], 1.35)
        sky = read(WEATHER / "Baseline/PhysicalSky.json")
        default = read(SKY / "Baseline/PhysicalSky.json")
        self.assertEqual(sky["masserColor"], [0.055, 0.052, 0.06])
        self.assertEqual(sky["secundaColor"], [0.03, 0.036, 0.038])
        self.assertEqual((sky["vanillaMix"], sky["cloudOriginalMix"]), (0.0, 0.5))
        for key in ("sunlightColor", "worldspaceWhitelist"):
            self.assertEqual(sky[key], default[key])
        for key in ("enabled", "overrideDirLight", "enableVolumetricClouds", "proceduralSun",
                    "cloudAmbientSHOnly", "cloudFastReconstruction", "cloudCascadeShadows"):
            self.assertIs(sky[key], True)
        self.assertFalse(sky["enableVanillaClouds"] or sky["cloudHalfResTrace"] or sky["vanillaSun"]["enableVanillaSkySunDisc"])
        self.assertEqual([sky[k] for k in ("rayMarchRange", "shadowVolumeRange", "marchStepScale", "cloudBlurRadius")],
                         [10.0, 8.0, 0.8, 1])
        post = read(WEATHER / "Baseline/PostProcessing.json")
        self.assertEqual(post["Histogram Auto Exposure"]["settings"]["AdaptationRange"], [-2.2, 6.0])
        ibl = read(WEATHER / "Baseline/ImageBasedLighting.json")
        self.assertEqual(ibl, read(SKY / "Baseline/ImageBasedLighting.json"))
        self.assertEqual((ibl["EnableIBL"], ibl["DALCMode"], ibl["UseStaticIBL"]), (1, 3, 1))
        self.assertIs(read(WEATHER / "Baseline/RadianceCascadesGI.json")["EnableNRCFallback"], False)
        fog = read(WEATHER / "Baseline/ExponentialHeightFog.json")
        for key in ("enabled", "volumetricFogEnabled", "disableVanillaFog", "useDynamicCubemaps", "useSkyIBL"):
            self.assertEqual(fog[key], 1)
        self.assertFalse((WEATHER / "Baseline/SnowCover.json").exists())

    def test_family_coverage_and_channels(self):
        data = self.data
        self.assertEqual(data["version"], 3)
        self.assertEqual(data["requires"], ["Skyrim.esm"])
        self.assertEqual({k: v["severity"] for k, v in data["families"].items()}, SEVERITY)
        native = read("Weather/Families.json")["families"]
        ids = []
        for name, family in data["families"].items():
            self.assertEqual(family["forms"], native[name]["forms"])
            ids.extend(family["forms"])
            self.assertEqual(len(family["windowTransmission"]), 3)
            self.assertTrue(all(0 <= c <= 2 for c in family["windowTransmission"]))
        self.assertEqual(len(ids), 61)
        self.assertEqual(len(set(ids)), 61)
        self.assertEqual(data["fallbacks"], {"Pleasant": "Clear", "Cloudy": "Broken clouds",
                                             "Rainy": "Rain", "Snow": "Snowfall"})
        channels = data["channels"]
        self.assertEqual(set(channels), {"clouds", "wind", "atmosphere", "fog", "lighting", "exposure",
                                         "precipitation", "wetness", "lightning"})
        for spec in channels.values():
            for direction in ("rise", "fall"):
                start, end = spec[direction]
                self.assertTrue(0 <= start < end <= 1)
        self.assertEqual(channels["clouds"]["prefixes"],
                         [["PhysicalSky", "cloudLayer"], ["PhysicalSky", "cloudMap"], ["CloudShadows"]])
        self.assertEqual(channels["lightning"]["prefixes"],
                         [["PhysicalSky", "lightning"], ["PhysicalSky", "supercellStorms"]])

    def test_weather_catalog_and_periods(self):
        controls = self.data["controls"]
        self.assertEqual(controls["Aerosol"], {"kind": "opacAerosol", "channel": "atmosphere"})
        # The compiler expands OPAC inputs into seven scalar catalog addresses.
        paths = [("PhysicalSky", key, axis) for key in ("aerosolScatter", "aerosolAbsorption") for axis in "xyz"]
        paths.append(("PhysicalSky", "aerosolPhaseG"))
        for path in paths:
            self.check_control(path, self.weathers)
        for key, spec in controls.items():
            self.assertIn(spec["channel"], self.data["channels"])
            if key != "Aerosol":
                self.assertEqual(set(spec), {"path", "channel"})
                paths.append(tuple(spec["path"]))
        self.assertEqual(len(paths), len(set(paths)))
        for name, family in self.data["families"].items():
            periods = family["exterior"]
            expected = {"base", "Dawn", "Sunrise", "Sunset", "Dusk", "Night"}
            if name in ("Clear", "Broken clouds"):
                expected.add("Day")
            self.assertEqual(set(periods), expected)
            self.assertEqual(set(periods["base"]), set(controls))
            self.assertEqual(periods["base"]["PurkinjeStrength"], 0)
            self.assertTrue(0.18 <= periods["Night"]["PurkinjeStrength"] <= 0.24)
            for period, values in periods.items():
                with self.subTest(family=name, period=period):
                    self.assertTrue(values)
                    for key, value in values.items():
                        if key == "Aerosol":
                            self.assertEqual(set(value), {"type", "loading", "humidity"})
                            self.assertIn(value["type"], {"continental", "maritime", "desert", "urban"})
                            self.assertTrue(0 <= value["loading"] <= 10 and 0 <= value["humidity"] <= 99)
                        else:
                            self.check_setting(controls[key]["path"], value, self.weathers)

    def test_period_tuning(self):
        exterior = {name: family["exterior"] for name, family in self.data["families"].items()}
        for name, ambient in (("Snowfall", 0.80), ("Rain", 0.90), ("Thunder", 0.84)):
            self.assertEqual(exterior[name]["Night"]["Ambient"], ambient)
        self.assertEqual(exterior["Snowfall"]["Sunset"]["Aerosol"],
                         {"type": "continental", "loading": 0.95, "humidity": 85.0})
        for name, scatter, fog in (("Clear", 0.85, 0.82), ("Broken clouds", 0.92, 0.88)):
            self.assertEqual(exterior[name]["Day"], {"VolumetricScatter": scatter, "FogInscatterMult": fog})

    def test_geography(self):
        biomes = self.data["biomes"]
        self.assertEqual({name: set(b["regions"]) for name, b in biomes.items()}, EXPECTED_REGIONS)
        self.assertEqual(sum(len(b["regions"]) for b in biomes.values()), 20)
        altitude = self.data["altitude"]
        self.assertEqual([altitude[k] for k in ("seaLevel", "range", "deadband")], [-14500, 45000, 250])
        # Check both altitude endpoints with every region, including neutral tundra.
        for mods in [{}, *(b["mods"] for b in biomes.values())]:
            for key in mods.keys() | altitude["mods"].keys():
                control = self.data["controls"][key]
                region, top = mods.get(key, {}), altitude["mods"].get(key, {})
                self.assertLessEqual(region.keys(), {"mul", "add"})
                self.assertLessEqual(top.keys(), {"mulAtTop", "addAtTop"})
                if key == "Aerosol":
                    for multiplier in (region.get("mul", 1), top.get("mulAtTop", 1)):
                        self.assertIn(type(multiplier), (int, float))
                        self.assertTrue(math.isfinite(multiplier))
                        self.assertGreaterEqual(multiplier, 0)
                    self.assertEqual(region.get("add", 0), 0)
                    self.assertEqual(top.get("addAtTop", 0), 0)
                    continue
                for family in self.data["families"].values():
                    for values in family["exterior"].values():
                        if key in values:
                            value = values[key] * region.get("mul", 1) + region.get("add", 0)
                            self.check_number(control["path"], value)
                            self.check_number(control["path"], value * top.get("mulAtTop", 1) + top.get("addAtTop", 0))

    def test_sky_ambient_curve(self):
        curve = {"Dawn": 0.03, "Sunrise": 0.12, "Day": 1.0, "Sunset": 0.12, "Dusk": 0.03, "Night": 0.03}
        for period, amount in curve.items():
            with self.subTest(period=period):
                doc = read(WEATHER / "TimeOfDay" / period / "Rogue Weather_ImageBasedLighting.json")
                self.assertEqual(doc["_feature"], "ImageBasedLighting")
                self.assertEqual(dict(leaves(doc)), {("DALCAmount",): amount})
                self.check_setting((doc["_feature"], "DALCAmount"), doc["DALCAmount"], self.weathers)

    def test_native_worldspaces(self):
        targets = {p.name for p in (SKY / "Locations").iterdir() if p.is_dir()}
        self.assertEqual(len(targets), 7)
        locations = WEATHER / "Locations"
        self.assertEqual({p.name for p in locations.iterdir() if p.is_dir()}, targets)
        for target in targets:
            for feature, key in (("ImageBasedLighting", "EnableIBL"), ("ExponentialHeightFog", "enabled")):
                with self.subTest(target=target, feature=feature):
                    doc = read(locations / target / f"Rogue Weather_{feature}.json")
                    self.assertEqual(doc["_feature"], feature)
                    self.assertEqual(doc["_metadata"]["targetType"], "Worldspace")
                    self.assertIs(doc["_metadata"]["timeOfDayEnabled"], False)
                    self.assertEqual(dict(leaves(doc)), {(key,): 0})

    def test_interior_parity(self):
        rooms = "Locations/Rooms.json"
        self.assertEqual((WEATHER / rooms).read_bytes(), (PACK / rooms).read_bytes())

        def interiors(pack):
            return {p.name.removeprefix(pack.name + "_"): p.read_bytes()
                    for p in (pack / "InteriorOnly").glob("*.json")}

        weather = interiors(WEATHER)
        fog = json.loads(weather.pop("ExponentialHeightFog.json"))
        self.assertEqual(fog["_feature"], "ExponentialHeightFog")
        self.assertEqual(dict(leaves(fog)), {("enabled",): 0})
        ibl = json.loads(weather.pop("ImageBasedLighting.json"))
        self.assertEqual(ibl["_feature"], "ImageBasedLighting")
        self.assertEqual(dict(leaves(ibl)), {("EnableIBL",): 0})
        self.assertEqual(set(weather), {"LinearLighting.json", "PostProcessing.json", "RadianceCascadesGI.json"})
        self.assertEqual(weather, interiors(PACK))

    def test_cloud_seeds(self):
        forms = {key for family in self.data["families"].values() for key in family["forms"]}
        files = {p.relative_to(WEATHER / "Weather").as_posix() for p in (WEATHER / "Weather").rglob("*.json")}
        self.assertEqual(files, {"Families.json"} | {f"{key}/Rogue Weather_PhysicalSky.json" for key in forms})
        for key in forms:
            with self.subTest(weather=key):
                seed = read(SKY / "Weather" / key / "Default Physical Sky_PhysicalSky.json")
                cloud = read(WEATHER / "Weather" / key / "Rogue Weather_PhysicalSky.json")
                self.assertEqual(cloud.pop("_feature"), "PhysicalSky")
                self.assertEqual(cloud.pop("_metadata")["description"], "Rogue Weather seeded cloud overwrite (Weather)")
                self.assertTrue(cloud)
                if key == "0x10A232~Skyrim.esm":
                    middle = seed["cloudLayer"]["middle"]
                    middle["densityScale"] = 0.032
                    state = middle["weather"]["states"][0]["value"]
                    state["thicknessVariation"]["range"] = [-1.0, 1.0, -0.18, 0.12]
                self.assertEqual(cloud, {k: seed[k] for k in ("cloudLayer", "cloudMap", "supercellStorms") if k in seed})
                for path, value in leaves(cloud, ("PhysicalSky",)):
                    if path[-1] == "states":
                        self.check_control(path[:-1], self.weathers)
                        self.assertEqual(self.catalog[path[:-1]]["type"], "Blend")
                    else:
                        self.check_setting(path, value, self.weathers)

    def test_scene_and_look_ownership(self):
        scene = {tuple(c["path"]) for c in self.data["controls"].values() if "path" in c}
        for file in WEATHER.rglob("*.json"):
            if file.parent == WEATHER / "Baseline":
                continue
            doc = read(file)
            if "_feature" in doc:
                scene.update(path for path, _ in leaves(doc, (doc["_feature"],)))
        for path in scene:
            self.assertNotEqual(path[0], "HDRDisplay")
            if path[0] == "PostProcessing":
                self.assertIn(path[1], METERING)

        # Locations are a separate layer from InteriorOnly. The verbatim Native
        # profiles specialize two vector components in the 515 mapped cells.
        rooms = {path for room in read(WEATHER / "Locations/Rooms.json")["profiles"].values()
                 for path, _ in leaves(room["settings"])}
        room_grade = {("PostProcessing", GRADE, "settings", "exposureTemperatureTint", "y"),
                      ("PostProcessing", GRADE, "settings", "oklchSaturation", "x")}
        for look in LOOKS:
            paths = {path for path, _ in look_settings(look)}
            self.assertFalse(scene & paths, look.name)
            self.assertEqual(rooms & paths, room_grade, look.name)

    def test_look_baselines(self):
        builtin = read(WEATHER / "Baseline/PostProcessing.json")
        self.assertEqual(len(LOOKS), 3)
        for look in LOOKS:
            with self.subTest(look=look.name):
                manifest = read(look / (look.name + ".json"))
                self.assertEqual((manifest["name"], manifest["type"], manifest["slot"]), (look.name, "Baseline", "look"))
                folder = look / "Baseline"
                expected = {"PostProcessing.json"}
                if look.name == "Rogue Look - True HDR":
                    expected.add("HDRDisplay.json")
                    hdr = read(folder / "HDRDisplay.json")
                    self.assertIs(hdr["enableHDR"], True)
                    self.assertTrue(400 <= hdr["hdrPeakNits"] <= 10000)
                    self.assertTrue(80 <= hdr["hdrPaperWhite"] < hdr["hdrPeakNits"])
                    self.assertTrue(0.5 <= hdr["hdrUIBrightness"] <= 5)
                self.assertEqual({file.name for file in folder.iterdir()}, expected)
                post = read(folder / "PostProcessing.json")
                self.assertLessEqual(post.keys(), CREATIVE)
                self.assertTrue(post[GRADE]["enabled"] and post[GRADE]["settings"]["useOpenDrt"])
                self.assertTrue(post["Camera"]["enabled"] and post["Camera"]["settings"]["EnableDithering"])
                if look.name == "Rogue Look - Filmic":
                    self.assertEqual(post, {key: builtin[key] for key in post})
                for path, value in look_settings(look):
                    self.assertIn(path, self.catalog.keys(), f"Unknown look setting {path}")
                    if self.catalog[path]["type"] == "Boolean":
                        self.assertIsInstance(value, bool)
                    else:
                        self.check_number(path, value)


if __name__ == "__main__":
    unittest.main()
