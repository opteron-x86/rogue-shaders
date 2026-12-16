"""Compile the Soft Body shader variants with fxc.

Soft Body variants are selected per draw at runtime, so the shader validation config never sees
SOFT_BODY. This compiles a fixed set of vertex, hull, domain and pixel variants of Lighting, Utility
and Effect with it defined. Exit status is the number of variants that failed.

Usage: python tools/softbody-shader-check.py [--root DIR] [--fxc PATH] [--opt O0|O1|O2|O3|Od] [--define NAME ...] [--no-curve]
"""

import argparse
import glob
import os
import subprocess
import sys
import tempfile


PROFILES = {"VSHADER": "vs_5_0", "HULLSHADER": "hs_5_0", "DOMAINSHADER": "ds_5_0", "PSHADER": "ps_5_0"}
CURVE = ("VSHADER", "HULLSHADER", "DOMAINSHADER")

# (shader, stages, defines); SOFT_BODY is added to every variant
VARIANTS = [
    ("Lighting", CURVE, ["SKINNED"]),
    ("Lighting", CURVE, ["SKINNED", "MODELSPACENORMALS", "SPECULAR", "SOFT_LIGHTING"]),
    ("Lighting", CURVE, ["SKINNED", "EYE"]),
    ("Lighting", ("PSHADER",), ["SKINNED", "DEFERRED", "TRUE_PBR"]),
    ("Lighting", ("PSHADER",), ["SKINNED", "MODELSPACENORMALS", "SPECULAR", "SOFT_LIGHTING", "DEFERRED"]),
    ("Utility", ("VSHADER",), ["SKINNED", "RENDER_DEPTH"]),
    ("Utility", CURVE, ["SKINNED", "RENDER_DEPTH", "SOFT_BODY_UTILITY_CURVE"]),
    ("Utility", CURVE, ["SKINNED", "RENDER_SHADOWMAP", "NO_PIXEL_SHADER", "SOFT_BODY_UTILITY_CURVE"]),
    ("Utility", CURVE, ["SKINNED", "VC", "TEXTURE", "ALPHA_TEST", "RENDER_SHADOWMAP", "RENDER_SHADOWMAP_CLAMPED", "SOFT_BODY_UTILITY_CURVE"]),
    ("Utility", ("VSHADER",), ["SKINNED", "TEXTURE", "NORMALS", "RENDER_NORMAL"]),
    ("Effect", ("VSHADER",), ["TEXCOORD", "SKINNED", "TEXTURE", "MOTIONVECTORS_NORMALS"]),
    ("Effect", ("VSHADER",), ["TEXCOORD", "SKINNED", "NORMALS", "BINORMAL_TANGENT", "TEXTURE", "LIGHTING"]),
]


def find_fxc():
    found = sorted(glob.glob(r"C:\Program Files (x86)\Windows Kits\10\bin\10.*\x64\fxc.exe"))
    return found[-1] if found else "fxc"


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    parser.add_argument("--fxc", default=None)
    parser.add_argument("--opt", default="Od")
    parser.add_argument("--define", nargs="*", default=[], help="added to every variant, such as VR")
    parser.add_argument("--no-curve", action="store_true", help="skip the hull and domain stages")
    args = parser.parse_args()
    fxc = args.fxc or find_fxc()
    root = args.root

    includes = [os.path.join(root, "package", "Shaders")]
    includes += sorted(glob.glob(os.path.join(root, "features", "*", "Shaders")))
    include_args = [arg for path in includes for arg in ("/I", path)]

    failures = 0
    with tempfile.TemporaryDirectory() as out:
        for shader, stages, defines in VARIANTS:
            source = os.path.join(root, "package", "Shaders", shader + ".hlsl")
            for stage in stages:
                if args.no_curve and stage in ("HULLSHADER", "DOMAINSHADER"):
                    continue
                macros = [stage, "SOFT_BODY", *defines, *args.define]
                cmd = [fxc, "/nologo", "/T", PROFILES[stage], "/E", "main", "/" + args.opt,
                       "/Fo", os.path.join(out, "out.cso"), *include_args]
                cmd += [arg for macro in macros for arg in ("/D", macro)]
                cmd.append(source)
                result = subprocess.run(cmd, capture_output=True, text=True)
                label = f"{shader} {stage} {' '.join(defines + args.define)}"
                if result.returncode:
                    failures += 1
                    print(f"FAIL {label}")
                    errors = [line for line in (result.stdout + result.stderr).splitlines() if "error" in line]
                    print("\n".join(errors[:20]))
                else:
                    print(f"ok   {label}")
    print(f"{failures} failed")
    return failures


if __name__ == "__main__":
    sys.exit(main())
