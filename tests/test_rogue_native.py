"""Verify the shipped scene settings against the catalog generated from the actual UI."""

import json
import math
import unittest

if __package__:
    from . import test_scene_settings_policy as policy
else:
    import test_scene_settings_policy as policy


ROOT = policy.ROOT
PACK = ROOT / "package/SKSE/Plugins/CommunityShaders/Presets/Rogue Native"
DARK = PACK.with_name("Rogue Native - Darker Interiors")
LUX = PACK.with_name("Rogue Lux")


def read(path):
    return json.loads((PACK / path).read_text(encoding="utf-8"))


def leaves(document, prefix=()):
    for name, value in document.items():
        if name.startswith("_"):
            continue
        path = (*prefix, name)
        if isinstance(value, dict):
            yield from leaves(value, path)
        else:
            yield path, value


class SceneSettingChecks(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = policy.POLICY_PATH.read_text(encoding="utf-8")

        def rules(name):
            return [policy.normalize_path(path) for path in policy.extract_paths(source, name)]

        cls.blacklist = rules("kSettingBlacklist")
        cls.locations = rules("kLocationFeatureWhitelist")
        cls.weathers = rules("kTimeOfDayFeatureWhitelist")
        cls.catalog = {
            (entry["feature"], *policy.decode_catalog_path(entry["path"]), entry["key"]): entry
            for entry in policy.GENERATOR.build_entries(ROOT) if entry["addressable"]
        }

    def check_control(self, raw, whitelist):
        self.assertIn(tuple(raw), self.catalog.keys(), msg=f"Unregistered setting {raw}")
        entry = self.catalog[tuple(raw)]
        address = policy.normalize_path(policy.catalog_address(entry))
        self.assertTrue(any(policy.is_prefix(path, address) for path in whitelist), raw)
        self.assertFalse(any(policy.is_prefix(path, address) for path in self.blacklist), raw)
        self.assertIn("SceneControllable", entry["flags"], raw)
        self.assertIn("Transitionable", entry["flags"], raw)

    def check_setting(self, raw, value, whitelist):
        self.check_control(raw, whitelist)
        self.check_number(raw, value)

    def check_number(self, raw, value):
        self.assertIn(type(value), (int, float))
        self.assertTrue(math.isfinite(value))
        entry = self.catalog[tuple(raw)]
        if entry["hasNumericBounds"] and entry["editorSemantic"] == "Numeric":
            self.assertLessEqual(entry["minimum"], value, raw)
            self.assertGreaterEqual(entry["maximum"], value, raw)


class RogueNativeTests(SceneSettingChecks):
    def test_reviewed_placed_lights(self):
        path = ROOT / "features/Light Limit Fix/AreaLights/rogue-rooms.json"
        groups = json.loads(path.read_text(encoding="utf-8"))["placed_lights"]
        by_ref = {ref: (g["cell"], g["base"], g["role"]) for g in groups for ref in g["match_refs"]}
        self.assertEqual(len(by_ref), sum(len(g["match_refs"]) for g in groups))
        for cell, count in (("165A3", 25), ("16A04", 44), ("16789", 6)):
            self.assertEqual(sum(c == f"0x{cell}~Skyrim.esm" for c, _, _ in by_ref.values()), count)
        for ref, room, base, source in (
            ("DCB9F", "165A3", "7BA11", "daylight"), ("DCBB3", "165A3", "7BA11", "daylight"),
            ("DCB9B", "165A3", "7BA11", "daylight"), ("DCDCE", "165A3", "B9BE7", "unlit"),
            ("DCD45", "165A3", "B9BE7", "candle"), ("1620A", "16A04", "3611F", "candle"),
            ("16139", "16A04", "CE016", "sky_fill"), ("CBA83", "16789", "CB92C", "candle"),
            ("CBA85", "16789", "10F52E", "daylight"),
        ):
            self.assertEqual(by_ref[f"0x{ref}~Skyrim.esm"], (f"0x{room}~Skyrim.esm", f"0x{base}~Skyrim.esm", source))
        self.assertNotIn("0xCBA82~Skyrim.esm", by_ref)  # Hearth uses the same base as the horn stand.

    def test_weather_uses_allowed_controls(self):
        for root in (PACK, LUX):
            data = read(root / "Weather/Families.json")
            self.assertEqual(data["requires"], ["Skyrim.esm"])
            controls = data["controls"]
            for name, family in data["families"].items():
                with self.subTest(pack=root.name, family=name):
                    self.assertEqual(set(controls), set(family["exterior"]["base"]))
                    self.assertTrue(all(peer is None for peer in family["forms"].values()))
                    for values in family["exterior"].values():
                        for control, number in values.items():
                            self.check_setting(controls[control], number, self.weathers)

    def test_low_sun_and_night_exposure_in_haze(self):
        families = read("Weather/Families.json")["families"]
        # A bright fog bank can fill the meter. Preserve an evening step
        # between the daylight look and the darker night exposure.
        for name in ("Valley mist", "Rain", "Snowfall", "Whiteout"):
            with self.subTest(family=name):
                values = families[name]["exterior"]
                day = values["base"]["ExposureCompensation"]
                night = values["Night"]["ExposureCompensation"]
                for edge in ("Dawn", "Dusk"):
                    self.assertLess(night, values[edge]["ExposureCompensation"])
                    self.assertLess(values[edge]["ExposureCompensation"], day)
                self.assertLessEqual(night, day - 0.5)

        # At the forge, direct shafts through mist must remain softer
        # than the clear-sky treatment at the same low sun angle.
        for period in ("Sunrise", "Sunset"):
            mist = families["Valley mist"]["exterior"][period]["SunShafts"]
            clear = families["Clear"]["exterior"][period]["SunShafts"]
            self.assertGreater(mist, 0.0)
            self.assertLess(mist, clear)

    def test_interiors_use_allowed_controls(self):
        for root in (PACK, DARK, LUX):
            for path in sorted((root / "InteriorOnly").glob("*.json")):
                data = read(path)
                self.assertEqual(path.stem, f"{root.name}_{data['_feature']}")
                for key, number in leaves(data, (data["_feature"],)):
                    self.check_setting(key, number, self.locations)
            for name, room in read(root / "Locations/Rooms.json")["profiles"].items():
                with self.subTest(pack=root.name, room=name):
                    for key, number in leaves(room["settings"]):
                        self.check_setting(key, number, self.locations)

    def test_darker_interiors_preserves_exterior_and_boot_settings(self):
        standard = read("Rogue Native.json")
        darker = read(DARK / (DARK.name + ".json"))
        self.assertEqual(darker["name"], DARK.name)
        for key in ("name", "tags"):
            standard.pop(key)
            darker.pop(key)
        self.assertEqual(standard, darker)
        for folder in ("Weather", "Baseline"):
            paths = {p.name for p in (PACK / folder).glob("*.json")}
            self.assertEqual(paths, {p.name for p in (DARK / folder).glob("*.json")})
            for name in paths:
                original, alternate = (read(root / folder / name) for root in (PACK, DARK))
                if name == "LightLimitFix.json":
                    self.assertTrue(original["HideInteriorGlows"] and original["HideInteriorLowMist"])
                    self.assertTrue(original["EnableNativeFixtureShadows"])
                    self.assertEqual(original["NativeDaylightBlend"], 1.0)
                    for key in ("NativeCandleIntensity", "NativeRoomFill"):
                        self.assertTrue(0 < alternate.pop(key) < original.pop(key) <= 1, key)
                    self.assertFalse(original.pop("HideInteriorBeams"))
                    self.assertTrue(alternate.pop("HideInteriorBeams"))
                self.assertEqual(original, alternate, name)
        self.assertFalse(any(DARK.rglob("SettingsUser.json")))
        self.assertFalse(any(DARK.rglob("NativeEmitters.json")))

    def test_darker_rooms_restrain_fill_and_keep_practical_lights(self):
        normal = read("Locations/Rooms.json")["profiles"]
        darker = read(DARK / "Locations/Rooms.json")["profiles"]
        self.assertEqual(normal.keys(), darker.keys())
        for key, room in darker.items():
            with self.subTest(room=key):
                self.assertEqual(room["cells"], normal[key]["cells"])
                old, new = normal[key]["settings"], room["settings"]
                self.assertLess(new["LinearLighting"]["ambientMult"], old["LinearLighting"]["ambientMult"])
                self.assertGreaterEqual(new["LinearLighting"]["pointLightMult"], 1.0)
                self.assertGreaterEqual(new["LightLimitFix"]["NativeFireIntensity"], 0.9)
                self.assertLess(new["RadianceCascadesGI"]["InteriorFallbackWeight"],
                                old["RadianceCascadesGI"]["InteriorFallbackWeight"])
                hist = new["PostProcessing"]["Histogram Auto Exposure"]["settings"]
                self.assertLess(hist["ExposureCompensation"], 0.0)
                self.assertGreater(hist["AdaptationRange"]["x"], -3.2)
        for room in ("Crypts", "Mines", "Nordic ruins", "Deep caverns"):
            s = darker[room]["settings"]
            self.assertLess(s["LinearLighting"]["ambientMult"], darker["Homes"]["settings"]["LinearLighting"]["ambientMult"])
            self.assertEqual(s["LightLimitFix"]["NativeWindowIntensity"], 0.0)

    def test_lux_leaves_window_and_room_sources_to_the_plugin(self):
        manifest = read(LUX / "Rogue Lux.json")
        self.assertEqual(manifest["name"], LUX.name)
        self.assertEqual(manifest["requiredPlugins"], ["Lux.esp"])
        self.assertNotIn("Effects11", manifest["disableAtBoot"])
        self.assertFalse(manifest["backends"]["effects11"])
        self.assertFalse(read(LUX / "Baseline/PostProcessing.json")["enable_effects11_post_pass"])
        self.assertFalse(read(LUX / "Baseline/ScreenSpaceGI.json")["Enabled"])
        gi = read(LUX / "Baseline/RadianceCascadesGI.json")
        self.assertTrue(gi["Enabled"] and gi["EnableInteriorCache"])
        self.assertEqual(gi["AOPower"], 1.0)
        lights = read(LUX / "Baseline/LightLimitFix.json")
        for flag in ("EnableNativeEmitters", "PreservePlacedLighting", "IgnoreCSLightWindows",
                     "EnableLocalShadows", "EnableNativeFixtureShadows", "FocusCandlelight"):
            self.assertTrue(lights[flag], flag)
        self.assertFalse(lights["HideInteriorBeams"])
        self.assertEqual(lights["NativeWindowIntensity"], 0.0)
        self.assertEqual(lights["NativeDaylightBlend"], 0.0)
        self.assertLessEqual(10 + lights["PlacedLightShadows"], lights["LocalShadowSlots"])
        self.assertTrue(0 < lights["NativeCandleIntensity"] < 1.0)
        rooms = read(LUX / "Locations/Rooms.json")["profiles"]
        stock = read("Locations/Rooms.json")["profiles"]
        self.assertEqual(rooms.keys(), stock.keys())
        for name, room in rooms.items():
            self.assertEqual(room["cells"], stock[name]["cells"])
            self.assertNotIn("LightLimitFix", room["settings"])
        self.assertEqual(rooms["Inns"]["newCellKeywords"], ["LocTypeInn"])
        self.assertEqual(rooms["Dwarven ruins"]["newCellKeywords"], ["LocTypeDungeon", "LocSetDwarvenRuin"])
        self.assertEqual(rooms["Mines"]["newCellKeywords"], ["LocTypeMine", "LocTypeClearable"])
        keywords = [tuple(sorted(room["newCellKeywords"])) for room in rooms.values() if "newCellKeywords" in room]
        self.assertEqual(len(keywords), len(set(keywords)))
        self.assertTrue(all(key and all(tag.startswith("Loc") for tag in key) for key in keywords))
        for name in ("Crypts", "Deep caverns", "Nordic ruins", "Mines"):
            self.assertLess(rooms[name]["settings"]["LinearLighting"]["ambientMult"],
                            rooms["Homes"]["settings"]["LinearLighting"]["ambientMult"])
        for pack in (PACK, DARK):
            for profile in read(pack / "Locations/Rooms.json")["profiles"].values():
                self.assertNotIn("newCellKeywords", profile)
            self.assertFalse(read(pack / "Baseline/LightLimitFix.json").get("PreservePlacedLighting"))
            self.assertFalse(read(pack / (pack.name + ".json")).get("requiredPlugins"))

    def test_skin_is_shared_and_respects_personal_wetness_and_texture_settings(self):
        for pack in (PACK, DARK, LUX):
            boot = read(pack / (pack.name + ".json"))["disableAtBoot"]
            self.assertIs(boot["Skin"], False)
            self.assertIs(boot["SubsurfaceScattering"], False)
            skin = read(pack / "Baseline/Skin.json")
            self.assertEqual(skin, read("Baseline/Skin.json"))
            self.assertTrue(skin["EnableSkin"] and skin["EnableEyeFacePolish"])
            self.assertTrue(0 < skin["EyeSocketOcclusion"] <= 1.5)
            self.assertTrue(skin["DefaultProfile"]["UseSSS"])
            self.assertFalse({"DetailTexture", "MaterialOutputFolder", "WetParams"} & skin.keys())
            blur = read(pack / "Baseline/SubsurfaceScattering.json")
            self.assertEqual(blur, read("Baseline/SubsurfaceScattering.json"))
            self.assertTrue(blur["UseMillimeterDiffusion"])
            self.assertEqual(blur["SSMode"], 1)
            self.assertEqual(blur["BurleySamples"], 16)
            r, g, b, mm = blur["MeanFreePathHuman"]
            self.assertTrue(1 >= r > g >= b > 0)
            self.assertTrue(0 < mm < 10)

    def test_surface_controls_keep_the_existing_ripple_budget(self):
        for pack in (PACK, DARK, LUX):
            self.assertIs(read(pack / (pack.name + ".json"))["disableAtBoot"]["WaterEffects"], False)
            settings = read(pack / "Baseline/WaterEffects.json")
            self.assertEqual(set(settings), {"EnableWaterOptics", "EnableCurrentDetail", "EnableRapidsFoam", "WaterClarity"})
            for key, value in settings.items():
                if key == "WaterClarity":
                    self.assertTrue(0.5 <= value <= 16.0)
                else:
                    self.assertIs(value, True)

    def test_native_requirements_and_exclusive_gi(self):
        pack = read("Rogue Native.json")
        self.assertEqual(pack["backends"]["effects11"], False)
        self.assertNotIn("Effects11", pack["disableAtBoot"])
        for feature in pack["requiredFeatures"]:
            self.assertFalse(pack["disableAtBoot"][feature])
        self.assertFalse(read("Baseline/PostProcessing.json")["enable_effects11_post_pass"])
        self.assertFalse(read("Baseline/ScreenSpaceGI.json")["Enabled"])
        self.assertTrue(pack["disableAtBoot"]["RayTracedGI"])
        gi = read("Baseline/RadianceCascadesGI.json")
        self.assertTrue(gi["Enabled"] and gi["EnableInteriorCache"])
        self.assertEqual(gi["AOPower"], 1.0)
        self.assertFalse(gi["EnableVanillaSSAO"])
        self.assertTrue(read("Baseline/LightLimitFix.json")["EnableNativeEmitters"])
        self.assertFalse(any(PACK.rglob("SettingsUser.json")))
        self.assertFalse(any(PACK.rglob("NativeEmitters.json")))


if __name__ == "__main__":
    unittest.main()
