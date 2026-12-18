#!/usr/bin/env python3
"""Fast 100%-local Linux -> Windows x64 build & MO2 staging script for Rogue Shaders.

Uses 32-thread clang-cl + lld-link + ninja against xwin + prebuilt vcpkg/CommonLibSSE sysroot.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
# Only CS packs receive the shared hearth baseline.
ROGUE_PACK_NAMES = ("Rogue Native", "Rogue Native - Darker Interiors", "Rogue Lux", "Rogue Weather")
ROGUE_LOOK_PACK_NAMES = ("Rogue Look - Filmic", "Rogue Look - Nordic", "Rogue Look - True HDR")
ROGUE_QUALITY_PACK_NAMES = ("Rogue Quality - Performance", "Rogue Quality - Balanced",
                            "Rogue Quality - Visuals", "Rogue Quality - Cinematic")
LEGACY_PRESET_NAMES = ("Lumina Native", "Lumina Weather", "Lumina Lighting")

_TRUTHY_INI_VALUES = {"true", "1", "yes", "on"}
_ALPHA_RE = re.compile(r"(?:^|[\r\n])[ \t]*[Aa]lpha[ \t]*=[ \t]*([A-Za-z0-9]+)")
_BETA_RE = re.compile(r"(?:^|[\r\n])[ \t]*[Bb]eta[ \t]*=[ \t]*([A-Za-z0-9]+)")
_UNRELEASED_RE = re.compile(r"(?:^|[\r\n])[ \t]*[Uu]nreleased[ \t]*=[ \t]*([A-Za-z0-9]+)")


def required_path(variable: str, purpose: str) -> Path:
    value = os.environ.get(variable)
    if not value:
        raise SystemExit(f"Set {variable} to {purpose}.")
    return Path(value)


def ninja_escape(p: str) -> str:
    return p.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def quote_arg(a: str) -> str:
    if any(ch in a for ch in (" ", "\t", '"', "'", "(", ")")):
        return '"' + a.replace('"', '\\"') + '"'
    return a


def write_if_changed(path: Path, text: str) -> None:
    if not path.is_file() or path.read_text(encoding="utf-8") != text:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")


def ensure_sysroot_and_codegen(sysroot: Path) -> Path:
    bs_sys = required_path("RS_BS_ROOT", "the Bottled-Shaders checkout") / ".local-sysroot"
    gen = sysroot / "generated"
    gen.mkdir(parents=True, exist_ok=True)
    for sub in ("vcpkg", "libs", "vc", "bin"):
        src = bs_sys / sub
        dst = sysroot / sub
        if src.exists() and not dst.exists():
            dst.symlink_to(src)

    # 1. SceneSettingsCatalog
    subprocess.run(
        [
            sys.executable,
            str(REPO_ROOT / "cmake" / "generate_scene_settings_catalog.py"),
            "--source-dir", str(REPO_ROOT),
            "--out-dir", str(gen),
            "--min-entries", "645",
            "--min-controllable", "538",
            "--min-controllable-features", "34",
            "--feature-floors", str(REPO_ROOT / "cmake" / "scene_settings_catalog_floors.json"),
            "--stamp", str(gen / "SceneSettingsCatalog.stamp"),
        ],
        check=True,
    )

    # 2. FeatureVersions.h
    fv_entries, core_names, alpha_names, beta_names, unrel_names = [], [], [], [], []
    for ini in sorted(REPO_ROOT.glob("features/*/Shaders/Features/*.ini")):
        feat = ini.stem
        txt = ini.read_text(encoding="utf-8-sig", errors="ignore")
        m = re.search(r"Version\s*=\s*(\d+)-(\d+)-(\d+)", txt)
        if m:
            fv_entries.append(f'\t\t{{"{feat}"sv, {{{m.group(1)},{m.group(2)},{m.group(3)}}}}}')
        ma = _ALPHA_RE.search(txt)
        mb = _BETA_RE.search(txt)
        mu = _UNRELEASED_RE.search(txt)
        if ma and ma.group(1).lower() in _TRUTHY_INI_VALUES:
            alpha_names.append(f'\t\t"{feat}"sv')
        elif mb and mb.group(1).lower() in _TRUTHY_INI_VALUES:
            beta_names.append(f'\t\t"{feat}"sv')
        if mu and mu.group(1).lower() in _TRUTHY_INI_VALUES:
            unrel_names.append(f'\t\t"{feat}"sv')
        if (ini.parent.parent.parent / "CORE").exists():
            core_names.append(f'\t\t"{feat}"sv')

    fv_tmpl = (REPO_ROOT / "cmake" / "FeatureVersions.h.in").read_text(encoding="utf-8")
    fv_out = (
        fv_tmpl.replace("@FEATURE_VERSIONS@", ",\n".join(fv_entries))
        .replace("@FEATURE_CORE_NAMES@", ",\n".join(core_names))
        .replace("@FEATURE_ALPHA_NAMES@", ",\n".join(alpha_names))
        .replace("@FEATURE_BETA_NAMES@", ",\n".join(beta_names))
        .replace("@FEATURE_UNRELEASED_NAMES@", ",\n".join(unrel_names))
    )
    write_if_changed(gen / "FeatureVersions.h", fv_out)

    # 3. ThemePresets.h
    themes = sorted(
        p.stem for p in (REPO_ROOT / "package" / "SKSE" / "Plugins" / "CommunityShaders" / "Themes").glob("*.json")
    )
    tp_tmpl = (REPO_ROOT / "cmake" / "ThemePresets.h.in").read_text(encoding="utf-8")
    tp_out = tp_tmpl.replace("@THEME_PRESET_COUNT@", str(len(themes))).replace(
        "@THEME_PRESET_NAMES@", ",\n".join(f'\t\t"{t}"' for t in themes)
    )
    write_if_changed(gen / "ThemePresets.h", tp_out)

    # 4. Plugin.h
    cmake = (REPO_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    version = re.search(r"(?im)^\s*VERSION\s+(\d+)\.(\d+)\.(\d+)\b", cmake)
    if not version:
        raise ValueError("Missing project VERSION major.minor.patch in CMakeLists.txt")
    major, minor, patch = version.groups()
    short_hash = subprocess.check_output(
        ["git", "-C", str(REPO_ROOT), "rev-parse", "--short=7", "HEAD"], text=True
    ).strip()
    git_branch = subprocess.check_output(
        ["git", "-C", str(REPO_ROOT), "rev-parse", "--abbrev-ref", "HEAD"], text=True
    ).strip() or "main"
    dirty = bool(
        subprocess.check_output(["git", "-C", str(REPO_ROOT), "status", "--porcelain"], text=True).strip()
    )
    pl_tmpl = (REPO_ROOT / "cmake" / "Plugin.h.in").read_text(encoding="utf-8")
    pl_out = (
        pl_tmpl.replace("@PROJECT_VERSION_MAJOR@", major)
        .replace("@PROJECT_VERSION_MINOR@", minor)
        .replace("@PROJECT_VERSION_PATCH@", patch)
        .replace("@PROJECT_NAME@", "CommunityShaders")
        .replace("@GIT_DESCRIBE@", f"v{major}.{minor}.{patch}-rogue-{short_hash}")
        .replace("@GIT_BRANCH@", git_branch)
        .replace("@GIT_HASH@", short_hash)
        .replace("@GIT_DIRTY@", "true" if dirty else "false")
    )
    write_if_changed(gen / "Plugin.h", pl_out)
    return gen


def build_vfs(roots: list[Path], out_path: Path, file_overrides: dict[str, Path]) -> Path:
    dir_entries: dict[Path, list[dict[str, str]]] = {}
    overrides_lower = {k.lower(): v for k, v in file_overrides.items()}
    for root in roots:
        if not root.is_dir():
            continue
        for cur, _dirs, files in os.walk(root):
            if not files:
                continue
            cur_p = Path(cur)
            entries = dir_entries.setdefault(cur_p, [])
            for fn in files:
                full = cur_p / fn
                ext = overrides_lower.get(str(full).lower(), full)
                entries.append({"type": "file", "name": fn, "external-contents": str(ext)})
    vfs = {
        "version": 0,
        "case-sensitive": False,
        "roots": [
            {"type": "directory", "name": str(d), "contents": contents}
            for d, contents in sorted(dir_entries.items())
        ],
    }
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(vfs), encoding="utf-8")
    return out_path


def resolve_extern(rel: str) -> Path:
    local = REPO_ROOT / "extern" / rel
    if local.is_dir() and any(local.iterdir()):
        return local
    return required_path("RS_BS_ROOT", "the Bottled-Shaders checkout") / "extern" / rel


def compile_dll(sysroot: Path, enable_loopback_server: bool = False) -> tuple[Path, Path]:
    bs_root = required_path("RS_BS_ROOT", "the Bottled-Shaders checkout")
    xwin_root = required_path("RS_XWIN_ROOT", "the xwin SDK directory")
    build_dir = REPO_ROOT / "build" / "local-clang-cl"
    obj_dir = build_dir / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)

    print(
        "[ROGUE SHADERS] LoopbackServer: "
        + ("ENABLED (dev build; links ws2_32.lib)" if enable_loopback_server else "DISABLED (release build; zero ws2_32 imports)")
    )

    vcpkg_inc = sysroot / "vcpkg" / "include"
    vcpkg_lib = sysroot / "vcpkg" / "lib"
    gen_inc = sysroot / "generated"
    extra_libs_dir = sysroot / "libs"

    clib_root = resolve_extern("CommonLibSSE-NG")
    ffx_root = resolve_extern("FidelityFX-SDK")
    sl_root = resolve_extern("Streamline-DX12")
    hdr_png_inc = REPO_ROOT / "extern" / "sk_hdr_png" / "include"
    core_inc = REPO_ROOT / "extern" / "dynamic-lod-streaming" / "core" / "include"

    shims_dir = build_dir / "shims"
    shims_dir.mkdir(parents=True, exist_ok=True)
    for xxh in ("xxhash.h", "xxh3.h"):
        src_xxh = Path("/usr/include") / xxh
        dst_xxh = shims_dir / xxh
        if src_xxh.is_file() and not dst_xxh.is_file():
            shutil.copy2(src_xxh, dst_xxh)

    sk_hdr_orig = hdr_png_inc / "sk_hdr_png.hpp"
    if sk_hdr_orig.is_file():
        sk_txt = sk_hdr_orig.read_text(encoding="utf-8")
        def fix_xmmatrix(m):
            b = m.group(0).replace("constexpr DirectX::XMMATRIX", "const DirectX::XMMATRIX")
            return b.replace("\n    { ", "\n    ").replace(" },", ",").replace(" }\n  };", "\n  };")
        sk_txt = re.sub(
            r"constexpr DirectX::XMMATRIX c_from\w+ =\n  \{.*?\n  \};", fix_xmmatrix, sk_txt, flags=re.S
        )
        write_if_changed(shims_dir / "sk_hdr_png.hpp", sk_txt)

    include_dirs = [
        shims_dir,
        REPO_ROOT / "include",
        REPO_ROOT / "src",
        gen_inc,
        core_inc,
        clib_root / "include",
        clib_root / "extern" / "openvr" / "headers",
        ffx_root / "sdk" / "include",
        ffx_root / "sdk" / "src" / "shared",
        sl_root / "include",
        hdr_png_inc,
        REPO_ROOT / "package" / "Shaders",
        vcpkg_inc,
        vcpkg_inc / "directx",
        vcpkg_inc / "directxtk",
        vcpkg_inc / "xbyak",
        vcpkg_inc / "tracy",
        vcpkg_inc / "Effects11",
    ]
    for feat_shader_dir in sorted((REPO_ROOT / "features").glob("*/Shaders")):
        if feat_shader_dir.is_dir():
            include_dirs.append(feat_shader_dir)

    defines = [
        "CommunityShaders_EXPORTS",
        "SKYRIM",
        "_WINDOWS",
        "_WINDLL",
        "_UNICODE",
        "UNICODE",
        "NDEBUG",
        "WINVER=0x0601",
        "_WIN32_WINNT=0x0601",
        "ENABLE_SKYRIM_SE=1",
        "ENABLE_SKYRIM_AE=1",
        "ENABLE_SKYRIM_VR=1",
        "HAS_SKYRIM_MULTI_TARGETING=1",
        "SKSE_SUPPORT_XBYAK=1",
        "SKSE_SUPPORT_PATCH_SAFETY=1",
        "ENABLE_ENB_EXTENDER",
        "SK_HDR_PNG_COMMUNITY_SHADERS",
        "SPDLOG_COMPILED_LIB",
        "SPDLOG_FMT_EXTERNAL",
        "TRACY_ENABLE",
        "TRACY_ON_DEMAND",
        "USING_XINPUT",
        "_USE_STD_VECTOR_ALGORITHMS=0",
        "STBI_NO_SIMD",
        "XXH_INLINE_ALL",
    ]
    if enable_loopback_server:
        defines.append("ENABLE_LOOPBACK_SERVER=1")

    xwin_msvc_ver_dir = next((xwin_root / "VC" / "Tools" / "MSVC").iterdir())
    sdk_inc_ver_dir = next((xwin_root / "Windows Kits" / "10" / "Include").iterdir())
    sdk_lib_ver_dir = next((xwin_root / "Windows Kits" / "10" / "Lib").iterdir())

    sysroot_vc = sysroot / "vc"
    use_sysroot_vc = (sysroot_vc / "include").is_dir() and (sysroot_vc / "lib" / "x64").is_dir()
    vc_inc = (sysroot_vc / "include") if use_sysroot_vc else (xwin_msvc_ver_dir / "include")
    vc_lib = (sysroot_vc / "lib" / "x64") if use_sysroot_vc else (xwin_msvc_ver_dir / "lib" / "x64")

    ms_compat_ver = "19.44"
    vc_ver_file = sysroot_vc / "VERSION.txt"
    if use_sysroot_vc and vc_ver_file.is_file():
        parts = vc_ver_file.read_text(encoding="utf-8", errors="ignore").strip().split(".")
        if len(parts) >= 2 and parts[0].isdigit() and parts[1].isdigit():
            ms_compat_ver = f"19.{parts[1]}"

    sdk_dx_overrides: dict[str, Path] = {}
    for hdr, sub in (
        ("d3dcommon.h", "um"),
        ("d3d12.h", "um"),
        ("d3d12sdklayers.h", "um"),
        ("d3d12shader.h", "um"),
        ("d3d12video.h", "um"),
        ("dxgiformat.h", "shared"),
        ("dxgicommon.h", "shared"),
    ):
        newer = vcpkg_inc / "directx" / hdr
        older = sdk_inc_ver_dir / sub / hdr
        if newer.is_file() and older.is_file():
            sdk_dx_overrides[str(older)] = newer

    vfs_path = build_vfs(
        [
            shims_dir,
            vcpkg_inc,
            vc_inc,
            sdk_inc_ver_dir,
            gen_inc,
            REPO_ROOT / "include",
            REPO_ROOT / "src",
            clib_root / "include",
            clib_root / "extern" / "openvr" / "headers",
            ffx_root / "sdk" / "include",
            sl_root / "include",
            REPO_ROOT / "package" / "Shaders",
            REPO_ROOT / "features",
        ],
        build_dir / "vfs_overlay.json",
        sdk_dx_overrides,
    )

    sys_inc_flags = [
        "/clang:-ivfsoverlay", f"/clang:{vfs_path}",
        "/imsvc", str(vc_inc),
        "/imsvc", str(sdk_inc_ver_dir / "ucrt"),
        "/imsvc", str(sdk_inc_ver_dir / "um"),
        "/imsvc", str(sdk_inc_ver_dir / "shared"),
        "/imsvc", str(sdk_inc_ver_dir / "winrt"),
        "/imsvc", str(sdk_inc_ver_dir / "cppwinrt"),
    ]

    prefix_map_flags = [
        f"/clang:-ffile-prefix-map={REPO_ROOT}=rogue-shaders",
        # A linked worktree can use vendor headers outside REPO_ROOT.parent.
        f"/clang:-ffile-prefix-map={bs_root}=deps",
        f"/clang:-ffile-prefix-map={xwin_root}=xwin",
        f"/clang:-ffile-prefix-map={sysroot}=sysroot",
        f"/clang:-ffile-prefix-map={REPO_ROOT.parent}=src",
        "/clang:-fdebug-compilation-dir=.",
    ]

    common_flags = [
        "--target=x86_64-pc-windows-msvc",
        f"-fms-compatibility-version={ms_compat_ver}",
        "/std:c++latest",
        "/EHsc",
        "/MD",
        "/O2",
        "/Ob2",
        "/clang:-msse4.1",
        "/fp:fast",
        "/Gw",
        "/utf-8",
        "/Zc:__cplusplus",
        "/Zc:preprocessor",
        "/bigobj",
        "-Wno-everything",
        *prefix_map_flags,
    ]
    for d in defines:
        common_flags.append(f"/D{d}")
    for inc in include_dirs:
        if inc.is_dir():
            common_flags.append(f"/I{inc}")
    common_flags.extend(sys_inc_flags)

    core_flags = [
        "--target=x86_64-pc-windows-msvc",
        f"-fms-compatibility-version={ms_compat_ver}",
        "/std:c++latest",
        "/EHsc",
        "/MD",
        "/O2",
        "/W4",
        f"/I{core_inc}",
        "/DNDEBUG",
        *prefix_map_flags,
        *sys_inc_flags,
    ]

    pch_header = REPO_ROOT / "include" / "PCH.h"
    local_pch = build_dir / "local_pch.h"
    write_if_changed(
        local_pch,
        '#pragma once\n'
        'typedef struct HSTRING__* HSTRING;\n'
        'extern "C" int __stdcall RoTransformError(long oldError, long newError, HSTRING message);\n'
        '#include "PCH.h"\n',
    )
    pch_file = build_dir / "local_pch.h.pch"
    common_flags.append(f"/I{build_dir}")

    lib_paths: list[Path] = []
    seen_libs: set[str] = set()
    skip_libs = {
        "communityshaders.lib", "catch2main.lib", "catch2.lib", "streamlod_core.lib",
        "foo.lib", "dxcompiler.lib", "dxil.lib", "turbojpeg.lib", "nrd.lib",
    }

    def add_lib(p: Path) -> None:
        key = p.name.lower()
        if key in skip_libs or key in seen_libs or not p.is_file():
            return
        seen_libs.add(key)
        lib_paths.append(p)

    for lib in sorted(extra_libs_dir.glob("*.lib")):
        add_lib(lib)
    add_lib(sl_root / "lib" / "x64" / "sl.interposer.lib")
    for lib in sorted(vcpkg_lib.glob("*.lib")):
        add_lib(lib)

    win_sys_libs = [
        "kernel32.lib", "user32.lib", "gdi32.lib", "winspool.lib", "shell32.lib",
        "ole32.lib", "oleaut32.lib", "uuid.lib", "comdlg32.lib", "advapi32.lib",
        "bcrypt.lib", "d3d11.lib", "d3d12.lib", "d3dcompiler.lib", "dbghelp.lib",
        "dxgi.lib", "shlwapi.lib", "version.lib", "windowsapp.lib",
        "windowscodecs.lib",
    ]
    if enable_loopback_server:
        win_sys_libs.append("ws2_32.lib")

    libcase_dir = build_dir / "libcase"
    libcase_dir.mkdir(parents=True, exist_ok=True)
    for d in (vc_lib, sdk_lib_ver_dir / "um" / "x64", sdk_lib_ver_dir / "ucrt" / "x64", extra_libs_dir, vcpkg_lib):
        if not d.is_dir():
            continue
        for libf in d.iterdir():
            if not libf.is_file() or libf.suffix.lower() != ".lib":
                continue
            stem = libf.stem
            for alias in (libf.name, f"{stem.upper()}.lib", f"{stem.lower()}.lib", f"{stem.capitalize()}.lib", f"{stem.upper()}.LIB"):
                dst = libcase_dir / alias
                if not dst.exists():
                    try:
                        dst.symlink_to(libf)
                    except FileExistsError:
                        pass

    rel_lib_args = []
    for p in lib_paths:
        dst = libcase_dir / p.name
        if not dst.exists():
            try:
                dst.symlink_to(p)
            except FileExistsError:
                pass
        rel_lib_args.append(quote_arg(f"libcase/{p.name}"))

    core_sources = sorted((REPO_ROOT / "extern" / "dynamic-lod-streaming" / "core" / "src").glob("*.cpp"))
    host_sources = sorted(list((REPO_ROOT / "src").rglob("*.cpp")) + list((REPO_ROOT / "src").rglob("*.cxx")))
    if not enable_loopback_server:
        host_sources = [
            p for p in host_sources
            if p.relative_to(REPO_ROOT / "src").as_posix() != "Features/RemoteControl/LoopbackServer.cpp"
        ]
    gen_sources = sorted(gen_inc.glob("*.cpp"))

    compat_shim_cpp = build_dir / "clang_compat_shims.cpp"
    write_if_changed(
        compat_shim_cpp,
        'namespace RE {\n'
        '    const char* TESModel::GetModel() const { return model.c_str(); }\n'
        '}\n',
    )

    dll_out = build_dir / "CommunityShaders.dll"
    pdb_out = build_dir / "CommunityShaders.pdb"
    flags_str = lambda fl: " ".join(quote_arg(x) for x in fl)

    ninja_lines = [
        "ninja_required_version = 1.10",
        "",
        "rule pch",
        f"  command = clang-cl {flags_str(common_flags)} -xc++-header $in /clang:-o /clang:$out /showIncludes",
        "  deps = msvc",
        "  description = PCH $out",
        "",
        "rule cxx_host",
        f"  command = clang-cl {flags_str(common_flags)} /clang:-include-pch /clang:{quote_arg(str(pch_file))} /c $in /Fo$out /showIncludes",
        "  deps = msvc",
        "  description = CXX $in",
        "",
        "rule cxx_core",
        f"  command = clang-cl {flags_str(core_flags)} /c $in /Fo$out /showIncludes",
        "  deps = msvc",
        "  description = CORE $in",
        "",
        "rule link_dll",
        "  command = lld-link @$out.rsp",
        "  rspfile = $out.rsp",
        "  rspfile_content = /DLL /NOLOGO /MACHINE:X64 /OPT:REF /OPT:ICF /DEBUG /PDB:CommunityShaders.pdb /PDBALTPATH:CommunityShaders.pdb /PDBSOURCEPATH:. /OUT:CommunityShaders.dll /LIBPATH:libcase "
        + " $rel_objs " + " ".join(rel_lib_args) + " " + " ".join(win_sys_libs),
        "  description = LINK $out",
        "",
        f"build {ninja_escape(str(pch_file))}: pch {ninja_escape(str(local_pch))} | {ninja_escape(str(pch_header))} {ninja_escape(str(gen_inc / 'Plugin.h'))} {ninja_escape(str(gen_inc / 'FeatureVersions.h'))}",
        "",
    ]

    all_objs = []
    for src in core_sources:
        rel = src.relative_to(REPO_ROOT / "extern" / "dynamic-lod-streaming")
        obj = obj_dir / "core" / (str(rel).replace("/", "__") + ".obj")
        obj.parent.mkdir(parents=True, exist_ok=True)
        all_objs.append(obj)
        ninja_lines.append(f"build {ninja_escape(str(obj))}: cxx_core {ninja_escape(str(src))}")

    for src in host_sources:
        rel = src.relative_to(REPO_ROOT / "src")
        obj = obj_dir / "host" / (str(rel).replace("/", "__") + ".obj")
        obj.parent.mkdir(parents=True, exist_ok=True)
        all_objs.append(obj)
        ninja_lines.append(f"build {ninja_escape(str(obj))}: cxx_host {ninja_escape(str(src))} | {ninja_escape(str(pch_file))}")

    for src in [*gen_sources, compat_shim_cpp]:
        obj = obj_dir / "gen" / (src.name + ".obj")
        obj.parent.mkdir(parents=True, exist_ok=True)
        all_objs.append(obj)
        ninja_lines.append(f"build {ninja_escape(str(obj))}: cxx_host {ninja_escape(str(src))} | {ninja_escape(str(pch_file))}")

    rel_objs_str = " ".join(quote_arg(str(o.relative_to(build_dir))) for o in all_objs)
    ninja_lines.append("")
    ninja_lines.append(f"build {ninja_escape(str(dll_out))}: link_dll " + " ".join(ninja_escape(str(o)) for o in all_objs))
    ninja_lines.append(f"  rel_objs = {rel_objs_str}")
    ninja_lines.append(f"default {ninja_escape(str(dll_out))}")
    (build_dir / "build.ninja").write_text("\n".join(ninja_lines) + "\n", encoding="utf-8")

    t0 = time.monotonic()
    subprocess.run(["ninja", "-C", str(build_dir)], check=True)
    dt = time.monotonic() - t0
    print(f"\n[ROGUE SHADERS] Built {dll_out} ({dll_out.stat().st_size / (1024*1024):.1f} MB) in {dt:.1f}s!")
    return dll_out, pdb_out


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def _collect_preserved_sdk_dlls(deploy_dir: Path) -> dict[Path, str]:
    """Returns resolved destination paths of fetch_fsr_sdk.py / fetch_xess_sdk.py-installed files to preserve across deploys."""
    preserved: dict[Path, str] = {}
    sdk_specs = (
        ("FidelityFX", "fsr_sdk_manifest.json", "fetch_fsr_sdk.py"),
        ("XeSS", "xess_sdk_manifest.json", "fetch_xess_sdk.py"),
    )
    for subdir, manifest_name, helper_name in sdk_specs:
        sdk_dir = deploy_dir / "Shaders" / "Upscaling" / subdir
        manifest_path = sdk_dir / manifest_name
        if not manifest_path.is_file():
            continue

        try:
            manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as exc:
            print(f"[ROGUE SHADERS] Warning: could not parse {manifest_path} ({exc}); deploying repo {subdir} files")
            continue

        files = manifest.get("files")
        if not isinstance(files, dict):
            continue

        release_tag = str(manifest.get("release_tag") or "unknown")
        for filename, meta in files.items():
            if not isinstance(filename, str) or not filename:
                continue
            dst_file = sdk_dir / filename
            if not dst_file.is_file():
                continue
            expected_sha = str(meta.get("sha256", "")).strip().lower() if isinstance(meta, dict) else ""
            if expected_sha:
                actual_sha = _sha256_file(dst_file)
                if actual_sha != expected_sha:
                    continue
                preserved[dst_file.resolve()] = f"{helper_name}, {release_tag}, sha256={actual_sha[:12]}..."
            else:
                preserved[dst_file.resolve()] = f"{helper_name}, {release_tag}"
    return preserved


def _classify_feature_release_gate(feat_dir: Path) -> tuple[bool, str, list[str]]:
    """Checks whether a feature directory should be excluded from a public release deploy.

    Returns (excluded_from_release, stage_reason, ini_filenames). A feature is excluded
    when it has no CORE marker file and at least one INI under Shaders/Features/ sets
    Alpha or Unreleased to a truthy value.
    """
    has_core = (feat_dir / "CORE").exists() or (feat_dir / "Core").exists()
    ini_dir = feat_dir / "Shaders" / "Features"
    ini_files = sorted(ini_dir.glob("*.ini")) if ini_dir.is_dir() else []
    ini_names = [p.name for p in ini_files]
    if has_core or not ini_files:
        return False, "", ini_names

    is_alpha = False
    is_unreleased = False
    for ini in ini_files:
        txt = ini.read_text(encoding="utf-8-sig", errors="ignore")
        ma = _ALPHA_RE.search(txt)
        mu = _UNRELEASED_RE.search(txt)
        if ma and ma.group(1).lower() in _TRUTHY_INI_VALUES:
            is_alpha = True
        if mu and mu.group(1).lower() in _TRUTHY_INI_VALUES:
            is_unreleased = True

    if not (is_alpha or is_unreleased):
        return False, "", ini_names

    reasons = []
    if is_alpha:
        reasons.append("Alpha")
    if is_unreleased:
        reasons.append("Unreleased")
    return True, "/".join(reasons), ini_names


def deploy_to_mo2(
    dll_path: Path,
    pdb_path: Path,
    deploy_dir: Path,
    fresh_base: bool = False,
    include_alpha: bool = False,
) -> None:
    if fresh_base or not (deploy_dir / "Shaders" / "Upscaling").is_dir():
        archive = required_path("RS_CS_BASE_7Z", "the base CS v2.0.3 AIO archive for a fresh deployment")
        if not archive.is_file():
            raise FileNotFoundError(f"RS_CS_BASE_7Z archive missing: {archive}")
        deploy_dir.mkdir(parents=True, exist_ok=True)
        subprocess.run(["7z", "x", "-y", str(archive), f"-o{deploy_dir}"], check=True, stdout=subprocess.DEVNULL)

    preserved_sdk = _collect_preserved_sdk_dlls(deploy_dir)
    logged_preserved: set[Path] = set()

    def copy_preserving_fsr(src: str, dst: str) -> str:
        dst_resolved = Path(dst).resolve()
        if dst_resolved in preserved_sdk:
            if dst_resolved not in logged_preserved:
                logged_preserved.add(dst_resolved)
                print(
                    f"[ROGUE SHADERS] Preserved SDK DLL: {dst_resolved.name} "
                    f"({preserved_sdk[dst_resolved]})"
                )
            return dst
        return shutil.copy2(src, dst)

    # Sync package/ and all release-eligible features/*/ runtime assets from repo
    pkg = REPO_ROOT / "package"
    preset_path = Path("SKSE/Plugins/CommunityShaders/Presets")
    presets = deploy_dir / preset_path
    if pkg.is_dir():
        shutil.copytree(pkg, deploy_dir, dirs_exist_ok=True, copy_function=copy_preserving_fsr,
                        ignore=lambda folder, names: LEGACY_PRESET_NAMES if Path(folder) == pkg / preset_path else ())
    for name in LEGACY_PRESET_NAMES:
        legacy = presets / name
        if legacy.is_symlink():
            legacy.unlink()
        elif legacy.is_dir():
            shutil.rmtree(legacy)
    for feat_dir in sorted((REPO_ROOT / "features").iterdir()):
        if not feat_dir.is_dir():
            continue
        excluded, stage_reason, ini_names = _classify_feature_release_gate(feat_dir)
        if excluded and not include_alpha:
            print(f"[ROGUE SHADERS] Skipped non-CORE {stage_reason} feature: {feat_dir.name}")
            for ini_name in ini_names:
                stale_ini = deploy_dir / "Shaders" / "Features" / ini_name
                if stale_ini.is_file() or stale_ini.is_symlink():
                    stale_ini.unlink()
                    print(
                        f"[ROGUE SHADERS] Pruned stale {stage_reason} feature INI: "
                        f"Shaders/Features/{ini_name}"
                    )
            continue
        for src_sub in feat_dir.iterdir():
            sub = "Textures" if src_sub.name.casefold() == "textures" else src_sub.name
            if sub in ("Shaders", "SKSE", "Textures", "Interface", "meshes", "ParticleLights") and src_sub.is_dir():
                shutil.copytree(src_sub, deploy_dir / sub, dirs_exist_ok=True, copy_function=copy_preserving_fsr)
        if feat_dir.name == "Terrain Helper":
            shutil.copy2(feat_dir / "TerrainHelper.esp", deploy_dir / "TerrainHelper.esp")
        area_lights_dir = feat_dir / "AreaLights"
        if area_lights_dir.is_dir():
            shutil.copytree(
                area_lights_dir,
                deploy_dir / "SKSE" / "Plugins" / "CommunityShaders" / "AreaLights",
                dirs_exist_ok=True,
            )
        emitters_dir = feat_dir / "Emitters"
        if emitters_dir.is_dir():
            shutil.copytree(
                emitters_dir,
                deploy_dir / "SKSE" / "Plugins" / "CommunityShaders" / "VolumetricEmitters",
                dirs_exist_ok=True,
            )
        if feat_dir.name == "Sparse Volumetrics":
            for name in ROGUE_PACK_NAMES:
                (presets / name / "Baseline").mkdir(parents=True, exist_ok=True)
                shutil.copy2(feat_dir / "Presets/Hearths.json", presets / name / "Baseline/SparseVolumetrics.json")
    detail_pack_shaders = REPO_ROOT / "packs" / "Detail Maps Pack" / "Shaders"
    if detail_pack_shaders.is_dir():
        shutil.copytree(detail_pack_shaders, deploy_dir / "Shaders", dirs_exist_ok=True)

    # Copy compiled DLL & PDB
    (deploy_dir / "SKSE" / "Plugins").mkdir(parents=True, exist_ok=True)
    shutil.copy2(dll_path, deploy_dir / "SKSE" / "Plugins" / "CommunityShaders.dll")
    shutil.copy2(pdb_path, deploy_dir / "SKSE" / "Plugins" / "CommunityShaders.pdb")

    for doc in ("COPYING.txt", "EXCEPTIONS.md"):
        if (REPO_ROOT / doc).is_file():
            shutil.copy2(REPO_ROOT / doc, deploy_dir / doc)

    meta_ini = deploy_dir / "meta.ini"
    if not meta_ini.is_file():
        meta_ini.write_text(
            "[General]\n"
            "modid=0\n"
            "version=2.0.3-rogue-m1\n"
            "newestVersion=\n"
            "category=\"0,\"\n"
            "nexusFileStatus=1\n"
            "installationFile=\n"
            "repository=Nexus\n"
            "ignoredVersion=\n"
            "comments=Rogue Shaders AIO (CS v2.0.3 fork + Dynamic LOD + Character Visuals)\n"
            "notes=\n"
            "nexusDescription=\n"
            "url=\n"
            "hasCustomURL=false\n"
            "lastNexusQuery=\n"
            "lastNexusUpdate=\n"
            "nexusLastModified=\n"
            "converted=false\n"
            "validated=false\n"
            "color=@Variant(\\0\\0\\0\\x43\\0\\xff\\xff\\0\\0\\0\\0\\0\\0\\0\\0)\n"
            "tracked=0\n"
            "endorsed=0\n\n"
            "[installedFiles]\n"
            "size=0\n",
            encoding="utf-8",
        )
    print(f"[ROGUE SHADERS] Deployed AIO mod to: {deploy_dir}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Build & deploy Rogue Shaders locally.")
    parser.add_argument("--deploy", type=Path, default=os.environ.get("RS_MO2_MOD") or None, help="MO2 mod directory (defaults to RS_MO2_MOD)")
    parser.add_argument("--no-deploy", action="store_true")
    parser.add_argument("--fresh-base", action="store_true")
    parser.add_argument(
        "--enable-loopback-server",
        action="store_true",
        help="Compile LoopbackServer.cpp and link ws2_32.lib (dev builds only; OFF by default for public releases).",
    )
    parser.add_argument(
        "--include-alpha",
        action="store_true",
        help="Deploy non-CORE Alpha/Unreleased feature assets and INIs to MO2 (excluded and pruned by default).",
    )
    args = parser.parse_args()
    if not args.no_deploy and args.deploy is None:
        parser.error("Specify --deploy PATH, set RS_MO2_MOD, or use --no-deploy.")
    if not args.no_deploy and (args.fresh_base or not (args.deploy / "Shaders" / "Upscaling").is_dir()):
        archive = required_path("RS_CS_BASE_7Z", "the base CS v2.0.3 AIO archive for a fresh deployment")
        if not archive.is_file():
            parser.error(f"RS_CS_BASE_7Z archive missing: {archive}")

    sysroot = REPO_ROOT / ".local-sysroot"
    ensure_sysroot_and_codegen(sysroot)
    dll_path, pdb_path = compile_dll(sysroot, enable_loopback_server=args.enable_loopback_server)
    if not args.no_deploy:
        deploy_to_mo2(
            dll_path,
            pdb_path,
            args.deploy,
            fresh_base=args.fresh_base,
            include_alpha=args.include_alpha,
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
