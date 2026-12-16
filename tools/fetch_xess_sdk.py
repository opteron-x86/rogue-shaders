#!/usr/bin/env python3
"""Helper CLI to download, verify, and install official Intel XeSS SDK signed DLLs.

Fetches official Intel signed Windows x64 `libxess.dll` (DX12 XMX + DP4a upscaler),
optional `libxess_dx11.dll` (native DX11 Intel Arc fallback), and Intel's `LICENSE.txt`
from Intel's official `intel/xess` repository into `Data/Shaders/Upscaling/XeSS/`
(or an MO2 mod root's `Shaders/Upscaling/XeSS/`).

Never commit downloaded `.dll` binaries into git.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import struct
import sys
import tempfile
import urllib.error
import urllib.parse
import urllib.request
import zipfile
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

GITHUB_REPO = "intel/xess"
GITHUB_API_RELEASES = f"https://api.github.com/repos/{GITHUB_REPO}/releases"
GITHUB_RAW_BASE = f"https://raw.githubusercontent.com/{GITHUB_REPO}"
DEFAULT_SDK_TAG = "v3.0.2"
BIN_SUBPATH = "bin"
LICENSE_FILENAME = "LICENSE.txt"

ALLOWED_DOWNLOAD_HOSTS = {
    "github.com",
    "api.github.com",
    "raw.githubusercontent.com",
    "objects.githubusercontent.com",
    "release-assets.githubusercontent.com",
    "media.githubusercontent.com",
}

REQUIRED_DLLS = ("libxess.dll",)
OPTIONAL_DX11_DLL = "libxess_dx11.dll"
MANIFEST_NAME = "xess_sdk_manifest.json"
USER_AGENT = "RogueShaders-fetch-xess-sdk/1.0 (+https://github.com/intel/xess)"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest().lower()


def verify_x64_pe_dll(data: bytes, filename: str, require_signature: bool = True) -> dict[str, Any]:
    """Validates MZ + PE32+ x64 DLL headers and checks for an Authenticode WIN_CERTIFICATE table."""
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError(f"{filename}: missing MZ executable signature")

    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_offset + 24 > len(data) or data[pe_offset : pe_offset + 4] != b"PE\x00\x00":
        raise ValueError(f"{filename}: missing PE header signature")

    machine, _sections = struct.unpack_from("<HH", data, pe_offset + 4)
    opt_header_size, characteristics = struct.unpack_from("<HH", data, pe_offset + 20)
    if machine != 0x8664:
        raise ValueError(f"{filename}: expected x64 PE machine 0x8664, got 0x{machine:04X}")
    if (characteristics & 0x2000) == 0:
        raise ValueError(f"{filename}: PE image does not have IMAGE_FILE_DLL flag set")

    opt_offset = pe_offset + 24
    if opt_header_size < 152 or opt_offset + opt_header_size > len(data):
        raise ValueError(f"{filename}: PE optional header truncated or too small ({opt_header_size} bytes)")

    magic = struct.unpack_from("<H", data, opt_offset)[0]
    if magic != 0x20B:
        raise ValueError(f"{filename}: expected PE32+ optional header magic 0x020B, got 0x{magic:04X}")

    num_rva_and_sizes = struct.unpack_from("<I", data, opt_offset + 108)[0]
    has_authenticode = False
    cert_offset = 0
    cert_size = 0
    if num_rva_and_sizes > 4 and opt_offset + 112 + 5 * 8 <= len(data):
        # IMAGE_DIRECTORY_ENTRY_SECURITY (index 4) uses a raw file offset, not an RVA.
        cert_offset, cert_size = struct.unpack_from("<II", data, opt_offset + 112 + 4 * 8)
        if cert_offset > 0 and cert_size >= 8 and cert_offset + cert_size <= len(data):
            dw_length, _w_revision, w_cert_type = struct.unpack_from("<IHH", data, cert_offset)
            # WIN_CERT_TYPE_PKCS_SIGNED_DATA == 0x0002
            if dw_length >= 8 and dw_length <= cert_size and w_cert_type == 0x0002:
                has_authenticode = True

    if require_signature and not has_authenticode:
        raise ValueError(
            f"{filename}: missing Authenticode PKCS#7 signature table "
            "(Intel XeSS requires officially signed Intel XeSS SDK DLLs)"
        )

    return {
        "machine": f"0x{machine:04X}",
        "pe32_plus": True,
        "authenticode_present": has_authenticode,
        "authenticode_size": cert_size,
    }


def validate_https_url(url: str) -> None:
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme != "https":
        raise ValueError(f"Refusing non-HTTPS URL: {url}")
    host = (parsed.hostname or "").lower()
    if host not in ALLOWED_DOWNLOAD_HOSTS:
        raise ValueError(
            f"Refusing unexpected download host '{host}' "
            "(expected official GitHub intel/xess host)"
        )


def build_bin_url(tag: str, dll_name: str) -> str:
    url = f"{GITHUB_RAW_BASE}/{urllib.parse.quote(tag, safe='')}/{BIN_SUBPATH}/{dll_name}"
    validate_https_url(url)
    return url


def build_license_url(tag: str) -> str:
    url = f"{GITHUB_RAW_BASE}/{urllib.parse.quote(tag, safe='')}/{LICENSE_FILENAME}"
    validate_https_url(url)
    return url


def fetch_json(url: str, timeout: int = 30) -> Any:
    validate_https_url(url)
    req = urllib.request.Request(
        url,
        headers={
            "Accept": "application/vnd.github+json",
            "User-Agent": USER_AGENT,
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def query_latest_sdk_tag(timeout: int = 30) -> str:
    """Queries GitHub releases for the newest Intel XeSS SDK release tag, falling back to DEFAULT_SDK_TAG."""
    releases = fetch_json(f"{GITHUB_API_RELEASES}?per_page=10", timeout=timeout)
    if isinstance(releases, list):
        for rel in releases:
            if rel.get("draft") or rel.get("prerelease"):
                continue
            tag = str(rel.get("tag_name") or "").strip()
            if tag.startswith(("v2.", "v3.")):
                return tag
    return DEFAULT_SDK_TAG


def download_bytes(url: str, timeout: int = 240) -> bytes:
    validate_https_url(url)
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    chunks: list[bytes] = []
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        while True:
            chunk = resp.read(256 * 1024)
            if not chunk:
                break
            chunks.append(chunk)
    return b"".join(chunks)


def resolve_dest_dir(dest_arg: Path) -> Path:
    """Resolves either a direct XeSS folder, Skyrim Data folder, or MO2 mod root."""
    norm_parts = [p.lower() for p in dest_arg.parts]
    if len(norm_parts) >= 3 and norm_parts[-3:] == ["shaders", "upscaling", "xess"]:
        return dest_arg
    if (dest_arg / "Shaders").is_dir() or (dest_arg / "SKSE").is_dir():
        return dest_arg / "Shaders" / "Upscaling" / "XeSS"
    if dest_arg.name.lower() == "data":
        return dest_arg / "Shaders" / "Upscaling" / "XeSS"
    return dest_arg


def install_dll_payloads(
    payloads: dict[str, bytes],
    dest_dir: Path,
    release_tag: str,
    source_urls: dict[str, str],
    license_bytes: bytes | None = None,
    pinned_hashes: dict[str, str] | None = None,
    require_signature: bool = True,
) -> dict[str, Any]:
    """Validates PE32+ x64 + Authenticode + optional SHA-256 and atomically installs DLLs, license, and manifest."""
    pinned = pinned_hashes or {}
    file_entries: dict[str, Any] = {}

    for dll_name, raw_bytes in payloads.items():
        pe_info = verify_x64_pe_dll(raw_bytes, dll_name, require_signature=require_signature)
        digest = sha256_bytes(raw_bytes)
        expected = pinned.get(dll_name)
        if expected is not None and digest != expected.lower():
            raise RuntimeError(
                f"SHA-256 verification FAILED for {dll_name}!\n"
                f"  Expected: {expected.lower()}\n"
                f"  Actual:   {digest}"
            )
        file_entries[dll_name] = {
            "size_bytes": len(raw_bytes),
            "sha256": digest,
            "source_url": source_urls.get(dll_name, ""),
            "authenticode_present": pe_info["authenticode_present"],
            "authenticode_size": pe_info["authenticode_size"],
        }

    dest_dir.mkdir(parents=True, exist_ok=True)
    for dll_name, raw_bytes in payloads.items():
        target = dest_dir / dll_name
        tmp = dest_dir / f".{dll_name}.tmp"
        tmp.write_bytes(raw_bytes)
        os.replace(tmp, target)
        print(
            f"[fetch_xess_sdk] Installed {target} "
            f"({len(raw_bytes) / (1024 * 1024):.2f} MB, sha256={file_entries[dll_name]['sha256'][:16]}..., "
            f"signed={file_entries[dll_name]['authenticode_present']})"
        )

    if license_bytes:
        license_target = dest_dir / LICENSE_FILENAME
        tmp_lic = dest_dir / f".{LICENSE_FILENAME}.tmp"
        tmp_lic.write_bytes(license_bytes)
        os.replace(tmp_lic, license_target)

    manifest = {
        "sdk_repo": GITHUB_REPO,
        "release_tag": release_tag,
        "installed_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "files": file_entries,
    }
    manifest_path = dest_dir / MANIFEST_NAME
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"[fetch_xess_sdk] Wrote verification manifest -> {manifest_path}")
    return manifest


def extract_from_zip(
    zip_path: Path,
    dest_dir: Path,
    dll_names: tuple[str, ...],
    pinned_hashes: dict[str, str] | None = None,
    require_signature: bool = True,
) -> dict[str, Any]:
    wanted = {name.lower(): name for name in dll_names}
    extracted: dict[str, bytes] = {}
    sources: dict[str, str] = {}
    license_bytes: bytes | None = None

    with zipfile.ZipFile(zip_path, "r") as zf:
        for info in zf.infolist():
            if info.is_dir():
                continue
            norm = info.filename.replace("\\", "/")
            base = norm.rsplit("/", 1)[-1].lower()
            if base in wanted:
                canonical = wanted[base]
                if canonical not in extracted or "/bin/" in f"/{norm.lower()}":
                    extracted[canonical] = zf.read(info)
                    sources[canonical] = f"{zip_path}::{norm}"
            elif base == LICENSE_FILENAME.lower() and license_bytes is None:
                license_bytes = zf.read(info)

    missing = [d for d in dll_names if d not in extracted]
    if missing:
        raise RuntimeError(f"Archive {zip_path.name} missing required DLL(s): {', '.join(missing)}")

    return install_dll_payloads(
        extracted,
        dest_dir,
        release_tag="local-zip",
        source_urls=sources,
        license_bytes=license_bytes,
        pinned_hashes=pinned_hashes,
        require_signature=require_signature,
    )


def extract_from_dir(
    src_dir: Path,
    dest_dir: Path,
    dll_names: tuple[str, ...],
    pinned_hashes: dict[str, str] | None = None,
    require_signature: bool = True,
) -> dict[str, Any]:
    payloads: dict[str, bytes] = {}
    sources: dict[str, str] = {}
    candidates_roots = [src_dir, src_dir / BIN_SUBPATH]

    for dll_name in dll_names:
        found: Path | None = None
        for root in candidates_roots:
            candidate = root / dll_name
            if candidate.is_file():
                found = candidate
                break
        if found is None:
            raise RuntimeError(f"Local directory {src_dir} does not contain {dll_name}")
        payloads[dll_name] = found.read_bytes()
        sources[dll_name] = str(found)

    license_bytes: bytes | None = None
    for root in candidates_roots:
        lic = root / LICENSE_FILENAME
        if lic.is_file():
            license_bytes = lic.read_bytes()
            break

    return install_dll_payloads(
        payloads,
        dest_dir,
        release_tag="local-dir",
        source_urls=sources,
        license_bytes=license_bytes,
        pinned_hashes=pinned_hashes,
        require_signature=require_signature,
    )


def verify_installed_dir(dest_dir: Path, dll_names: tuple[str, ...] = REQUIRED_DLLS, require_signature: bool = True) -> int:
    manifest_path = dest_dir / MANIFEST_NAME
    manifest: dict[str, Any] | None = None
    if manifest_path.is_file():
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    ok = True
    for dll_name in dll_names:
        p = dest_dir / dll_name
        if not p.is_file():
            print(f"[fetch_xess_sdk] MISSING: {p}", file=sys.stderr)
            ok = False
            continue
        raw = p.read_bytes()
        try:
            pe_info = verify_x64_pe_dll(raw, dll_name, require_signature=require_signature)
        except ValueError as exc:
            print(f"[fetch_xess_sdk] INVALID PE: {exc}", file=sys.stderr)
            ok = False
            continue

        digest = sha256_bytes(raw)
        if manifest and dll_name in manifest.get("files", {}):
            expected = str(manifest["files"][dll_name].get("sha256", "")).lower()
            if expected and digest != expected:
                print(
                    f"[fetch_xess_sdk] SHA-256 MISMATCH for {dll_name}: expected {expected}, got {digest}",
                    file=sys.stderr,
                )
                ok = False
                continue
            print(
                f"[fetch_xess_sdk] VERIFIED {p} "
                f"(x64 PE32+, signed={pe_info['authenticode_present']}, manifest SHA-256 {digest[:16]}...)"
            )
        else:
            print(
                f"[fetch_xess_sdk] PRESENT {p} "
                f"(x64 PE32+, signed={pe_info['authenticode_present']}, sha256={digest[:16]}..., no manifest)"
            )

    return 0 if ok else 1


def _build_synthetic_x64_dll(signed: bool = True, machine: int = 0x8664, is_dll: bool = True) -> bytes:
    """Builds a minimal synthetic PE32+ image for offline --check self-testing (never written to repo)."""
    pe_offset = 0x80
    opt_size = 0xF0
    cert_offset = pe_offset + 24 + opt_size
    cert_payload = struct.pack("<IHH", 16, 0x0200, 0x0002) + b"\x30\x82\x00\x04\x00\x00\x00\x00"
    total_size = cert_offset + (len(cert_payload) if signed else 0) + 64
    buf = bytearray(total_size)

    buf[0:2] = b"MZ"
    struct.pack_into("<I", buf, 0x3C, pe_offset)
    buf[pe_offset : pe_offset + 4] = b"PE\x00\x00"
    characteristics = 0x2022 if is_dll else 0x0022
    struct.pack_into("<HHIIIHH", buf, pe_offset + 4, machine, 1, 0, 0, 0, opt_size, characteristics)

    opt_off = pe_offset + 24
    struct.pack_into("<H", buf, opt_off, 0x020B)
    struct.pack_into("<I", buf, opt_off + 108, 16)
    if signed:
        struct.pack_into("<II", buf, opt_off + 112 + 4 * 8, cert_offset, len(cert_payload))
        buf[cert_offset : cert_offset + len(cert_payload)] = cert_payload
    return bytes(buf)


def run_self_check() -> int:
    """Runs offline unit checks verifying PE32+/Authenticode validation, URL allowlist, and zip/manifest round-trip."""
    print("[fetch_xess_sdk] Running self-check suite...")

    valid_url = build_bin_url(DEFAULT_SDK_TAG, REQUIRED_DLLS[0])
    validate_https_url(valid_url)
    validate_https_url(build_license_url(DEFAULT_SDK_TAG))
    for bad_url in (
        "http://raw.githubusercontent.com/intel/xess/main/bin/libxess.dll",
        "https://evil.example.com/libxess.dll",
    ):
        try:
            validate_https_url(bad_url)
        except ValueError:
            pass
        else:
            raise AssertionError(f"Expected URL rejection for {bad_url}")

    good_dll = _build_synthetic_x64_dll(signed=True)
    info = verify_x64_pe_dll(good_dll, "synthetic_signed.dll", require_signature=True)
    assert info["authenticode_present"] is True and info["pe32_plus"] is True

    unsigned_dll = _build_synthetic_x64_dll(signed=False)
    try:
        verify_x64_pe_dll(unsigned_dll, "synthetic_unsigned.dll", require_signature=True)
    except ValueError:
        pass
    else:
        raise AssertionError("Expected unsigned DLL rejection when require_signature=True")

    x86_dll = _build_synthetic_x64_dll(signed=True, machine=0x014C)
    try:
        verify_x64_pe_dll(x86_dll, "synthetic_x86.dll", require_signature=True)
    except ValueError:
        pass
    else:
        raise AssertionError("Expected non-x64 DLL rejection")

    non_dll = _build_synthetic_x64_dll(signed=True, is_dll=False)
    try:
        verify_x64_pe_dll(non_dll, "synthetic_exe.exe", require_signature=True)
    except ValueError:
        pass
    else:
        raise AssertionError("Expected non-DLL rejection")

    with tempfile.TemporaryDirectory(prefix="rogue_xess_check_") as tmp:
        tmp_path = Path(tmp)
        mod_root = tmp_path / "Rogue Shaders"
        (mod_root / "Shaders").mkdir(parents=True)
        resolved = resolve_dest_dir(mod_root)
        assert resolved == mod_root / "Shaders" / "Upscaling" / "XeSS", f"Unexpected dest: {resolved}"

        zip_path = tmp_path / "synthetic_xess_sdk.zip"
        dx12_bytes = _build_synthetic_x64_dll(signed=True) + b"XESS_DX12"
        dx11_bytes = _build_synthetic_x64_dll(signed=True) + b"XESS_DX11"
        with zipfile.ZipFile(zip_path, "w") as zf:
            zf.writestr(f"{BIN_SUBPATH}/{REQUIRED_DLLS[0]}", dx12_bytes)
            zf.writestr(f"{BIN_SUBPATH}/{OPTIONAL_DX11_DLL}", dx11_bytes)
            zf.writestr(LICENSE_FILENAME, b"Intel Simplified Software License\n")

        dlls = REQUIRED_DLLS + (OPTIONAL_DX11_DLL,)
        extract_from_zip(
            zip_path,
            resolved,
            dlls,
            pinned_hashes={
                REQUIRED_DLLS[0]: sha256_bytes(dx12_bytes),
                OPTIONAL_DX11_DLL: sha256_bytes(dx11_bytes),
            },
            require_signature=True,
        )
        assert (resolved / LICENSE_FILENAME).is_file()
        assert verify_installed_dir(resolved, dlls, require_signature=True) == 0

        tampered = resolved / REQUIRED_DLLS[0]
        tampered.write_bytes(dx12_bytes + b"TAMPER")
        assert verify_installed_dir(resolved, dlls, require_signature=True) == 1

    print("[fetch_xess_sdk] Self-check PASS (URL allowlist, PE32+/Authenticode validation, zip install, manifest & tamper verification).")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description=(
            "Download and verify official Intel XeSS SDK signed redistributable DLLs "
            "(libxess.dll + optional libxess_dx11.dll) for Rogue Shaders."
        )
    )
    p.add_argument(
        "--dest",
        type=Path,
        default=Path("Data/Shaders/Upscaling/XeSS"),
        help=(
            "Destination XeSS folder, Skyrim Data folder, or MO2 mod root "
            "(auto-appends Shaders/Upscaling/XeSS when given a mod root or Data folder)."
        ),
    )
    p.add_argument(
        "--tag",
        default="",
        help=f"Specific intel/xess GitHub tag to fetch (default: latest release or {DEFAULT_SDK_TAG}).",
    )
    p.add_argument(
        "--with-dx11",
        action="store_true",
        help="Also fetch libxess_dx11.dll (native DX11 fallback for Intel Arc GPUs).",
    )
    p.add_argument("--sha256-xess", default="", help="Optional pinned SHA-256 hex digest for libxess.dll.")
    p.add_argument("--sha256-dx11", default="", help="Optional pinned SHA-256 hex digest for libxess_dx11.dll.")
    p.add_argument("--from-zip", type=Path, default=None, help="Offline install from a local Intel XeSS SDK zip archive.")
    p.add_argument("--from-dir", type=Path, default=None, help="Offline install from a local Intel XeSS SDK directory.")
    p.add_argument("--verify", action="store_true", help="Verify already-installed XeSS DLLs (PE32+ x64, Authenticode, manifest SHA-256).")
    p.add_argument("--check", action="store_true", help="Run built-in offline self-test suite.")
    p.add_argument("--dry-run", action="store_true", help="Resolve tag and display download URLs/target directory without writing files.")
    return p


def _parse_pinned_hashes(args: argparse.Namespace) -> dict[str, str]:
    pinned: dict[str, str] = {}
    for flag, dll_name, value in (
        ("--sha256-xess", REQUIRED_DLLS[0], args.sha256_xess.strip().lower()),
        ("--sha256-dx11", OPTIONAL_DX11_DLL, args.sha256_dx11.strip().lower()),
    ):
        if value:
            if len(value) != 64 or any(c not in "0123456789abcdef" for c in value):
                raise ValueError(f"{flag} must be a 64-character hex digest.")
            pinned[dll_name] = value
    return pinned


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    dest_dir = resolve_dest_dir(args.dest)
    dll_names = REQUIRED_DLLS + ((OPTIONAL_DX11_DLL,) if args.with_dx11 else ())

    if args.check:
        rc = run_self_check()
        if rc != 0:
            return rc
        if args.dry_run:
            tag = args.tag.strip() or DEFAULT_SDK_TAG
            print(f"[fetch_xess_sdk] Dry-run plan (SDK tag {tag}):")
            print(f"[fetch_xess_sdk] Target dir: {dest_dir}")
            for dll_name in dll_names:
                print(f"[fetch_xess_sdk]   {dll_name} <- {build_bin_url(tag, dll_name)}")
            return 0
        return 0

    if args.verify:
        return verify_installed_dir(dest_dir, dll_names=dll_names, require_signature=True)

    try:
        pinned_hashes = _parse_pinned_hashes(args)
    except ValueError as exc:
        print(f"[fetch_xess_sdk] Error: {exc}", file=sys.stderr)
        return 2

    if args.from_zip is not None:
        if not args.from_zip.is_file():
            print(f"[fetch_xess_sdk] Error: local zip not found: {args.from_zip}", file=sys.stderr)
            return 2
        if args.dry_run:
            print(f"[fetch_xess_sdk] Dry-run offline zip install: {args.from_zip} -> {dest_dir}")
            return 0
        extract_from_zip(args.from_zip, dest_dir, dll_names, pinned_hashes=pinned_hashes)
        return 0

    if args.from_dir is not None:
        if not args.from_dir.is_dir():
            print(f"[fetch_xess_sdk] Error: local directory not found: {args.from_dir}", file=sys.stderr)
            return 2
        if args.dry_run:
            print(f"[fetch_xess_sdk] Dry-run offline directory install: {args.from_dir} -> {dest_dir}")
            return 0
        extract_from_dir(args.from_dir, dest_dir, dll_names, pinned_hashes=pinned_hashes)
        return 0

    tag = args.tag.strip()
    if not tag:
        print(f"[fetch_xess_sdk] Querying latest Intel XeSS SDK release: {GITHUB_API_RELEASES}")
        try:
            tag = query_latest_sdk_tag()
        except urllib.error.URLError as exc:
            print(
                f"[fetch_xess_sdk] Warning: GitHub API unreachable ({exc}); falling back to default tag {DEFAULT_SDK_TAG}",
                file=sys.stderr,
            )
            tag = DEFAULT_SDK_TAG

    urls = {dll_name: build_bin_url(tag, dll_name) for dll_name in dll_names}
    lic_url = build_license_url(tag)
    print(f"[fetch_xess_sdk] SDK Release: {tag}")
    print(f"[fetch_xess_sdk] Target dir:  {dest_dir}")
    for dll_name, url in urls.items():
        print(f"[fetch_xess_sdk]   {dll_name} <- {url}")
    print(f"[fetch_xess_sdk]   {LICENSE_FILENAME} <- {lic_url}")

    if args.dry_run:
        return 0

    payloads: dict[str, bytes] = {}
    for dll_name, url in urls.items():
        print(f"[fetch_xess_sdk] Downloading {dll_name}...")
        try:
            payloads[dll_name] = download_bytes(url)
        except urllib.error.URLError as exc:
            print(f"[fetch_xess_sdk] Download failed for {dll_name}: {exc}", file=sys.stderr)
            return 1

    license_bytes: bytes | None = None
    try:
        license_bytes = download_bytes(lic_url, timeout=60)
    except urllib.error.URLError as exc:
        print(f"[fetch_xess_sdk] Warning: failed to download {LICENSE_FILENAME}: {exc}", file=sys.stderr)

    install_dll_payloads(
        payloads,
        dest_dir,
        release_tag=tag,
        source_urls=urls,
        license_bytes=license_bytes,
        pinned_hashes=pinned_hashes,
        require_signature=True,
    )
    print("[fetch_xess_sdk] Done! Restart Skyrim to activate Intel XeSS upscaling.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
