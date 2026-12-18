#!/usr/bin/env python3
"""Build a reproducible, Data-rooted Rogue Native ZIP from a checkout and a release DLL.

The optional --fidelityfx directory must contain the full fetch_fsr_sdk.py
--with-framegen set and its verification manifest. No installed mod tree is copied.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
from collections.abc import Iterable
from pathlib import Path
from tempfile import TemporaryDirectory
from unicodedata import normalize
from zipfile import ZIP_DEFLATED, ZipFile, ZipInfo

if __package__:
    from . import fetch_fsr_sdk as fsr
    from . import fetch_xess_sdk as xess_sdk
    from .build_rogue_local import (
        ROGUE_LOOK_PACK_NAMES, ROGUE_PACK_NAMES, ROGUE_QUALITY_PACK_NAMES, _classify_feature_release_gate,
    )
else:
    import fetch_fsr_sdk as fsr
    import fetch_xess_sdk as xess_sdk
    from build_rogue_local import (
        ROGUE_LOOK_PACK_NAMES, ROGUE_PACK_NAMES, ROGUE_QUALITY_PACK_NAMES, _classify_feature_release_gate,
    )

ROOT = Path(__file__).resolve().parents[1]
PLUGIN = "SKSE/Plugins/CommunityShaders"
LUX_PACK = "Rogue Lux"
WEATHER_PACK = "Rogue Weather"
HYBRID_PACK = "Rogue Default PS"
HYBRID_BASELINES = ("PhysicalSky", "ViewAtmosphere", "ExponentialHeightFog", "ImageBasedLighting",
                    "LinearLighting", "Skylighting", "VolumetricLighting", "SkySync", "RainRefraction",
                    "PostProcessing", "RadianceCascadesGI", "ScreenSpaceGI", "LightLimitFix")
HDR_LOOK = "Rogue Look - True HDR"
PACK_NAMES = ROGUE_PACK_NAMES
PACKS = {f"{PLUGIN}/Presets/{name}": name for name in PACK_NAMES}
LOOK_PACKS = {f"{PLUGIN}/Presets/{name}": name for name in ROGUE_LOOK_PACK_NAMES}
QUALITY_PACKS = {f"{PLUGIN}/Presets/{name}": name for name in ROGUE_QUALITY_PACK_NAMES}
QUALITY_SETTINGS = {
    "RadianceCascadesGI": {"CascadeCount", "NearFieldCascades", "RaySteps", "BaseProbeSpacing",
                           "EnableSpecularGI", "UseWorldSceneProxy"},
    "PhysicalSky": {"cloudHalfResTrace", "marchStepScale", "cloudCascadeShadows", "halfResApShadow"},
    "ViewAtmosphere": {"nearPixelSize", "nearSlices", "middlePixelSize", "middleSlices",
                       "distantPixelSize", "distantSlices"},
}
QUALITY_EFFECTS = {
    "COD Bloom": set(),
    "Local Exposure": {"BlurredLuminanceKernelSize"},
    "Lens Flare": {"FFTResolution", "Intensity", "ThresholdEV"},
    "Physical Glare": {"FFTResolution", "Intensity", "ThresholdEV"},
    "Physical Lens": {"Intensity", "ThresholdEV", "StarburstIntensity"},
    "Depth of Field": {"AutoFocus", "GatherQuality", "BlurQuality", "FNumber", "MaxFarCoCRadius", "MaxNearCoCRadius"},
    "Motion Blur": set(),
    "Sun Rays": {"Quality", "SunIntensity", "MoonIntensity"},
}
PACK = f"{PLUGIN}/Presets/{PACK_NAMES[0]}"
FFX = "Shaders/Upscaling/FidelityFX"
XESS = "Shaders/Upscaling/XeSS"
SDK_FILES = (*fsr.REQUIRED_DLLS, fsr.OPTIONAL_FRAMEGEN_DLL)
XESS_ALLOWED_DLLS = (*xess_sdk.REQUIRED_DLLS, xess_sdk.OPTIONAL_DX11_DLL)
BUNDLED_FFX = (fsr.REQUIRED_DLLS[0], fsr.OPTIONAL_FRAMEGEN_DLL)
STREAMLINE = ("nvngx_dlss.dll", "sl.common.dll", "sl.dlss.dll", "sl.interposer.dll", "sl.pcl.dll", "sl.reflex.dll")
VENDOR_DLLS = {f"{FFX}/{n}" for n in BUNDLED_FFX} | {f"Shaders/Upscaling/Streamline/{n}" for n in STREAMLINE}
RUNTIME = {p.casefold(): p for p in ("Interface", "Shaders", "SKSE", "meshes", "ParticleLights", "Textures")}
PRESETS = {"default physical sky", "default post processing",
           *(name.casefold() for name in (*PACK_NAMES, *ROGUE_LOOK_PACK_NAMES, *ROGUE_QUALITY_PACK_NAMES))}
DOCS = ("rogue-native.md", "rogue-lux.md", "rogue-weather.md", "switch-post-processing.md",
        "native-rcgi.md", "native-post-processing.md",
        "texture-streaming-compatibility.md")
NOTICES = {
    "TRADEMARKS.md": "TRADEMARKS.md",
    "extern/dynamic-lod-streaming/LICENSE": "LICENSE-Dynamic-LOD.txt",
    "extern/dynamic-lod-streaming/core/third_party/meshoptimizer/LICENSE.md": "LICENSE-meshoptimizer.md",
    "extern/sk_hdr_png/LICENSE": "LICENSE-sk_hdr_png.txt",
}
NATIVE_FEATURES = ("LightLimitFix", "LinearLighting", "PostProcessing", "SkySync", "SceneManager",
                   "RadianceCascadesGI", "CloudShadows", "WetnessEffects", "Skylighting", "VolumetricLighting")
PERSONAL = {"meta.ini", "settingsuser.json", "settingsprofile.json", "scenemanager.json", "nativeemitters.json",
            "featuredefaults.json", "communityshaders_imgui.ini", "imgui.ini", "enbseries.ini", "enblocal.ini"}
EXCLUDED = {"arealights", "effects11", "enbseries", "renderdoc", "shadercache", "scenesettings", "profiles", "tests", "__pycache__"}
# The optional runtime contains only RS support assets. Never walk an
# installed effects directory or include an injector or a user's shaders.
EFFECTS11_ASSETS = (
    "Shaders/Features/Effects11.ini",
    *(f"Shaders/Effects11/{name}" for name in (
        "AdaptationSunMaskPS.hlsl", "ApplyVolumetricRaysPS.hlsl", "BlurVolumetricRaysCS.hlsl",
        "ColorCorrectionCS.hlsl", "CopyPS.hlsl", "DownsamplePS.hlsl", "ProceduralSun.hlsli",
        "QuadVS.hlsl", "RaymarchVolumetricRaysPS.hlsl", "SettingsPatches.json", "ShaderPatches.json",
        "SkyScattering.hlsli", "StandardDepthCS.hlsl", "SunRaysPS.hlsl")),
)
ASSETS = {".ini", ".json", ".hlsl", ".hlsli", ".png", ".jpg", ".dds", ".ttf", ".nif", ".wpc", ".md", ".txt", ".license"}
Files = dict[str, Path | bytes]


def check_file(source: Path) -> None:
    if (source.is_symlink() or not source.is_file() or not source.stat().st_size
            or (source.is_relative_to(ROOT) and source.resolve() != source)):
        raise ValueError(f"Missing, linked or empty file {source}")


def verify_plugin(dll: Path) -> None:
    check_file(dll)
    verify_plugin_payload(dll.read_bytes(), dll.name)


def verify_plugin_payload(image: bytes, name: str) -> None:
    fsr.verify_x64_pe_dll(image, name, require_signature=False)
    # Check serialized keys. Optimized string_view comparisons can split the
    # longer preset name across constants. Validate both IDs in validate_pack.
    if not all(marker in image for marker in (b"Community Shaders", b"SKSEPlugin_Load", b"SKSEPlugin_Version",
                                              b"EnableInteriorCache", b"Rogue Native", b"PlacedLightShadows",
                                              b"EnableLTCPointLights", b"UseMillimeterDiffusion", b"EyeSocketOcclusion",
                                              b"EnableWaterOptics", b"EnableCurrentDetail")):
        raise ValueError("Expected a Community Shaders SKSE plugin with Rogue Native support")
    if b"LoopbackServer: listening" in image or b"ws2_32.dll" in image.lower():
        raise ValueError("Build a release DLL with the loopback server disabled")
    # Only scan our own binary. SDK DLLs can contain upstream debug metadata.
    if re.search(rb"(?i)[/\\](?:home|users)[/\\][^/\\\0]{1,96}[/\\][ -~]{1,512}\.(?:cpp|hpp|h|pdb)\0", image):
        raise ValueError("Remap compiler paths before packaging the release DLL")


def verify_hearth_support(image: bytes) -> None:
    if not all(key in image for key in (b"ReplaceHearths", b"ReplaceTorchFlames", b"ReplaceCandleFlames")):
        raise ValueError("This plugin does not support hearth replacement")


def read_object(source: Path) -> dict:
    check_file(source)
    data = json.loads(source.read_text(encoding="utf-8-sig"))
    if not isinstance(data, dict) or not data:
        raise ValueError(f"Expected a nonempty JSON object in {source}")
    return data


def sdk_manifest(sdk: Path) -> bytes:
    """Keep verification data, omitting local source paths, download URLs and installation times."""
    if sdk.is_symlink():
        raise ValueError(f"Linked FidelityFX directory {sdk}")
    manifest = read_object(sdk / fsr.MANIFEST_NAME)
    records = manifest.get("files")
    if not isinstance(records, dict):
        raise ValueError("Missing FidelityFX file records")
    tag = manifest.get("release_tag", "local")
    if not isinstance(tag, str) or not re.fullmatch(r"v?2\.\d+(?:\.\d+)*(?:[-.][a-zA-Z0-9.-]+)?|local(?:-dir|-zip)?", tag):
        raise ValueError("Expected a FidelityFX SDK 2.x or local release tag")
    verified = {}
    for name in SDK_FILES:
        source = sdk / name
        check_file(source)
        payload = source.read_bytes()
        info = fsr.verify_x64_pe_dll(payload, name)
        digest = hashlib.sha256(payload).hexdigest()
        record = records.get(name)
        if not isinstance(record, dict) or str(record.get("sha256", "")).lower() != digest:
            raise ValueError(f"Missing or mismatched FidelityFX SHA-256 for {name}")
        if record.get("size_bytes", len(payload)) != len(payload):
            raise ValueError(f"FidelityFX size mismatch for {name}")
        verified[name] = {"sha256": digest, "size_bytes": len(payload), "authenticode_present": True,
                          "authenticode_size": info["authenticode_size"]}
    clean = {"sdk_repo": fsr.GITHUB_REPO, "release_tag": tag, "files": verified}
    return (json.dumps(clean, indent=2, sort_keys=True) + "\n").encode()


def xess_manifest(xess_dir: Path) -> tuple[bytes, list[str]]:
    """Validate verified Intel XeSS DLLs and license from fetch_xess_sdk.py without private metadata."""
    if xess_dir.is_symlink():
        raise ValueError(f"Linked XeSS directory {xess_dir}")
    manifest = read_object(xess_dir / xess_sdk.MANIFEST_NAME)
    records = manifest.get("files")
    if not isinstance(records, dict):
        raise ValueError("Missing XeSS file records")
    tag = manifest.get("release_tag", "local")
    if not isinstance(tag, str) or not re.fullmatch(r"v?[23]\.\d+(?:\.\d+)*(?:[-.][a-zA-Z0-9.-]+)?|local(?:-dir|-zip)?", tag):
        raise ValueError("Expected an Intel XeSS 2.x/3.x or local release tag")
    check_file(xess_dir / xess_sdk.LICENSE_FILENAME)

    selected_dlls: list[str] = []
    verified: dict[str, dict] = {}
    for name in XESS_ALLOWED_DLLS:
        required = name in xess_sdk.REQUIRED_DLLS
        if not required and name not in records:
            continue
        source = xess_dir / name
        check_file(source)
        payload = source.read_bytes()
        info = xess_sdk.verify_x64_pe_dll(payload, name)
        digest = hashlib.sha256(payload).hexdigest()
        record = records.get(name)
        if not isinstance(record, dict) or str(record.get("sha256", "")).lower() != digest:
            raise ValueError(f"Missing or mismatched XeSS SHA-256 for {name}")
        if record.get("size_bytes", len(payload)) != len(payload):
            raise ValueError(f"XeSS size mismatch for {name}")
        verified[name] = {"sha256": digest, "size_bytes": len(payload), "authenticode_present": True,
                          "authenticode_size": info["authenticode_size"]}
        selected_dlls.append(name)

    clean = {"sdk_repo": xess_sdk.GITHUB_REPO, "release_tag": tag, "files": verified}
    return (json.dumps(clean, indent=2, sort_keys=True) + "\n").encode(), selected_dlls


def check_paths(names: Iterable[str]) -> None:
    """Windows and mod managers collapse path spellings that Linux can keep separate."""
    spellings = {}
    for name in names:
        folded = name.casefold()
        if ("arealights" in folded.split("/") or
                re.search(r"/presets/rogue [^/]+/baseline/upscaling[.]json$", folded)):
            raise ValueError(f"Obsolete package entry {name}")
        parts = name.split("/")
        for index, part in enumerate(parts, 1):
            if (not part or part.endswith((" ", ".")) or re.search(r'[\x00-\x1f<>:"\\|?*]', part)
                    or re.fullmatch(r"(?i)(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\..*)?", part)):
                raise ValueError(f"Unsafe game path {name!r}")
            prefix = "/".join(parts[:index])
            key = normalize("NFC", prefix).casefold()
            is_file = index == len(parts)
            previous = spellings.get(key)
            if previous and (is_file or previous != (prefix, False)):
                raise ValueError(f"Conflicting game paths {previous[0]!r} and {name!r}")
            spellings[key] = (prefix, is_file)


def release_asset(dest: str, replace_sdk: bool) -> bool:
    """Only source assets go into the archive. Never copy a settings or SDK directory wholesale."""
    parts = dest.casefold().split("/")
    if any(p in EXCLUDED or p.startswith(".") for p in parts) or parts[-1] == "effects11.ini":
        return False
    if parts[-1] in PERSONAL:
        raise ValueError(f"Unexpected personal file {dest}")
    if parts[0] == "skse":
        if parts[:3] == ["skse", "plugins", "communityshaders"] and len(parts) > 4:
            if parts[3] == "presets" and parts[4] not in PRESETS | {"readme.md"}:
                return False
            if parts[3] not in ("licenses", "presets", "themes", "translations", "unifiedwatercache"):
                raise ValueError(f"Unexpected plugin data {dest}")
            if parts[3] == "unifiedwatercache" and parts[4:] != ["tamriel_precache.wpc"]:
                raise ValueError(f"Unexpected cache {dest}")
        elif dest != "SKSE/Plugins/BehaviorDataInjector/SnowDeformation_BDI.json":
            raise ValueError(f"Unexpected plugin data {dest}")
    suffix = Path(dest).suffix.casefold()
    if parts[-1] == fsr.MANIFEST_NAME:
        raise ValueError("Provide a verified SDK via --fidelityfx")
    if parts[-1] == xess_sdk.MANIFEST_NAME:
        raise ValueError("Provide a verified XeSS SDK via --xess")
    if suffix == ".dll":
        if dest not in VENDOR_DLLS:
            raise ValueError(f"Unexpected binary {dest}")
        return not (replace_sdk and dest.startswith(f"{FFX}/"))
    if suffix not in ASSETS and parts[-1] != "license":
        raise ValueError(f"Unexpected release file {dest}")
    return True


def validate_files(files: Files) -> None:
    check_paths(files)
    required = [
        f"{PLUGIN}.dll", "TerrainHelper.esp", "THIRDPARTY.txt", "COPYING.txt", "EXCEPTIONS.md",
        f"{PLUGIN}/Translations/en.json", f"{PLUGIN}/Licenses/THIRD_PARTY.md",
        f"{PLUGIN}/Licenses/LICENSE-Perapechka-MIT.txt", f"{PLUGIN}/Licenses/LICENSE-SebH-MIT.txt",
        "Shaders/Lighting.hlsl", "Shaders/DeferredCompositeCS.hlsl", "Shaders/LightLimitFix/LightLimitFix.hlsli",
        "Shaders/RadianceCascadesGI/PrepareProbes.cs.hlsl",
        "Shaders/RadianceCascadesGI/TraceCascade.cs.hlsl", "Shaders/RadianceCascadesGI/CaptureInterior.cs.hlsl",
        "Shaders/PostProcessing/HistogramAutoExposure/histogram.cs.hlsl", "Shaders/PostProcessing/LUT/LutEval.hlsli",
        "Shaders/PostProcessing/ColorGrading/Include/RenoDX.MIT.LICENSE", "Shaders/ProceduralLightning/LICENSE",
        "Shaders/DetailMaps/Rules/Default.json", "Shaders/DetailMaps/Sets/CREDITS.md", f"{FFX}/license.md",
        "Shaders/Upscaling/Streamline/license.txt", "Shaders/Upscaling/Streamline/nvngx_dlss.license.txt",
        "Shaders/Upscaling/Streamline/reflex.license.txt",
    ]
    required += sorted(VENDOR_DLLS)
    for path in files:
        parts = path.casefold().split("/")
        if ("effects11" in parts or "enbseries" in parts or parts[-1] in {"effects11.ini", "enbseries.ini", "enblocal.ini"}
                or path.casefold().endswith((".fx", ".fxh", ".dllplugin"))) and path not in EFFECTS11_ASSETS:
            raise ValueError(f"Unexpected Effects 11 payload {path}")
    if any(name in files for name in EFFECTS11_ASSETS):
        required += EFFECTS11_ASSETS
    if "Shaders/Features/SparseVolumetrics.ini" in files:
        required += [f"Shaders/SparseVolumetrics/{name}" for name in (
            "HearthCS.hlsl", "HearthFlame.hlsli", "AttachedFlame.hlsl", "FlameCommon.hlsli",
            "FluidCardCommon.hlsli", "FluidCardSim.hlsli", "FluidCardSimCS.hlsl",
            "FluidCardRender.hlsl", "FluidCardFlickerCS.hlsl", "HeatShimmerCS.hlsl",
            "SmokeBoundsCS.hlsl", "FluidRaymarchCS.hlsl",
            "FluidCompositeCS.hlsl", "FluidAdvectCombustCS.hlsl", "FluidProjectCS.hlsl",
            "FluidInjectCS.hlsl", "Common.hlsli")]
        required.append(f"{PLUGIN}/VolumetricEmitters/defaults.json")
        required += [f"{pack}/Baseline/SparseVolumetrics.json" for pack in PACKS]
    if f"{FFX}/{fsr.MANIFEST_NAME}" in files:
        required += [f"{FFX}/{n}" for n in SDK_FILES]
    if f"{XESS}/{xess_sdk.MANIFEST_NAME}" in files:
        required += [f"{XESS}/{n}" for n in xess_sdk.REQUIRED_DLLS]
        required.append(f"{XESS}/{xess_sdk.LICENSE_FILENAME}")
    required += [f"Shaders/SnowCover/default/main{s}.dds" for s in ("", "_n", "_rmaos")]
    required += [f"Interface/CommunityShaders/Icons/glyphs/{n}" for n in (
        "fa-solid-900.ttf", "game-icons.ttf", "tabler-icons.ttf",
        "Font-Awesome-LICENSE.txt", "Game-Icons-LICENSE.txt", "Tabler-Icons-LICENSE.txt")]
    required += ["Shaders/Water.hlsl", "Shaders/Effect.hlsl", "Shaders/Features/WaterEffects.ini",
                 "Shaders/WaterEffects/WaterOptics.hlsli", "Shaders/WaterEffects/WaterCaustics.hlsli"]
    required += [f"Shaders/ViewAtmosphere/{stage}.cs.hlsl"
                 for stage in ("LightScattering", "Integrate", "Composite", "Reflection")]
    if "Shaders/Features/PhysicalSky.ini" in files:
        required.append("Shaders/PhysicalSky/VanillaSun.hlsli")
    if "Shaders/PhysicalSky/NdfNoise.cs.hlsl" in files:
        required.append("Shaders/PhysicalSky/WeatherMip.cs.hlsl")
    required += ["Shaders/Features/Skin.ini", "Shaders/Features/SubsurfaceScattering.ini",
                 "Shaders/Skin/Skin.hlsli", "Shaders/Skin/skin_detail_n.dds"]
    required += [f"Shaders/SubsurfaceScattering/{n}" for n in (
        "DiffuseExtractionCS.hlsl", "SeparableSSSCS.hlsl", "SSSCommon.hlsli", "MillimeterDiffusion.hlsli")]
    baselines = (*NATIVE_FEATURES, "WaterEffects", "Skin", "SubsurfaceScattering", "ScreenSpaceGI",
                 "ExponentialHeightFog", "ImageBasedLighting", "PhysicalSky")
    for pack, title in PACKS.items():
        if title == HYBRID_PACK:
            validate_hybrid(files, pack)
            continue
        required += [f"{pack}/{n}" for n in (f"{title}.json", "Locations/Rooms.json", "Weather/Families.json", "cover.png")]
        required += [f"{pack}/Baseline/{n}.json" for n in baselines if n != "SceneManager"]
        interiors = ["LinearLighting", "PostProcessing", "RadianceCascadesGI"]
        if title == WEATHER_PACK:
            interiors.extend(("ImageBasedLighting", "ExponentialHeightFog"))
        required += [f"{pack}/InteriorOnly/{title}_{n}.json" for n in interiors]
        if title == WEATHER_PACK:
            required += [f"{pack}/Baseline/{n}.json" for n in (
                "CapsuleShadows", "RainRefraction", "TreeWind", "ProceduralAurora", "ProceduralLightning")]
    for pack, title in LOOK_PACKS.items():
        required += [f"{pack}/{title}.json", f"{pack}/Baseline/PostProcessing.json"]
        if title == HDR_LOOK:
            required.append(f"{pack}/Baseline/HDRDisplay.json")
    for name in required:
        if name not in files:
            raise ValueError(f"Missing native asset {name}")
    for pack, title in PACKS.items():
        validate_pack(files, pack, title)
    for pack, title in LOOK_PACKS.items():
        validate_look(files, pack, title)
    for pack, title in QUALITY_PACKS.items():
        validate_quality(files, pack, title)


def validate_hybrid(files: Files, pack: str) -> None:
    sky = ROOT / "features/Physical Sky" / PLUGIN / "Presets/Default Physical Sky"
    interiors = ("LinearLighting", "PostProcessing", "RadianceCascadesGI", "ImageBasedLighting", "ExponentialHeightFog")
    expected = {f"{pack}/{HYBRID_PACK}.json", f"{pack}/cover.png", f"{pack}/Locations/Rooms.json"}
    expected.update(f"{pack}/Baseline/{feature}.json" for feature in HYBRID_BASELINES)
    expected.update(f"{pack}/InteriorOnly/{HYBRID_PACK}_{feature}.json" for feature in interiors)
    for folder, count in (("Weather", 82), ("TimeOfDay", 6), ("Locations", 14)):
        overrides = list((sky / folder).glob("*/*.json"))
        if len(overrides) != count:
            raise ValueError(f"Missing or unexpected {folder} files in {sky}")
        expected.update(f"{pack}/{folder}/{p.parent.name}/{p.name.replace(sky.name, HYBRID_PACK)}" for p in overrides)
    sparse = f"{pack}/Baseline/SparseVolumetrics.json"
    if sparse in files:
        expected.add(sparse)
        if read_object(files[sparse]) != read_object(ROOT / "features/Sparse Volumetrics/Presets/Hearths.json"):
            raise ValueError(f"Invalid hearth settings for {HYBRID_PACK}")
    actual = {name for name in files if name.startswith(f"{pack}/")}
    if actual != expected:
        raise ValueError(f"Missing or unexpected files for {HYBRID_PACK}: {sorted(expected ^ actual)}")


def validate_look(files: Files, pack: str, title: str) -> None:
    manifest = read_object(files[f"{pack}/{title}.json"])
    if manifest.get("name") != title or manifest.get("type") != "Baseline" or manifest.get("slot") != "look":
        raise ValueError(f"Invalid look manifest for {title}")
    baseline = f"{pack}/Baseline/"
    allowed = {baseline + "PostProcessing.json"}
    if title == HDR_LOOK:
        allowed.add(baseline + "HDRDisplay.json")
    if {name for name in files if name.startswith(baseline)} != allowed:
        raise ValueError(f"Unexpected baseline files for {title}")
    post = read_object(files[baseline + "PostProcessing.json"])
    grade = post.get("Color Grading and Tone Mapping")
    if (not isinstance(grade, dict) or grade.get("enabled") is not True
            or not isinstance(grade.get("settings"), dict) or grade["settings"].get("useOpenDrt") is not True
            or post.keys() - {"Color Grading and Tone Mapping", "Camera", "Vignette", "LUT", "Physical Glare",
                              "Physical Lens", "Depth of Field", "Motion Blur"}):
        raise ValueError(f"Invalid look settings for {title}")
    if title == HDR_LOOK and read_object(files[f"{pack}/Baseline/HDRDisplay.json"]).get("enableHDR") is not True:
        raise ValueError(f"Missing HDR output for {title}")


def validate_quality(files: Files, pack: str, title: str) -> None:
    """Keep the quality slot independent of scene controls, feature switches and looks."""
    manifest_path = f"{pack}/{title}.json"
    baseline = f"{pack}/Baseline/"
    required = {manifest_path, baseline + "PostProcessing.json"}
    required.update(f"{baseline}{name}.json" for name in QUALITY_SETTINGS)
    actual = {name for name in files if name.startswith(f"{pack}/")}
    if actual != required:
        raise ValueError(f"Missing or unexpected files for {title}: {sorted(required ^ actual)}")
    manifest = read_object(files[manifest_path])
    if (manifest.get("name") != title or manifest.get("type") != "Baseline" or manifest.get("slot") != "quality"
            or "disableAtBoot" in manifest or "requiredFeatures" in manifest):
        raise ValueError(f"Invalid quality manifest for {title}")
    for feature, keys in QUALITY_SETTINGS.items():
        if read_object(files[f"{baseline}{feature}.json"]).keys() != keys:
            raise ValueError(f"Invalid {feature} settings for {title}")
    post = read_object(files[baseline + "PostProcessing.json"])
    for effect, group in post.items():
        if (effect not in QUALITY_EFFECTS or not isinstance(group, dict) or group.keys() - {"enabled", "settings"}
                or not isinstance(group.get("enabled"), bool)):
            raise ValueError(f"Invalid quality effect {effect} for {title}")
        settings = group.get("settings", {})
        if not isinstance(settings, dict) or settings.keys() - QUALITY_EFFECTS[effect]:
            raise ValueError(f"Invalid {effect} settings for {title}")


def validate_weather(files: Files, pack: str, data: dict) -> None:
    families = data["families"]
    if (data.get("version") != 3 or len(families) != 11
            or not all(isinstance(row, dict) and isinstance(row.get("forms"), dict) and row["forms"]
                       for row in families.values())):
        raise ValueError("Invalid Rogue Weather families")
    forms = [key for row in families.values() for key in row["forms"]]
    expected = {f"{pack}/Weather/{key}/{WEATHER_PACK}_PhysicalSky.json" for key in forms}
    actual = {name for name in files if name.startswith(f"{pack}/Weather/") and name != f"{pack}/Weather/Families.json"}
    if len(forms) != 61 or len(expected) != 61:
        raise ValueError("Expected 61 distinct Rogue Weather records")
    if actual != expected:
        raise ValueError(f"Missing or unexpected Rogue Weather cloud files: {sorted(expected ^ actual)}")


def validate_pack(files: Files, pack: str, title: str) -> None:
    manifest = read_object(files[f"{pack}/{title}.json"])
    features = manifest.get("requiredFeatures")
    boot = manifest.get("disableAtBoot")
    backends = manifest.get("backends")
    if (manifest.get("name") != title or not isinstance(features, list) or not all(isinstance(f, str) for f in features)
            or not set(NATIVE_FEATURES).issubset(features) or len(set(features)) != len(features)
            or not isinstance(boot, dict) or "Effects11" in boot or "Effects11" in features
            or not isinstance(backends, dict) or backends.get("effects11") is not False
            or manifest.get("requiredPlugins", []) != (["Lux.esp"] if title == LUX_PACK else [])):
        raise ValueError(f"Invalid preset manifest for {title}")
    if title in (WEATHER_PACK, HYBRID_PACK) and (
            manifest.get("type") != "CS" or not {"PhysicalSky", "ExponentialHeightFog"}.issubset(features)):
        raise ValueError(f"Invalid atmosphere requirements for {title}")
    lighting = read_object(files[f"{pack}/Baseline/LightLimitFix.json"])
    if (lighting.get("EnableLTCPointLights") is not True or lighting.get("EnableLocalShadows") is not (title == LUX_PACK)
            or lighting.get("PlacedLightShadows") != (6 if title == LUX_PACK else 0)):
        raise ValueError(f"Incorrect light settings for {title}")
    if title == HYBRID_PACK and (boot.get("RayTracedGI") is not True or boot.get("ImageBasedLighting") is not False
                                 or boot.get("RainRefraction") is not False):
        raise ValueError(f"Invalid startup settings for {title}")
    for feature in features:
        if boot.get(feature) is not False or f"Shaders/Features/{feature}.ini" not in files:
            raise ValueError(f"Missing or disabled required feature {feature}")
    for name, path in files.items():
        if name.startswith(f"{pack}/") and name.endswith(".json"):
            data = read_object(path)
            hybrid_override = title == HYBRID_PACK and Path(name).parent.parent.name in {"Weather", "TimeOfDay", "Locations"}
            if "/InteriorOnly/" in name or hybrid_override:
                if Path(name).stem != f"{title}_{data.get('_feature')}":
                    raise ValueError(f"Incorrect feature key in {name}")
            for suffix, key in (("Locations/Rooms.json", "profiles"), ("Weather/Families.json", "families")):
                if name.endswith(suffix) and (not isinstance(data.get(key), dict) or not data[key]):
                    raise ValueError(f"No {key} in {name}")
            if title == WEATHER_PACK and name == f"{pack}/Weather/Families.json":
                validate_weather(files, pack, data)
            elif title == WEATHER_PACK and name.startswith(f"{pack}/Weather/"):
                keys = data.keys() - {"_feature", "_metadata"}
                if (data.get("_feature") != "PhysicalSky" or not isinstance(data.get("_metadata"), dict)
                        or not keys or keys - {"cloudLayer", "cloudMap", "supercellStorms"}
                        or any(not isinstance(data[key], dict) or not data[key] for key in keys)):
                    raise ValueError(f"Invalid cloud overwrite in {name}")


def install_guide(source: Path) -> bytes:
    """Label repository-only examples in an installed copy."""
    check_file(source)
    text = source.read_text(encoding="utf-8")
    text = re.sub(r"\[([^\]\n]+)\]\(\.\./((?:tests|src)/[^)\n]+)\)",
                  lambda link: f"{link[1]} (source tree, `{link[2]}`)", text)
    return text.encode("utf-8")


def inventory(dll: Path, sdk: Path | None, *, xess: Path | None = None, include_hearths: bool = False, include_effects11: bool = False) -> Files:
    verify_plugin(dll)
    files: Files = {}

    def add(source: Path | bytes, dest: str) -> None:
        if dest in files:
            raise ValueError(f"Duplicate game path {dest}")
        if isinstance(source, Path):
            check_file(source)
        files[dest] = source

    def tree(folder: Path, prefix: str) -> None:
        if folder.is_symlink() or not folder.is_dir():
            raise ValueError(f"Missing or linked source directory {folder}")
        for source in sorted(folder.rglob("*")):
            if source.is_symlink():
                raise ValueError(f"Linked source {source}")
            if source.is_dir():
                continue
            dest = prefix + source.relative_to(folder).as_posix()
            if release_asset(dest, sdk is not None):
                add(source, dest)

    def runtime(folder: Path) -> None:
        if folder.is_symlink() or not folder.is_dir():
            raise ValueError(f"Missing or linked source directory {folder}")
        for directory in sorted(folder.iterdir()):
            root = RUNTIME.get(directory.name.casefold())
            if root:
                tree(directory, root + "/")

    runtime(ROOT / "package")
    if include_effects11:
        if b"Effects 11 Preset" not in dll.read_bytes():
            raise ValueError("This plugin does not support independent Effects 11 preset selection")
        support = ROOT / "features/Effects11"
        for name in EFFECTS11_ASSETS:
            source = support / name
            if any(p.is_symlink() for p in (support, source.parent, source.parent.parent)):
                raise ValueError(f"Linked Effects 11 asset path {name}")
            add(source, name)
    tree(ROOT / "src/Menu/Icons/glyphs", "Interface/CommunityShaders/Icons/glyphs/")
    tree(ROOT / "packs/Detail Maps Pack/Shaders", "Shaders/")
    for feature in sorted((ROOT / "features").iterdir()):
        if not feature.is_dir() or feature.name.casefold() == "effects11":
            continue
        if feature.is_symlink():
            raise ValueError(f"Linked feature {feature}")
        hearths = feature.name == "Sparse Volumetrics"
        if _classify_feature_release_gate(feature)[0] and not (hearths and include_hearths):
            continue
        runtime(feature)
        if hearths:
            verify_hearth_support(dll.read_bytes())
            add(feature / "Emitters/defaults.json", f"{PLUGIN}/VolumetricEmitters/defaults.json")
            for pack in PACKS:
                add(feature / "Presets/Hearths.json", f"{pack}/Baseline/SparseVolumetrics.json")
    for name in ("COPYING.txt", "EXCEPTIONS.md"):
        add(ROOT / name, name)
        add(ROOT / name, f"{PLUGIN}/Licenses/{name}")
    for source, notice in NOTICES.items():
        add(ROOT / source, f"{PLUGIN}/Licenses/{notice}")
    for name in DOCS:
        add(install_guide(ROOT / "docs" / name), f"{PLUGIN}/Docs/{name}")
    add(ROOT / "features/Screenshot/THIRDPARTY.txt", "THIRDPARTY.txt")
    add(ROOT / "features/Terrain Helper/TerrainHelper.esp", "TerrainHelper.esp")
    add(dll, f"{PLUGIN}.dll")
    if sdk:
        add(sdk_manifest(sdk), f"{FFX}/{fsr.MANIFEST_NAME}")
        for name in SDK_FILES:
            add(sdk / name, f"{FFX}/{name}")
    if xess:
        xess_manifest_bytes, xess_dlls = xess_manifest(xess)
        add(xess_manifest_bytes, f"{XESS}/{xess_sdk.MANIFEST_NAME}")
        add(xess / xess_sdk.LICENSE_FILENAME, f"{XESS}/{xess_sdk.LICENSE_FILENAME}")
        for name in xess_dlls:
            add(xess / name, f"{XESS}/{name}")
    validate_files(files)
    return files


def package(files: Files, destination: Path) -> None:
    if destination.suffix.lower() != ".zip" or destination.is_symlink():
        raise ValueError("Choose a .zip file as the output")
    check_paths(files)
    manifest = files.get(f"{FFX}/{fsr.MANIFEST_NAME}")
    sdk_files = json.loads(manifest)["files"] if isinstance(manifest, bytes) else {}
    xess_manifest_blob = files.get(f"{XESS}/{xess_sdk.MANIFEST_NAME}")
    xess_files = json.loads(xess_manifest_blob)["files"] if isinstance(xess_manifest_blob, bytes) else {}
    destination.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(dir=destination.parent) as scratch:
        output = Path(scratch) / "staging.zip"
        with ZipFile(output, "w") as archive:
            for name, source in sorted(files.items()):
                entry = ZipInfo(name)
                entry.create_system = 3
                entry.external_attr = 0o100644 << 16
                if isinstance(source, Path):
                    check_file(source)
                payload = source if isinstance(source, bytes) else source.read_bytes()
                if name == f"{PLUGIN}.dll":
                    verify_plugin_payload(payload, name)
                    if "Shaders/Features/SparseVolumetrics.ini" in files:
                        verify_hearth_support(payload)
                elif name in VENDOR_DLLS:
                    fsr.verify_x64_pe_dll(payload, name)
                if payload.startswith(b"version https://git-lfs.github.com/spec/v1"):
                    raise ValueError(f"Unfetched Git LFS asset {name}")
                if name.startswith(f"{FFX}/") and name.endswith(".dll") and sdk_files:
                    if hashlib.sha256(payload).hexdigest() != sdk_files[Path(name).name]["sha256"]:
                        raise ValueError(f"FidelityFX file changed during packaging: {name}")
                if name.startswith(f"{XESS}/") and name.endswith(".dll") and xess_files:
                    if hashlib.sha256(payload).hexdigest() != xess_files[Path(name).name]["sha256"]:
                        raise ValueError(f"XeSS file changed during packaging: {name}")
                archive.writestr(entry, payload, compress_type=ZIP_DEFLATED, compresslevel=6)
        with ZipFile(output) as archive:
            if archive.namelist() != sorted(files) or archive.testzip() is not None:
                raise ValueError("Failed ZIP verification")
        checksum = fsr.sha256_file(output)
        os.replace(output, destination)
    print(f"Verified {len(files)} files, {destination.stat().st_size} bytes")
    print(f"{checksum}  {destination.name}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dll", required=True, type=Path, help="Release CommunityShaders.dll")
    parser.add_argument("--fidelityfx", type=Path, help="Verified FidelityFX directory including SDK manifest")
    parser.add_argument("--xess", type=Path, help="Verified Intel XeSS directory including SDK manifest and LICENSE.txt")
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--include-hearths", action="store_true",
                        help="Compatibility option. Sparse Volumetrics is included by default.")
    parser.add_argument("--include-effects11", action="store_true",
                        help="Include RS support for player-supplied Effects 11 presets")
    args = parser.parse_args()
    try:
        package(inventory(args.dll, args.fidelityfx, xess=args.xess, include_hearths=args.include_hearths,
                          include_effects11=args.include_effects11), args.output)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
