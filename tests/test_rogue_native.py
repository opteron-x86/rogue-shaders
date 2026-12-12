"""Verify the shipped scene settings against the catalog generated from the actual UI."""

import json
import math
import unittest

from test_scene_settings_policy import (
    GENERATOR, POLICY_PATH, ROOT, catalog_address, extract_paths, is_prefix, normalize_path,
)


PACK = ROOT / "package/SKSE/Plugins/CommunityShaders/Presets/Rogue Native"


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


class RogueNativeTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        policy = POLICY_PATH.read_text(encoding="utf-8")

        def rules(name):
            return [normalize_path(path) for path in extract_paths(policy, name)]

        cls.blacklist = rules("kSettingBlacklist")
        cls.locations = rules("kLocationFeatureWhitelist")
        cls.weathers = rules("kTimeOfDayFeatureWhitelist")
        cls.catalog = {normalize_path(catalog_address(entry)): entry
                       for entry in GENERATOR.build_entries(ROOT)
                       if entry["addressable"] and "SceneControllable" in entry["flags"]}

    def check_setting(self, raw, value, policy):
        address = normalize_path(tuple(key for key in raw if key != "settings"))
        self.assertIn(address, self.catalog.keys(), msg=f"Unregistered setting {raw}")
        self.assertTrue(any(is_prefix(path, address) for path in policy), raw)
        self.assertFalse(any(is_prefix(path, address) for path in self.blacklist), raw)
        self.assertIn(type(value), (int, float))
        self.assertTrue(math.isfinite(value))
        entry = self.catalog[address]
        self.assertIn("Transitionable", entry["flags"], raw)
        if entry["hasNumericBounds"] and entry["editorSemantic"] == "Numeric":
            self.assertLessEqual(entry["minimum"], value, raw)
            self.assertGreaterEqual(entry["maximum"], value, raw)

    def test_weather_uses_allowed_controls(self):
        data = read("Weather/Families.json")
        self.assertEqual(data["requires"], ["Skyrim.esm"])
        controls = data["controls"]
        for name, family in data["families"].items():
            with self.subTest(family=name):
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
        for path in sorted((PACK / "InteriorOnly").glob("*.json")):
            data = read(path)
            for key, number in leaves(data, (data["_feature"],)):
                self.check_setting(key, number, self.locations)
        for name, room in read("Locations/Rooms.json")["profiles"].items():
            with self.subTest(room=name):
                for key, number in leaves(room["settings"]):
                    self.check_setting(key, number, self.locations)

    def test_native_requirements_and_exclusive_gi(self):
        pack = read("Rogue Native.json")
        self.assertEqual(pack["backends"]["effects11"], False)
        self.assertTrue(pack["disableAtBoot"]["Effects11"])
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
