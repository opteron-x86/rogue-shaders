"""Check that the Soft Body feature's descriptor bits and vertex output semantics are its own.

Run on a tree that has Soft Body, such as a fork's integration branch. The options first move a bit, a
semantic or the record slots, for fitting Soft Body to a fork. Register overlaps show up as compile
errors in tools/softbody-shader-check.py. Exit status 1 on a collision, unless --allow-collision
names it as known.

Usage:
  python tools/softbody-compat.py --root DIR [--lighting-bit N] [--effect-bit N] [--utility-bit N]
      [--lighting-contact N] [--utility-world N] [--curve-semantic N] [--record-slot N]
      [--allow-collision lighting|effect|utility[:ENTRY] ...]

--allow-collision lighting:WorldMap accepts Soft Body sharing its Lighting bit with WorldMap and nothing else.
"""

import argparse
import os
import re
import sys

ENUMS = {"lighting": "LightingShaderFlags", "effect": "EffectShaderFlags", "utility": "UtilityShaderFlags"}
# Lighting descriptors carry the technique in bits 24-29
LIGHTING_TECHNIQUE_BITS = range(24, 30)
RECORD_BUFFERS = ("Vertices", "Contacts", "Surfaces")


def read(path):
    with open(path, encoding="utf-8", newline="") as f:
        return f.read()


def write(path, text):
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(text)


def replace_one(text, pattern, replacement, what):
    text, count = re.subn(pattern, replacement, text)
    if count != 1:
        sys.exit(f"{what} not found")
    return text


def enum_body(text, name):
    match = re.search(r"enum class " + name + r"\b[^{]*\{(.*?)\};", text, re.S)
    if not match:
        sys.exit(f"enum {name} not found")
    return match


def set_bit(text, name, bit):
    match = enum_body(text, name)
    body = replace_one(match.group(1), r"(\n\s*SoftBody = )1u? << \d+,", rf"\g<1>1u << {bit},", f"{name}::SoftBody")
    return text[: match.start(1)] + body + text[match.end(1) :]


def bit_users(text, name):
    users = {}
    for entry, shift in re.findall(r"\n\s*(\w+)\s*=\s*1u?\s*<<\s*(\d+)", enum_body(text, name).group(1)):
        users.setdefault(int(shift), []).append(entry)
    return users


def semantic(text, member):
    return int(re.search(rf"\b{member}: TEXCOORD(\d+)", text).group(1))


def semantic_users(text, index, members):
    return [line.strip() for line in text.splitlines() if re.search(rf":\s*TEXCOORD{index}\b", line) and not any(m in line for m in members)]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", required=True)
    parser.add_argument("--lighting-bit", type=int)
    parser.add_argument("--effect-bit", type=int)
    parser.add_argument("--utility-bit", type=int)
    parser.add_argument("--lighting-contact", type=int)
    parser.add_argument("--utility-world", type=int)
    parser.add_argument("--curve-semantic", type=int, help="first of the two TEXCOORDs of SoftBody::CurvePoint")
    parser.add_argument("--record-slot", type=int, help="first of the three vertex shader texture slots of the records")
    parser.add_argument("--allow-collision", nargs="*", default=[])
    args = parser.parse_args()

    header = os.path.join(args.root, "src", "ShaderCache.h")
    source = os.path.join(args.root, "src", "Features", "SoftBody.cpp")
    lighting = os.path.join(args.root, "package", "Shaders", "Lighting.hlsl")
    utility = os.path.join(args.root, "package", "Shaders", "Utility.hlsl")
    include = os.path.join(args.root, "features", "Soft Body", "Shaders", "SoftBody", "SoftBody.hlsli")

    text = read(header)
    for key, bit in (("lighting", args.lighting_bit), ("effect", args.effect_bit), ("utility", args.utility_bit)):
        if bit is not None:
            text = set_bit(text, ENUMS[key], bit)
    write(header, text)
    if args.lighting_contact is not None:
        write(lighting, replace_one(read(lighting), r"(\bSoftBodyContact: TEXCOORD)\d+", rf"\g<1>{args.lighting_contact}", "SoftBodyContact"))
    if args.utility_world is not None:
        write(utility, replace_one(read(utility), r"(\bSoftBodyWorldPosition: TEXCOORD)\d+", rf"\g<1>{args.utility_world}", "SoftBodyWorldPosition"))
    if args.curve_semantic is not None:
        text = replace_one(read(include), r"(\bNormal: TEXCOORD)\d+", rf"\g<1>{args.curve_semantic}", "CurvePoint::Normal")
        write(include, replace_one(text, r"(\bClipNormal: TEXCOORD)\d+", rf"\g<1>{args.curve_semantic + 1}", "CurvePoint::ClipNormal"))
    if args.record_slot is not None:
        text = read(include)
        for i, name in enumerate(RECORD_BUFFERS):
            text = replace_one(text, rf"(> {name} : register\(t)\d+\)", rf"\g<1>{args.record_slot + i})", f"{name} register")
        write(include, text)
        write(source, replace_one(read(source), r"(constexpr UINT kRecordSlot = )\d+;", rf"\g<1>{args.record_slot};", "kRecordSlot"))

    problems = []
    text = read(header)
    for key, name in ENUMS.items():
        users = bit_users(text, name)
        bit = next(shift for shift, entries in users.items() if "SoftBody" in entries)
        others = [entry for entry in users[bit] if entry != "SoftBody"]
        if key == "lighting" and bit in LIGHTING_TECHNIQUE_BITS:
            others.append("the technique field")
        print(f"{name}::SoftBody = 1 << {bit}" + (f"  shared with {', '.join(others)}" if others else ""))
        if others:
            problems.append((key, f"{name} bit {bit} is also used by {', '.join(others)}", others))
        free = [shift for shift in range(32) if shift not in users and not (key == "lighting" and shift in LIGHTING_TECHNIQUE_BITS)]
        print(f"  free bits: {free or 'none'}")

    curve = semantic(read(include), "Normal")
    slot = int(re.search(r"> Vertices : register\(t(\d+)\)", read(include)).group(1))
    print(f"CurvePoint: TEXCOORD{curve}, TEXCOORD{curve + 1}; records: t{slot}-t{slot + 2}")
    members = ("SoftBodyContact", "SoftBodyWorldPosition", "SoftBodyCurve")
    for path, member, key in ((lighting, "SoftBodyContact", "lighting"), (utility, "SoftBodyWorldPosition", "utility")):
        text = read(path)
        own = semantic(text, member)
        print(f"{os.path.basename(path)} {member}: TEXCOORD{own}")
        if own in (curve, curve + 1):
            problems.append((key, f"{member} TEXCOORD{own} is also a CurvePoint semantic", []))
        for index in (own, curve, curve + 1):
            for line in semantic_users(text, index, members):
                problems.append((key, f"{os.path.basename(path)} TEXCOORD{index} is also used by: {line}", []))

    failed = False
    for key, message, entries in problems:
        known = key in args.allow_collision or (entries and all(f"{key}:{entry}" in args.allow_collision for entry in entries))
        failed |= not known
        print(f"{'KNOWN' if known else 'COLLISION'}: {message}")
        if os.environ.get("GITHUB_ACTIONS"):
            print(f"::{'warning' if known else 'error'}::{message}")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
