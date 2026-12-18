"""Offline checks for the standalone archive builder. Run from the repository root."""

import hashlib
import io
import json
import posixpath
import re
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path
from unittest.mock import patch
from zipfile import ZipFile

from tools import build_rogue_local as local
from tools import fetch_fsr_sdk as fsr
from tools import fetch_xess_sdk as xess_sdk
from tools import package_rogue_native as release


class NativePackageTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)
        self.plugin = self.root / "CommunityShaders.dll"
        markers = (b"Community Shaders", b"SKSEPlugin_Load", b"SKSEPlugin_Version", b"Rogue Native",
                   b"EnableInteriorCache", b"PlacedLightShadows", b"EnableLTCPointLights",
                   b"UseMillimeterDiffusion", b"EyeSocketOcclusion",
                   b"EnableWaterOptics", b"EnableCurrentDetail", b"ReplaceHearths", b"ReplaceTorchFlames",
                   b"ReplaceCandleFlames")
        self.plugin.write_bytes(fsr._build_synthetic_x64_dll(signed=False) + b"\0".join(markers))

    def sdk(self):
        folder = self.root / "verified"
        payloads = {n: fsr._build_synthetic_x64_dll() + n.encode() for n in release.SDK_FILES}
        with redirect_stdout(io.StringIO()):
            fsr.install_dll_payloads(payloads, folder, "v2.4.0", {n: "/home/user/private/" + n for n in payloads})
        return folder

    def test_checkout_data_layout_and_runtime_coverage(self):
        files = release.inventory(self.plugin, None)
        self.assertIs(files["SKSE/Plugins/CommunityShaders.dll"], self.plugin)
        self.assertEqual(len(files), len({name.casefold() for name in files}))
        self.assertFalse(any(n.startswith(("Data/", "AreaLights/", "Renderdoc/")) for n in files))
        for word in ("arealights/", "lumina ", "effects11", "settingsuser.json", "meta.ini", ".pdb"):
            self.assertFalse(any(word in n.casefold() for n in files), word)
        self.assertNotIn("Shaders/Features/RayTracedGI.ini", files)
        sparse = release.ROOT / "features/Sparse Volumetrics"
        self.assertIn("Shaders/Features/SparseVolumetrics.ini", files)
        self.assertEqual(files[f"{release.PLUGIN}/VolumetricEmitters/defaults.json"], sparse / "Emitters/defaults.json")
        for shader in (sparse / "Shaders/SparseVolumetrics").rglob("*"):
            if shader.is_file():
                self.assertEqual(files[shader.relative_to(sparse).as_posix()], shader)
        for prefix in (*release.PACKS, *release.LOOK_PACKS, *release.QUALITY_PACKS):
            source = release.ROOT / "package" / prefix
            actual = {n for n in files if n.startswith(prefix + "/")}
            expected = {f"{prefix}/{p.relative_to(source).as_posix()}" for p in source.rglob("*") if p.is_file()}
            self.assertTrue(expected)
            if prefix in release.PACKS:
                baseline = f"{prefix}/Baseline/SparseVolumetrics.json"
                expected.add(baseline)
                self.assertEqual(files[baseline], sparse / "Presets/Hearths.json")
            self.assertEqual(actual, expected)
        for name in ("TerrainHelper.esp", "Textures/heightmaps/readme.txt", "COPYING.txt", "EXCEPTIONS.md",
                     "THIRDPARTY.txt", "Shaders/DetailMaps/Sets/CREDITS.md", "Shaders/Features/LinearLighting.ini",
                     f"{release.PLUGIN}/Licenses/THIRD_PARTY.md", f"{release.PLUGIN}/Docs/rogue-native.md",
                     f"{release.PLUGIN}/Docs/rogue-weather.md"):
            self.assertIn(name, files)
        for source, notice in release.NOTICES.items():
            self.assertEqual(files[f"{release.PLUGIN}/Licenses/{notice}"], release.ROOT / source)
        self.assertNotIn(f"{release.FFX}/{fsr.MANIFEST_NAME}", files)
        self.assertNotIn(f"{release.FFX}/{fsr.REQUIRED_DLLS[1]}", files)

    def test_bundled_preset_list_and_descriptions(self):
        files = release.inventory(self.plugin, None)
        prefix = f"{release.PLUGIN}/Presets/"
        additions = {"Rogue Weather", "Rogue Default PS", "Rogue Look - Filmic", "Rogue Look - Nordic", "Rogue Look - True HDR",
                     *local.ROGUE_QUALITY_PACK_NAMES}
        expected = additions | {"Rogue Native", "Rogue Native - Darker Interiors", "Rogue Lux",
                                "Default Physical Sky", "Default Post Processing"}
        self.assertEqual(release.PACK_NAMES[0], "Rogue Native")
        self.assertEqual({f[len(prefix):].split("/")[0] for f in files
                          if f.startswith(prefix) and "/" in f[len(prefix):]}, expected)
        for pack in expected:
            manifest = release.read_object(files[f"{prefix}{pack}/{pack}.json"])
            self.assertEqual(manifest["name"], pack)
            if pack in additions:
                self.assertTrue(manifest["description"].strip())
            else:
                self.assertNotIn("description", manifest)
        for removed in ("Pi-Cho Filmic", "Modern Filmic"):
            self.assertFalse((release.ROOT / "package" / prefix / removed).exists())
            self.assertFalse(release.release_asset(f"{prefix}{removed}/{removed}.json", False))

    def test_local_deploy_merges_terrain_textures_and_copies_plugin(self):
        repo = self.root / "repo"
        features = repo / "features"
        for path in ("Terrain Shadows - Heightmaps/textures/terrain/height.dds",
                     "Other/Textures/other.dds", "Terrain Helper/TerrainHelper.esp"):
            asset = features / path
            asset.parent.mkdir(parents=True, exist_ok=True)
            asset.write_bytes(b"asset")
        mod = self.root / "mod"
        (mod / "Shaders/Upscaling").mkdir(parents=True)
        pdb = self.plugin.with_suffix(".pdb")
        pdb.touch()
        with patch.object(local, "REPO_ROOT", repo), redirect_stdout(io.StringIO()):
            local.deploy_to_mo2(self.plugin, pdb, mod)
        for path in ("Textures/terrain/height.dds", "Textures/other.dds", "TerrainHelper.esp"):
            self.assertEqual((mod / path).read_bytes(), b"asset")
        self.assertNotIn("textures", {p.name for p in mod.iterdir()})

    def test_upgrade_prunes_only_legacy_presets(self):
        repo = self.root / "repo"
        (repo / "features").mkdir(parents=True)
        mod = self.root / "mod"
        (mod / "Shaders/Upscaling").mkdir(parents=True)
        plugin = mod / release.PLUGIN
        presets = plugin / "Presets"
        legacy = ("Lumina Native", "Lumina Weather", "Lumina Lighting")
        for name in (*legacy, "Lumina Weather Custom"):
            (presets / name).mkdir(parents=True)
            (presets / name / "preset.json").write_text("{}", encoding="utf-8")
        settings = plugin / "SettingsUser.json"
        settings.write_text('{"custom": true}', encoding="utf-8")
        source = repo / "package" / release.PLUGIN / "Presets"
        for name in (*legacy, *local.ROGUE_QUALITY_PACK_NAMES):
            (source / name).mkdir(parents=True)
            (source / name / f"{name}.json").write_text("{}", encoding="utf-8")
        pdb = self.plugin.with_suffix(".pdb")
        pdb.touch()
        with patch.object(local, "REPO_ROOT", repo), redirect_stdout(io.StringIO()):
            local.deploy_to_mo2(self.plugin, pdb, mod)
        self.assertEqual({p.name for p in presets.iterdir()}, {"Lumina Weather Custom", *local.ROGUE_QUALITY_PACK_NAMES})
        self.assertEqual((presets / "Lumina Weather Custom/preset.json").read_text(encoding="utf-8"), "{}")
        self.assertEqual(settings.read_text(encoding="utf-8"), '{"custom": true}')

    def test_shared_atmosphere_assets_and_vanilla_sun_presets(self):
        files = release.inventory(self.plugin, None)
        self.assertIn("Shaders/Features/PhysicalSky.ini", files)
        self.assertIn("Shaders/PhysicalSky/VanillaSun.hlsli", files)
        self.assertIn("Shaders/ProceduralLightning/BoltPS.hlsl", files)
        self.assertNotIn("Shaders/Features/ProceduralSun.ini", files)
        self.assertFalse(any(path.startswith("Shaders/ProceduralSun/") or
                             path.endswith("/Baseline/ProceduralSun.json") for path in files))
        for stage in ("LightScattering", "Integrate", "Composite", "Reflection"):
            self.assertIn(f"Shaders/ViewAtmosphere/{stage}.cs.hlsl", files)
        self.assertFalse(any(path.startswith("Shaders/ExponentialHeightFog/VolumetricFog")
                             and path.endswith("CS.hlsl") for path in files))
        for pack, title in release.PACKS.items():
            sky = release.read_object(files[f"{pack}/Baseline/PhysicalSky.json"])
            if title == release.HYBRID_PACK:
                self.assertTrue(sky["proceduralSun"])
            else:
                self.assertFalse(sky["vanillaSun"]["enableVanillaSkySunDisc"])
            manifest = release.read_object(files[f"{pack}/{title}.json"])
            self.assertNotIn("ProceduralSun", manifest["disableAtBoot"])
        post = f"{release.PLUGIN}/Presets/Default Post Processing"
        sky = release.read_object(files[f"{post}/Baseline/PhysicalSky.json"])
        self.assertFalse(sky["enabled"])
        self.assertTrue(sky["vanillaSun"]["enableVanillaSkySunDisc"])
        self.assertEqual(sky["vanillaSun"]["diskIntensity"], 2000.0)
        manifest = release.read_object(files[f"{post}/Default Post Processing.json"])
        self.assertFalse(manifest["disableAtBoot"]["PhysicalSky"])

    def test_default_hearths_and_legacy_flag(self):
        files = release.inventory(self.plugin, None)
        self.assertEqual(files, release.inventory(self.plugin, None, include_hearths=True))
        valid = self.plugin.read_bytes()
        for marker in (b"ReplaceHearths", b"ReplaceTorchFlames", b"ReplaceCandleFlames"):
            self.plugin.write_bytes(valid.replace(marker, b"legacy"))
            for flag in (False, True):
                with self.subTest(marker=marker, flag=flag), self.assertRaisesRegex(ValueError, "hearth replacement"):
                    release.inventory(self.plugin, None, include_hearths=flag)
        self.plugin.write_bytes(valid)
        self.assertNotIn("Shaders/Features/Effects11.ini", files)
        for pack in release.PACKS:
            config = release.read_object(files[f"{pack}/Baseline/SparseVolumetrics.json"])
            self.assertTrue(config["Enabled"] and config["ReplaceHearths"])
            self.assertTrue(config["ReplaceTorchFlames"] and config["ReplaceCandleFlames"])
            self.assertIs(config["HearthSmoke"], False)
            self.assertFalse(config["EnableDynamicSpells"])
            self.assertEqual(config["SpriteReplacementMode"], 0)
        for asset in ("SmokeBoundsCS.hlsl", "AttachedFlame.hlsl", "HearthFlame.hlsli", "FlameCommon.hlsli",
                      "FluidCardCommon.hlsli", "FluidCardSim.hlsli", "FluidCardSimCS.hlsl", "FluidCardRender.hlsl",
                      "FluidCardFlickerCS.hlsl", "HeatShimmerCS.hlsl"):
            path = f"Shaders/SparseVolumetrics/{asset}"
            with self.subTest(asset=asset), self.assertRaisesRegex(ValueError, asset):
                release.validate_files({k: v for k, v in files.items() if k != path})

    def test_effects11_runtime_is_optional_and_contains_no_presets(self):
        plain = release.inventory(self.plugin, None)
        self.assertFalse(set(plain).intersection(release.EFFECTS11_ASSETS))
        with self.assertRaisesRegex(ValueError, "independent Effects 11"):
            release.inventory(self.plugin, None, include_effects11=True)
        with self.plugin.open("ab") as stream:
            stream.write(b"\0Effects 11 Preset\0")
        files = release.inventory(self.plugin, None, include_effects11=True)
        self.assertEqual(set(files) - set(plain), set(release.EFFECTS11_ASSETS))
        for pack, title in release.PACKS.items():
            manifest = release.read_object(files[f"{pack}/{title}.json"])
            self.assertNotIn("Effects11", manifest["disableAtBoot"])
            self.assertNotIn("Effects11", manifest["requiredFeatures"])
            self.assertFalse(manifest["backends"]["effects11"])
        for path in ("Shaders/Features/Effects11.ini", "Shaders/Effects11/SettingsPatches.json",
                     "Shaders/Effects11/QuadVS.hlsl"):
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "Missing native asset"):
                release.validate_files({k: v for k, v in files.items() if k != path})
        for path in ("Shaders/Effects11/stray.fx", "enbseries.ini", "enblocal.ini",
                     "Shaders/Effects11/secret.json", f"{release.PLUGIN}/Effects11/Presets/Test/test.fxh"):
            with self.subTest(path=path), self.assertRaisesRegex(ValueError, "Unexpected Effects 11 payload"):
                release.validate_files({**files, path: b"unrelated"})

    def test_deploy_removes_retired_assets_and_preserves_custom_baselines(self):
        repo = self.root / "repo"
        mod = self.root / "mod"
        (mod / "Shaders/Upscaling").mkdir(parents=True)
        plugin = mod / release.PLUGIN
        for folder in (repo / "features/Light Limit Fix/AreaLights", plugin / "AreaLights"):
            folder.mkdir(parents=True)
            (folder / "native.json").write_text("{}")
        presets = plugin / "Presets"
        for name in (*local.ROGUE_PACK_NAMES, "Rogue Custom"):
            baseline = presets / name / "Baseline"
            baseline.mkdir(parents=True)
            (baseline / "Upscaling.json").write_text("{}")
        pdb = self.plugin.with_suffix(".pdb")
        pdb.touch()
        with patch.object(local, "REPO_ROOT", repo), redirect_stdout(io.StringIO()):
            local.deploy_to_mo2(self.plugin, pdb, mod)
        self.assertFalse(list(mod.rglob("AreaLights")))
        self.assertEqual(list(presets.rglob("Upscaling.json")), [presets / "Rogue Custom/Baseline/Upscaling.json"])

    def test_archive_excludes_obsolete_assets(self):
        files = release.inventory(self.plugin, None)
        archive = self.root / "presets.zip"
        subset = {name: path for name, path in files.items() if name.startswith(release.PLUGIN + "/Presets/")}
        with redirect_stdout(io.StringIO()):
            release.package(subset, archive)
        with ZipFile(archive) as packaged:
            self.assertFalse(any("/AreaLights/" in name or name.endswith("/Baseline/Upscaling.json")
                                 for name in packaged.namelist()))
        for name in ("AreaLights/native.json", f"{release.PLUGIN}/AreaLights/native.json",
                     f"{release.PACK}/Baseline/Upscaling.json"):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "Obsolete"):
                release.package({**files, name: b"{}"}, archive)

    def test_installed_guide_links_resolve(self):
        files = release.inventory(self.plugin, None)
        folder = f"{release.PLUGIN}/Docs"
        for name in release.DOCS:
            guide = files[f"{folder}/{name}"].decode("utf-8")
            for link in re.findall(r"\]\(([^)]+)\)", guide):
                if link.startswith(("https://", "#")):
                    continue
                path, _, anchor = link.partition("#")
                target = posixpath.normpath(posixpath.join(folder, path))
                self.assertIn(target, files)
                if anchor:
                    headings = re.findall(r"^#+\s+(.+)$", files[target].decode("utf-8"), re.MULTILINE)
                    self.assertIn(anchor, {h.casefold().replace(" ", "-") for h in headings}, link)

    def test_shader_includes_resolve_with_exact_case(self):
        files = release.inventory(self.plugin, None)
        optional = {"Effects11/ProceduralSun.hlsli": "EFFECTS11",
                    "Effects11/SkyScattering.hlsli": "EFFECTS11"}
        includes = re.compile(r'^\s*#\s*include\s+"([^"]+)"')
        for name, path in files.items():
            if not name.endswith((".hlsl", ".hlsli")):
                continue
            lines = path.read_text(encoding="utf-8-sig").splitlines()
            for index, line in enumerate(lines):
                match = includes.match(line)
                if not match:
                    continue
                target = match.group(1).replace("\\", "/")
                if any(posixpath.normpath(posixpath.join(root, target)) in files
                       for root in ("Shaders", posixpath.dirname(name))):
                    continue
                with self.subTest(file=name, line=index + 1, include=target):
                    self.assertIn(target, optional)
                    self.assertRegex(lines[index - 1], rf"^\s*#\s*if\s+defined\({optional[target]}\)")

    def test_required_files_and_contents(self):
        files = release.inventory(self.plugin, None)
        presets = f"{release.PLUGIN}/Presets"
        weather = f"{presets}/Rogue Weather"
        hybrid = f"{presets}/Rogue Default PS"
        quality = f"{presets}/Rogue Quality - Balanced"
        manifest = f"{quality}/Rogue Quality - Balanced.json"
        clouds = [name for name in files if name.startswith(f"{weather}/Weather/0x")]
        self.assertEqual(len(clouds), 61)
        for name in ("Shaders/Features/SceneManager.ini", f"{release.PACK}/Baseline/VolumetricLighting.json",
                     clouds[0], f"{weather}/Baseline/RainRefraction.json", f"{weather}/Weather/Families.json",
                     f"{presets}/Rogue Look - Filmic/Rogue Look - Filmic.json",
                     f"{presets}/Rogue Look - Nordic/Baseline/PostProcessing.json",
                     f"{presets}/Rogue Look - True HDR/Baseline/HDRDisplay.json",
                     manifest, f"{quality}/Baseline/PostProcessing.json", f"{quality}/Baseline/PhysicalSky.json",
                     f"{quality}/Baseline/RadianceCascadesGI.json", f"{quality}/Baseline/ViewAtmosphere.json",
                     "Shaders/WaterEffects/WaterOptics.hlsli", f"{release.PACK}/Baseline/WaterEffects.json",
                     "Shaders/SubsurfaceScattering/MillimeterDiffusion.hlsli", "Shaders/Skin/skin_detail_n.dds",
                     f"{release.PACK}/Baseline/Skin.json", f"{release.PACK}/Baseline/SubsurfaceScattering.json",
                     f"{release.PACK} - Darker Interiors/Baseline/LightLimitFix.json",
                     f"{release.PLUGIN}/Presets/Rogue Lux/Baseline/LightLimitFix.json",
                     f"{hybrid}/Baseline/ViewAtmosphere.json", f"{hybrid}/cover.png",
                     next(n for n in files if n.startswith(f"{hybrid}/Weather/")),
                     next(n for n in files if n.startswith(f"{hybrid}/Locations/0x")),
                     next(n for n in files if n.startswith(f"{hybrid}/TimeOfDay/")), f"{release.FFX}/license.md"):
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "Missing"):
                release.validate_files({k: v for k, v in files.items() if k != name})
        invalid = self.root / "invalid.json"
        seed = {"_feature": "PhysicalSky", "_metadata": {}}
        cloud = {**seed, "cloudMap": {"coverage": 1}}
        for name, value in (
            (f"{release.PACK}/Rogue Native.json", {"requiredFeatures": [], "backends": None}),
            (f"{weather}/Weather/Families.json", {"version": 2, "families": {"Clear": {}}}),
            (clouds[0], seed),
            (clouds[0], {"_feature": "PhysicalSky", "cloudMap": cloud["cloudMap"]}),
            (clouds[0], {**cloud, "_metadata": None}),
            (clouds[0], {**cloud, "lightningIntensity": 1.0}),
            (clouds[0], {**seed, "cloudLayer": None}),
            (clouds[0], {**cloud, "cloudMap": {}}),
            (clouds[0], {**cloud, "cloudLayer": {}}),
            (clouds[0], {**cloud, "supercellStorms": [{}]}),
            (f"{presets}/Rogue Look - Filmic/Rogue Look - Filmic.json", {"type": "CS"}),
            (f"{presets}/Rogue Look - Nordic/Baseline/PostProcessing.json", {"COD Bloom": {"enabled": True}}),
            (f"{presets}/Rogue Look - True HDR/Baseline/HDRDisplay.json", {"enableHDR": False}),
            (manifest, {**release.read_object(files[manifest]), "slot": "look"}),
            (manifest, {**release.read_object(files[manifest]), "disableAtBoot": {}}),
            (f"{quality}/Baseline/HDRDisplay.json", {"enableHDR": True}),
            (f"{quality}/Baseline/PostProcessing.json", {"Camera": {"enabled": True}}),
            (f"{quality}/Baseline/PostProcessing.json", {"COD Bloom": {"enabled": True, "settings": {"Threshold": 1.0}}}),
            (f"{quality}/Baseline/PhysicalSky.json", {"enabled": True}),
            (f"{quality}/Baseline/RadianceCascadesGI.json", {"GIStrength": 1.0}),
            (f"{quality}/Baseline/ViewAtmosphere.json", {"enabled": 1}),
            (f"{release.PLUGIN}/Presets/Rogue Lux/Baseline/LightLimitFix.json", {"EnableLocalShadows": False}),
            (f"{release.PACK} - Darker Interiors/Weather/Families.json", {"families": {}}),
            (f"{release.PACK}/Weather/Families.json", {"families": {}}),
            (f"{release.PACK}/Locations/Rooms.json", {"profiles": []}),
            (f"{release.PACK}/InteriorOnly/Rogue Native_LinearLighting.json", {"_feature": "Other"}),
            (f"{hybrid}/Baseline/SparseVolumetrics.json", {"ReplaceHearths": False}),
            (f"{hybrid}/Weather/Families.json", {"families": {"Clear": {}}}),
        ):
            invalid.write_text(json.dumps(value), encoding="utf-8")
            with self.subTest(name=name, value=value), self.assertRaises(ValueError):
                release.validate_files({**files, name: invalid})

    def test_personal_files_and_non_native_presets(self):
        for name in (f"{release.PLUGIN}/AreaLights/native.json", "Shaders/Features/Effects11.INI", "Shaders/EFFECTS11/QuadVS.hlsl", "Shaders/Tests/dev.hlsl",
                     f"{release.PLUGIN}/Presets/LUMINA Lighting/Lumina Lighting.json",
                     f"{release.PLUGIN}/Presets/My profile/My profile.json",
                     f"{release.PLUGIN}/SceneSettings/Location.json"):
            self.assertFalse(release.release_asset(name, False), name)
        for name in ("Shaders/Features/MeTa.Ini", "Shaders/User.DLL", "SKSE/Plugins/CommunityShaders_ImGui.ini",
                     f"{release.PLUGIN}/SETTINGSUSER.JSON", f"{release.PLUGIN}/NativeEmitters.json",
                     f"{release.FFX}/{fsr.MANIFEST_NAME}", "Shaders/test.pdb", "Textures/save.ess"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                release.release_asset(name, False)

    def test_nonportable_paths_and_collisions(self):
        for names in (["Shaders/Game", "Shaders/game"], ["Textures/one", "textures/two"],
                      ["mesh", "mesh/test.nif"], ["x/../y"], ["/Data"], ["a:b"], ["alias. "],
                      ["a\\b"], ["CON.txt"], ["Shaders/test", "Shaders/test"]):
            with self.subTest(names=names), self.assertRaises(ValueError):
                release.check_paths(names)

    def test_reject_invalid_and_development_plugins(self):
        valid = self.plugin.read_bytes()
        for image in (b"not a DLL", fsr._build_synthetic_x64_dll(), valid.replace(b"Rogue Native", b"legacy"),
                      valid.replace(b"PlacedLightShadows", b"legacy"), valid.replace(b"EnableLTCPointLights", b"legacy"),
                      valid + b"\\home\\author\\deps\\CommonLibSSE-NG\\include\\RE\\A.h\0",
                      valid + b"C:\\Users\\Author\\project\\bin\\CommunityShaders.pdb\0",
                      valid + b"Ws2_32.DLL",
                      valid + b"LoopbackServer: listening"):
            self.plugin.write_bytes(image)
            with self.assertRaises(ValueError):
                release.verify_plugin(self.plugin)

    def test_full_sdk_overrides_and_retains_hashes_without_private_metadata(self):
        folder = self.sdk()
        files = release.inventory(self.plugin, folder)
        manifest = files[f"{release.FFX}/{fsr.MANIFEST_NAME}"]
        self.assertNotIn(b"/home/user", manifest)
        self.assertNotIn(b"installed_utc", manifest)
        records = json.loads(manifest)["files"]
        self.assertEqual(set(records), set(release.SDK_FILES))
        for name in release.SDK_FILES:
            source = files[f"{release.FFX}/{name}"]
            self.assertEqual(source, folder / name)
            self.assertEqual(records[name]["sha256"], hashlib.sha256(source.read_bytes()).hexdigest())
        self.assertIn(f"{release.FFX}/license.md", files)

    def test_sdk_fails_closed_before_replacing_an_archive(self):
        folder = self.sdk()
        manifest = folder / fsr.MANIFEST_NAME
        document = json.loads(manifest.read_text(encoding="utf-8"))
        name = fsr.OPTIONAL_FRAMEGEN_DLL
        original = (folder / name).read_bytes()
        files = {k: v for k, v in release.inventory(self.plugin, folder).items() if k.startswith(release.FFX + "/")}
        (folder / name).write_bytes(original + b"changed")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            release.sdk_manifest(folder)
        previous = self.root / "release.zip"
        previous.write_bytes(b"prior release")
        with self.assertRaisesRegex(ValueError, "changed"):
            release.package(files, previous)
        self.assertEqual(previous.read_bytes(), b"prior release")
        (folder / name).write_bytes(fsr._build_synthetic_x64_dll(signed=False))
        with self.assertRaisesRegex(ValueError, "Authenticode"):
            release.sdk_manifest(folder)
        (folder / name).write_bytes(original)
        del document["files"][name]
        manifest.write_text(json.dumps(document), encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            release.sdk_manifest(folder)
        (folder / name).unlink()
        with self.assertRaisesRegex(ValueError, "Missing"):
            release.sdk_manifest(folder)

    def test_reproducible_zip_and_lfs_guard(self):
        files = {"Shaders/Features/Example.ini": b"one", "COPYING.txt": b"two"}
        first, second = (self.root / name for name in ("first.zip", "second.zip"))
        with redirect_stdout(io.StringIO()):
            release.package(files, first)
            release.package(dict(reversed(list(files.items()))), second)
        self.assertEqual(first.read_bytes(), second.read_bytes())
        with ZipFile(first) as archive:
            self.assertEqual(archive.namelist(), sorted(files))
            self.assertEqual(archive.read("COPYING.txt"), b"two")
        with self.assertRaisesRegex(ValueError, "LFS"):
            release.package({"texture.dds": b"version https://git-lfs.github.com/spec/v1\n"}, first)
        self.assertEqual(first.read_bytes(), second.read_bytes())

    def test_optional_xess_sdk_packaging_and_validation(self):
        folder = self.root / "verified_xess"
        dlls = (*xess_sdk.REQUIRED_DLLS, xess_sdk.OPTIONAL_DX11_DLL)
        payloads = {n: xess_sdk._build_synthetic_x64_dll() + n.encode() for n in dlls}
        with redirect_stdout(io.StringIO()):
            xess_sdk.install_dll_payloads(
                payloads,
                folder,
                "v3.0.2",
                {n: "/home/user/private/" + n for n in payloads},
                license_bytes=b"Intel Simplified Software License\n",
            )
        files = release.inventory(self.plugin, None, xess=folder)
        manifest = files[f"{release.XESS}/{xess_sdk.MANIFEST_NAME}"]
        self.assertNotIn(b"/home/user", manifest)
        self.assertNotIn(b"installed_utc", manifest)
        records = json.loads(manifest)["files"]
        self.assertEqual(set(records), set(dlls))
        self.assertIn(f"{release.XESS}/{xess_sdk.LICENSE_FILENAME}", files)
        for name in dlls:
            source = files[f"{release.XESS}/{name}"]
            self.assertEqual(source, folder / name)
            self.assertEqual(records[name]["sha256"], hashlib.sha256(source.read_bytes()).hexdigest())

        # Tampered DLL fails closed before replacing existing ZIP
        orig = (folder / xess_sdk.REQUIRED_DLLS[0]).read_bytes()
        (folder / xess_sdk.REQUIRED_DLLS[0]).write_bytes(orig + b"tampered")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            release.xess_manifest(folder)
        (folder / xess_sdk.REQUIRED_DLLS[0]).write_bytes(orig)

        # Missing LICENSE.txt fails closed
        (folder / xess_sdk.LICENSE_FILENAME).unlink()
        with self.assertRaisesRegex(ValueError, "Missing"):
            release.xess_manifest(folder)


if __name__ == "__main__":
    unittest.main()
