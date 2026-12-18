"""Verify the shipped scene settings against the catalog generated from the actual UI."""

import json
import math
import unittest

if __package__:
    from . import test_scene_settings_policy as policy
else:
    import test_scene_settings_policy as policy


ROOT = policy.ROOT
PACK = ROOT / "package/SKSE/Plugins/CommunityShaders/Presets/Rogue Default PS"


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


class DefaultPresetTests(SceneSettingChecks):
    def test_shipped_layout(self):
        self.assertEqual({p.name for p in PACK.parent.iterdir()}, {"README.md", "Rogue Default PS"})
        for path in ("SKSE/Plugins/CommunityShaders/AreaLights", "Shaders/Features/ProceduralSun.ini",
                     "Shaders/ProceduralSun"):
            self.assertFalse((ROOT / "package" / path).exists(), path)
        self.assertTrue((ROOT / "features/Effects11/Shaders/Effects11/ProceduralSun.hlsli").is_file())

    def test_shipped_presets_leave_upscaling_and_retired_lighting_controls_alone(self):
        removed = {
            "EnableLTCAreaLights", "LTCAreaLightIntensity", "LTCAreaLightMaxDistance", "EnableNativeEmitters",
            "PreservePlacedLighting", "FocusCandlelight", "IgnoreCSLightWindows", "NativeEmitterBudget",
            "NativeWindowIntensity", "NativeFireIntensity", "EnableNativeFixtureShadows", "NativeDaylightBlend",
            "NativeRoomFill", "NativeCandleIntensity", "HideInteriorGlows", "HideEmbersGlow",
            "HideInteriorLowMist", "HideInteriorBeams",
        }
        self.assertFalse(list(PACK.parent.glob("Rogue */Baseline/Upscaling.json")))
        for path in PACK.parent.rglob("*.json"):
            with self.subTest(path=path):
                def check_keys(obj):
                    self.assertFalse(removed.intersection(obj))
                    return obj

                json.loads(path.read_text(encoding="utf-8"), object_hook=check_keys)
        lights = read("Baseline/LightLimitFix.json")
        self.assertIs(lights["EnableLTCPointLights"], True)
        self.assertIs(lights["EnableLocalShadows"], False)
        self.assertEqual(lights["PlacedLightShadows"], 0)

    def test_interiors_use_allowed_controls(self):
        for path in sorted((PACK / "InteriorOnly").glob("*.json")):
            data = read(path)
            self.assertEqual(path.stem, f"{PACK.name}_{data['_feature']}")
            if data["_feature"] in {"ImageBasedLighting", "ExponentialHeightFog"}:
                continue  # Discrete switches are checked against Default Physical Sky.
            for key, number in leaves(data, (data["_feature"],)):
                self.check_setting(key, number, self.locations)
        for name, room in read("Locations/Rooms.json")["profiles"].items():
            with self.subTest(room=name):
                self.assertNotIn("LightLimitFix", room["settings"])
                for key, number in leaves(room["settings"]):
                    self.check_setting(key, number, self.locations)

    def test_room_profiles(self):
        rooms = read("Locations/Rooms.json")["profiles"]
        self.assertEqual(len(rooms), 17)
        cells = [cell for room in rooms.values() for cell in room["cells"]]
        self.assertEqual(len(cells), 515)
        self.assertEqual(len(set(cells)), len(cells))
        self.assertEqual(rooms["Inns"]["newCellKeywords"], ["LocTypeInn"])
        self.assertEqual(rooms["Dwarven ruins"]["newCellKeywords"], ["LocTypeDungeon", "LocSetDwarvenRuin"])
        self.assertEqual(rooms["Mines"]["newCellKeywords"], ["LocTypeMine", "LocTypeClearable"])
        keywords = [tuple(sorted(room["newCellKeywords"])) for room in rooms.values() if "newCellKeywords" in room]
        self.assertEqual(len(keywords), len(set(keywords)))
        self.assertTrue(all(key and all(tag.startswith("Loc") for tag in key) for key in keywords))
        for name in ("Crypts", "Deep caverns", "Nordic ruins", "Mines"):
            self.assertLess(rooms[name]["settings"]["LinearLighting"]["ambientMult"],
                            rooms["Homes"]["settings"]["LinearLighting"]["ambientMult"])

    def test_requirements_and_exclusive_gi(self):
        pack = read("Rogue Default PS.json")
        self.assertEqual(pack["backends"]["effects11"], False)
        self.assertNotIn("Effects11", pack["disableAtBoot"])
        for feature in pack["requiredFeatures"]:
            self.assertFalse(pack["disableAtBoot"][feature])
        self.assertFalse(read("Baseline/PostProcessing.json").get("enable_effects11_post_pass", False))
        self.assertFalse(read("Baseline/ScreenSpaceGI.json")["Enabled"])
        self.assertTrue(pack["disableAtBoot"]["RayTracedGI"])
        gi = read("Baseline/RadianceCascadesGI.json")
        self.assertTrue(gi["Enabled"] and gi["EnableInteriorCache"])
        self.assertEqual(gi["AOPower"], 1.0)
        self.assertFalse(gi["EnableVanillaSSAO"])
        self.assertFalse(any(PACK.rglob("SettingsUser.json")))
        self.assertFalse(any(PACK.rglob("NativeEmitters.json")))


if __name__ == "__main__":
    unittest.main()
