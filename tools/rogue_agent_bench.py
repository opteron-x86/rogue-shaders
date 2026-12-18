#!/usr/bin/env python3
"""Rogue Shaders Agentic Lookdev, Profiler & VLM Benchmark CLI.

Stdlib-first Python client and orchestrator for the embedded Rogue Shaders /
Community Shaders loopback MCP & REST server (127.0.0.1:17842 by default).

Supports both REST (`/health`, `/tools`, `/tools/<name>`) and MCP JSON-RPC 2.0
(`/mcp`) transports, cross-vendor GPU/CPU profiling via
`communityshaders.inspect kind=profiler` + `communityshaders.frames`,
deterministic scene & GPU buffer capture via `rogue.scene` + `rogue.buffers`,
and perceptual PSNR/SSIM image diffing for automated VLM lookdev loops.
"""

from __future__ import annotations

import argparse
import html
import json
import math
import re
import shutil
import statistics
import struct
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib
from dataclasses import dataclass
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from datetime import datetime
from pathlib import Path, PureWindowsPath
from typing import Any

DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 17842
DEFAULT_RUNTIME_RELPATH = Path("Data/SKSE/Plugins/RogueShaders/remote_runtime.json")

CANONICAL_SCENES: list[dict[str, Any]] = [
    {"name": "noon_clear", "gameHour": 12.0, "weather": "SkyrimClear"},
    {"name": "golden_dusk", "gameHour": 19.25, "weather": "SkyrimClear"},
    {"name": "moonlit_night", "gameHour": 1.0, "weather": "SkyrimClear"},
    {"name": "overcast_rain", "gameHour": 14.0, "weather": "SkyrimStormRain"},
    {"name": "snow_blizzard", "gameHour": 10.5, "weather": "SkyrimStormSnow"},
]


class RogueClientError(RuntimeError):
    """Raised when the loopback server is unreachable or returns a protocol error."""


def resolve_endpoint(
    host: str,
    port: int | None,
    runtime_json: Path | None,
) -> tuple[str, int, Path | None]:
    """Resolve target host/port from explicit flags or remote_runtime.json."""
    if port is not None:
        return host, port, runtime_json

    candidates: list[Path] = []
    if runtime_json is not None:
        candidates.append(runtime_json)
    else:
        candidates.append(Path.cwd() / DEFAULT_RUNTIME_RELPATH)
        candidates.append(Path(__file__).resolve().parent.parent / DEFAULT_RUNTIME_RELPATH)

    for cand in candidates:
        if not cand.is_file():
            continue
        try:
            data = json.loads(cand.read_text(encoding="utf-8"))
        except (OSError, json.JSONDecodeError):
            continue
        if not isinstance(data, dict):
            continue
        if data.get("running") is False:
            continue
        discovered_port = data.get("port")
        if isinstance(discovered_port, int) and 1 <= discovered_port <= 65535:
            discovered_host = str(data.get("host") or host)
            return discovered_host, discovered_port, cand

    return host, DEFAULT_PORT, runtime_json


class RogueClient:
    """Zero-dependency HTTP REST + MCP JSON-RPC 2.0 client for Rogue Shaders."""

    def __init__(
        self,
        host: str = DEFAULT_HOST,
        port: int = DEFAULT_PORT,
        transport: str = "rest",
        timeout: float = 15.0,
    ) -> None:
        self.host = host
        self.port = port
        self.transport = transport
        self.timeout = timeout
        self.base_url = f"http://{host}:{port}"
        self._rpc_id = 0
        self._mcp_initialized = False

    def _http_json(
        self,
        method: str,
        path: str,
        payload: dict[str, Any] | None = None,
    ) -> Any:
        url = f"{self.base_url}{path}"
        body = json.dumps(payload).encode("utf-8") if payload is not None else None
        headers = {"Accept": "application/json"}
        if body is not None:
            headers["Content-Type"] = "application/json; charset=utf-8"
        req = urllib.request.Request(url, data=body, headers=headers, method=method)
        try:
            with urllib.request.urlopen(req, timeout=self.timeout) as resp:
                raw = resp.read().decode("utf-8", errors="replace").strip()
                if not raw:
                    return {}
                return json.loads(raw)
        except urllib.error.HTTPError as exc:
            err_body = exc.read().decode("utf-8", errors="replace")
            raise RogueClientError(f"HTTP {exc.code} on {method} {path}: {err_body}") from exc
        except urllib.error.URLError as exc:
            raise RogueClientError(
                f"Cannot reach Rogue Shaders loopback server at {self.base_url} "
                f"(enable Embedded Loopback Server in Developer Tools): {exc.reason}"
            ) from exc
        except json.JSONDecodeError as exc:
            raise RogueClientError(f"Invalid JSON response from {method} {path}: {exc}") from exc

    def _next_rpc_id(self) -> int:
        self._rpc_id += 1
        return self._rpc_id

    def health(self) -> dict[str, Any]:
        data = self._http_json("GET", "/health")
        if not isinstance(data, dict):
            raise RogueClientError("Unexpected /health response shape")
        return data

    def mcp_initialize(self) -> dict[str, Any]:
        resp = self._http_json(
            "POST",
            "/mcp",
            {
                "jsonrpc": "2.0",
                "id": self._next_rpc_id(),
                "method": "initialize",
                "params": {
                    "protocolVersion": "2024-11-05",
                    "capabilities": {},
                    "clientInfo": {"name": "rogue-agent-bench", "version": "1.0.0"},
                },
            },
        )
        if "error" in resp:
            raise RogueClientError(f"MCP initialize failed: {resp['error']}")
        self._http_json(
            "POST",
            "/mcp",
            {"jsonrpc": "2.0", "method": "notifications/initialized"},
        )
        self._mcp_initialized = True
        return resp.get("result", {})

    def list_tools(self) -> list[dict[str, Any]]:
        if self.transport == "mcp":
            if not self._mcp_initialized:
                self.mcp_initialize()
            resp = self._http_json(
                "POST",
                "/mcp",
                {"jsonrpc": "2.0", "id": self._next_rpc_id(), "method": "tools/list", "params": {}},
            )
            if "error" in resp:
                raise RogueClientError(f"MCP tools/list failed: {resp['error']}")
            return list(resp.get("result", {}).get("tools", []))

        data = self._http_json("GET", "/tools")
        if isinstance(data, dict) and isinstance(data.get("tools"), list):
            return data["tools"]
        raise RogueClientError("Unexpected /tools response shape")

    def call_tool(self, name: str, arguments: dict[str, Any] | None = None) -> Any:
        args = arguments or {}
        if self.transport == "mcp":
            if not self._mcp_initialized:
                self.mcp_initialize()
            resp = self._http_json(
                "POST",
                "/mcp",
                {
                    "jsonrpc": "2.0",
                    "id": self._next_rpc_id(),
                    "method": "tools/call",
                    "params": {"name": name, "arguments": args},
                },
            )
            if "error" in resp:
                raise RogueClientError(f"MCP tools/call({name}) failed: {resp['error']}")
            result = resp.get("result", {})
            if isinstance(result, dict):
                if "structuredContent" in result:
                    return result["structuredContent"]
                content = result.get("content", [])
                if isinstance(content, list) and content and isinstance(content[0], dict):
                    text = content[0].get("text", "")
                    try:
                        return json.loads(text)
                    except json.JSONDecodeError:
                        return {"text": text}
            return result

        encoded = urllib.parse.quote(name, safe="._-")
        return self._http_json("POST", f"/tools/{encoded}", args)

    def get_frame_count(self) -> int:
        state = self.call_tool("communityshaders.inspect", {"kind": "state"})
        return int(state.get("frame_count", 0)) if isinstance(state, dict) else 0

    def wait_frames(
        self,
        delta_frames: int,
        poll_interval: float = 0.05,
        timeout: float = 30.0,
    ) -> int:
        if delta_frames <= 0:
            return self.get_frame_count()
        start_frame = self.get_frame_count()
        target = start_frame + delta_frames
        deadline = time.monotonic() + timeout
        current = start_frame
        while current < target and time.monotonic() < deadline:
            time.sleep(poll_interval)
            current = self.get_frame_count()
        return current


# ---------------------------------------------------------------------------
# Stdlib-first image I/O (PNG / PFM / BMP) + perceptual PSNR / SSIM metrics
# ---------------------------------------------------------------------------


@dataclass
class FloatImage:
    """Normalized float32-equivalent RGB image with values in [0, 1] (or linear HDR)."""

    width: int
    height: int
    rgb: list[tuple[float, float, float]]  # row-major length width * height


def _paeth_predictor(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def _read_png_stdlib(path: Path) -> FloatImage:
    raw = path.read_bytes()
    if raw[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"Not a valid PNG signature: {path}")

    pos = 8
    width = height = bit_depth = color_type = 0
    idat_chunks: list[bytes] = []

    while pos + 8 <= len(raw):
        length, ctype = struct.unpack(">I4s", raw[pos : pos + 8])
        pos += 8
        cdata = raw[pos : pos + length]
        pos += length + 4  # skip CRC
        if ctype == b"IHDR":
            width, height, bit_depth, color_type, comp, filt, interlace = struct.unpack(">IIBBBBB", cdata)
            if comp != 0 or filt != 0 or interlace != 0:
                raise ValueError(f"Unsupported PNG compression/interlace in {path}")
            if bit_depth not in (8, 16):
                raise ValueError(f"Unsupported PNG bit depth {bit_depth} in {path}")
        elif ctype == b"IDAT":
            idat_chunks.append(cdata)
        elif ctype == b"IEND":
            break

    channels_map = {0: 1, 2: 3, 4: 2, 6: 4}
    if color_type not in channels_map:
        raise ValueError(f"Unsupported PNG color type {color_type} in {path} (install Pillow for paletted PNGs)")
    channels = channels_map[color_type]
    bytes_per_sample = bit_depth // 8
    bpp = channels * bytes_per_sample
    stride = width * bpp

    decompressed = zlib.decompress(b"".join(idat_chunks))
    expected_len = height * (stride + 1)
    if len(decompressed) < expected_len:
        raise ValueError(f"Truncated PNG image data in {path}")

    prev_row = bytearray(stride)
    rgb: list[tuple[float, float, float]] = []
    inv_max = 1.0 / (65535.0 if bit_depth == 16 else 255.0)

    idx = 0
    for _ in range(height):
        filt_type = decompressed[idx]
        idx += 1
        row = bytearray(decompressed[idx : idx + stride])
        idx += stride

        if filt_type == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif filt_type == 2:  # Up
            for i in range(stride):
                row[i] = (row[i] + prev_row[i]) & 0xFF
        elif filt_type == 3:  # Average
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((left + prev_row[i]) >> 1)) & 0xFF
        elif filt_type == 4:  # Paeth
            for i in range(stride):
                left = row[i - bpp] if i >= bpp else 0
                up = prev_row[i]
                up_left = prev_row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth_predictor(left, up, up_left)) & 0xFF
        elif filt_type != 0:
            raise ValueError(f"Unknown PNG filter type {filt_type} in {path}")

        if bit_depth == 8:
            for x in range(width):
                off = x * bpp
                if channels == 1 or channels == 2:
                    g = row[off] * inv_max
                    rgb.append((g, g, g))
                else:
                    rgb.append((row[off] * inv_max, row[off + 1] * inv_max, row[off + 2] * inv_max))
        else:
            for x in range(width):
                off = x * bpp
                if channels == 1 or channels == 2:
                    g = ((row[off] << 8) | row[off + 1]) * inv_max
                    rgb.append((g, g, g))
                else:
                    r = ((row[off] << 8) | row[off + 1]) * inv_max
                    g = ((row[off + 2] << 8) | row[off + 3]) * inv_max
                    b = ((row[off + 4] << 8) | row[off + 5]) * inv_max
                    rgb.append((r, g, b))
        prev_row = row

    return FloatImage(width=width, height=height, rgb=rgb)


def _read_pfm_stdlib(path: Path) -> FloatImage:
    with path.open("rb") as f:
        magic = f.readline().strip()
        if magic not in (b"PF", b"Pf"):
            raise ValueError(f"Invalid PFM header in {path}")
        dims_line = f.readline().strip()
        while dims_line.startswith(b"#"):
            dims_line = f.readline().strip()
        w_str, h_str = dims_line.split()
        width, height = int(w_str), int(h_str)
        scale = float(f.readline().strip())
        endian = "<" if scale < 0 else ">"
        channels = 3 if magic == b"PF" else 1
        data = f.read(width * height * channels * 4)

    floats = struct.unpack(f"{endian}{width * height * channels}f", data)
    # PFM scanlines are stored bottom-to-top.
    rgb: list[tuple[float, float, float]] = [(0.0, 0.0, 0.0)] * (width * height)
    for y in range(height):
        src_y = height - 1 - y
        for x in range(width):
            dst_idx = y * width + x
            src_idx = (src_y * width + x) * channels
            if channels == 1:
                v = floats[src_idx]
                rgb[dst_idx] = (v, v, v)
            else:
                rgb[dst_idx] = (floats[src_idx], floats[src_idx + 1], floats[src_idx + 2])
    return FloatImage(width=width, height=height, rgb=rgb)


def _read_bmp_stdlib(path: Path) -> FloatImage:
    raw = path.read_bytes()
    if raw[:2] != b"BM":
        raise ValueError(f"Invalid BMP header in {path}")
    pixel_offset = struct.unpack_from("<I", raw, 10)[0]
    width, height_signed = struct.unpack_from("<ii", raw, 18)
    bpp = struct.unpack_from("<H", raw, 28)[0]
    compression = struct.unpack_from("<I", raw, 30)[0]
    if compression != 0 or bpp not in (24, 32):
        raise ValueError(f"Unsupported BMP format (bpp={bpp}, comp={compression}) in {path}")
    height = abs(height_signed)
    top_down = height_signed < 0
    bytes_per_px = bpp // 8
    row_stride = ((width * bytes_per_px + 3) // 4) * 4

    rgb: list[tuple[float, float, float]] = [(0.0, 0.0, 0.0)] * (width * height)
    inv = 1.0 / 255.0
    for y in range(height):
        src_y = y if top_down else (height - 1 - y)
        row_start = pixel_offset + src_y * row_stride
        for x in range(width):
            off = row_start + x * bytes_per_px
            b, g, r = raw[off], raw[off + 1], raw[off + 2]
            rgb[y * width + x] = (r * inv, g * inv, b * inv)
    return FloatImage(width=width, height=height, rgb=rgb)


def load_image_rgb(path: Path) -> FloatImage:
    """Load PNG, PFM, or BMP into normalized RGB FloatImage (uses Pillow if available)."""
    suffix = path.suffix.lower()
    if suffix == ".pfm":
        return _read_pfm_stdlib(path)

    try:
        from PIL import Image  # type: ignore

        with Image.open(path) as im:
            im_rgb = im.convert("RGB")
            width, height = im_rgb.size
            raw_bytes = im_rgb.tobytes()
            inv = 1.0 / 255.0
            rgb = [
                (raw_bytes[i] * inv, raw_bytes[i + 1] * inv, raw_bytes[i + 2] * inv)
                for i in range(0, len(raw_bytes), 3)
            ]
            return FloatImage(width=width, height=height, rgb=rgb)
    except ImportError:
        pass

    if suffix == ".png":
        return _read_png_stdlib(path)
    if suffix == ".bmp":
        return _read_bmp_stdlib(path)
    raise ValueError(f"Unsupported image format '{suffix}' without Pillow installed: {path}")


def save_png_rgb(path: Path, width: int, height: int, rgb_bytes: bytes) -> None:
    """Write an 8-bit RGB PNG using pure Python stdlib (zlib + struct)."""
    if len(rgb_bytes) != width * height * 3:
        raise ValueError("rgb_bytes length must equal width * height * 3")

    def png_chunk(chunk_type: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(chunk_type)
        crc = zlib.crc32(data, crc) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + chunk_type + data + struct.pack(">I", crc)

    raw_rows = bytearray()
    stride = width * 3
    for y in range(height):
        raw_rows.append(0)  # Filter type 0 (None)
        raw_rows.extend(rgb_bytes[y * stride : (y + 1) * stride])

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    idat = zlib.compress(bytes(raw_rows), level=6)
    png_data = (
        b"\x89PNG\r\n\x1a\n"
        + png_chunk(b"IHDR", ihdr)
        + png_chunk(b"IDAT", idat)
        + png_chunk(b"IEND", b"")
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(png_data)


def _turbo_heatmap_byte(t: float) -> tuple[int, int, int]:
    """Simple perceptual false-color ramp from dark indigo (0) -> cyan -> yellow -> red (1)."""
    v = max(0.0, min(1.0, t))
    if v < 0.25:
        u = v / 0.25
        r, g, b = 0.05 * u, 0.15 * u, 0.25 + 0.55 * u
    elif v < 0.5:
        u = (v - 0.25) / 0.25
        r, g, b = 0.05 + 0.15 * u, 0.15 + 0.70 * u, 0.80 - 0.20 * u
    elif v < 0.75:
        u = (v - 0.5) / 0.25
        r, g, b = 0.20 + 0.75 * u, 0.85 + 0.10 * u, 0.60 - 0.55 * u
    else:
        u = (v - 0.75) / 0.25
        r, g, b = 0.95 + 0.05 * u, 0.95 - 0.80 * u, 0.05
    return int(round(r * 255)), int(round(g * 255)), int(round(b * 255))


def compute_image_metrics(
    baseline: FloatImage,
    candidate: FloatImage,
    diff_out: Path | None = None,
    diff_gain: float = 4.0,
    change_threshold: float = 0.02,
) -> dict[str, Any]:
    """Compute MAE, MSE, RMSE, PSNR (dB), and windowed Rec.709 SSIM between two images."""
    if baseline.width != candidate.width or baseline.height != candidate.height:
        raise ValueError(
            f"Image dimension mismatch: baseline={baseline.width}x{baseline.height}, "
            f"candidate={candidate.width}x{candidate.height}"
        )

    w, h = baseline.width, baseline.height
    n = w * h
    if n == 0:
        raise ValueError("Cannot compare empty images")

    sum_sq = 0.0
    sum_abs = 0.0
    ch_abs = [0.0, 0.0, 0.0]
    max_abs = 0.0
    changed_px = 0
    luma_a = [0.0] * n
    luma_b = [0.0] * n
    heatmap = bytearray(n * 3) if diff_out is not None else None

    for i in range(n):
        ar, ag, ab = baseline.rgb[i]
        br, bg, bb = candidate.rgb[i]
        dr = abs(ar - br)
        dg = abs(ag - bg)
        db = abs(ab - bb)
        ch_abs[0] += dr
        ch_abs[1] += dg
        ch_abs[2] += db
        px_mae = (dr + dg + db) / 3.0
        sum_abs += px_mae
        sum_sq += (dr * dr + dg * dg + db * db) / 3.0
        px_max = max(dr, dg, db)
        if px_max > max_abs:
            max_abs = px_max
        if px_max > change_threshold:
            changed_px += 1
        luma_a[i] = 0.2126 * ar + 0.7152 * ag + 0.0722 * ab
        luma_b[i] = 0.2126 * br + 0.7152 * bg + 0.0722 * bb
        if heatmap is not None:
            hr, hg, hb = _turbo_heatmap_byte(px_mae * diff_gain)
            off = i * 3
            heatmap[off] = hr
            heatmap[off + 1] = hg
            heatmap[off + 2] = hb

    mse = sum_sq / n
    rmse = math.sqrt(mse)
    mae = sum_abs / n
    psnr_db = float("inf") if mse <= 1e-12 else 10.0 * math.log10(1.0 / mse)

    # 8x8 windowed luminance SSIM (Wang et al. 2004, L=1.0).
    c1 = 0.01 * 0.01
    c2 = 0.03 * 0.03
    win = 8
    ssim_sum = 0.0
    ssim_blocks = 0
    for y0 in range(0, h, win):
        y1 = min(h, y0 + win)
        for x0 in range(0, w, win):
            x1 = min(w, x0 + win)
            count = (y1 - y0) * (x1 - x0)
            if count <= 0:
                continue
            ma = mb = 0.0
            for y in range(y0, y1):
                row_off = y * w
                for x in range(x0, x1):
                    idx = row_off + x
                    ma += luma_a[idx]
                    mb += luma_b[idx]
            ma /= count
            mb /= count
            va = vb = cov = 0.0
            for y in range(y0, y1):
                row_off = y * w
                for x in range(x0, x1):
                    idx = row_off + x
                    da = luma_a[idx] - ma
                    db = luma_b[idx] - mb
                    va += da * da
                    vb += db * db
                    cov += da * db
            denom_var = max(1, count - 1)
            va /= denom_var
            vb /= denom_var
            cov /= denom_var
            num = (2.0 * ma * mb + c1) * (2.0 * cov + c2)
            den = (ma * ma + mb * mb + c1) * (va + vb + c2)
            ssim_sum += num / den if den > 0.0 else 1.0
            ssim_blocks += 1

    mean_ssim = ssim_sum / max(1, ssim_blocks)

    result: dict[str, Any] = {
        "width": w,
        "height": h,
        "mae": round(mae, 6),
        "mse": round(mse, 8),
        "rmse": round(rmse, 6),
        "psnrDb": None if math.isinf(psnr_db) else round(psnr_db, 3),
        "identical": math.isinf(psnr_db),
        "ssim": round(mean_ssim, 6),
        "maxAbsDelta": round(max_abs, 6),
        "changedPixelPct": round((changed_px / n) * 100.0, 3),
        "channelMae": {
            "r": round(ch_abs[0] / n, 6),
            "g": round(ch_abs[1] / n, 6),
            "b": round(ch_abs[2] / n, 6),
        },
    }

    if diff_out is not None and heatmap is not None:
        save_png_rgb(diff_out, w, h, bytes(heatmap))
        result["diffHeatmap"] = str(diff_out)

    return result


# ---------------------------------------------------------------------------
# Profiler & FrameRecorder helpers (cross-vendor: AMD + NVIDIA + Intel)
# ---------------------------------------------------------------------------


def _percentile(sorted_vals: list[float], pct: float) -> float:
    if not sorted_vals:
        return 0.0
    k = (len(sorted_vals) - 1) * (pct / 100.0)
    lo = math.floor(k)
    hi = math.ceil(k)
    if lo == hi:
        return sorted_vals[lo]
    return sorted_vals[lo] * (hi - k) + sorted_vals[hi] * (k - lo)


def summarize_series(values: list[float]) -> dict[str, float]:
    if not values:
        return {"count": 0, "meanMs": 0.0, "medianMs": 0.0, "p95Ms": 0.0, "p99Ms": 0.0, "minMs": 0.0, "maxMs": 0.0}
    ordered = sorted(float(v) for v in values)
    return {
        "count": len(ordered),
        "meanMs": round(statistics.fmean(ordered), 4),
        "medianMs": round(statistics.median(ordered), 4),
        "p95Ms": round(_percentile(ordered, 95.0), 4),
        "p99Ms": round(_percentile(ordered, 99.0), 4),
        "minMs": round(ordered[0], 4),
        "maxMs": round(ordered[-1], 4),
    }


def record_frame_window(client: RogueClient, duration_sec: float) -> dict[str, Any]:
    """Capture Present-to-Present frame and CPU timings via communityshaders.frames."""
    started = client.call_tool("communityshaders.frames", {"action": "start"})
    if isinstance(started, dict) and "error" in started:
        return {"error": started["error"]}
    time.sleep(max(0.05, duration_sec))
    client.call_tool("communityshaders.frames", {"action": "stop"})
    deadline = time.monotonic() + 5.0
    while time.monotonic() < deadline:
        st = client.call_tool("communityshaders.frames", {"action": "status"})
        if isinstance(st, dict) and not st.get("recording", False):
            break
        time.sleep(0.025)
    rec = client.call_tool("communityshaders.frames", {"action": "read"})
    cols = rec.get("columns", {}) if isinstance(rec, dict) else {}
    frame_ms = cols.get("frameMs", [])
    thread_cpu = cols.get("presentThreadCpuMs", [])
    proc_cpu = cols.get("processCpuMs", [])
    fg_flags = cols.get("frameGeneration", [])
    frame_summary = summarize_series(frame_ms)
    fps = round(1000.0 / frame_summary["meanMs"], 2) if frame_summary["meanMs"] > 0.0 else 0.0
    return {
        "id": rec.get("id", 0),
        "frames": rec.get("frames", len(frame_ms)),
        "full": rec.get("full", False),
        "fps": fps,
        "frameGenerationActive": any(bool(x) for x in fg_flags),
        "frameMs": frame_summary,
        "presentThreadCpuMs": summarize_series(thread_cpu),
        "processCpuMs": summarize_series(proc_cpu),
    }


def collect_profiler_snapshot(
    client: RogueClient,
    pass_filter: str = "",
    duration_sec: float = 0.0,
    include_nvperf: bool = False,
) -> dict[str, Any]:
    """Collect cross-vendor GPU pass timings + optional FrameRecorder window."""
    # Prime the profiler in case it was idle, then wait a few frames for live timestamps.
    first = client.call_tool("communityshaders.inspect", {"kind": "profiler", "filter": pass_filter})
    if isinstance(first, dict) and not first.get("passes"):
        client.wait_frames(4)
        first = client.call_tool("communityshaders.inspect", {"kind": "profiler", "filter": pass_filter})

    passes = list(first.get("passes", [])) if isinstance(first, dict) else []
    passes.sort(key=lambda p: float(p.get("gpuAvgMs", p.get("gpuMs", 0.0))), reverse=True)
    report: dict[str, Any] = {
        "frame": first.get("frame", {}) if isinstance(first, dict) else {},
        "totalGpuMs": first.get("totalGpuMs", 0.0) if isinstance(first, dict) else 0.0,
        "totalCpuMs": first.get("totalCpuMs", 0.0) if isinstance(first, dict) else 0.0,
        "frame_count": first.get("frame_count", 0) if isinstance(first, dict) else 0,
        "passes": passes,
    }
    if duration_sec > 0.0:
        report["frames"] = record_frame_window(client, duration_sec)
    if include_nvperf:
        report["nvperf"] = client.call_tool("communityshaders.nvperf", {"action": "status"})
    return report


def _extract_vram_metrics(payload: dict[str, Any]) -> dict[str, float | None]:
    """Extract optional VRAM telemetry (MB) from profiler or engine state payloads."""
    vram_obj = payload.get("vram") if isinstance(payload.get("vram"), dict) else {}
    usage_mb = vram_obj.get("usageMB", payload.get("vramUsageMB"))
    budget_mb = vram_obj.get("budgetMB", payload.get("vramBudgetMB"))
    if usage_mb is None and isinstance(vram_obj.get("usageBytes"), (int, float)):
        usage_mb = float(vram_obj["usageBytes"]) / (1024.0 * 1024.0)
    if budget_mb is None and isinstance(vram_obj.get("budgetBytes"), (int, float)):
        budget_mb = float(vram_obj["budgetBytes"]) / (1024.0 * 1024.0)
    usage_f = round(float(usage_mb), 2) if isinstance(usage_mb, (int, float)) else None
    budget_f = round(float(budget_mb), 2) if isinstance(budget_mb, (int, float)) else None
    pct = round((usage_f / budget_f) * 100.0, 2) if (usage_f is not None and budget_f and budget_f > 0.0) else None
    return {"usageMB": usage_f, "budgetMB": budget_f, "pct": pct}


def _extract_draw_calls(payload: dict[str, Any]) -> int | None:
    """Extract optional per-frame draw call count from profiler or state payloads."""
    for key in ("drawCalls", "totalDrawCalls", "draw_calls"):
        val = payload.get(key)
        if isinstance(val, (int, float)):
            return int(val)
    render_stats = payload.get("renderStats")
    if isinstance(render_stats, dict) and isinstance(render_stats.get("drawCalls"), (int, float)):
        return int(render_stats["drawCalls"])
    return None


def collect_pass_timings_over_frames(
    client: RogueClient,
    num_frames: int = 60,
    pass_filter: str = "",
    poll_interval: float = 0.015,
    timeout_sec: float = 30.0,
) -> dict[str, Any]:
    """Sample LoopbackServer GPU/CPU pass timings, VRAM, and draw calls across N frames."""
    target_frames = max(1, int(num_frames))

    # Prime profiler on first query.
    snap = client.call_tool("communityshaders.inspect", {"kind": "profiler", "filter": pass_filter})
    if isinstance(snap, dict) and snap.get("error"):
        raise RogueClientError(str(snap["error"]))
    if isinstance(snap, dict) and not snap.get("passes"):
        client.wait_frames(4)
        snap = client.call_tool("communityshaders.inspect", {"kind": "profiler", "filter": pass_filter})

    per_pass_gpu: dict[str, list[float]] = {}
    per_pass_cpu: dict[str, list[float]] = {}
    total_gpu_samples: list[float] = []
    total_cpu_samples: list[float] = []
    frame_ms_samples: list[float] = []
    vram_usage_samples: list[float] = []
    vram_budget_mb: float | None = None
    draw_call_samples: list[float] = []

    seen_frame = -1
    collected_frames = 0
    deadline = time.monotonic() + max(timeout_sec, 1.0)

    def ingest_snapshot(data: dict[str, Any], is_final_history_backfill: bool = False) -> bool:
        nonlocal seen_frame, collected_frames, vram_budget_mb
        if data.get("error"):
            raise RogueClientError(str(data["error"]))
        fc = int(data.get("frame_count", seen_frame + 1))
        if fc == seen_frame and not is_final_history_backfill:
            return False
        seen_frame = fc
        collected_frames += 1

        total_gpu_samples.append(float(data.get("totalGpuMs", 0.0)))
        total_cpu_samples.append(float(data.get("totalCpuMs", 0.0)))

        fr = data.get("frame")
        if isinstance(fr, dict):
            f_ms = fr.get("ms", fr.get("avgMs"))
            if isinstance(f_ms, (int, float)) and float(f_ms) > 0.0:
                frame_ms_samples.append(float(f_ms))

        vram = _extract_vram_metrics(data)
        if vram["usageMB"] is not None:
            vram_usage_samples.append(float(vram["usageMB"]))
        if vram["budgetMB"] is not None:
            vram_budget_mb = float(vram["budgetMB"])

        dc = _extract_draw_calls(data)
        if dc is not None:
            draw_call_samples.append(float(dc))

        for entry in data.get("passes") or []:
            if not isinstance(entry, dict):
                continue
            name = str(entry.get("name") or "")
            if not name:
                continue
            gpu_ms = entry.get("gpuMs", entry.get("gpuAvgMs"))
            if isinstance(gpu_ms, (int, float)):
                per_pass_gpu.setdefault(name, []).append(float(gpu_ms))
            cpu_ms = entry.get("cpuMs", entry.get("cpuAvgMs"))
            if isinstance(cpu_ms, (int, float)):
                per_pass_cpu.setdefault(name, []).append(float(cpu_ms))
        return True

    if isinstance(snap, dict):
        ingest_snapshot(snap)

    while collected_frames < target_frames and time.monotonic() < deadline:
        if poll_interval > 0.0:
            time.sleep(poll_interval)
        nxt = client.call_tool("communityshaders.inspect", {"kind": "profiler", "filter": pass_filter})
        if isinstance(nxt, dict):
            ingest_snapshot(nxt)
            snap = nxt

    # Backfill from gpuHistory if the engine was paused or frame cadence was slower than timeout.
    if isinstance(snap, dict):
        for entry in snap.get("passes") or []:
            if not isinstance(entry, dict):
                continue
            name = str(entry.get("name") or "")
            hist = entry.get("gpuHistory")
            if name and isinstance(hist, list) and len(hist) > len(per_pass_gpu.get(name, [])):
                per_pass_gpu[name] = [float(x) for x in hist[-target_frames:]]

    # Also check state endpoint once for VRAM/drawCalls if profiler payload omitted them.
    if not vram_usage_samples or not draw_call_samples:
        try:
            state = client.call_tool("communityshaders.inspect", {"kind": "state"})
            if isinstance(state, dict):
                if not vram_usage_samples:
                    sv = _extract_vram_metrics(state)
                    if sv["usageMB"] is not None:
                        vram_usage_samples.append(float(sv["usageMB"]))
                    if sv["budgetMB"] is not None:
                        vram_budget_mb = float(sv["budgetMB"])
                if not draw_call_samples:
                    sdc = _extract_draw_calls(state)
                    if sdc is not None:
                        draw_call_samples.append(float(sdc))
        except RogueClientError:
            pass

    pass_summaries: list[dict[str, Any]] = []
    for name, samples in per_pass_gpu.items():
        gpu_stats = summarize_series(samples)
        cpu_stats = summarize_series(per_pass_cpu.get(name, []))
        pass_summaries.append(
            {
                "name": name,
                "samples": gpu_stats["count"],
                "p50Ms": gpu_stats["medianMs"],
                "p95Ms": gpu_stats["p95Ms"],
                "meanMs": gpu_stats["meanMs"],
                "minMs": gpu_stats["minMs"],
                "maxMs": gpu_stats["maxMs"],
                "cpuP50Ms": cpu_stats["medianMs"],
                "cpuP95Ms": cpu_stats["p95Ms"],
            }
        )
    pass_summaries.sort(key=lambda item: float(item["p50Ms"]), reverse=True)

    gpu_total_stats = summarize_series(total_gpu_samples)
    cpu_total_stats = summarize_series(total_cpu_samples)
    frame_stats = summarize_series(frame_ms_samples)
    vram_stats = summarize_series(vram_usage_samples) if vram_usage_samples else None
    dc_stats = summarize_series(draw_call_samples) if draw_call_samples else None

    vram_p50 = round(vram_stats["medianMs"], 2) if vram_stats else None
    vram_pct = round((vram_p50 / vram_budget_mb) * 100.0, 2) if (vram_p50 is not None and vram_budget_mb and vram_budget_mb > 0.0) else None
    fps_p50 = round(1000.0 / frame_stats["medianMs"], 2) if frame_stats["medianMs"] > 0.0 else 0.0

    return {
        "framesSampled": collected_frames,
        "targetFrames": target_frames,
        "filter": pass_filter,
        "totalGpu": {
            "p50Ms": gpu_total_stats["medianMs"],
            "p95Ms": gpu_total_stats["p95Ms"],
            "meanMs": gpu_total_stats["meanMs"],
        },
        "totalCpu": {
            "meanMs": cpu_total_stats["meanMs"],
            "p50Ms": cpu_total_stats["medianMs"],
            "p95Ms": cpu_total_stats["p95Ms"],
        },
        "frame": {
            "p50Ms": frame_stats["medianMs"],
            "p95Ms": frame_stats["p95Ms"],
            "fpsP50": fps_p50,
        },
        "vram": {
            "usageMB": vram_p50,
            "budgetMB": round(vram_budget_mb, 2) if vram_budget_mb is not None else None,
            "pct": vram_pct,
        },
        "drawCalls": {
            "p50": int(round(dc_stats["medianMs"])) if dc_stats else None,
            "p95": int(round(dc_stats["p95Ms"])) if dc_stats else None,
        },
        "passes": pass_summaries,
    }


def build_pass_comparison(
    before: dict[str, Any],
    after: dict[str, Any],
    label_before: str = "Before",
    label_after: str = "After",
) -> dict[str, Any]:
    """Build per-pass and aggregate before/after performance delta report."""
    before_map = {p["name"]: p for p in before.get("passes", [])}
    after_map = {p["name"]: p for p in after.get("passes", [])}
    all_names = sorted(
        set(before_map.keys()) | set(after_map.keys()),
        key=lambda n: max(
            float(before_map.get(n, {}).get("p50Ms", 0.0)),
            float(after_map.get(n, {}).get("p50Ms", 0.0)),
        ),
        reverse=True,
    )

    compared_passes: list[dict[str, Any]] = []
    for name in all_names:
        b = before_map.get(name)
        a = after_map.get(name)
        b_p50 = float(b["p50Ms"]) if b else 0.0
        a_p50 = float(a["p50Ms"]) if a else 0.0
        b_p95 = float(b["p95Ms"]) if b else 0.0
        a_p95 = float(a["p95Ms"]) if a else 0.0
        d_p50 = a_p50 - b_p50
        d_p95 = a_p95 - b_p95
        d_pct = ((d_p50 / b_p50) * 100.0) if b_p50 > 1e-6 else (100.0 if a_p50 > 0.0 else 0.0)
        compared_passes.append(
            {
                "name": name,
                "beforeP50Ms": round(b_p50, 4),
                "afterP50Ms": round(a_p50, 4),
                "deltaP50Ms": round(d_p50, 4),
                "deltaP50Pct": round(d_pct, 2),
                "beforeP95Ms": round(b_p95, 4),
                "afterP95Ms": round(a_p95, 4),
                "deltaP95Ms": round(d_p95, 4),
            }
        )

    b_gpu = float((before.get("totalGpu") or {}).get("p50Ms", 0.0))
    a_gpu = float((after.get("totalGpu") or {}).get("p50Ms", 0.0))
    b_gpu95 = float((before.get("totalGpu") or {}).get("p95Ms", 0.0))
    a_gpu95 = float((after.get("totalGpu") or {}).get("p95Ms", 0.0))
    b_vram = (before.get("vram") or {}).get("usageMB")
    a_vram = (after.get("vram") or {}).get("usageMB")
    b_dc = (before.get("drawCalls") or {}).get("p50")
    a_dc = (after.get("drawCalls") or {}).get("p50")

    return {
        "labels": {"before": label_before, "after": label_after},
        "summary": {
            "totalGpuP50Ms": {
                "before": round(b_gpu, 4),
                "after": round(a_gpu, 4),
                "deltaMs": round(a_gpu - b_gpu, 4),
                "deltaPct": round(((a_gpu - b_gpu) / b_gpu) * 100.0, 2) if b_gpu > 1e-6 else 0.0,
            },
            "totalGpuP95Ms": {
                "before": round(b_gpu95, 4),
                "after": round(a_gpu95, 4),
                "deltaMs": round(a_gpu95 - b_gpu95, 4),
            },
            "vramUsageMB": {
                "before": b_vram,
                "after": a_vram,
                "deltaMB": round(a_vram - b_vram, 2) if (b_vram is not None and a_vram is not None) else None,
                "budgetMB": (after.get("vram") or {}).get("budgetMB") or (before.get("vram") or {}).get("budgetMB"),
            },
            "drawCallsP50": {
                "before": b_dc,
                "after": a_dc,
                "delta": (a_dc - b_dc) if (b_dc is not None and a_dc is not None) else None,
            },
        },
        "passes": compared_passes,
    }


def format_pass_report_markdown(report: dict[str, Any]) -> str:
    """Format standalone or before/after GPU pass profiler results as Markdown."""
    lines: list[str] = ["# Rogue Shaders GPU Pass Profiler Report", ""]
    mode = report.get("mode", "live")
    lines.append(
        f"- **Mode**: `{mode}` | **Endpoint**: `{report.get('endpoint', 'n/a')}` | "
        f"**Timestamp**: `{report.get('timestamp', '')}`"
    )
    lines.append("")

    comparison = report.get("comparison")
    if isinstance(comparison, dict):
        labels = comparison.get("labels") or {}
        lb = labels.get("before", "Before")
        la = labels.get("after", "After")
        summ = comparison.get("summary") or {}
        g50 = summ.get("totalGpuP50Ms") or {}
        g95 = summ.get("totalGpuP95Ms") or {}
        vr = summ.get("vramUsageMB") or {}
        dc = summ.get("drawCallsP50") or {}

        lines.extend(
            [
                "## Summary (Before vs After)",
                "",
                f"| Metric | {lb} | {la} | Delta |",
                "| --- | ---: | ---: | ---: |",
                f"| Total GPU P50 (ms) | {g50.get('before', 0.0):.3f} | {g50.get('after', 0.0):.3f} | "
                f"{g50.get('deltaMs', 0.0):+.3f} ({g50.get('deltaPct', 0.0):+.1f}%) |",
                f"| Total GPU P95 (ms) | {g95.get('before', 0.0):.3f} | {g95.get('after', 0.0):.3f} | "
                f"{g95.get('deltaMs', 0.0):+.3f} |",
            ]
        )
        if vr.get("before") is not None or vr.get("after") is not None:
            b_str = f"{vr['before']:.1f} MB" if vr.get("before") is not None else "n/a"
            a_str = f"{vr['after']:.1f} MB" if vr.get("after") is not None else "n/a"
            d_str = f"{vr['deltaMB']:+.1f} MB" if vr.get("deltaMB") is not None else "n/a"
            budget = f" / {vr['budgetMB']:.0f} MB" if vr.get("budgetMB") else ""
            lines.append(f"| VRAM Usage{budget} | {b_str} | {a_str} | {d_str} |")
        if dc.get("before") is not None or dc.get("after") is not None:
            b_dc = str(dc["before"]) if dc.get("before") is not None else "n/a"
            a_dc = str(dc["after"]) if dc.get("after") is not None else "n/a"
            d_dc = f"{dc['delta']:+d}" if dc.get("delta") is not None else "n/a"
            lines.append(f"| Draw Calls (P50) | {b_dc} | {a_dc} | {d_dc} |")

        lines.extend(
            [
                "",
                "## Per-Pass GPU Comparison",
                "",
                f"| Pass | {lb} P50 (ms) | {la} P50 (ms) | Delta P50 | {lb} P95 (ms) | {la} P95 (ms) |",
                "| --- | ---: | ---: | ---: | ---: | ---: |",
            ]
        )
        for p in comparison.get("passes", []):
            lines.append(
                f"| {p['name']} | {p['beforeP50Ms']:.3f} | {p['afterP50Ms']:.3f} | "
                f"{p['deltaP50Ms']:+.3f}ms ({p['deltaP50Pct']:+.1f}%) | "
                f"{p['beforeP95Ms']:.3f} | {p['afterP95Ms']:.3f} |"
            )
        return "\n".join(lines) + "\n"

    cap = report.get("capture") or {}
    tg = cap.get("totalGpu") or {}
    tc = cap.get("totalCpu") or {}
    fr = cap.get("frame") or {}
    vr = cap.get("vram") or {}
    dc = cap.get("drawCalls") or {}
    vram_str = (
        f"{vr['usageMB']:.1f} / {vr['budgetMB']:.0f} MB ({vr['pct']:.1f}%)"
        if vr.get("usageMB") is not None and vr.get("budgetMB")
        else (f"{vr['usageMB']:.1f} MB" if vr.get("usageMB") is not None else "n/a")
    )
    dc_str = f"{dc['p50']} (p95 {dc['p95']})" if dc.get("p50") is not None else "n/a"

    lines.extend(
        [
            "## Summary",
            "",
            "| Metric | Value |",
            "| --- | ---: |",
            f"| Frames Sampled | {cap.get('framesSampled', 0)} |",
            f"| Total GPU P50 / P95 (ms) | {tg.get('p50Ms', 0.0):.3f} / {tg.get('p95Ms', 0.0):.3f} |",
            f"| Total CPU P50 / P95 (ms) | {tc.get('p50Ms', 0.0):.3f} / {tc.get('p95Ms', 0.0):.3f} |",
            f"| Frame P50 / P95 (ms) | {fr.get('p50Ms', 0.0):.3f} / {fr.get('p95Ms', 0.0):.3f} ({fr.get('fpsP50', 0.0):.1f} FPS) |",
            f"| VRAM Usage | {vram_str} |",
            f"| Draw Calls | {dc_str} |",
            "",
            "## Per-Pass GPU Timings",
            "",
            "| Pass | Samples | GPU P50 (ms) | GPU P95 (ms) | GPU Mean (ms) | CPU P50 (ms) |",
            "| --- | ---: | ---: | ---: | ---: | ---: |",
        ]
    )
    for p in cap.get("passes", []):
        lines.append(
            f"| {p['name']} | {p['samples']} | {p['p50Ms']:.3f} | {p['p95Ms']:.3f} | "
            f"{p['meanMs']:.3f} | {p['cpuP50Ms']:.3f} |"
        )
    return "\n".join(lines) + "\n"


def _run_profile_passes_dry_run(args: argparse.Namespace) -> dict[str, Any]:
    """Run an end-to-end --profile-passes verification against an in-process mock LoopbackServer."""
    state_box: dict[str, Any] = {"frame": 1000, "enabled": False}

    class MockProfilerHandler(BaseHTTPRequestHandler):
        def log_message(self, format: str, *a: Any) -> None:  # noqa: A002
            return

        def _send_json(self, code: int, obj: Any) -> None:
            raw = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self) -> None:
            if self.path == "/health":
                self._send_json(200, {"status": "ok", "service": "MockLoopback", "plugin": "CommunityShaders", "toolCount": 2})
            else:
                self._send_json(404, {"error": "not found"})

        def do_POST(self) -> None:
            length = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")

            if self.path == "/tools/communityshaders.feature":
                action = body.get("action")
                if action == "get":
                    self._send_json(200, {"Enabled": state_box["enabled"]})
                elif action == "set":
                    settings = body.get("settings") or {}
                    state_box["enabled"] = bool(settings.get("Enabled", state_box["enabled"]))
                    self._send_json(200, {"action": "set", "applied": True})
                elif action == "toggle":
                    state_box["enabled"] = bool(body.get("enabled", not state_box["enabled"]))
                    self._send_json(200, {"action": "toggle", "queued": True})
                else:
                    self._send_json(200, [{"shortName": "MockFeature", "loaded": True}])
                return

            if self.path == "/tools/communityshaders.inspect":
                kind = body.get("kind")
                state_box["frame"] += 1
                f = state_box["frame"]
                enabled = bool(state_box["enabled"])
                # Deterministic micro-jitter across frames for realistic p50 vs p95 spread.
                jitter = ((f % 7) - 3) * 0.015
                spike = 0.22 if (f % 19 == 0) else 0.0

                if kind == "state":
                    self._send_json(
                        200,
                        {
                            "plugin": "CommunityShaders",
                            "frame_count": f,
                            "vram": {"usageMB": 4824.0 if enabled else 4820.0, "budgetMB": 12288.0},
                            "drawCalls": 2410,
                        },
                    )
                    return

                if kind == "profiler":
                    filt = str(body.get("filter") or "")
                    passes = [
                        {
                            "name": "DeferredComposite",
                            "gpuMs": round((1.58 if enabled else 2.42) + jitter + spike, 4),
                            "cpuMs": round(0.11 + abs(jitter) * 0.1, 4),
                        },
                        {
                            "name": "RadianceCascadesGI::Trace",
                            "gpuMs": round((1.42 if enabled else 1.76) + jitter * 0.8 + spike * 0.6, 4),
                            "cpuMs": round(0.14 + abs(jitter) * 0.1, 4),
                        },
                        {
                            "name": "ShadowMaps",
                            "gpuMs": round(1.85 + jitter * 0.6, 4),
                            "cpuMs": round(0.42, 4),
                        },
                        {
                            "name": "ViewAtmosphere::Composite",
                            "gpuMs": round(0.68 + jitter * 0.3, 4),
                            "cpuMs": round(0.08, 4),
                        },
                        {
                            "name": "PostProcessing",
                            "gpuMs": round(0.54 + jitter * 0.2, 4),
                            "cpuMs": round(0.07, 4),
                        },
                    ]
                    if enabled:
                        passes.append(
                            {
                                "name": "MockFeature::Setup",
                                "gpuMs": round(0.11 + abs(jitter) * 0.15, 4),
                                "cpuMs": 0.03,
                            }
                        )
                    if filt:
                        passes = [p for p in passes if filt in p["name"]]
                    total_gpu = round(sum(float(p["gpuMs"]) for p in passes), 4)
                    total_cpu = round(sum(float(p["cpuMs"]) for p in passes), 4)
                    self._send_json(
                        200,
                        {
                            "frame": {"ms": round(total_gpu + 2.4, 4), "avgMs": round(total_gpu + 2.4, 4), "frameGeneration": False},
                            "totalGpuMs": total_gpu,
                            "totalCpuMs": total_cpu,
                            "frame_count": f,
                            "vram": {"usageMB": 4824.0 if enabled else 4820.0, "budgetMB": 12288.0},
                            "drawCalls": 2410,
                            "passes": passes,
                        },
                    )
                    return

            self._send_json(404, {"error": "not found"})

    server = ThreadingHTTPServer(("127.0.0.1", 0), MockProfilerHandler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        client = RogueClient("127.0.0.1", port, transport="rest", timeout=5.0)
        assert client.health()["status"] == "ok"

        num_frames = max(5, int(args.frames))
        state_box["enabled"] = False
        before = collect_pass_timings_over_frames(client, num_frames=num_frames, pass_filter=args.filter, poll_interval=0.0)

        state_box["enabled"] = True
        after = collect_pass_timings_over_frames(client, num_frames=num_frames, pass_filter=args.filter, poll_interval=0.0)

        comparison = build_pass_comparison(before, after, label_before="Baseline (OFF)", label_after="Mock feature (ON)")

        # Self-verify computed percentiles and deltas.
        assert before["framesSampled"] == num_frames and after["framesSampled"] == num_frames
        for leg in (before, after):
            assert leg["vram"]["usageMB"] is not None and leg["drawCalls"]["p50"] == 2410
            for p in leg["passes"]:
                assert p["p50Ms"] <= p["p95Ms"] + 1e-6
        if not args.filter or "DeferredComposite" in args.filter:
            dc_row = next((p for p in comparison["passes"] if p["name"] == "DeferredComposite"), None)
            assert dc_row is not None and dc_row["deltaP50Ms"] < 0.0

        return {
            "mode": "dry-run",
            "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            "endpoint": client.base_url,
            "before": before,
            "after": after,
            "comparison": comparison,
        }
    finally:
        server.shutdown()
        server.server_close()


def cmd_profile_passes(args: argparse.Namespace) -> int:
    """Profile GPU passes across N frames and emit Markdown/JSON standalone or before/after comparison."""
    if args.dry_run:
        report = _run_profile_passes_dry_run(args)
    else:
        host, port, _ = resolve_endpoint(args.host, args.port, args.runtime_json)
        client = RogueClient(host=host, port=port, transport=args.transport, timeout=args.timeout)
        ts = time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime())

        if args.compare_feature:
            feat = args.compare_feature
            orig_settings = client.call_tool("communityshaders.feature", {"action": "get", "shortName": feat})
            try:
                if isinstance(orig_settings, dict) and "Enabled" in orig_settings:
                    off_blob = dict(orig_settings)
                    off_blob["Enabled"] = False
                    client.call_tool("communityshaders.feature", {"action": "set", "shortName": feat, "settings": off_blob})
                else:
                    client.call_tool("communityshaders.feature", {"action": "toggle", "shortName": feat, "enabled": False})
                client.wait_frames(args.settle_frames)
                before = collect_pass_timings_over_frames(client, num_frames=args.frames, pass_filter=args.filter)

                if isinstance(orig_settings, dict) and "Enabled" in orig_settings:
                    on_blob = dict(orig_settings)
                    on_blob["Enabled"] = True
                    client.call_tool("communityshaders.feature", {"action": "set", "shortName": feat, "settings": on_blob})
                else:
                    client.call_tool("communityshaders.feature", {"action": "toggle", "shortName": feat, "enabled": True})
                client.wait_frames(args.settle_frames)
                after = collect_pass_timings_over_frames(client, num_frames=args.frames, pass_filter=args.filter)
            finally:
                if isinstance(orig_settings, dict) and "error" not in orig_settings:
                    client.call_tool("communityshaders.feature", {"action": "set", "shortName": feat, "settings": orig_settings})

            report = {
                "mode": "live-compare",
                "feature": feat,
                "timestamp": ts,
                "endpoint": client.base_url,
                "before": before,
                "after": after,
                "comparison": build_pass_comparison(before, after, label_before=f"{feat} OFF", label_after=f"{feat} ON"),
            }
        else:
            capture = collect_pass_timings_over_frames(client, num_frames=args.frames, pass_filter=args.filter)
            report = {
                "mode": "live",
                "timestamp": ts,
                "endpoint": client.base_url,
                "capture": capture,
            }
            if args.baseline_report:
                prior = json.loads(args.baseline_report.read_text(encoding="utf-8"))
                before_cap = prior.get("capture") or prior.get("after") or prior.get("before") or prior
                report["before"] = before_cap
                report["after"] = capture
                report["comparison"] = build_pass_comparison(
                    before_cap,
                    capture,
                    label_before=args.baseline_report.stem,
                    label_after="Current",
                )

    markdown = format_pass_report_markdown(report)
    if args.out_json:
        args.out_json.parent.mkdir(parents=True, exist_ok=True)
        args.out_json.write_text(json.dumps(report, indent=2), encoding="utf-8")
    if args.out_md:
        args.out_md.parent.mkdir(parents=True, exist_ok=True)
        args.out_md.write_text(markdown, encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(markdown, end="")
    return 0


# ---------------------------------------------------------------------------
# Subcommand handlers
# ---------------------------------------------------------------------------


def cmd_status(client: RogueClient, args: argparse.Namespace) -> int:
    health = client.health()
    state = client.call_tool("communityshaders.inspect", {"kind": "state"})
    cache = client.call_tool("communityshaders.inspect", {"kind": "shadercache"})
    scene = client.call_tool("rogue.scene", {"action": "get"})
    payload = {"health": health, "state": state, "shadercache": cache, "scene": scene}
    if args.json:
        print(json.dumps(payload, indent=2))
        return 0

    print(f"Endpoint:    {client.base_url} (transport={client.transport})")
    print(f"Service:     {health.get('service')} / {health.get('plugin')} v{health.get('version')} (pid={health.get('pid')})")
    print(f"Frame Count: {state.get('frame_count')} | Tools: {health.get('toolCount')}")
    print(
        f"ShaderCache: compiling={cache.get('compiling')} completed={cache.get('completedTasks')}/"
        f"{cache.get('totalTasks')} failed={cache.get('currentFailedCount')}"
    )
    if isinstance(scene, dict) and scene.get("time"):
        t = scene["time"]
        w = (scene.get("weather") or {}).get("current") or {}
        loc = scene.get("location") or {}
        cell = loc.get("cell") or {}
        print(
            f"Scene:       hour={t.get('gameHour', 0):.2f} scale={t.get('timeScale', 0):.1f} "
            f"weather={w.get('editorId') or w.get('formId') or 'unknown'} "
            f"cell={cell.get('editorId') or cell.get('name') or 'unknown'} (interior={loc.get('interior')})"
        )
    return 0


def cmd_tools(client: RogueClient, args: argparse.Namespace) -> int:
    tools = client.list_tools()
    if args.json:
        print(json.dumps({"tools": tools}, indent=2))
        return 0
    print(f"Registered tools ({len(tools)} via {client.transport} @ {client.base_url}):")
    for tool in tools:
        name = tool.get("name", "")
        desc = str(tool.get("description", ""))
        summary = desc.split(". ", 1)[0]
        print(f"  - {name}: {summary}")
        if args.verbose:
            print("      schema:", json.dumps(tool.get("inputSchema", {})))
    return 0


def cmd_profile(client: RogueClient, args: argparse.Namespace) -> int:
    report = collect_profiler_snapshot(
        client,
        pass_filter=args.filter,
        duration_sec=args.duration,
        include_nvperf=args.nvperf,
    )
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2), encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
        return 0

    frame = report.get("frame", {})
    print(
        f"Frame: avg={frame.get('avgMs', 0.0):.3f}ms p95={frame.get('p95Ms', 0.0):.3f}ms "
        f"p99={frame.get('p99Ms', 0.0):.3f}ms | Total GPU={report.get('totalGpuMs', 0.0):.3f}ms "
        f"CPU={report.get('totalCpuMs', 0.0):.3f}ms (FG={frame.get('frameGeneration', False)})"
    )
    if "frames" in report and isinstance(report["frames"], dict) and "frameMs" in report["frames"]:
        fr = report["frames"]
        fm = fr["frameMs"]
        print(
            f"FrameRecorder ({fr['frames']} frames): {fr['fps']:.1f} FPS | "
            f"mean={fm['meanMs']:.3f}ms p95={fm['p95Ms']:.3f}ms p99={fm['p99Ms']:.3f}ms | "
            f"presentThreadCpu={fr['presentThreadCpuMs']['meanMs']:.3f}ms"
        )
    passes = report.get("passes", [])[: args.top]
    if passes:
        print(f"\nTop {len(passes)} GPU passes:")
        print(f"  {'Pass':<42} {'GPU Avg':>9} {'GPU P95':>9} {'CPU Avg':>9}")
        for p in passes:
            print(
                f"  {str(p.get('name', '')):<42} "
                f"{float(p.get('gpuAvgMs', 0.0)):>8.3f}ms "
                f"{float(p.get('gpuP95Ms', 0.0)):>8.3f}ms "
                f"{float(p.get('cpuAvgMs', 0.0)):>8.3f}ms"
            )
    if "nvperf" in report:
        nv = report["nvperf"]
        print(
            f"\nNsight Perf: built={nv.get('built')} gpuSupported={nv.get('gpuSupported')} "
            f"device={nv.get('device') or nv.get('deviceError') or 'n/a'}"
        )
    return 0


def _load_capture_cell(client: RogueClient, cell: str, timeout: float = 30.0) -> dict[str, Any]:
    """Load once and wait for the requested room to persist across two rendered frames."""
    travel = client.call_tool("rogue.scene", {"action": "teleport", "cell": cell})
    if not isinstance(travel, dict) or travel.get("error") or not travel.get("applied"):
        raise RogueClientError(f"Cannot load {cell!r} for capture. Response was {travel!r}")

    deadline = time.monotonic() + timeout
    first_frame = None
    while time.monotonic() < deadline:
        time.sleep(0.1)
        scene = client.call_tool("rogue.scene", {"action": "get"})
        if not isinstance(scene, dict) or scene.get("error"):
            raise RogueClientError(f"Cannot check arrival in {cell!r}. Response was {scene!r}")
        location = scene.get("location")
        room = location.get("cell") if isinstance(location, dict) else None
        current = room.get("editorId") if isinstance(room, dict) else None
        frame = scene.get("frame_count")
        if (not isinstance(current, str) or current.casefold() != cell.casefold()
                or scene.get("loading") or not isinstance(frame, int)):
            first_frame = None
        elif first_frame is None:
            first_frame = frame
        elif frame > first_frame:
            return {"teleport": travel, "scene": scene}
    raise RogueClientError(f"Timed out waiting for {cell!r} to finish loading. Capture skipped.")


def _apply_capture_scene(client: RogueClient, params: dict[str, Any]) -> dict[str, Any] | None:
    # The destination's spawn point can overwrite coordinates applied during travel.
    fields = params.copy()
    cell = fields.pop("cell", None)
    if cell is not None and (not isinstance(cell, str) or not cell):
        raise RogueClientError("Expected a non-empty cell EditorID")
    arrival = _load_capture_cell(client, cell) if cell else None
    if not fields:
        return arrival
    result = client.call_tool("rogue.scene", {"action": "set", **fields})
    if not isinstance(result, dict) or result.get("error"):
        raise RogueClientError(f"Cannot apply capture settings. Response was {result!r}")
    for part in ("time", "weather", "teleport", "camera"):
        if part in result and (not isinstance(result[part], dict) or result[part].get("error")):
            raise RogueClientError(f"Cannot apply capture {part}. Response was {result[part]!r}")
    if arrival:
        result["teleport"] = {**arrival["teleport"], **result.get("teleport", {})}
    return result


def _apply_optional_scene_args(client: RogueClient, args: argparse.Namespace) -> dict[str, Any] | None:
    scene_params: dict[str, Any] = {}
    if getattr(args, "cell", None) is not None:
        scene_params["cell"] = args.cell
    if getattr(args, "hour", None) is not None:
        scene_params["gameHour"] = args.hour
    if getattr(args, "timescale", None) is not None:
        scene_params["timeScale"] = args.timescale
    if getattr(args, "weather", None):
        scene_params["weather"] = args.weather
        scene_params["override"] = True
    if getattr(args, "pos", None):
        scene_params["position"] = list(args.pos)
    if getattr(args, "angle_deg", None):
        scene_params["angleDeg"] = list(args.angle_deg)
    if getattr(args, "fov", None) is not None:
        scene_params["fov"] = args.fov
    if getattr(args, "free_camera", None) is not None:
        scene_params["freeCamera"] = args.free_camera
    return _apply_capture_scene(client, scene_params)


def _buffer_name(value: str) -> str:
    """One portable name below the game's BufferDumps directory."""
    name = re.sub(r"[^A-Za-z0-9_-]+", "_", value).strip("_") or "capture"
    if re.fullmatch(r"(?i)con|prn|aux|nul|com[1-9]|lpt[1-9]", name):
        return "_" + name
    return name


def cmd_capture(client: RogueClient, args: argparse.Namespace) -> int:
    scene_applied = _apply_optional_scene_args(client, args)
    if scene_applied is not None and args.settle_frames > 0:
        client.wait_frames(args.settle_frames)

    buf_list = [b.strip() for b in args.buffers.split(",") if b.strip()]
    req: dict[str, Any] = {
        "action": "capture",
        "buffers": "all" if buf_list == ["all"] else buf_list,
        "format": args.format,
        "includeScreenshot": not args.no_screenshot,
        "exposure": args.exposure,
    }
    if args.output_dir:
        req["outputDir"] = _buffer_name(PureWindowsPath(args.output_dir).name)
    if args.prefix:
        req["prefix"] = _buffer_name(args.prefix)

    dump = client.call_tool("rogue.buffers", req)
    scene_snap = client.call_tool("rogue.scene", {"action": "get"})
    manifest = {"capture": dump, "scene": scene_snap}
    if scene_applied is not None:
        manifest["sceneApplied"] = scene_applied

    out_dir_str = dump.get("outputDir") if isinstance(dump, dict) else None
    if out_dir_str:
        out_dir = Path(out_dir_str)
        if out_dir.is_dir():
            (out_dir / f"{req.get('prefix', 'capture')}_manifest.json").write_text(
                json.dumps(manifest, indent=2), encoding="utf-8"
            )

    if args.json:
        print(json.dumps(manifest, indent=2))
        return 0

    print(f"Capture #{dump.get('captureId')} -> {dump.get('outputDir')}")
    for name, meta in (dump.get("buffers") or {}).items():
        paths = [f"{k}={v}" for k, v in meta.items() if k in ("png", "dds", "pfm")]
        print(f"  [ok]   {name:<18} {meta.get('width')}x{meta.get('height')} {meta.get('format')}  {', '.join(paths)}")
    for name, reason in (dump.get("skipped") or {}).items():
        print(f"  [skip] {name:<18} {reason}")
    shot = dump.get("screenshot") or {}
    if shot.get("requested"):
        print(f"  [shot] Screenshot queued -> {shot.get('directory')}")
    return 0


def _parse_kv_setting(expr: str) -> tuple[str, Any]:
    if "=" not in expr:
        raise ValueError(f"Expected Key=Value setting, got '{expr}'")
    key, raw_val = expr.split("=", 1)
    key = key.strip()
    raw_val = raw_val.strip()
    try:
        return key, json.loads(raw_val)
    except json.JSONDecodeError:
        return key, raw_val


def cmd_ab_diff(client: RogueClient | None, args: argparse.Namespace) -> int:
    # Mode 1: Pure offline perceptual image diff (no live game needed).
    if args.baseline and args.candidate:
        img_a = load_image_rgb(args.baseline)
        img_b = load_image_rgb(args.candidate)
        metrics = compute_image_metrics(
            img_a,
            img_b,
            diff_out=args.diff_out,
            diff_gain=args.diff_gain,
        )
        report = {
            "mode": "offline",
            "baseline": str(args.baseline),
            "candidate": str(args.candidate),
            "metrics": metrics,
        }
        if args.report_out:
            args.report_out.parent.mkdir(parents=True, exist_ok=True)
            args.report_out.write_text(json.dumps(report, indent=2), encoding="utf-8")
        if args.json:
            print(json.dumps(report, indent=2))
            return 0
        psnr_str = "INF (identical)" if metrics["identical"] else f"{metrics['psnrDb']:.2f} dB"
        print(
            f"A/B Diff ({metrics['width']}x{metrics['height']}): "
            f"PSNR={psnr_str} | SSIM={metrics['ssim']:.5f} | "
            f"MAE={metrics['mae']:.5f} | Changed={metrics['changedPixelPct']:.2f}%"
        )
        if args.diff_out:
            print(f"Diff heatmap saved: {args.diff_out}")
        return 0

    # Mode 2: Live A/B capture & diff against running game.
    if client is None or not args.feature:
        raise RogueClientError("Specify either (--baseline AND --candidate) or --feature <ShortName> for live A/B diff.")

    out_dir = (args.output_dir or Path(f"ab_diff_{args.feature}_{int(time.time())}")).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    buf_list = [b.strip() for b in args.buffers.split(",") if b.strip()]

    orig_settings = client.call_tool("communityshaders.feature", {"action": "get", "shortName": args.feature})
    feature_list = client.call_tool("communityshaders.feature", {"action": "list"})
    orig_loaded = None
    if isinstance(feature_list, list):
        for entry in feature_list:
            if entry.get("shortName") == args.feature:
                orig_loaded = bool(entry.get("loaded", True))
                break

    candidate_patch: dict[str, Any] = {}
    for expr in args.set_setting or []:
        k, v = _parse_kv_setting(expr)
        candidate_patch[k] = v

    try:
        # Capture A (baseline)
        client.wait_frames(args.settle_frames)
        prof_a = collect_profiler_snapshot(client, duration_sec=args.duration)
        cap_a = client.call_tool(
            "rogue.buffers",
            {
                "action": "capture",
                "buffers": buf_list,
                "format": "png",
                "outputDir": _buffer_name(out_dir.name),
                "prefix": "A_baseline",
                "includeScreenshot": False,
            },
        )

        # Apply B (candidate)
        if args.toggle:
            client.call_tool("communityshaders.feature", {"action": "toggle", "shortName": args.feature})
        if candidate_patch:
            merged = dict(orig_settings) if isinstance(orig_settings, dict) else {}
            merged.update(candidate_patch)
            client.call_tool(
                "communityshaders.feature",
                {"action": "set", "shortName": args.feature, "settings": merged},
            )

        client.wait_frames(args.settle_frames)
        prof_b = collect_profiler_snapshot(client, duration_sec=args.duration)
        cap_b = client.call_tool(
            "rogue.buffers",
            {
                "action": "capture",
                "buffers": buf_list,
                "format": "png",
                "outputDir": _buffer_name(out_dir.name),
                "prefix": "B_candidate",
                "includeScreenshot": False,
            },
        )
    finally:
        # Always restore baseline state.
        if args.toggle and orig_loaded is not None:
            client.call_tool(
                "communityshaders.feature",
                {"action": "toggle", "shortName": args.feature, "enabled": orig_loaded},
            )
        if candidate_patch and isinstance(orig_settings, dict):
            client.call_tool(
                "communityshaders.feature",
                {"action": "set", "shortName": args.feature, "settings": orig_settings},
            )

    buffer_diffs: dict[str, Any] = {}
    bufs_a = cap_a.get("buffers", {}) if isinstance(cap_a, dict) else {}
    bufs_b = cap_b.get("buffers", {}) if isinstance(cap_b, dict) else {}
    for name in bufs_a:
        if name not in bufs_b:
            continue
        p_a = Path(bufs_a[name].get("png", ""))
        p_b = Path(bufs_b[name].get("png", ""))
        if p_a.is_file() and p_b.is_file():
            heatmap_path = out_dir / f"diff_{name}.png"
            buffer_diffs[name] = compute_image_metrics(
                load_image_rgb(p_a),
                load_image_rgb(p_b),
                diff_out=heatmap_path,
                diff_gain=args.diff_gain,
            )

    gpu_a = float(prof_a.get("totalGpuMs", 0.0))
    gpu_b = float(prof_b.get("totalGpuMs", 0.0))
    report = {
        "mode": "live",
        "feature": args.feature,
        "toggle": bool(args.toggle),
        "patch": candidate_patch,
        "outputDir": str(out_dir),
        "perf": {
            "baselineGpuMs": round(gpu_a, 4),
            "candidateGpuMs": round(gpu_b, 4),
            "deltaGpuMs": round(gpu_b - gpu_a, 4),
            "baselineFrame": prof_a.get("frame", {}),
            "candidateFrame": prof_b.get("frame", {}),
            "baselineFrames": prof_a.get("frames"),
            "candidateFrames": prof_b.get("frames"),
        },
        "buffers": buffer_diffs,
        "captures": {"baseline": cap_a, "candidate": cap_b},
    }
    report_path = args.report_out or (out_dir / "ab_report.json")
    report_path.write_text(json.dumps(report, indent=2), encoding="utf-8")

    if args.json:
        print(json.dumps(report, indent=2))
        return 0

    print(f"Live A/B Diff for {args.feature} -> {report_path}")
    print(f"  GPU total: {gpu_a:.3f}ms -> {gpu_b:.3f}ms (delta {gpu_b - gpu_a:+.3f}ms)")
    for name, m in buffer_diffs.items():
        psnr_str = "INF" if m["identical"] else f"{m['psnrDb']:.2f}dB"
        print(f"  {name:<18} PSNR={psnr_str:<10} SSIM={m['ssim']:.5f} Changed={m['changedPixelPct']:.2f}%")
    return 0


def cmd_benchmark(client: RogueClient, args: argparse.Namespace) -> int:
    scenes = (
        json.loads(args.scenes.read_text(encoding="utf-8"))
        if args.scenes
        else CANONICAL_SCENES
    )
    if not isinstance(scenes, list) or not scenes:
        raise RogueClientError("Scenes file must be a non-empty JSON array of scene objects.")

    out_dir = (args.output_dir or Path(f"rogue_benchmark_{int(time.time())}")).resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    buf_list = [b.strip() for b in args.buffers.split(",") if b.strip()]

    orig_scene = client.call_tool("rogue.scene", {"action": "get"})
    orig_scale = ((orig_scene.get("time") or {}).get("timeScale")) if isinstance(orig_scene, dict) else None

    results: list[dict[str, Any]] = []
    capture_dirs: set[str] = set()
    try:
        for idx, spec in enumerate(scenes):
            name = str(spec.get("name") or f"scene_{idx:02d}")
            set_args: dict[str, Any] = {"timeScale": 0.0}
            for key in ("gameHour", "weather", "override", "cell", "position", "angle", "angleDeg", "fov", "freeCamera"):
                if key in spec:
                    set_args[key] = spec[key]
            if "weather" in spec and "override" not in set_args:
                set_args["override"] = True

            _apply_capture_scene(client, set_args)
            client.wait_frames(args.settle_frames)

            prof = collect_profiler_snapshot(client, duration_sec=args.duration, include_nvperf=args.nvperf)
            cap = None
            if not args.no_capture:
                # Distinct labels can map to the same Windows folder after sanitizing.
                base = scene_dir = _buffer_name(name)
                suffix = 2
                while scene_dir.casefold() in capture_dirs:
                    scene_dir = f"{base}_{suffix}"
                    suffix += 1
                capture_dirs.add(scene_dir.casefold())
                cap = client.call_tool(
                    "rogue.buffers",
                    {
                        "action": "capture",
                        "buffers": buf_list,
                        "format": args.format,
                        "outputDir": f"{_buffer_name(out_dir.name)}/{scene_dir}",
                        "prefix": scene_dir,
                        "includeScreenshot": not args.no_screenshot,
                    },
                )
            results.append({"name": name, "spec": spec, "profiler": prof, "capture": cap})
    finally:
        if orig_scale is not None:
            client.call_tool("rogue.scene", {"action": "set_time", "timeScale": orig_scale})
        client.call_tool("rogue.scene", {"action": "set_weather", "release": True})

    summary = {
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "endpoint": client.base_url,
        "outputDir": str(out_dir),
        "scenes": results,
    }
    summary_path = out_dir / "benchmark_summary.json"
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")

    md_lines = [
        "# Rogue Shaders Multi-Scene Benchmark",
        "",
        "| Scene | Avg Frame (ms) | P95 Frame (ms) | FPS | Total GPU (ms) | Total CPU (ms) |",
        "| --- | ---: | ---: | ---: | ---: | ---: |",
    ]
    for entry in results:
        prof = entry["profiler"]
        fr = (prof.get("frames") or {}).get("frameMs") or {}
        mean_ms = fr.get("meanMs", (prof.get("frame") or {}).get("avgMs", 0.0))
        p95_ms = fr.get("p95Ms", (prof.get("frame") or {}).get("p95Ms", 0.0))
        fps = (prof.get("frames") or {}).get("fps", 1000.0 / mean_ms if mean_ms > 0 else 0.0)
        md_lines.append(
            f"| {entry['name']} | {mean_ms:.3f} | {p95_ms:.3f} | {fps:.1f} | "
            f"{float(prof.get('totalGpuMs', 0.0)):.3f} | {float(prof.get('totalCpuMs', 0.0)):.3f} |"
        )
    md_path = out_dir / "benchmark_summary.md"
    md_path.write_text("\n".join(md_lines) + "\n", encoding="utf-8")

    if args.json:
        print(json.dumps(summary, indent=2))
    else:
        print("\n".join(md_lines))
        print(f"\nSaved benchmark report: {summary_path}")
    return 0


# ---------------------------------------------------------------------------
# Weather contact sheets
# ---------------------------------------------------------------------------

# Representative base-game and Dragonborn weather records in contact sheet order.
DEFAULT_WEATHER_FAMILIES = {
    "Clear": "0x10A230~Skyrim.esm",
    "Alpine sun": "0x10A23B~Skyrim.esm",
    "Broken clouds": "0x10A233~Skyrim.esm",
    "Alpine cloud": "0x10A23F~Skyrim.esm",
    "Valley mist": "0x10A232~Skyrim.esm",
    "Rain": "0x10A231~Skyrim.esm",
    "Thunder": "0x10A23C~Skyrim.esm",
    "Snowfall": "0x4D7FB~Skyrim.esm",
    "Whiteout": "0xC8221~Skyrim.esm",
    "Solstheim haze": "0x18471~Dragonborn.esm",
    "Ash storm": "0x32336~Dragonborn.esm",
}


def _weather_spec(key: str) -> str:
    # rogue.scene accepts EditorIDs and runtime FormIDs, not plugin-local SPIDs.
    local, sep, plugin = key.partition("~")
    if not key.strip():
        raise ValueError("Empty weather form key")
    if not sep:
        return key
    masters = ("skyrim.esm", "update.esm", "dawnguard.esm", "hearthfires.esm", "dragonborn.esm")
    if plugin.lower() not in masters:
        raise ValueError(f"Unknown load index for {plugin}. Use a runtime hex FormID or EditorID for {key}")
    if not re.fullmatch(r"(?:0[xX])?[a-fA-F0-9]{1,6}", local):
        raise ValueError(f"Invalid local weather FormID: {key}")
    return f"0x{masters.index(plugin.lower()):02X}{int(local, 16):06X}"


def _matrix_slug(name: str) -> str:
    return re.sub(r"[\W_]+", "-", name.lower()).strip("-") or "unnamed"


def _parse_hours(value: str) -> dict[str, float]:
    hours: dict[str, float] = {}
    for item in value.split(","):
        label, _, raw = item.rpartition("=")
        try:
            hour = float(raw)
        except ValueError as exc:
            raise argparse.ArgumentTypeError(f"Invalid game hour: {item!r}") from exc
        label = label.strip() if "=" in item else f"{hour:g}"
        if not label or not 0 <= hour < 24:
            raise argparse.ArgumentTypeError(f"Expected [label=]hour in [0,24): {item!r}")
        if _matrix_slug(label) in map(_matrix_slug, hours):
            raise argparse.ArgumentTypeError(f"Duplicate hour label: {label}")
        hours[label] = hour
    return hours


def _load_weather_families(manifest: Path | None, selection: str | None) -> dict[str, str]:
    keys = DEFAULT_WEATHER_FAMILIES
    if manifest is not None:
        data = json.loads(manifest.read_text(encoding="utf-8-sig"))
        groups = data.get("families") if isinstance(data, dict) else None
        if not isinstance(groups, dict) or not groups:
            raise ValueError(f"Expected a non-empty families object in {manifest}")
        keys = {}
        for name, group in groups.items():
            forms = group.get("forms") if isinstance(group, dict) else None
            if not name.strip() or not isinstance(forms, dict) or not forms:
                raise ValueError(f"Expected a named family with forms in {manifest}: {name!r}")
            keys[name] = next(iter(forms))  # Preserve a per-cell error if none resolve.
            for key in forms:
                try:
                    _weather_spec(key)
                except ValueError:
                    continue
                keys[name] = key
                break
    names = list(keys) if selection is None else [item.strip() for item in selection.split(",")]
    families = {}
    for name in names:
        if name not in keys:
            raise ValueError(f"Unknown family {name!r}. Available: {', '.join(keys)}")
        if _matrix_slug(name) in map(_matrix_slug, families):
            raise ValueError(f"Duplicate family filename: {name}")
        families[name] = keys[name]
    return families


def _capture_matrix_png(client: RogueClient, directory: Path, target: Path) -> None:
    """ScreenshotFeature queues an asynchronous write and returns only its directory."""
    existing = set(directory.glob("CS_*"))
    # BuildScreenshotPath uses local time with millisecond precision, before async encoding.
    requested = datetime.now().strftime("CS_%Y-%m-%d_%H-%M-%S_%f")[:-3]
    reply = client.call_tool("communityshaders.capture", {"kind": "screenshot"})
    if not isinstance(reply, dict) or not reply.get("queued"):
        raise RogueClientError(f"Screenshot request failed: {reply!r}")
    deadline = time.monotonic() + client.timeout
    while time.monotonic() < deadline:
        for path in directory.glob("CS_*"):
            if path in existing:
                continue
            if re.fullmatch(r"CS_\d{4}-\d{2}-\d{2}_\d{2}-\d{2}-\d{2}_\d{3}", path.stem) and path.stem < requested:
                continue
            if path.suffix.lower() in (".bmp", ".avif"):
                raise RogueClientError("Select PNG in the Screenshot feature before capturing a matrix")
            if path.suffix.lower() != ".png" or path.stat().st_size < 33:
                continue
            try:
                with path.open("rb") as stream:
                    if stream.read(8) != b"\x89PNG\r\n\x1a\n":
                        continue
                    stream.seek(-12, 2)
                    if stream.read() != b"\0\0\0\0IEND\xaeB\x60\x82":
                        continue
                shutil.copyfile(path, target)
                return
            except PermissionError:
                continue  # Windows may still hold an exclusive write handle.
        time.sleep(0.05)
    raise RogueClientError(f"Timed out waiting for a new PNG in {directory}")


def _matrix_restore_params(client: RogueClient) -> dict[str, Any]:
    scene = client.call_tool("rogue.scene", {"action": "get"})
    if not isinstance(scene, dict) or scene.get("error"):
        raise RogueClientError(f"Cannot read original scene: {scene!r}")
    clock, weather = scene.get("time"), scene.get("weather")
    if not isinstance(clock, dict) or not isinstance(weather, dict) or clock.get("error") or weather.get("error"):
        raise RogueClientError(f"Cannot read original weather and hour: {scene!r}")
    hour = clock.get("gameHour")
    original = weather.get("override") or weather.get("current")
    spec = (original.get("formId") or original.get("editorId")) if isinstance(original, dict) else None
    if not spec or not isinstance(hour, (int, float)) or not 0 <= hour < 24:
        raise RogueClientError(f"Cannot snapshot original weather and hour: {scene!r}")
    return {"gameHour": hour, "weather": spec, "override": bool(weather.get("override"))}


def _matrix_clock(client: RogueClient, *, dry_run: bool = False) -> dict[str, Any]:
    """Keep the last scene sample even if the clocks never converge."""
    deadline = time.monotonic() + 8.0
    last_sample = {
        "game_hour": None, "time_scale": None, "sky_hour": None, "transition_pct": None,
        "meter_luminance": None, "frame_count": None, "clock_synced": False,
    }
    previous = None
    matches = 0
    while True:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return last_sample
        original = getattr(client, "timeout", None)
        clamp = isinstance(original, (int, float)) and not isinstance(original, bool)
        try:
            if clamp:
                client.timeout = min(original, remaining)
            scene = client.call_tool("rogue.scene", {"action": "get"})
        except TimeoutError:
            return last_sample
        except RogueClientError as exc:
            cause = exc.__cause__
            if isinstance(cause, urllib.error.URLError):
                cause = cause.reason
            if isinstance(cause, TimeoutError):
                return last_sample
            raise
        finally:
            if clamp:
                client.timeout = original
        if not isinstance(scene, dict) or scene.get("error"):
            raise RogueClientError(f"Cannot read matrix scene: {scene!r}")
        clock, weather, meter = (
            section if isinstance(section, dict) else {}
            for section in (scene.get("time"), scene.get("weather"), scene.get("meter"))
        )
        frame = scene.get("frame_count")
        last_sample = {
            "game_hour": clock.get("gameHour"), "time_scale": clock.get("timeScale"),
            "sky_hour": weather.get("currentGameHour"), "transition_pct": weather.get("transitionPct"),
            "meter_luminance": meter.get("luminance"), "frame_count": frame, "clock_synced": False,
        }
        for key, value in last_sample.items():
            if type(value) is float and not math.isfinite(value):
                last_sample[key] = None
        hour, sky = last_sample["game_hour"], last_sample["sky_hour"]
        if not all(type(h) in (int, float) for h in (hour, sky)) or type(frame) is not int:
            return last_sample
        # The dry-run server advances on every request. Avoid spinning on a frozen mock.
        if dry_run and frame == previous:
            return last_sample
        if abs(math.remainder(hour - sky, 24.0)) > 0.05:
            matches = 0
        elif previous is None or frame > previous:
            matches += 1
        elif frame < previous:
            matches = 1
        previous = frame
        if matches == 3:
            last_sample["clock_synced"] = True
            return last_sample
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            return last_sample
        if not dry_run:
            time.sleep(min(0.05, remaining))


def _matrix_screenshot_dir(client: RogueClient, game_dir: Path, override: Path | None) -> Path:
    if override is not None:
        try:
            next(override.iterdir(), None)
        except OSError as exc:
            raise ValueError(f"Cannot read --screenshot-dir {override}: {exc}") from exc
        return override
    if not (game_dir / "SkyrimSE.exe").is_file():
        raise ValueError(f"SkyrimSE.exe missing in {game_dir}. Specify --screenshot-dir or run from the game directory.")
    settings = client.call_tool("communityshaders.feature", {"action": "get", "shortName": "Screenshot", "effective": True})
    if not isinstance(settings, dict) or not isinstance(settings.get("ScreenshotPath"), str):
        raise RogueClientError(f"Cannot read Screenshot settings: {settings!r}")
    path = settings["ScreenshotPath"]
    if sys.platform != "win32" and PureWindowsPath(path).is_absolute():
        raise ValueError(f"Windows ScreenshotPath {path!r} requires a host path via --screenshot-dir")
    return game_dir / path.replace("\\", "/")


def _write_matrix_json(out: Path, matrix: dict[str, Any]) -> None:
    temp = out / "matrix.json.tmp"
    temp.write_text(json.dumps(matrix, indent=2), encoding="utf-8")
    temp.replace(out / "matrix.json")


def _capture_matrix(client: RogueClient, args: argparse.Namespace, directory: Path, matrix: dict[str, Any]) -> None:
    (args.out / "frames").mkdir(parents=True, exist_ok=True)
    (args.out / "contact_sheet.png").unlink(missing_ok=True)
    restore = None
    if args.restore:
        try:
            restore = _matrix_restore_params(client)
        except (RogueClientError, OSError, ValueError) as exc:
            print(f"Warning: continuing without scene restore: {exc}", file=sys.stderr)
    try:
        for name, key in matrix["families"].items():
            for label, hour in args.hours.items():
                started = time.monotonic()
                image = f"frames/{_matrix_slug(name)}__{_matrix_slug(label)}.png"
                cell = {"family": name, "weather": key, "hour_label": label, "hour": hour}
                try:
                    (args.out / image).unlink(missing_ok=True)
                    cell["weather"] = _weather_spec(key)
                    _apply_capture_scene(client, {"gameHour": hour, "weather": cell["weather"], "override": True})
                    if args.settle_seconds:
                        time.sleep(args.settle_seconds)
                    cell.update(_matrix_clock(client, dry_run=args.dry_run))
                    if args.profile_frames:
                        stats = collect_pass_timings_over_frames(client, num_frames=args.profile_frames)
                        cell["framesSampled"] = stats["framesSampled"]
                        if stats["passes"]:
                            cell.update(gpu_ms=stats["totalGpu"]["meanMs"], cpu_ms=stats["totalCpu"]["meanMs"],
                                        fps=stats["frame"]["fpsP50"])
                    _capture_matrix_png(client, directory, args.out / image)
                    cell["image"] = image
                except (RogueClientError, OSError, ValueError) as exc:
                    cell["error"] = str(exc)
                    print(f"{name} / {label}: {exc}", file=sys.stderr)
                cell["elapsed_s"] = round(time.monotonic() - started, 4)
                matrix["cells"].append(cell)
                _write_matrix_json(args.out, matrix)
    finally:
        if restore:
            steps = [restore] if restore["override"] else [{"release": True}, restore]
            errors = []
            for params in steps:
                try:
                    _apply_capture_scene(client, params)
                except (RogueClientError, OSError, ValueError) as exc:
                    errors.append(str(exc))
                    print(f"Could not restore scene: {exc}", file=sys.stderr)
            if errors:
                matrix["restore_error"] = "; ".join(errors)
        _write_matrix_json(args.out, matrix)


def _matrix_headers(hours: dict[str, float]) -> list[str]:
    return [f"{label} ({hour:g})" if label != f"{hour:g}" else f"{hour:g} h" for label, hour in hours.items()]


def _write_matrix_html(out: Path, matrix: dict[str, Any]) -> None:
    title = html.escape(matrix["label"])
    lines = [f"""<!doctype html>
<html lang="en"><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>{title}</title>
<style>
body {{background:#10141b;color:#e8edf6;font:15px system-ui;margin:24px}}
h1 {{font-size:22px}} table {{border-spacing:5px;width:100%}}
th {{background:#1d2633;padding:12px;white-space:nowrap;position:sticky;z-index:1}}
thead th {{top:0}} tbody th {{left:0;text-align:left}}
td {{position:relative;min-width:220px;padding:0;background:#251c22;color:#ffb4ac;text-align:center}}
img {{width:100%;display:block}} a:focus img,a:hover img {{outline:2px solid #80e2ce}}
span {{position:absolute;right:6px;bottom:6px;background:#091016da;color:#80e2ce;
       padding:4px 7px;border-radius:4px;pointer-events:none;font-variant-numeric:tabular-nums}}
</style>
<h1>{title}</h1><table><thead><tr><th>Weather</th>"""]
    for header in _matrix_headers(matrix["hours"]):
        lines.append(f'<th scope="col">{html.escape(header)}</th>')
    lines.append("</tr></thead><tbody>")
    cells = iter(matrix["cells"])
    for family in matrix["families"]:
        lines.append(f'<tr><th scope="row">{html.escape(family)}</th>')
        for label in matrix["hours"]:
            cell = next(cells)
            if "error" in cell:
                lines.append(f'<td>{html.escape(cell["error"])}</td>')
                continue
            src = html.escape(cell["image"])
            alt = html.escape(f"{family} / {label}")
            badge = f'<span>{cell["gpu_ms"]:.2f} ms GPU</span>' if "gpu_ms" in cell else ""
            lines.append(f'<td><a href="{src}"><img src="{src}" alt="{alt}"></a>{badge}</td>')
        lines.append("</tr>")
    lines.append("</tbody></table></html>")
    (out / "index.html").write_text("\n".join(lines), encoding="utf-8")


def _write_matrix_png(out: Path, matrix: dict[str, Any], width: int) -> None:
    try:
        from PIL import Image, ImageDraw, ImageFont, ImageOps
    except ImportError:
        print("Pillow unavailable, skipping contact_sheet.png. Open index.html instead.", file=sys.stderr)
        return

    try:
        font = ImageFont.truetype("DejaVuSans.ttf", 16)
    except OSError:
        font = ImageFont.load_default()

    def text_width(text: str) -> int:
        if hasattr(font, "getlength"):
            return math.ceil(font.getlength(text))
        return font.getsize(text)[0]

    height = max(1, round(width * 9 / 16))
    for cell in matrix["cells"]:
        if "error" not in cell:
            with Image.open(out / cell["image"]) as frame:
                height = max(1, round(width * frame.height / frame.width))
            break
    headers = _matrix_headers(matrix["hours"])
    families = matrix["families"]
    left = max(140, max(text_width(name) for name in families) + 28)
    stride = max(width + 4, max(text_width(text) for text in headers) + 14)
    size = (max(left + stride * len(headers), text_width(matrix["label"]) + 32),
            84 + (height + 4) * len(families))
    sheet = Image.new("RGB", size, "#10141b")
    draw = ImageDraw.Draw(sheet)
    draw.rectangle((0, 0, size[0], 42), fill="#1d2633")
    draw.text((14, 11), matrix["label"], font=font, fill="#80e2ce")
    for col, header in enumerate(headers):
        draw.text((left + col * stride, 52), header, font=font, fill="white")
    cells = iter(matrix["cells"])
    for row, family in enumerate(families):
        y = 84 + row * (height + 4)
        draw.text((14, y + height // 2 - 9), family, font=font, fill="white")
        for col in range(len(headers)):
            x = left + col * stride
            cell = next(cells)
            if "error" in cell:
                draw.text((x, y), "Capture failed", font=font, fill="#ffb4ac")
                continue
            with Image.open(out / cell["image"]) as frame:
                sheet.paste(ImageOps.contain(frame.convert("RGB"), (width, height)), (x, y))
            if "gpu_ms" in cell:
                badge = f'{cell["gpu_ms"]:.2f} ms GPU'
                draw.rectangle((x, y, x + text_width(badge) + 14, y + 26), fill="#10141b")
                draw.text((x + 6, y + 3), badge, font=font, fill="#80e2ce")
    sheet.save(out / "contact_sheet.png")


def _run_matrix_dry_run(args: argparse.Namespace, matrix: dict[str, Any]) -> None:
    """Exercise the REST tools, including screenshot discovery, without Skyrim."""
    scene = {"time": {"gameHour": 9.5, "timeScale": 0}, "weather": {"current": {"formId": "0x0000081A"}, "override": None}}
    frame = 0

    def respond(path: str, body: dict[str, Any]) -> dict[str, Any]:
        nonlocal frame
        frame += 1
        if path == "/tools/rogue.scene":
            if body["action"] == "get":
                scene["weather"].update(currentGameHour=scene["time"]["gameHour"], transitionPct=1.0)
                return {**scene, "frame_count": frame}
            if body["action"] == "set":
                if body.get("release"):
                    scene["weather"]["override"] = None
                if "weather" in body:
                    if not re.fullmatch(r"(?:0[xX])?[0-9a-fA-F]{1,8}|[A-Za-z_][A-Za-z_0-9]*", body["weather"]):
                        return {"weather": {"error": "Expected a hex FormID or EditorID"}}
                    current = {"formId": body["weather"]}
                    scene["weather"].update(current=current, override=current if body["override"] else None)
                if "gameHour" in body:
                    scene["time"]["gameHour"] = body["gameHour"]
                return {"scene": scene}
        if path == "/tools/communityshaders.inspect" and body["kind"] == "profiler":
            return {"frame_count": frame, "frame": {"ms": 10}, "totalGpuMs": 7 + frame % 2,
                    "totalCpuMs": 3, "passes": [{"name": "Sky", "gpuMs": 1}]}
        if path == "/tools/communityshaders.capture" and body["kind"] == "screenshot":
            seed = zlib.crc32(scene["weather"]["current"]["formId"].encode())
            light = int(200 - 14 * abs(12 - scene["time"]["gameHour"]))
            pixels = b"".join(bytes((seed % 128, light, 80 + y * 10)) * 16 for y in range(9))
            save_png_rgb(game_dir / f"CS_{frame}.png", 16, 9, pixels)
            return {"queued": True, "screenshotDir": "Screenshots"}
        return {"error": f"Unexpected mock request {path} {body}"}

    class MockMatrixHandler(BaseHTTPRequestHandler):
        def log_message(self, format: str, *a: Any) -> None:  # noqa: A002
            return

        def do_POST(self) -> None:
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            raw = json.dumps(respond(self.path, body)).encode()
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

    with tempfile.TemporaryDirectory() as tmp:
        game_dir = Path(tmp)
        try:
            server = ThreadingHTTPServer((DEFAULT_HOST, 0), MockMatrixHandler)
        except PermissionError:
            # Sandboxed runners can forbid even local sockets. Keep the same REST dispatch.
            class InMemoryClient(RogueClient):
                def _http_json(self, method: str, path: str, payload: dict[str, Any] | None = None) -> Any:
                    return respond(path, payload or {})

            _capture_matrix(InMemoryClient(), args, game_dir, matrix)
            return
        with server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                _capture_matrix(RogueClient(port=server.server_address[1]), args, game_dir, matrix)
            finally:
                server.shutdown()


def cmd_weather_matrix(args: argparse.Namespace) -> int:
    if not math.isfinite(args.settle_seconds) or args.settle_seconds < 0:
        raise ValueError("--settle-seconds must be finite and non-negative")
    if args.tile_width <= 0 or args.profile_frames < 0:
        raise ValueError("--tile-width must be positive and --profile-frames must be non-negative")
    matrix = {
        "label": args.label,
        "timestamp": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "families": _load_weather_families(args.manifest, args.families),
        "hours": args.hours,
        "cells": [],
    }
    if args.dry_run:
        _run_matrix_dry_run(args, matrix)
    else:
        host, port, runtime = resolve_endpoint(args.host, args.port, args.runtime_json)
        client = RogueClient(host=host, port=port, transport=args.transport, timeout=args.timeout)
        game_dir = Path.cwd()
        if runtime and runtime.resolve().as_posix().lower().endswith("/" + DEFAULT_RUNTIME_RELPATH.as_posix().lower()):
            game_dir = runtime.resolve().parents[len(DEFAULT_RUNTIME_RELPATH.parts) - 1]
        directory = _matrix_screenshot_dir(client, game_dir, args.screenshot_dir)
        _capture_matrix(client, args, directory, matrix)

    _write_matrix_html(args.out, matrix)
    _write_matrix_png(args.out, matrix, args.tile_width)
    failures = sum("error" in cell for cell in matrix["cells"])
    print(json.dumps(matrix, indent=2) if args.json else f"Weather matrix -> {args.out / 'index.html'} ({failures} failed)")
    return 1 if failures == len(matrix["cells"]) or "restore_error" in matrix else 0


def cmd_self_test(_args: argparse.Namespace) -> int:
    """Verify REST + MCP clients and pure-stdlib PNG/PFM/PSNR/SSIM math offline."""
    mock_tools = [
        {"name": "communityshaders.inspect", "description": "Inspect state.", "inputSchema": {"type": "object"}},
        {"name": "rogue.scene", "description": "Scene control.", "inputSchema": {"type": "object"}},
    ]

    class MockHandler(BaseHTTPRequestHandler):
        def log_message(self, format: str, *a: Any) -> None:  # noqa: A002
            return

        def _send_json(self, code: int, obj: Any) -> None:
            raw = json.dumps(obj).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            self.wfile.write(raw)

        def do_GET(self) -> None:
            if self.path == "/health":
                self._send_json(200, {"status": "ok", "service": "Mock", "plugin": "CommunityShaders", "toolCount": 2})
            elif self.path == "/tools":
                self._send_json(200, {"tools": mock_tools})
            else:
                self._send_json(404, {"error": "not found"})

        def do_POST(self) -> None:
            length = int(self.headers.get("Content-Length", "0"))
            body = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
            if self.path == "/tools/communityshaders.inspect":
                self._send_json(200, {"plugin": "CommunityShaders", "frame_count": 42})
            elif self.path == "/mcp":
                method = body.get("method")
                if "id" not in body:
                    self.send_response(202)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                rid = body["id"]
                if method == "initialize":
                    self._send_json(200, {"jsonrpc": "2.0", "id": rid, "result": {"protocolVersion": "2024-11-05"}})
                elif method == "tools/list":
                    self._send_json(200, {"jsonrpc": "2.0", "id": rid, "result": {"tools": mock_tools}})
                elif method == "tools/call":
                    payload = {"plugin": "CommunityShaders", "frame_count": 99}
                    self._send_json(
                        200,
                        {
                            "jsonrpc": "2.0",
                            "id": rid,
                            "result": {
                                "content": [{"type": "text", "text": json.dumps(payload)}],
                                "structuredContent": payload,
                                "isError": False,
                            },
                        },
                    )
            else:
                self._send_json(404, {"error": "not found"})

    server = ThreadingHTTPServer(("127.0.0.1", 0), MockHandler)
    port = server.server_address[1]
    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        rest = RogueClient("127.0.0.1", port, transport="rest")
        assert rest.health()["status"] == "ok"
        assert len(rest.list_tools()) == 2
        assert rest.call_tool("communityshaders.inspect", {"kind": "state"})["frame_count"] == 42

        mcp = RogueClient("127.0.0.1", port, transport="mcp")
        assert len(mcp.list_tools()) == 2
        assert mcp.call_tool("communityshaders.inspect", {"kind": "state"})["frame_count"] == 99

        with tempfile.TemporaryDirectory() as tmp:
            tmp_dir = Path(tmp)
            w, h = 16, 16
            img_a_bytes = bytes([(x * 15) & 255 for y in range(h) for x in range(w) for _ in range(3)])
            img_b_bytes = bytes([min(255, ((x * 15) & 255) + 10) for y in range(h) for x in range(w) for _ in range(3)])
            pa, pb, pdiff = tmp_dir / "a.png", tmp_dir / "b.png", tmp_dir / "diff.png"
            save_png_rgb(pa, w, h, img_a_bytes)
            save_png_rgb(pb, w, h, img_b_bytes)

            ia = load_image_rgb(pa)
            ib = load_image_rgb(pb)
            same = compute_image_metrics(ia, ia)
            assert same["identical"] and same["ssim"] == 1.0
            diff = compute_image_metrics(ia, ib, diff_out=pdiff)
            assert not diff["identical"] and 20.0 < diff["psnrDb"] < 40.0
            assert 0.5 < diff["ssim"] < 1.0
            assert pdiff.is_file() and pdiff.stat().st_size > 0
    finally:
        server.shutdown()
        server.server_close()

    print("self-test OK: REST client, MCP JSON-RPC 2.0 client, stdlib PNG/PSNR/SSIM verified.")
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="rogue_agent_bench.py",
        description="Rogue Shaders Loopback MCP/REST CLI, Profiler & VLM Lookdev Bench.",
    )
    parser.add_argument("--host", default=DEFAULT_HOST, help="Loopback host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=None, help="Loopback port (overrides --runtime-json; default: 17842)")
    parser.add_argument("--runtime-json", type=Path, default=None, help="Path to remote_runtime.json")
    parser.add_argument("--transport", choices=("rest", "mcp"), default="rest", help="Wire transport: rest or mcp")
    parser.add_argument("--timeout", type=float, default=15.0, help="HTTP request timeout in seconds")
    parser.add_argument("--json", action="store_true", help="Emit structured JSON output")

    # Top-level --profile-passes mode for automated before/after GPU pass profiling.
    parser.add_argument("--profile-passes", action="store_true", help="Run multi-frame GPU pass profiler via LoopbackServer")
    parser.add_argument("--dry-run", action="store_true", help="Run --profile-passes against an in-process mock LoopbackServer")
    parser.add_argument("--frames", type=int, default=60, help="Number of frames to sample in --profile-passes mode (default: 60)")
    parser.add_argument("--filter", default="", help="Optional substring filter for pass names in --profile-passes mode")
    parser.add_argument("--compare-feature", default=None, help="Toggle/compare a feature (e.g. RadianceCascadesGI) OFF vs ON in --profile-passes mode")
    parser.add_argument("--baseline-report", type=Path, default=None, help="Prior --profile-passes JSON report for before/after comparison")
    parser.add_argument("--settle-frames", type=int, default=12, help="Frames to settle between OFF/ON legs in --profile-passes mode")
    parser.add_argument("--out-json", type=Path, default=None, help="Write --profile-passes JSON report to file")
    parser.add_argument("--out-md", type=Path, default=None, help="Write --profile-passes Markdown report to file")

    sub = parser.add_subparsers(dest="command", required=False)

    sub.add_parser("status", help="Inspect server health, shader cache, and current Skyrim scene")

    p_tools = sub.add_parser("tools", help="List tools registered on the loopback server")
    p_tools.add_argument("--verbose", action="store_true", help="Include full JSON inputSchema per tool")

    p_prof = sub.add_parser("profile", help="Collect cross-vendor GPU/CPU pass timings and frame timings")
    p_prof.add_argument("--filter", default="", help="Substring filter for pass names")
    p_prof.add_argument("--duration", type=float, default=2.0, help="FrameRecorder duration in seconds (0 to skip)")
    p_prof.add_argument("--top", type=int, default=20, help="Number of heaviest GPU passes to print")
    p_prof.add_argument("--nvperf", action="store_true", help="Also query NVIDIA Nsight Perf status")
    p_prof.add_argument("--out", type=Path, default=None, help="Write full profiler report JSON to file")

    p_cap = sub.add_parser("capture", help="Capture diagnostic GPU buffers and optional screenshot")
    p_cap.add_argument("--buffers", default="hdr,normal_roughness,depth,ao,gi,ssr", help="Comma-separated buffers or 'all'")
    p_cap.add_argument("--format", choices=("png", "dds", "pfm", "both", "all"), default="png")
    p_cap.add_argument("--output-dir", type=Path, default=None, help="Folder name under the game's BufferDumps directory")
    p_cap.add_argument("--prefix", default="")
    p_cap.add_argument("--exposure", type=float, default=1.0, help="HDR-to-PNG preview exposure multiplier")
    p_cap.add_argument("--no-screenshot", action="store_true", help="Do not trigger ScreenshotFeature alongside buffer dump")
    p_cap.add_argument("--hour", type=float, default=None, help="Optional scene gameHour [0..24)")
    p_cap.add_argument("--timescale", type=float, default=None, help="Optional scene timeScale (0 pauses)")
    p_cap.add_argument("--weather", default=None, help="Optional weather EditorID or hex FormID")
    p_cap.add_argument("--cell", default=None, help="Load this cell EditorID before applying the camera and weather")
    p_cap.add_argument("--pos", type=float, nargs=3, metavar=("X", "Y", "Z"), default=None)
    p_cap.add_argument("--angle-deg", type=float, nargs=3, metavar=("RX", "RY", "RZ"), default=None)
    p_cap.add_argument("--fov", type=float, default=None)
    p_cap.add_argument("--free-camera", type=lambda s: s.lower() in ("1", "true", "yes", "on"), default=None)
    p_cap.add_argument("--settle-frames", type=int, default=8, help="Frames to settle after scene edits")

    p_matrix = sub.add_parser("weather-matrix", help="Capture weather families across game hours",
                              description="Use SDR PNG screenshots. Run from the SkyrimSE.exe directory, supply "
                                          "--runtime-json under the game's Data/SKSE/Plugins/RogueShaders, "
                                          "or specify --screenshot-dir.")
    p_matrix.add_argument("--screenshot-dir", type=Path, help="Existing host screenshot directory for live captures "
                          "(use for MO2 overwrite or Windows paths on Proton). Overrides ScreenshotPath.")
    p_matrix.add_argument("--out", type=Path, default=Path("build/weather-matrix"), help="Gallery output directory")
    p_matrix.add_argument("--label", default="Weather matrix", help="Gallery and contact sheet title")
    p_matrix.add_argument("--manifest", type=Path, help="Families.json to sample instead of the built-in weather samples")
    p_matrix.add_argument("--families", help="Comma-separated family names (default: all)")
    p_matrix.add_argument("--hours", type=_parse_hours, default="Dawn=7.5,Sunrise=8.0,Day=12.0,Sunset=18.5,Dusk=20.0,Night=1.0",
                          help="Comma-separated hours in [0,24), e.g. Dawn=7.5,12,Night=1")
    p_matrix.add_argument("--settle-seconds", type=float, default=1.5, help="Wait after each scene change (default: 1.5)")
    p_matrix.add_argument("--tile-width", type=int, default=480, help="PNG tile width in pixels (default: 480)")
    p_matrix.add_argument("--profile-frames", type=int, default=0, help="Profiler samples per cell (0 disables)")
    p_matrix.add_argument("--restore", action=argparse.BooleanOptionalAction, default=True,
                          help="Restore the original hour and weather after capture (default: enabled)")
    p_matrix.add_argument("--dry-run", action="store_true", default=argparse.SUPPRESS,
                          help="Use a mock LoopbackServer and tiny PNGs")

    p_ab = sub.add_parser("ab-diff", help="Compute perceptual PSNR/SSIM diff (offline pair or live A/B feature test)")
    p_ab.add_argument("--baseline", type=Path, default=None, help="Baseline image path (offline mode)")
    p_ab.add_argument("--candidate", type=Path, default=None, help="Candidate image path (offline mode)")
    p_ab.add_argument("--diff-out", type=Path, default=None, help="Optional PNG heatmap output path (offline mode)")
    p_ab.add_argument("--diff-gain", type=float, default=4.0, help="Heatmap visual error gain multiplier")
    p_ab.add_argument("--feature", default=None, help="Feature shortName for live A/B test")
    p_ab.add_argument("--set", dest="set_setting", action="append", help="Candidate setting Key=JsonValue (repeatable)")
    p_ab.add_argument("--toggle", action="store_true", help="Toggle the feature loaded state for candidate B")
    p_ab.add_argument("--buffers", default="hdr,normal_roughness,ao,gi,ssr", help="Buffers to compare in live A/B mode")
    p_ab.add_argument("--settle-frames", type=int, default=12, help="Frames to settle before each capture")
    p_ab.add_argument("--duration", type=float, default=2.0, help="FrameRecorder duration per A/B leg (seconds)")
    p_ab.add_argument("--output-dir", type=Path, default=None,
                      help="Local report and heatmap directory. Captures go under BufferDumps.")
    p_ab.add_argument("--report-out", type=Path, default=None, help="Write A/B JSON report to path")

    p_bench = sub.add_parser("benchmark", help="Run multi-scene visual + cross-vendor performance benchmark")
    p_bench.add_argument("--scenes", type=Path, default=None, help="JSON file of scene specs (defaults to canonical suite)")
    p_bench.add_argument("--buffers", default="hdr,normal_roughness,depth,ao,gi,ssr")
    p_bench.add_argument("--format", choices=("png", "dds", "pfm", "both", "all"), default="png")
    p_bench.add_argument("--duration", type=float, default=3.0, help="FrameRecorder seconds per scene")
    p_bench.add_argument("--settle-frames", type=int, default=16, help="Frames to settle after each scene switch")
    p_bench.add_argument("--output-dir", type=Path, default=None,
                         help="Local reports directory. Captures go under BufferDumps.")
    p_bench.add_argument("--no-capture", action="store_true", help="Skip buffer dumps (timings only)")
    p_bench.add_argument("--no-screenshot", action="store_true", help="Skip ScreenshotFeature trigger")
    p_bench.add_argument("--nvperf", action="store_true", help="Include Nsight Perf status per scene")

    sub.add_parser("self-test", help="Run offline unit verification of REST/MCP client and PNG/PSNR/SSIM")
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)

    if args.profile_passes:
        try:
            return cmd_profile_passes(args)
        except RogueClientError as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2

    if not args.command:
        parser.error("Specify a subcommand (status, tools, profile, capture, ab-diff, benchmark, weather-matrix, self-test) or --profile-passes")

    if args.command == "self-test":
        return cmd_self_test(args)

    if args.command == "ab-diff" and args.baseline and args.candidate:
        return cmd_ab_diff(None, args)

    if args.command == "weather-matrix":
        try:
            return cmd_weather_matrix(args)
        except (RogueClientError, OSError, ValueError) as exc:
            print(f"error: {exc}", file=sys.stderr)
            return 2

    host, port, _ = resolve_endpoint(args.host, args.port, args.runtime_json)
    client = RogueClient(host=host, port=port, transport=args.transport, timeout=args.timeout)

    try:
        if args.command == "status":
            return cmd_status(client, args)
        if args.command == "tools":
            return cmd_tools(client, args)
        if args.command == "profile":
            return cmd_profile(client, args)
        if args.command == "capture":
            return cmd_capture(client, args)
        if args.command == "ab-diff":
            return cmd_ab_diff(client, args)
        if args.command == "benchmark":
            return cmd_benchmark(client, args)
        parser.error(f"Unknown command: {args.command}")
    except RogueClientError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
