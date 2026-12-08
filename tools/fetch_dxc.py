#!/usr/bin/env python3
"""MIT helper CLI to download, SHA-256 verify, and install Microsoft DirectXShaderCompiler (DXC).

Fetches official Windows x64 `dxcompiler.dll` + `dxil.dll` from Microsoft's
`DirectXShaderCompiler` GitHub Releases into a Skyrim mod or SKSE plugin folder so
DX12Bridge / DX12ShaderCache can compile SM 6.6-6.8 HLSL (e.g. RadianceCascadesGI SM 6.6
and NeuralTextureCompression SM 6.6) at runtime on AMD RX 7900 XTX / NVIDIA RTX GPUs.

License: MIT (compatible with Microsoft DirectXShaderCompiler NCSA/LLVM license).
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

GITHUB_API_BASE = "https://api.github.com/repos/microsoft/DirectXShaderCompiler/releases"
ALLOWED_DOWNLOAD_HOSTS = {
    "github.com",
    "objects.githubusercontent.com",
    "release-assets.githubusercontent.com",
}
REQUIRED_DLLS = ("dxcompiler.dll", "dxil.dll")
USER_AGENT = "RogueShaders-fetch-dxc/1.0 (+https://github.com/microsoft/DirectXShaderCompiler)"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().lower()


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest().lower()


def verify_x64_pe_dll(data: bytes, filename: str) -> None:
    """Validates MZ + PE header and confirms AMD64 (x64) DLL machine type."""
    if len(data) < 0x100 or data[:2] != b"MZ":
        raise ValueError(f"{filename}: missing MZ executable signature")
    pe_offset = struct.unpack_from("<I", data, 0x3C)[0]
    if pe_offset + 24 > len(data) or data[pe_offset : pe_offset + 4] != b"PE\x00\x00":
        raise ValueError(f"{filename}: missing PE header signature")
    machine, _sections = struct.unpack_from("<HH", data, pe_offset + 4)
    characteristics = struct.unpack_from("<H", data, pe_offset + 22)[0]
    if machine != 0x8664:
        raise ValueError(f"{filename}: expected x64 PE machine 0x8664, got 0x{machine:04X}")
    if (characteristics & 0x2000) == 0:
        raise ValueError(f"{filename}: PE image does not have IMAGE_FILE_DLL flag set")


def validate_https_url(url: str) -> None:
    parsed = urllib.parse.urlparse(url)
    if parsed.scheme != "https":
        raise ValueError(f"Refusing non-HTTPS URL: {url}")
    host = (parsed.hostname or "").lower()
    if host not in ALLOWED_DOWNLOAD_HOSTS:
        raise ValueError(f"Refusing unexpected download host '{host}' (expected official GitHub Microsoft release)")


def fetch_json(url: str, timeout: int = 30) -> dict[str, Any]:
    req = urllib.request.Request(
        url,
        headers={
            "Accept": "application/vnd.github+json",
            "User-Agent": USER_AGENT,
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8"))


def select_windows_x64_asset(release: dict[str, Any]) -> tuple[dict[str, Any], str | None]:
    """Selects the official Windows x64 dxc_*.zip asset and optional GitHub/checksum SHA-256."""
    assets = release.get("assets") or []
    candidates: list[dict[str, Any]] = []
    checksum_assets: dict[str, dict[str, Any]] = {}

    for asset in assets:
        name = str(asset.get("name") or "")
        lower = name.lower()
        if lower.endswith(".sha256") or lower.endswith(".sha256sum"):
            checksum_assets[lower] = asset
        elif lower.startswith("dxc_") and lower.endswith(".zip"):
            if "arm64" in lower or "linux" in lower or "macos" in lower:
                continue
            candidates.append(asset)

    if not candidates:
        raise RuntimeError(f"No Windows x64 dxc_*.zip asset found in release {release.get('tag_name')}")

    # Prefer standard Windows release archive (shortest clean name, e.g. dxc_YYYY_MM_DD.zip)
    candidates.sort(key=lambda a: (len(str(a.get("name", ""))), str(a.get("name", ""))))
    chosen = candidates[0]

    expected_sha: str | None = None
    digest = str(chosen.get("digest") or "").strip().lower()
    if digest.startswith("sha256:") and len(digest) == 7 + 64:
        expected_sha = digest[7:]
    else:
        chosen_lower = str(chosen.get("name") or "").lower()
        chk_asset = checksum_assets.get(chosen_lower + ".sha256") or checksum_assets.get(chosen_lower + ".sha256sum")
        if chk_asset and chk_asset.get("browser_download_url"):
            chk_url = str(chk_asset["browser_download_url"])
            validate_https_url(chk_url)
            req = urllib.request.Request(chk_url, headers={"User-Agent": USER_AGENT})
            with urllib.request.urlopen(req, timeout=30) as resp:
                token = resp.read().decode("utf-8", errors="ignore").strip().split()[0].lower()
                if len(token) == 64 and all(ch in "0123456789abcdef" for ch in token):
                    expected_sha = token

    return chosen, expected_sha


def download_file(url: str, dest: Path, timeout: int = 120) -> str:
    validate_https_url(url)
    req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
    hasher = hashlib.sha256()
    with urllib.request.urlopen(req, timeout=timeout) as resp, dest.open("wb") as out:
        while True:
            chunk = resp.read(256 * 1024)
            if not chunk:
                break
            hasher.update(chunk)
            out.write(chunk)
    return hasher.hexdigest().lower()


def extract_and_install_zip(
    zip_path: Path,
    dest_dir: Path,
    expected_zip_sha256: str | None,
    release_tag: str,
    source_url: str,
) -> dict[str, Any]:
    actual_zip_sha = sha256_file(zip_path)
    if expected_zip_sha256 is not None:
        expected_clean = expected_zip_sha256.strip().lower()
        if actual_zip_sha != expected_clean:
            raise RuntimeError(
                f"SHA-256 verification FAILED for {zip_path.name}!\n"
                f"  Expected: {expected_clean}\n"
                f"  Actual:   {actual_zip_sha}"
            )
        print(f"[fetch_dxc] Archive SHA-256 VERIFIED: {actual_zip_sha}")
    else:
        print(f"[fetch_dxc] Archive SHA-256: {actual_zip_sha} (no upstream digest provided; pass --sha256 to pin)")

    extracted: dict[str, bytes] = {}
    license_bytes: bytes | None = None

    with zipfile.ZipFile(zip_path, "r") as zf:
        for info in zf.infolist():
            norm = info.filename.replace("\\", "/").lower()
            for dll_name in REQUIRED_DLLS:
                if norm.endswith(f"/x64/{dll_name}") or norm == f"bin/x64/{dll_name}":
                    extracted[dll_name] = zf.read(info)
            if norm.endswith("license-llvm.txt") or norm.endswith("license.txt"):
                license_bytes = zf.read(info)

    missing = [d for d in REQUIRED_DLLS if d not in extracted]
    if missing:
        raise RuntimeError(f"Release zip did not contain bin/x64/{', '.join(missing)}")

    # Validate x64 PE DLL headers before writing any files.
    dll_hashes: dict[str, str] = {}
    for dll_name, raw_bytes in extracted.items():
        verify_x64_pe_dll(raw_bytes, dll_name)
        dll_hashes[dll_name] = sha256_bytes(raw_bytes)

    dest_dir.mkdir(parents=True, exist_ok=True)
    for dll_name, raw_bytes in extracted.items():
        target = dest_dir / dll_name
        tmp = dest_dir / f".{dll_name}.tmp"
        tmp.write_bytes(raw_bytes)
        os.replace(tmp, target)
        print(f"[fetch_dxc] Installed {target} ({len(raw_bytes) / (1024 * 1024):.2f} MB, sha256={dll_hashes[dll_name][:16]}...)")

    if license_bytes is not None:
        (dest_dir / "LICENSE-DXC.txt").write_bytes(license_bytes)

    manifest = {
        "release_tag": release_tag,
        "source_url": source_url,
        "archive_name": zip_path.name,
        "archive_sha256": actual_zip_sha,
        "installed_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "files": {
            dll_name: {
                "size_bytes": len(extracted[dll_name]),
                "sha256": dll_hashes[dll_name],
            }
            for dll_name in REQUIRED_DLLS
        },
    }
    manifest_path = dest_dir / "dxc_manifest.json"
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"[fetch_dxc] Wrote verification manifest -> {manifest_path}")
    return manifest


def verify_installed_dir(dest_dir: Path) -> int:
    manifest_path = dest_dir / "dxc_manifest.json"
    manifest: dict[str, Any] | None = None
    if manifest_path.is_file():
        manifest = json.loads(manifest_path.read_text(encoding="utf-8"))

    ok = True
    for dll_name in REQUIRED_DLLS:
        p = dest_dir / dll_name
        if not p.is_file():
            print(f"[fetch_dxc] MISSING: {p}", file=sys.stderr)
            ok = False
            continue
        raw = p.read_bytes()
        try:
            verify_x64_pe_dll(raw, dll_name)
        except ValueError as e:
            print(f"[fetch_dxc] INVALID PE: {e}", file=sys.stderr)
            ok = False
            continue
        digest = sha256_bytes(raw)
        if manifest and dll_name in manifest.get("files", {}):
            expected = str(manifest["files"][dll_name].get("sha256", "")).lower()
            if expected and digest != expected:
                print(f"[fetch_dxc] SHA-256 MISMATCH for {dll_name}: expected {expected}, got {digest}", file=sys.stderr)
                ok = False
                continue
            print(f"[fetch_dxc] VERIFIED {p} (x64 PE + manifest SHA-256 {digest[:16]}...)")
        else:
            print(f"[fetch_dxc] PRESENT {p} (x64 PE valid, sha256={digest[:16]}..., no manifest)")

    return 0 if ok else 1


def resolve_dest_dir(dest_arg: Path) -> Path:
    """Resolves either a direct plugin dir or an MO2 mod root into .../SKSE/Plugins/CommunityShaders."""
    if (dest_arg / "SKSE" / "Plugins").is_dir() or (dest_arg / "Shaders").is_dir():
        return dest_arg / "SKSE" / "Plugins" / "CommunityShaders"
    return dest_arg


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Download and SHA-256 verify official Microsoft DirectXShaderCompiler (dxcompiler.dll + dxil.dll) for Rogue Shaders."
    )
    p.add_argument(
        "--dest",
        type=Path,
        default=Path("Data/SKSE/Plugins/CommunityShaders"),
        help="Destination plugin directory OR MO2 mod root (auto-appends SKSE/Plugins/CommunityShaders when given a mod root).",
    )
    p.add_argument("--tag", default="", help="Specific Microsoft DirectXShaderCompiler release tag (default: latest release).")
    p.add_argument("--sha256", default="", help="Optional pinned SHA-256 hex digest to verify the downloaded/local zip against.")
    p.add_argument("--from-zip", type=Path, default=None, help="Offline install from a previously downloaded Microsoft dxc_*.zip archive.")
    p.add_argument("--verify", action="store_true", help="Verify already-installed dxcompiler.dll + dxil.dll (PE x64 + dxc_manifest.json SHA-256).")
    p.add_argument("--dry-run", action="store_true", help="Query release metadata and display download URL/digest without writing files.")
    return p


def main(argv: list[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    dest_dir = resolve_dest_dir(args.dest)

    if args.verify:
        return verify_installed_dir(dest_dir)

    pinned_sha = args.sha256.strip().lower() or None
    if pinned_sha is not None and (len(pinned_sha) != 64 or any(c not in "0123456789abcdef" for c in pinned_sha)):
        print("[fetch_dxc] Error: --sha256 must be a 64-character hex digest.", file=sys.stderr)
        return 2

    if args.from_zip is not None:
        if not args.from_zip.is_file():
            print(f"[fetch_dxc] Error: local zip not found: {args.from_zip}", file=sys.stderr)
            return 2
        extract_and_install_zip(args.from_zip, dest_dir, pinned_sha, release_tag="local-zip", source_url=str(args.from_zip))
        return 0

    api_url = f"{GITHUB_API_BASE}/tags/{urllib.parse.quote(args.tag)}" if args.tag else f"{GITHUB_API_BASE}/latest"
    print(f"[fetch_dxc] Querying Microsoft DirectXShaderCompiler release: {api_url}")
    try:
        release = fetch_json(api_url)
    except urllib.error.URLError as exc:
        print(f"[fetch_dxc] Network error querying GitHub Releases API: {exc}", file=sys.stderr)
        return 1

    tag_name = str(release.get("tag_name") or "unknown")
    asset, upstream_sha = select_windows_x64_asset(release)
    asset_name = str(asset["name"])
    download_url = str(asset["browser_download_url"])
    validate_https_url(download_url)

    expected_sha = pinned_sha or upstream_sha
    if pinned_sha and upstream_sha and pinned_sha != upstream_sha:
        print(
            f"[fetch_dxc] Error: --sha256 ({pinned_sha}) disagrees with GitHub release digest ({upstream_sha})",
            file=sys.stderr,
        )
        return 1

    print(f"[fetch_dxc] Release:     {tag_name}")
    print(f"[fetch_dxc] Asset:       {asset_name}")
    print(f"[fetch_dxc] URL:         {download_url}")
    print(f"[fetch_dxc] SHA-256:     {expected_sha or '(not published in release metadata)'}")
    print(f"[fetch_dxc] Target dir:  {dest_dir}")

    if args.dry_run:
        return 0

    with tempfile.TemporaryDirectory(prefix="rogue_dxc_") as tmpdir:
        zip_path = Path(tmpdir) / asset_name
        print(f"[fetch_dxc] Downloading {asset_name}...")
        download_file(download_url, zip_path)
        extract_and_install_zip(zip_path, dest_dir, expected_sha, release_tag=tag_name, source_url=download_url)

    print("[fetch_dxc] Done! Restart Skyrim to activate Runtime DXC SM 6.6-6.8 compilation.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
