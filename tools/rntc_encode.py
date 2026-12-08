#!/usr/bin/env python3
"""Offline Rogue Neural Texture Compression (.rntc) encoder, decoder, and self-test CLI.

Compresses 1-4 PBR material textures (Albedo, Normal, RMAOS, Height/Emissive) into a compact
clean-room .rntc binary container matching src/NTC/NTCFormat.h and DecodeRNTC.cs.hlsl byte-for-byte.

Architecture:
  - 2-level multi-resolution UNORM8 8-channel latent feature grids:
      Fine   (W/4 x H/4 x 8B) + Coarse (W/8 x H/8 x 8B)  => 5.0 bpp total for all 4 PBR maps!
  - Tiny 2-layer FP16 MLP (16 -> 16 -> outChannels, LeakyReLU) => 544 FP16 weights = 1,088 bytes!
  - Achieves ~4x-8x compression vs mipmapped BC7/BC4 4-map PBR DDS sets (~25x vs raw RGBA8).

Backends:
  - PyTorch GPU/CPU training (when `torch` is installed)
  - Pure-NumPy SVD analytical init + vectorized Adam/QAT optimizer (always available, zero extra deps)

License: GPL-3.0 (Rogue Shaders clean-room implementation).
"""

from __future__ import annotations

import argparse
import math
import struct
import sys
import time
import zlib
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

try:
    from PIL import Image
except ImportError:
    Image = None  # type: ignore[assignment]

try:
    import torch
    import torch.nn.functional as F
except ImportError:
    torch = None  # type: ignore[assignment]
    F = None  # type: ignore[assignment]

# ---------------------------------------------------------------------------
# Binary format constants — MUST mirror src/NTC/NTCFormat.h byte-for-byte
# ---------------------------------------------------------------------------
RNTC_MAGIC = 0x43544E52  # 'RNTC' little-endian
RNTC_VERSION_MAJOR = 1
RNTC_VERSION_MINOR = 0
RNTC_HEADER_SIZE = 128

LATENT_CHANNELS = 8
MLP_INPUT_DIM = 16
MLP_HIDDEN_DIM = 16
MAX_OUTPUT_CHANNELS = 16
MAX_MAPS = 4
MLP_WEIGHT_HALF_COUNT = (MLP_HIDDEN_DIM * MLP_INPUT_DIM) + MLP_HIDDEN_DIM + (MAX_OUTPUT_CHANNELS * MLP_HIDDEN_DIM) + MAX_OUTPUT_CHANNELS  # 544
MLP_WEIGHT_BYTE_SIZE = MLP_WEIGHT_HALF_COUNT * 2  # 1,088 bytes

SEMANTIC_UNUSED = 0
SEMANTIC_ALBEDO = 1
SEMANTIC_NORMAL = 2
SEMANTIC_RMAOS = 3
SEMANTIC_HEIGHT = 4
SEMANTIC_EMISSIVE = 5

SEMANTIC_NAMES = {
    SEMANTIC_UNUSED: "Unused",
    SEMANTIC_ALBEDO: "Albedo",
    SEMANTIC_NORMAL: "Normal",
    SEMANTIC_RMAOS: "RMAOS",
    SEMANTIC_HEIGHT: "Height",
    SEMANTIC_EMISSIVE: "Emissive",
}

MAP_FLAG_NONE = 0
MAP_FLAG_SRGB = 1 << 0
MAP_FLAG_RECONSTRUCT_NORMAL_Z = 1 << 1
MAP_FLAG_GENERATE_MIPS = 1 << 2

ARCHIVE_FLAG_NONE = 0
ARCHIVE_FLAG_CLAMP_ADDRESS = 1 << 0
ARCHIVE_FLAG_GENERATE_MIPS = 1 << 1

HEADER_PREFIX_FMT = "<IHHII II HHHH BBBB fffff II"
MAP_DESC_FMT = "<BBBBI 2f"
assert struct.calcsize(HEADER_PREFIX_FMT) == 64
assert struct.calcsize(MAP_DESC_FMT) == 16
assert struct.calcsize(HEADER_PREFIX_FMT) + MAX_MAPS * struct.calcsize(MAP_DESC_FMT) == RNTC_HEADER_SIZE


@dataclass
class MapSpec:
    semantic: int
    channel_offset: int
    channel_count: int
    flags: int
    dxgi_format: int = 0
    default_xy: float = 0.0
    default_alpha: float = 1.0


@dataclass
class RntcContainer:
    width: int
    height: int
    fine_width: int
    fine_height: int
    coarse_width: int
    coarse_height: int
    out_channels: int
    flags: int
    leaky_relu_slope: float
    fine_scale: float
    fine_bias: float
    coarse_scale: float
    coarse_bias: float
    maps: list[MapSpec]
    w0_fp16: np.ndarray       # (16, 16) float16
    b0_fp16: np.ndarray       # (16,) float16
    w1_fp16: np.ndarray       # (16, 16) float16
    b1_fp16: np.ndarray       # (16,) float16
    fine_grid: np.ndarray     # (fine_h, fine_w, 8) uint8
    coarse_grid: np.ndarray   # (coarse_h, coarse_w, 8) uint8

    def serialize(self) -> bytes:
        weights_flat = np.concatenate([
            self.w0_fp16.astype("<f2").reshape(-1),
            self.b0_fp16.astype("<f2").reshape(-1),
            self.w1_fp16.astype("<f2").reshape(-1),
            self.b1_fp16.astype("<f2").reshape(-1),
        ])
        assert weights_flat.size == MLP_WEIGHT_HALF_COUNT

        fine0 = np.ascontiguousarray(self.fine_grid[:, :, 0:4], dtype=np.uint8)
        fine1 = np.ascontiguousarray(self.fine_grid[:, :, 4:8], dtype=np.uint8)
        coarse0 = np.ascontiguousarray(self.coarse_grid[:, :, 0:4], dtype=np.uint8)
        coarse1 = np.ascontiguousarray(self.coarse_grid[:, :, 4:8], dtype=np.uint8)

        payload = weights_flat.tobytes() + fine0.tobytes() + fine1.tobytes() + coarse0.tobytes() + coarse1.tobytes()
        crc = zlib.crc32(payload) & 0xFFFFFFFF

        prefix = struct.pack(
            HEADER_PREFIX_FMT,
            RNTC_MAGIC,
            RNTC_VERSION_MAJOR,
            RNTC_VERSION_MINOR,
            RNTC_HEADER_SIZE,
            self.flags,
            self.width,
            self.height,
            self.fine_width,
            self.fine_height,
            self.coarse_width,
            self.coarse_height,
            LATENT_CHANNELS,
            MLP_HIDDEN_DIM,
            self.out_channels,
            len(self.maps),
            float(self.leaky_relu_slope),
            float(self.fine_scale),
            float(self.fine_bias),
            float(self.coarse_scale),
            float(self.coarse_bias),
            crc,
            len(payload),
        )

        map_bytes = bytearray()
        for idx in range(MAX_MAPS):
            if idx < len(self.maps):
                m = self.maps[idx]
                map_bytes += struct.pack(
                    MAP_DESC_FMT,
                    m.semantic,
                    m.channel_offset,
                    m.channel_count,
                    m.flags,
                    m.dxgi_format,
                    float(m.default_xy),
                    float(m.default_alpha),
                )
            else:
                map_bytes += struct.pack(MAP_DESC_FMT, 0, 0, 0, 0, 0, 0.0, 1.0)

        header = prefix + bytes(map_bytes)
        assert len(header) == RNTC_HEADER_SIZE
        return header + payload

    @classmethod
    def parse(cls, data: bytes) -> "RntcContainer":
        if len(data) < RNTC_HEADER_SIZE:
            raise ValueError("Data shorter than 128-byte RNTC header")

        fields = struct.unpack_from(HEADER_PREFIX_FMT, data, 0)
        (
            magic,
            ver_maj,
            ver_min,
            header_size,
            flags,
            width,
            height,
            fine_w,
            fine_h,
            coarse_w,
            coarse_h,
            latent_ch,
            hidden_dim,
            out_ch,
            map_count,
            slope,
            fine_scale,
            fine_bias,
            coarse_scale,
            coarse_bias,
            payload_crc,
            payload_size,
        ) = fields

        if magic != RNTC_MAGIC:
            raise ValueError(f"Invalid RNTC magic: 0x{magic:08X}")
        if ver_maj != RNTC_VERSION_MAJOR:
            raise ValueError(f"Unsupported RNTC major version: {ver_maj}.{ver_min}")
        if header_size != RNTC_HEADER_SIZE:
            raise ValueError(f"Unexpected header size: {header_size}")
        if latent_ch != LATENT_CHANNELS or hidden_dim != MLP_HIDDEN_DIM:
            raise ValueError(f"Unsupported MLP dims: latent={latent_ch}, hidden={hidden_dim}")
        if map_count == 0 or map_count > MAX_MAPS:
            raise ValueError(f"Invalid map count: {map_count}")

        maps: list[MapSpec] = []
        for idx in range(map_count):
            off = 64 + idx * 16
            sem, ch_off, ch_cnt, mflags, dxgi_fmt, def_xy, def_a = struct.unpack_from(MAP_DESC_FMT, data, off)
            maps.append(MapSpec(sem, ch_off, ch_cnt, mflags, dxgi_fmt, def_xy, def_a))

        payload = data[RNTC_HEADER_SIZE : RNTC_HEADER_SIZE + payload_size]
        if len(payload) != payload_size:
            raise ValueError("Truncated RNTC payload")
        actual_crc = zlib.crc32(payload) & 0xFFFFFFFF
        if actual_crc != payload_crc:
            raise ValueError(f"CRC32 mismatch: expected 0x{payload_crc:08X}, got 0x{actual_crc:08X}")

        off = 0
        weights_fp16 = np.frombuffer(payload, dtype="<f2", count=MLP_WEIGHT_HALF_COUNT, offset=off).copy()
        off += MLP_WEIGHT_BYTE_SIZE

        w0 = weights_fp16[0:256].reshape(16, 16)
        b0 = weights_fp16[256:272].reshape(16)
        w1 = weights_fp16[272:528].reshape(16, 16)
        b1 = weights_fp16[528:544].reshape(16)

        fine_plane = fine_w * fine_h * 4
        coarse_plane = coarse_w * coarse_h * 4
        expected_total = MLP_WEIGHT_BYTE_SIZE + 2 * fine_plane + 2 * coarse_plane
        if payload_size != expected_total:
            raise ValueError(f"Payload byte size {payload_size} != expected {expected_total}")

        fine0 = np.frombuffer(payload, dtype=np.uint8, count=fine_plane, offset=off).reshape(fine_h, fine_w, 4)
        off += fine_plane
        fine1 = np.frombuffer(payload, dtype=np.uint8, count=fine_plane, offset=off).reshape(fine_h, fine_w, 4)
        off += fine_plane
        coarse0 = np.frombuffer(payload, dtype=np.uint8, count=coarse_plane, offset=off).reshape(coarse_h, coarse_w, 4)
        off += coarse_plane
        coarse1 = np.frombuffer(payload, dtype=np.uint8, count=coarse_plane, offset=off).reshape(coarse_h, coarse_w, 4)

        fine_grid = np.concatenate([fine0, fine1], axis=-1).copy()
        coarse_grid = np.concatenate([coarse0, coarse1], axis=-1).copy()

        return cls(
            width=width,
            height=height,
            fine_width=fine_w,
            fine_height=fine_h,
            coarse_width=coarse_w,
            coarse_height=coarse_h,
            out_channels=out_ch,
            flags=flags,
            leaky_relu_slope=slope,
            fine_scale=fine_scale,
            fine_bias=fine_bias,
            coarse_scale=coarse_scale,
            coarse_bias=coarse_bias,
            maps=maps,
            w0_fp16=w0,
            b0_fp16=b0,
            w1_fp16=w1,
            b1_fp16=b1,
            fine_grid=fine_grid,
            coarse_grid=coarse_grid,
        )

    def estimate_bc7_bytes(self) -> int:
        pixels = self.width * self.height
        total = 0
        for m in self.maps:
            base = (pixels // 2) if m.channel_count == 1 else pixels
            mip_bytes = (base * 4) // 3 if (m.flags & MAP_FLAG_GENERATE_MIPS) else base
            total += mip_bytes + 148
        return total

    def estimate_raw_bytes(self) -> int:
        pixels = self.width * self.height
        total = 0
        for m in self.maps:
            base = pixels * 4
            total += (base * 4) // 3 if (m.flags & MAP_FLAG_GENERATE_MIPS) else base
        return total


# ---------------------------------------------------------------------------
# Lightweight image & DDS loader (PNG/TGA/JPG via Pillow + fallback raw/BC DDS)
# ---------------------------------------------------------------------------
def _decode_rgb565(c: np.ndarray) -> np.ndarray:
    r = ((c >> 11) & 31).astype(np.float32) * (255.0 / 31.0)
    g = ((c >> 5) & 63).astype(np.float32) * (255.0 / 63.0)
    b = (c & 31).astype(np.float32) * (255.0 / 31.0)
    return np.stack([r, g, b], axis=-1)


def _decode_bc1_blocks(raw: bytes, width: int, height: int) -> np.ndarray:
    bx = max(1, (width + 3) // 4)
    by = max(1, (height + 3) // 4)
    blocks = np.frombuffer(raw[: bx * by * 8], dtype=np.uint8).reshape(by, bx, 8)
    c0 = blocks[:, :, 0].astype(np.uint16) | (blocks[:, :, 1].astype(np.uint16) << 8)
    c1 = blocks[:, :, 2].astype(np.uint16) | (blocks[:, :, 3].astype(np.uint16) << 8)
    bits = (
        blocks[:, :, 4].astype(np.uint32)
        | (blocks[:, :, 5].astype(np.uint32) << 8)
        | (blocks[:, :, 6].astype(np.uint32) << 16)
        | (blocks[:, :, 7].astype(np.uint32) << 24)
    )
    rgb0 = _decode_rgb565(c0)
    rgb1 = _decode_rgb565(c1)
    gt = (c0 > c1)[..., None]
    rgb2 = np.where(gt, (2.0 * rgb0 + rgb1) / 3.0, 0.5 * (rgb0 + rgb1))
    rgb3 = np.where(gt, (rgb0 + 2.0 * rgb1) / 3.0, 0.0)
    pal = np.stack([rgb0, rgb1, rgb2, rgb3], axis=-2)  # (by, bx, 4, 3)

    out = np.zeros((by * 4, bx * 4, 4), dtype=np.float32)
    out[:, :, 3] = 255.0
    for py in range(4):
        for px in range(4):
            shift = (py * 4 + px) * 2
            idx = (bits >> shift) & 3
            vals = np.take_along_axis(pal, idx[..., None, None], axis=-2)[..., 0, :]
            out[py::4, px::4, 0:3] = vals
            if not np.all(gt):
                trans = (~gt[..., 0]) & (idx == 3)
                out[py::4, px::4, 3] = np.where(trans, 0.0, 255.0)
    return np.clip(out[:height, :width] / 255.0, 0.0, 1.0)


def _decode_bc4_blocks(raw: bytes, width: int, height: int) -> np.ndarray:
    bx = max(1, (width + 3) // 4)
    by = max(1, (height + 3) // 4)
    blocks = np.frombuffer(raw[: bx * by * 8], dtype=np.uint8).reshape(by, bx, 8)
    a0 = blocks[:, :, 0].astype(np.float32)
    a1 = blocks[:, :, 1].astype(np.float32)
    gt = a0 > a1

    pal = np.zeros((by, bx, 8), dtype=np.float32)
    pal[:, :, 0] = a0
    pal[:, :, 1] = a1
    for i in range(6):
        pal[:, :, 2 + i] = np.where(
            gt,
            ((6 - i) * a0 + (1 + i) * a1) / 7.0,
            (((4 - i) * a0 + (1 + i) * a1) / 5.0) if i < 4 else (0.0 if i == 4 else 255.0),
        )

    bits = np.zeros((by, bx), dtype=np.uint64)
    for b in range(6):
        bits |= blocks[:, :, 2 + b].astype(np.uint64) << (8 * b)

    out = np.zeros((by * 4, bx * 4), dtype=np.float32)
    for py in range(4):
        for px in range(4):
            shift = (py * 4 + px) * 3
            idx = ((bits >> shift) & 7).astype(np.int64)
            out[py::4, px::4] = np.take_along_axis(pal, idx[..., None], axis=-1)[..., 0]
    return np.clip(out[:height, :width] / 255.0, 0.0, 1.0)


def _load_dds_fallback(path: Path) -> np.ndarray:
    raw = path.read_bytes()
    if len(raw) < 128 or raw[:4] != b"DDS ":
        raise ValueError(f"Not a valid DDS file: {path}")
    height, width = struct.unpack_from("<II", raw, 12)
    pf_flags, fourcc, bitcount, rmask, gmask, bmask, amask = struct.unpack_from("<I4sIIIII", raw, 80)

    data_offset = 128
    dxgi_fmt = 0
    if (pf_flags & 0x4) and fourcc == b"DX10":
        dxgi_fmt = struct.unpack_from("<I", raw, 128)[0]
        data_offset = 148

    payload = raw[data_offset:]
    if (pf_flags & 0x4) and fourcc in (b"DXT1",) or dxgi_fmt in (70, 71, 72):
        return _decode_bc1_blocks(payload, width, height)
    if (pf_flags & 0x4) and fourcc in (b"ATI1", b"BC4U") or dxgi_fmt in (79, 80):
        r = _decode_bc4_blocks(payload, width, height)
        return np.stack([r, r, r, np.ones_like(r)], axis=-1)
    if (pf_flags & 0x4) and fourcc in (b"ATI2", b"BC5U") or dxgi_fmt in (82, 83):
        bx = max(1, (width + 3) // 4)
        by = max(1, (height + 3) // 4)
        blocks = np.frombuffer(payload[: bx * by * 16], dtype=np.uint8).reshape(by * bx, 16)
        rx = _decode_bc4_blocks(np.ascontiguousarray(blocks[:, 0:8]).tobytes(), width, height)
        ry = _decode_bc4_blocks(np.ascontiguousarray(blocks[:, 8:16]).tobytes(), width, height)
        nx = rx * 2.0 - 1.0
        ny = ry * 2.0 - 1.0
        nz = np.sqrt(np.clip(1.0 - nx * nx - ny * ny, 0.0, 1.0)) * 0.5 + 0.5
        return np.stack([rx, ry, nz, np.ones_like(rx)], axis=-1)
    if (pf_flags & 0x4) and fourcc == b"DXT5" or dxgi_fmt in (76, 77, 78):
        bx = max(1, (width + 3) // 4)
        by = max(1, (height + 3) // 4)
        blocks = np.frombuffer(payload[: bx * by * 16], dtype=np.uint8).reshape(by * bx, 16)
        alpha = _decode_bc4_blocks(np.ascontiguousarray(blocks[:, 0:8]).tobytes(), width, height)
        rgba = _decode_bc1_blocks(np.ascontiguousarray(blocks[:, 8:16]).tobytes(), width, height)
        rgba[:, :, 3] = alpha
        return rgba
    if (pf_flags & 0x40) and bitcount == 32 or dxgi_fmt in (28, 29, 87, 91):
        arr = np.frombuffer(payload[: width * height * 4], dtype=np.uint8).reshape(height, width, 4).astype(np.float32) / 255.0
        if bmask == 0x000000FF or dxgi_fmt in (87, 91):
            arr = arr[:, :, [2, 1, 0, 3]]
        return arr

    raise ValueError(
        f"Unsupported DDS compression (fourcc={fourcc!r}, dxgi={dxgi_fmt}) in {path}; "
        "install Pillow with DDS/BC7 support or convert to PNG first."
    )


def load_image_rgba(path: Path, target_size: tuple[int, int] | None = None) -> np.ndarray:
    """Loads an image (PNG/TGA/JPG/DDS) as float32 RGBA in [0, 1] of shape (H, W, 4)."""
    if Image is not None:
        try:
            with Image.open(path) as img:
                rgba = img.convert("RGBA")
                if target_size is not None and rgba.size != target_size:
                    rgba = rgba.resize(target_size, Image.Resampling.LANCZOS)
                return np.asarray(rgba, dtype=np.float32) / 255.0
        except Exception:
            if path.suffix.lower() != ".dds":
                raise

    arr = _load_dds_fallback(path)
    if target_size is not None and (arr.shape[1], arr.shape[0]) != target_size:
        if Image is None:
            raise RuntimeError("Pillow is required to resize mismatched input images")
        u8 = np.clip(np.rint(arr * 255.0), 0, 255).astype(np.uint8)
        resized = Image.fromarray(u8, mode="RGBA").resize(target_size, Image.Resampling.LANCZOS)
        arr = np.asarray(resized, dtype=np.float32) / 255.0
    return arr


def save_image_rgba(path: Path, rgba: np.ndarray) -> None:
    if Image is None:
        raise RuntimeError("Pillow is required to save decoded PNG images")
    u8 = np.clip(np.rint(rgba * 255.0), 0, 255).astype(np.uint8)
    path.parent.mkdir(parents=True, exist_ok=True)
    Image.fromarray(u8, mode="RGBA").save(path)


# ---------------------------------------------------------------------------
# Exact GPU-equivalent bilinear sampling & reference decoder
# ---------------------------------------------------------------------------
def _precompute_bilinear_coords(out_h: int, out_w: int, grid_h: int, grid_w: int, clamp: bool) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Precomputes flat indices and bilinear weights matching HLSL Texture2D.SampleLevel."""
    ys = (np.arange(out_h, dtype=np.float32) + 0.5) / float(out_h) * float(grid_h) - 0.5
    xs = (np.arange(out_w, dtype=np.float32) + 0.5) / float(out_w) * float(grid_w) - 0.5

    y0 = np.floor(ys).astype(np.int32)
    x0 = np.floor(xs).astype(np.int32)
    fy = (ys - y0).astype(np.float32)[:, None]
    fx = (xs - x0).astype(np.float32)[None, :]

    if clamp:
        y1 = np.clip(y0 + 1, 0, grid_h - 1)
        x1 = np.clip(x0 + 1, 0, grid_w - 1)
        y0 = np.clip(y0, 0, grid_h - 1)
        x0 = np.clip(x0, 0, grid_w - 1)
    else:
        y1 = (y0 + 1) % grid_h
        x1 = (x0 + 1) % grid_w
        y0 = y0 % grid_h
        x0 = x0 % grid_w

    w00 = ((1.0 - fy) * (1.0 - fx)).reshape(-1)
    w01 = ((1.0 - fy) * fx).reshape(-1)
    w10 = (fy * (1.0 - fx)).reshape(-1)
    w11 = (fy * fx).reshape(-1)

    i00 = (y0[:, None] * grid_w + x0[None, :]).reshape(-1)
    i01 = (y0[:, None] * grid_w + x1[None, :]).reshape(-1)
    i10 = (y1[:, None] * grid_w + x0[None, :]).reshape(-1)
    i11 = (y1[:, None] * grid_w + x1[None, :]).reshape(-1)
    return i00, i01, i10, i11, w00, w01, w10, w11


def _bilinear_sample_flat(
    grid: np.ndarray,
    coords: tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray],
) -> np.ndarray:
    """Samples (grid_h, grid_w, C) -> (N, C) using precomputed GPU-matching bilinear weights."""
    i00, i01, i10, i11, w00, w01, w10, w11 = coords
    flat = grid.reshape(-1, grid.shape[-1])
    return (
        flat[i00] * w00[:, None]
        + flat[i01] * w01[:, None]
        + flat[i10] * w10[:, None]
        + flat[i11] * w11[:, None]
    )


def _bilinear_scatter_grad(
    grad_out: np.ndarray,
    grid_shape: tuple[int, int, int],
    coords: tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray],
) -> np.ndarray:
    """Exact backward pass of _bilinear_sample_flat via fast vectorized np.bincount."""
    i00, i01, i10, i11, w00, w01, w10, w11 = coords
    gh, gw, ch = grid_shape
    n_cells = gh * gw
    grad_flat = np.empty((n_cells, ch), dtype=np.float32)
    for c in range(ch):
        gc = grad_out[:, c]
        acc = (
            np.bincount(i00, weights=gc * w00, minlength=n_cells)
            + np.bincount(i01, weights=gc * w01, minlength=n_cells)
            + np.bincount(i10, weights=gc * w10, minlength=n_cells)
            + np.bincount(i11, weights=gc * w11, minlength=n_cells)
        )
        grad_flat[:, c] = acc
    return grad_flat.reshape(gh, gw, ch)


def decode_rntc(container: RntcContainer) -> dict[str, np.ndarray]:
    """Bit-accurate reference CPU decoder matching DecodeRNTC.cs.hlsl (FP16 weights + UNORM8 grids)."""
    clamp = bool(container.flags & ARCHIVE_FLAG_CLAMP_ADDRESS)
    fine_coords = _precompute_bilinear_coords(container.height, container.width, container.fine_height, container.fine_width, clamp)
    coarse_coords = _precompute_bilinear_coords(container.height, container.width, container.coarse_height, container.coarse_width, clamp)

    fine_f = container.fine_grid.astype(np.float32) / 255.0
    coarse_f = container.coarse_grid.astype(np.float32) / 255.0

    x_fine = _bilinear_sample_flat(fine_f, fine_coords) * float(container.fine_scale) + float(container.fine_bias)
    x_coarse = _bilinear_sample_flat(coarse_f, coarse_coords) * float(container.coarse_scale) + float(container.coarse_bias)
    x = np.concatenate([x_fine, x_coarse], axis=-1)  # (N, 16)

    # Evaluate using the exact FP16-quantized weights unpacked to float32 (mirrors f16tof32 in HLSL).
    w0 = container.w0_fp16.astype(np.float32)
    b0 = container.b0_fp16.astype(np.float32)
    w1 = container.w1_fp16.astype(np.float32)
    b1 = container.b1_fp16.astype(np.float32)

    z0 = x @ w0.T + b0
    slope = float(container.leaky_relu_slope)
    h = np.where(z0 >= 0.0, z0, z0 * slope)
    y = np.clip(h @ w1.T + b1, 0.0, 1.0).reshape(container.height, container.width, MAX_OUTPUT_CHANNELS)

    decoded: dict[str, np.ndarray] = {}
    for m in container.maps:
        name = SEMANTIC_NAMES.get(m.semantic, f"Map{m.semantic}")
        c_off = m.channel_offset
        c_cnt = m.channel_count
        rgba = np.empty((container.height, container.width, 4), dtype=np.float32)
        rgba[:, :, 0] = y[:, :, c_off]
        if c_cnt == 1:
            rgba[:, :, 1] = rgba[:, :, 0]
            rgba[:, :, 2] = rgba[:, :, 0]
            rgba[:, :, 3] = m.default_alpha
        else:
            rgba[:, :, 1] = y[:, :, c_off + 1] if c_cnt > 1 else m.default_xy
            rgba[:, :, 2] = y[:, :, c_off + 2] if c_cnt > 2 else m.default_xy
            rgba[:, :, 3] = y[:, :, c_off + 3] if c_cnt > 3 else m.default_alpha
            if (m.flags & MAP_FLAG_RECONSTRUCT_NORMAL_Z) and c_cnt == 2:
                nxy = rgba[:, :, 0:2] * 2.0 - 1.0
                nz = np.sqrt(np.clip(1.0 - np.sum(nxy * nxy, axis=-1), 0.0, 1.0))
                rgba[:, :, 2] = nz * 0.5 + 0.5
                rgba[:, :, 3] = 1.0
        decoded[name] = rgba
    return decoded


# ---------------------------------------------------------------------------
# Smart Analytical SVD + Least-Squares Initialization
# ---------------------------------------------------------------------------
def _area_downsample(img: np.ndarray, dst_h: int, dst_w: int) -> np.ndarray:
    """Fast area-averaged downsample from (H, W, C) to (dst_h, dst_w, C)."""
    src_h, src_w, c = img.shape
    if src_h % dst_h == 0 and src_w % dst_w == 0:
        sh = src_h // dst_h
        sw = src_w // dst_w
        return img.reshape(dst_h, sh, dst_w, sw, c).mean(axis=(1, 3))
    ys = np.clip((np.arange(dst_h) * src_h) // dst_h, 0, src_h - 1)
    xs = np.clip((np.arange(dst_w) * src_w) // dst_w, 0, src_w - 1)
    return img[np.ix_(ys, xs)]


def _analytical_init(
    target_stack: np.ndarray,
    fine_h: int,
    fine_w: int,
    coarse_h: int,
    coarse_w: int,
    clamp: bool,
    slope: float,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Initializes latent grids & MLP weights via multi-scale PCA/SVD + least squares."""
    h_img, w_img, out_c = target_stack.shape
    coarse_coords = _precompute_bilinear_coords(h_img, w_img, coarse_h, coarse_w, clamp)
    fine_coords = _precompute_bilinear_coords(h_img, w_img, fine_h, fine_w, clamp)

    # 1. Coarse grid encodes macro low-frequency structure via truncated SVD.
    coarse_ds = _area_downsample(target_stack, coarse_h, coarse_w)
    coarse_mean = coarse_ds.mean(axis=(0, 1), keepdims=True)
    coarse_centered = (coarse_ds - coarse_mean).reshape(-1, out_c)
    _, _, vt_c = np.linalg.svd(coarse_centered, full_matrices=False)
    k_c = min(LATENT_CHANNELS, vt_c.shape[0])
    proj_c = np.zeros((coarse_h * coarse_w, LATENT_CHANNELS), dtype=np.float32)
    raw_c = coarse_centered @ vt_c[:k_c].T
    scale_c = np.maximum(np.percentile(np.abs(raw_c), 99.5, axis=0), 1e-4)
    proj_c[:, :k_c] = np.clip(raw_c / scale_c * 0.85, -0.95, 0.95)
    coarse_grid = proj_c.reshape(coarse_h, coarse_w, LATENT_CHANNELS)

    # 2. Fine grid encodes residual high-frequency detail via truncated SVD.
    coarse_up = _bilinear_sample_flat(coarse_ds, coarse_coords).reshape(h_img, w_img, out_c)
    residual = target_stack - coarse_up
    fine_ds = _area_downsample(residual, fine_h, fine_w)
    fine_centered = fine_ds.reshape(-1, out_c)
    _, _, vt_f = np.linalg.svd(fine_centered, full_matrices=False)
    k_f = min(LATENT_CHANNELS, vt_f.shape[0])
    proj_f = np.zeros((fine_h * fine_w, LATENT_CHANNELS), dtype=np.float32)
    raw_f = fine_centered @ vt_f[:k_f].T
    scale_f = np.maximum(np.percentile(np.abs(raw_f), 99.5, axis=0), 1e-4)
    proj_f[:, :k_f] = np.clip(raw_f / scale_f * 0.85, -0.95, 0.95)
    fine_grid = proj_f.reshape(fine_h, fine_w, LATENT_CHANNELS)

    # 3. Initialize Layer 0 as a clean positive-region pass-through + mild cross-feature mix.
    w0 = np.eye(MLP_HIDDEN_DIM, MLP_INPUT_DIM, dtype=np.float32) * 0.5
    b0 = np.full((MLP_HIDDEN_DIM,), 0.5, dtype=np.float32)

    # 4. Closed-form least squares for Layer 1 (W1, b1) directly against target_stack!
    x_fine = _bilinear_sample_flat(fine_grid, fine_coords)
    x_coarse = _bilinear_sample_flat(coarse_grid, coarse_coords)
    x = np.concatenate([x_fine, x_coarse], axis=-1)
    z0 = x @ w0.T + b0
    hidden = np.where(z0 >= 0.0, z0, z0 * slope)

    # Subsample up to 65,536 pixels for fast lstsq solve
    n_pix = hidden.shape[0]
    step = max(1, n_pix // 65536)
    h_sub = hidden[::step]
    y_sub = target_stack.reshape(-1, out_c)[::step]
    design = np.concatenate([h_sub, np.ones((h_sub.shape[0], 1), dtype=np.float32)], axis=-1)
    sol, _, _, _ = np.linalg.lstsq(design, y_sub, rcond=None)  # (17, out_c)

    w1 = np.zeros((MAX_OUTPUT_CHANNELS, MLP_HIDDEN_DIM), dtype=np.float32)
    b1 = np.zeros((MAX_OUTPUT_CHANNELS,), dtype=np.float32)
    w1[:out_c, :] = sol[:MLP_HIDDEN_DIM, :].T
    b1[:out_c] = sol[MLP_HIDDEN_DIM, :]
    return fine_grid, coarse_grid, w0, b0, w1, b1


# ---------------------------------------------------------------------------
# Pure-NumPy Vectorized Adam + Quantization-Aware Trainer
# ---------------------------------------------------------------------------
def _train_numpy(
    target_stack: np.ndarray,
    fine_h: int,
    fine_w: int,
    coarse_h: int,
    coarse_w: int,
    clamp: bool,
    slope: float,
    steps: int,
    lr: float,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    h_img, w_img, out_c = target_stack.shape
    fine_grid, coarse_grid, w0, b0, w1, b1 = _analytical_init(
        target_stack, fine_h, fine_w, coarse_h, coarse_w, clamp, slope
    )

    fine_coords = _precompute_bilinear_coords(h_img, w_img, fine_h, fine_w, clamp)
    coarse_coords = _precompute_bilinear_coords(h_img, w_img, coarse_h, coarse_w, clamp)
    target_flat = target_stack.reshape(-1, out_c).astype(np.float32)
    n_pix = target_flat.shape[0]
    inv_n = 2.0 / float(n_pix * out_c)

    params = [fine_grid, coarse_grid, w0, b0, w1[:out_c], b1[:out_c]]
    m_state = [np.zeros_like(p) for p in params]
    v_state = [np.zeros_like(p) for p in params]
    beta1, beta2, eps = 0.9, 0.999, 1e-8

    qat_start = max(1, int(steps * 0.72))

    for step in range(1, steps + 1):
        # Cosine annealing learning rate
        progress = float(step - 1) / float(max(1, steps))
        cur_lr = lr * (0.12 + 0.88 * 0.5 * (1.0 + math.cos(math.pi * progress)))

        # Straight-through UNORM8 quantization-aware training in final 28% of steps
        if step >= qat_start:
            fg_eff = np.rint(np.clip(params[0] * 0.5 + 0.5, 0.0, 1.0) * 255.0) / 255.0 * 2.0 - 1.0
            cg_eff = np.rint(np.clip(params[1] * 0.5 + 0.5, 0.0, 1.0) * 255.0) / 255.0 * 2.0 - 1.0
        else:
            fg_eff = np.clip(params[0], -1.0, 1.0)
            cg_eff = np.clip(params[1], -1.0, 1.0)

        x_f = _bilinear_sample_flat(fg_eff, fine_coords)
        x_c = _bilinear_sample_flat(cg_eff, coarse_coords)
        x = np.concatenate([x_f, x_c], axis=-1)

        z0 = x @ params[2].T + params[3]
        mask_pos = z0 >= 0.0
        h = np.where(mask_pos, z0, z0 * slope)

        y_raw = h @ params[4].T + params[5]
        y = np.clip(y_raw, 0.0, 1.0)

        # MSE loss gradient (with soft pass-through on saturation so gradients stay alive)
        diff = y - target_flat
        d_y = diff * inv_n

        g_w1 = d_y.T @ h
        g_b1 = d_y.sum(axis=0)

        d_h = d_y @ params[4]
        d_z0 = np.where(mask_pos, d_h, d_h * slope)

        g_w0 = d_z0.T @ x
        g_b0 = d_z0.sum(axis=0)

        d_x = d_z0 @ params[2]
        g_fine = _bilinear_scatter_grad(d_x[:, 0:8], params[0].shape, fine_coords)
        g_coarse = _bilinear_scatter_grad(d_x[:, 8:16], params[1].shape, coarse_coords)

        grads = [g_fine, g_coarse, g_w0, g_b0, g_w1, g_b1]
        bc1 = 1.0 - (beta1 ** step)
        bc2 = 1.0 - (beta2 ** step)

        for idx, (p, g) in enumerate(zip(params, grads)):
            # Give latent grids slightly higher LR than MLP weights for rapid spatial convergence
            p_lr = cur_lr * (2.2 if idx < 2 else 0.75)
            m_state[idx] = beta1 * m_state[idx] + (1.0 - beta1) * g
            v_state[idx] = beta2 * v_state[idx] + (1.0 - beta2) * (g * g)
            m_hat = m_state[idx] / bc1
            v_hat = v_state[idx] / bc2
            p -= p_lr * m_hat / (np.sqrt(v_hat) + eps)

        params[0] = np.clip(params[0], -1.0, 1.0)
        params[1] = np.clip(params[1], -1.0, 1.0)

    w1_full = np.zeros((MAX_OUTPUT_CHANNELS, MLP_HIDDEN_DIM), dtype=np.float32)
    b1_full = np.zeros((MAX_OUTPUT_CHANNELS,), dtype=np.float32)
    w1_full[:out_c] = params[4]
    b1_full[:out_c] = params[5]
    return params[0], params[1], params[2], params[3], w1_full, b1_full


# ---------------------------------------------------------------------------
# Optional PyTorch GPU/CPU Trainer (used automatically when torch is installed)
# ---------------------------------------------------------------------------
def _train_torch(
    target_stack: np.ndarray,
    fine_h: int,
    fine_w: int,
    coarse_h: int,
    coarse_w: int,
    clamp: bool,
    slope: float,
    steps: int,
    lr: float,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    assert torch is not None and F is not None
    h_img, w_img, out_c = target_stack.shape
    fine_np, coarse_np, w0_np, b0_np, w1_np, b1_np = _analytical_init(
        target_stack, fine_h, fine_w, coarse_h, coarse_w, clamp, slope
    )

    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")

    def make_bilinear_tensors(gh: int, gw: int) -> tuple[Any, ...]:
        coords = _precompute_bilinear_coords(h_img, w_img, gh, gw, clamp)
        return (
            torch.from_numpy(coords[0].astype(np.int64)).to(device),
            torch.from_numpy(coords[1].astype(np.int64)).to(device),
            torch.from_numpy(coords[2].astype(np.int64)).to(device),
            torch.from_numpy(coords[3].astype(np.int64)).to(device),
            torch.from_numpy(coords[4]).to(device).unsqueeze(-1),
            torch.from_numpy(coords[5]).to(device).unsqueeze(-1),
            torch.from_numpy(coords[6]).to(device).unsqueeze(-1),
            torch.from_numpy(coords[7]).to(device).unsqueeze(-1),
        )

    def sample_t(grid_t: Any, c_t: tuple[Any, ...]) -> Any:
        i00, i01, i10, i11, w00, w01, w10, w11 = c_t
        flat = grid_t.reshape(-1, grid_t.shape[-1])
        return flat[i00] * w00 + flat[i01] * w01 + flat[i10] * w10 + flat[i11] * w11

    f_coords = make_bilinear_tensors(fine_h, fine_w)
    c_coords = make_bilinear_tensors(coarse_h, coarse_w)
    target_t = torch.from_numpy(target_stack.reshape(-1, out_c).astype(np.float32)).to(device)

    fine_t = torch.nn.Parameter(torch.from_numpy(fine_np).to(device))
    coarse_t = torch.nn.Parameter(torch.from_numpy(coarse_np).to(device))
    w0_t = torch.nn.Parameter(torch.from_numpy(w0_np).to(device))
    b0_t = torch.nn.Parameter(torch.from_numpy(b0_np).to(device))
    w1_t = torch.nn.Parameter(torch.from_numpy(w1_np[:out_c].copy()).to(device))
    b1_t = torch.nn.Parameter(torch.from_numpy(b1_np[:out_c].copy()).to(device))

    opt = torch.optim.Adam(
        [
            {"params": [fine_t, coarse_t], "lr": lr * 2.2},
            {"params": [w0_t, b0_t, w1_t, b1_t], "lr": lr * 0.75},
        ]
    )
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=max(1, steps), eta_min=lr * 0.1)
    qat_start = max(1, int(steps * 0.72))

    for step in range(1, steps + 1):
        opt.zero_grad(set_to_none=True)
        if step >= qat_start:
            fg_q = torch.round(torch.clamp(fine_t * 0.5 + 0.5, 0.0, 1.0) * 255.0) / 255.0 * 2.0 - 1.0
            cg_q = torch.round(torch.clamp(coarse_t * 0.5 + 0.5, 0.0, 1.0) * 255.0) / 255.0 * 2.0 - 1.0
            fg_eff = fine_t + (fg_q - fine_t).detach()
            cg_eff = coarse_t + (cg_q - coarse_t).detach()
        else:
            fg_eff = torch.clamp(fine_t, -1.0, 1.0)
            cg_eff = torch.clamp(coarse_t, -1.0, 1.0)

        x = torch.cat([sample_t(fg_eff, f_coords), sample_t(cg_eff, c_coords)], dim=-1)
        h = F.leaky_relu(F.linear(x, w0_t, b0_t), negative_slope=slope)
        y = torch.clamp(F.linear(h, w1_t, b1_t), 0.0, 1.0)
        loss = F.mse_loss(y, target_t)
        loss.backward()
        opt.step()
        sched.step()
        with torch.no_grad():
            fine_t.clamp_(-1.0, 1.0)
            coarse_t.clamp_(-1.0, 1.0)

    w1_full = np.zeros((MAX_OUTPUT_CHANNELS, MLP_HIDDEN_DIM), dtype=np.float32)
    b1_full = np.zeros((MAX_OUTPUT_CHANNELS,), dtype=np.float32)
    w1_full[:out_c] = w1_t.detach().cpu().numpy()
    b1_full[:out_c] = b1_t.detach().cpu().numpy()
    return (
        fine_t.detach().cpu().numpy(),
        coarse_t.detach().cpu().numpy(),
        w0_t.detach().cpu().numpy(),
        b0_t.detach().cpu().numpy(),
        w1_full,
        b1_full,
    )


# ---------------------------------------------------------------------------
# High-level encode API & metrics
# ---------------------------------------------------------------------------
def compute_psnr(ref: np.ndarray, pred: np.ndarray) -> float:
    mse = float(np.mean((ref.astype(np.float64) - pred.astype(np.float64)) ** 2))
    if mse <= 1e-12:
        return 99.0
    return 10.0 * math.log10(1.0 / mse)


def encode_material_maps(
    input_maps: list[tuple[int, np.ndarray, int]],
    fine_stride: int = 4,
    coarse_stride: int = 8,
    steps: int = 160,
    lr: float = 0.025,
    clamp: bool = False,
    generate_mips: bool = True,
    backend: str = "auto",
    leaky_slope: float = 0.0625,
) -> tuple[RntcContainer, str]:
    """Encodes a list of (semantic, rgba_float32, channel_count) maps into an RntcContainer."""
    if not input_maps or len(input_maps) > MAX_MAPS:
        raise ValueError(f"Expected 1..{MAX_MAPS} input maps, got {len(input_maps)}")

    h_img, w_img = input_maps[0][1].shape[:2]
    map_specs: list[MapSpec] = []
    channel_slices: list[np.ndarray] = []
    chan_cursor = 0

    for sem, rgba, ch_count in input_maps:
        if rgba.shape[0] != h_img or rgba.shape[1] != w_img:
            raise ValueError("All input PBR maps must share identical dimensions")
        if chan_cursor + ch_count > MAX_OUTPUT_CHANNELS:
            raise ValueError("Total active channels exceed RNTC 16-channel limit")

        mflags = MAP_FLAG_GENERATE_MIPS if generate_mips else MAP_FLAG_NONE
        if sem == SEMANTIC_ALBEDO:
            mflags |= MAP_FLAG_SRGB
        if sem == SEMANTIC_NORMAL and ch_count == 2:
            mflags |= MAP_FLAG_RECONSTRUCT_NORMAL_Z

        map_specs.append(
            MapSpec(
                semantic=sem,
                channel_offset=chan_cursor,
                channel_count=ch_count,
                flags=mflags,
                dxgi_format=0,
                default_xy=0.5 if sem == SEMANTIC_NORMAL else 0.0,
                default_alpha=1.0,
            )
        )
        channel_slices.append(rgba[:, :, :ch_count])
        chan_cursor += ch_count

    target_stack = np.concatenate(channel_slices, axis=-1).astype(np.float32)
    fine_w = max(4, (w_img + fine_stride - 1) // fine_stride)
    fine_h = max(4, (h_img + fine_stride - 1) // fine_stride)
    coarse_w = max(2, (w_img + coarse_stride - 1) // coarse_stride)
    coarse_h = max(2, (h_img + coarse_stride - 1) // coarse_stride)

    use_torch = (backend == "torch") or (backend == "auto" and torch is not None)
    if use_torch and torch is None:
        raise RuntimeError("--backend torch requested, but PyTorch is not installed")

    backend_used = ("torch-cuda" if (use_torch and torch is not None and torch.cuda.is_available()) else "torch-cpu") if use_torch else "numpy"

    if use_torch:
        fg, cg, w0, b0, w1, b1 = _train_torch(target_stack, fine_h, fine_w, coarse_h, coarse_w, clamp, leaky_slope, steps, lr)
    else:
        fg, cg, w0, b0, w1, b1 = _train_numpy(target_stack, fine_h, fine_w, coarse_h, coarse_w, clamp, leaky_slope, steps, lr)

    fine_u8 = np.clip(np.rint((fg * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)
    coarse_u8 = np.clip(np.rint((cg * 0.5 + 0.5) * 255.0), 0, 255).astype(np.uint8)

    archive_flags = ARCHIVE_FLAG_NONE
    if clamp:
        archive_flags |= ARCHIVE_FLAG_CLAMP_ADDRESS
    if generate_mips:
        archive_flags |= ARCHIVE_FLAG_GENERATE_MIPS

    container = RntcContainer(
        width=w_img,
        height=h_img,
        fine_width=fine_w,
        fine_height=fine_h,
        coarse_width=coarse_w,
        coarse_height=coarse_h,
        out_channels=chan_cursor,
        flags=archive_flags,
        leaky_relu_slope=leaky_slope,
        fine_scale=2.0,
        fine_bias=-1.0,
        coarse_scale=2.0,
        coarse_bias=-1.0,
        maps=map_specs,
        w0_fp16=w0.astype(np.float16),
        b0_fp16=b0.astype(np.float16),
        w1_fp16=w1.astype(np.float16),
        b1_fp16=b1.astype(np.float16),
        fine_grid=fine_u8,
        coarse_grid=coarse_u8,
    )
    return container, backend_used


# ---------------------------------------------------------------------------
# Synthetic 4-Map PBR Test Generator (for `self-test` verification)
# ---------------------------------------------------------------------------
def build_synthetic_pbr_set(size: int = 256) -> dict[str, np.ndarray]:
    """Generates a realistic seamless 4-map PBR material (Albedo, Normal, RMAOS, Height)."""
    ys = (np.arange(size, dtype=np.float32) + 0.5) / float(size)
    xs = (np.arange(size, dtype=np.float32) + 0.5) / float(size)
    u, v = np.meshgrid(xs, ys)
    two_pi = 2.0 * math.pi

    # Staggered carved stonework + subtle metallic inlays
    row_f = v * 4.0
    row_idx = np.floor(row_f).astype(np.int32)
    fy = row_f - np.floor(row_f)
    col_f = u * 2.0 + (row_idx & 1) * 0.5
    fx = col_f - np.floor(col_f)

    edge_x = np.minimum(fx, 1.0 - fx)
    edge_y = np.minimum(fy, 1.0 - fy)
    seam = np.minimum(edge_x * 16.0, edge_y * 12.0)
    brick = np.clip((seam - 0.35) * 2.5, 0.0, 1.0)

    # Smooth brass medallion ring inside each stone block
    dx = (fx - 0.5) * 2.0
    dy = (fy - 0.5) * 2.0
    dist = np.sqrt(dx * dx + dy * dy)
    brass = np.clip(1.0 - np.abs(dist - 0.42) * 8.0, 0.0, 1.0) * brick

    # Periodic multi-frequency stone grain & weathering
    macro_warm = 0.5 + 0.5 * np.sin(two_pi * (u * 2.0 + v))
    macro_moss = 0.5 + 0.5 * np.cos(two_pi * (u - v * 2.0))
    grain = 0.5 + 0.25 * np.sin(two_pi * (u * 6.0 + v * 4.0)) + 0.25 * np.cos(two_pi * (u * 5.0 - v * 7.0))

    # Height map
    height = np.clip(0.18 + 0.55 * brick + 0.14 * brass + 0.09 * grain, 0.0, 1.0)

    # Tangent-space normal derived cleanly from height gradient
    dh_du = np.roll(height, -1, axis=1) - np.roll(height, 1, axis=1)
    dh_dv = np.roll(height, -1, axis=0) - np.roll(height, 1, axis=0)
    nx = np.clip(-dh_du * 3.5, -0.85, 0.85)
    ny = np.clip(-dh_dv * 3.5, -0.85, 0.85)
    nz = np.sqrt(np.clip(1.0 - nx * nx - ny * ny, 0.0, 1.0))

    # Albedo RGBA (stone + moss patina + Dwemer brass inlay)
    stone_r = 0.22 + 0.28 * brick + 0.09 * macro_warm + 0.06 * grain
    stone_g = 0.21 + 0.25 * brick + 0.08 * macro_moss + 0.05 * grain
    stone_b = 0.20 + 0.22 * brick + 0.06 * (1.0 - macro_warm) + 0.05 * grain
    alb_r = np.clip(stone_r * (1.0 - brass) + 0.84 * brass, 0.0, 1.0)
    alb_g = np.clip(stone_g * (1.0 - brass) + 0.65 * brass, 0.0, 1.0)
    alb_b = np.clip(stone_b * (1.0 - brass) + 0.26 * brass, 0.0, 1.0)
    albedo = np.stack([alb_r, alb_g, alb_b, np.ones_like(alb_r)], axis=-1).astype(np.float32)

    normal = np.stack([nx * 0.5 + 0.5, ny * 0.5 + 0.5, nz * 0.5 + 0.5, np.ones_like(nx)], axis=-1).astype(np.float32)

    # RMAOS: Roughness, Metallic, Ambient Occlusion, Specular
    roughness = np.clip(0.84 - 0.24 * brick - 0.42 * brass + 0.08 * macro_moss, 0.08, 0.98)
    metallic = np.clip(brass * 0.95, 0.0, 1.0)
    ao = np.clip(0.32 + 0.62 * brick + 0.06 * grain, 0.0, 1.0)
    spec = np.clip(0.45 + 0.15 * brass + 0.08 * macro_warm, 0.0, 1.0)
    rmaos = np.stack([roughness, metallic, ao, spec], axis=-1).astype(np.float32)

    height_rgba = np.stack([height, height, height, np.ones_like(height)], axis=-1).astype(np.float32)
    return {"Albedo": albedo, "Normal": normal, "RMAOS": rmaos, "Height": height_rgba}


# ---------------------------------------------------------------------------
# CLI subcommands
# ---------------------------------------------------------------------------
def cmd_encode(args: argparse.Namespace) -> int:
    t0 = time.monotonic()
    target_size = (args.width, args.height_px) if (args.width and args.height_px) else None
    raw_inputs: list[tuple[int, Path, int]] = []

    if args.albedo:
        raw_inputs.append((SEMANTIC_ALBEDO, Path(args.albedo), 4 if args.albedo_alpha else 3))
    if args.normal:
        raw_inputs.append((SEMANTIC_NORMAL, Path(args.normal), 2 if args.normal_xy else 3))
    if args.rmaos:
        raw_inputs.append((SEMANTIC_RMAOS, Path(args.rmaos), 4))
    if args.height:
        raw_inputs.append((SEMANTIC_HEIGHT, Path(args.height), 1))
    if args.emissive:
        raw_inputs.append((SEMANTIC_EMISSIVE, Path(args.emissive), 3))

    if not raw_inputs:
        print("Error: specify at least one map (--albedo, --normal, --rmaos, --height, --emissive).", file=sys.stderr)
        return 2

    loaded_maps: list[tuple[int, np.ndarray, int]] = []
    ref_maps: dict[str, np.ndarray] = {}
    for sem, path, ch_cnt in raw_inputs:
        rgba = load_image_rgba(path, target_size=target_size)
        if target_size is None:
            target_size = (rgba.shape[1], rgba.shape[0])
        loaded_maps.append((sem, rgba, ch_cnt))
        ref_maps[SEMANTIC_NAMES[sem]] = rgba

    container, backend_used = encode_material_maps(
        loaded_maps,
        fine_stride=args.fine_stride,
        coarse_stride=args.coarse_stride,
        steps=args.steps,
        lr=args.lr,
        clamp=args.clamp,
        generate_mips=not args.no_mips,
        backend=args.backend,
    )

    blob = container.serialize()
    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(blob)

    # Verify round-trip parse & report PSNR
    parsed = RntcContainer.parse(blob)
    decoded = decode_rntc(parsed)
    dt = time.monotonic() - t0

    bc7_bytes = parsed.estimate_bc7_bytes()
    raw_bytes = parsed.estimate_raw_bytes()
    ratio_bc7 = bc7_bytes / max(1, len(blob))
    ratio_raw = raw_bytes / max(1, len(blob))

    print(f"[RNTC] Encoded -> {out_path} ({len(blob) / 1024.0:.1f} KB) in {dt:.2f}s via {backend_used}")
    print(f"       Dimensions: {parsed.width}x{parsed.height} | Fine: {parsed.fine_width}x{parsed.fine_height} | Coarse: {parsed.coarse_width}x{parsed.coarse_height}")
    print(f"       Compression: {ratio_bc7:.2f}x smaller than mipmapped BC7/BC4 DDS ({bc7_bytes / 1024.0:.1f} KB), {ratio_raw:.2f}x vs raw RGBA8")
    for name, dec_img in decoded.items():
        ref_img = ref_maps[name]
        psnr = compute_psnr(ref_img[:, :, :3], dec_img[:, :, :3])
        print(f"       {name:8s} PSNR: {psnr:.2f} dB")
    return 0


def cmd_decode(args: argparse.Namespace) -> int:
    data = Path(args.input).read_bytes()
    container = RntcContainer.parse(data)
    t0 = time.monotonic()
    decoded = decode_rntc(container)
    dt = (time.monotonic() - t0) * 1000.0

    out_prefix = Path(args.out_prefix)
    for name, rgba in decoded.items():
        out_file = out_prefix.parent / f"{out_prefix.name}_{name.lower()}.png"
        save_image_rgba(out_file, rgba)
        print(f"[RNTC] Wrote {out_file} ({container.width}x{container.height})")
    print(f"[RNTC] Decoded {len(decoded)} map(s) in {dt:.1f} ms (CPU reference)")
    return 0


def cmd_info(args: argparse.Namespace) -> int:
    data = Path(args.input).read_bytes()
    c = RntcContainer.parse(data)
    bc7_bytes = c.estimate_bc7_bytes()
    raw_bytes = c.estimate_raw_bytes()
    print(f"File:        {args.input} ({len(data):,} bytes, CRC32 OK)")
    print(f"Resolution:  {c.width}x{c.height}")
    print(f"Latent Grid: Fine {c.fine_width}x{c.fine_height}x8 + Coarse {c.coarse_width}x{c.coarse_height}x8")
    print(f"MLP:         16 -> 16 -> {c.out_channels} (FP16, {MLP_WEIGHT_BYTE_SIZE} bytes, slope={c.leaky_relu_slope})")
    print(f"Compression: {bc7_bytes / max(1, len(data)):.2f}x vs mipmapped BC7/BC4 ({bc7_bytes:,} B), {raw_bytes / max(1, len(data)):.2f}x vs raw")
    for idx, m in enumerate(c.maps):
        print(f"  Map {idx}: {SEMANTIC_NAMES.get(m.semantic, '?'):8s} ch[{m.channel_offset}..{m.channel_offset + m.channel_count - 1}] flags=0x{m.flags:02X}")
    return 0


def cmd_self_test(args: argparse.Namespace) -> int:
    size = args.size
    print(f"[RNTC self-test] Generating synthetic {size}x{size} 4-map PBR material (Albedo + Normal + RMAOS + Height)...")
    ref_maps = build_synthetic_pbr_set(size)
    input_maps = [
        (SEMANTIC_ALBEDO, ref_maps["Albedo"], 3),
        (SEMANTIC_NORMAL, ref_maps["Normal"], 2),  # XY encoded, Z reconstructed on GPU/decoder
        (SEMANTIC_RMAOS, ref_maps["RMAOS"], 4),
        (SEMANTIC_HEIGHT, ref_maps["Height"], 1),
    ]

    t_enc0 = time.monotonic()
    container, backend_used = encode_material_maps(
        input_maps,
        fine_stride=4,
        coarse_stride=8,
        steps=args.steps,
        lr=0.025,
        clamp=False,
        generate_mips=True,
        backend=args.backend,
    )
    enc_s = time.monotonic() - t_enc0

    blob = container.serialize()
    parsed = RntcContainer.parse(blob)

    t_dec0 = time.monotonic()
    decoded = decode_rntc(parsed)
    dec_ms = (time.monotonic() - t_dec0) * 1000.0

    bc7_bytes = parsed.estimate_bc7_bytes()
    raw_bytes = parsed.estimate_raw_bytes()
    ratio_bc7 = bc7_bytes / max(1, len(blob))
    ratio_raw = raw_bytes / max(1, len(blob))

    psnrs: dict[str, float] = {}
    for name, ref_img in ref_maps.items():
        dec_img = decoded[name]
        # Evaluate all active channels (3 for Albedo/Normal, 4 for RMAOS, 1 for Height)
        eval_ch = 4 if name == "RMAOS" else (1 if name == "Height" else 3)
        psnrs[name] = compute_psnr(ref_img[:, :, :eval_ch], dec_img[:, :, :eval_ch])

    avg_psnr = sum(psnrs.values()) / len(psnrs)
    min_psnr = min(psnrs.values())

    print(f"[RNTC self-test] Backend: {backend_used} | Encode: {enc_s:.2f}s | Reference Decode: {dec_ms:.1f} ms")
    print(f"[RNTC self-test] Archive: {len(blob) / 1024.0:.2f} KB vs {bc7_bytes / 1024.0:.2f} KB BC7/BC4 ({ratio_bc7:.2f}x smaller, {ratio_raw:.2f}x vs raw)")
    for name, val in psnrs.items():
        print(f"                 {name:8s} PSNR = {val:.2f} dB")
    print(f"[RNTC self-test] Overall Avg PSNR = {avg_psnr:.2f} dB (Min = {min_psnr:.2f} dB)")

    if ratio_bc7 < 4.0:
        print(f"[RNTC self-test] FAIL: compression ratio {ratio_bc7:.2f}x below 4.0x target", file=sys.stderr)
        return 1
    if avg_psnr < args.min_psnr:
        print(f"[RNTC self-test] FAIL: average PSNR {avg_psnr:.2f} dB below {args.min_psnr:.2f} dB target", file=sys.stderr)
        return 1

    print("[RNTC self-test] PASS")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Rogue Neural Texture Compression (.rntc) encoder/decoder CLI.")
    sub = p.add_subparsers(dest="cmd", required=True)

    p_enc = sub.add_parser("encode", help="Encode 1-4 PBR maps (PNG/DDS) into a .rntc archive.")
    p_enc.add_argument("--albedo", help="Path to Albedo / Diffuse texture")
    p_enc.add_argument("--normal", help="Path to tangent-space Normal texture")
    p_enc.add_argument("--rmaos", help="Path to RMAOS texture")
    p_enc.add_argument("--height", help="Path to Height / Displacement texture")
    p_enc.add_argument("--emissive", help="Path to Emissive texture")
    p_enc.add_argument("-o", "--output", required=True, help="Output .rntc path")
    p_enc.add_argument("--width", type=int, default=0, help="Optional target output width")
    p_enc.add_argument("--height-px", dest="height_px", type=int, default=0, help="Optional target output height")
    p_enc.add_argument("--fine-stride", type=int, default=4, choices=(2, 4, 8), help="Fine latent grid downsample stride (default: 4)")
    p_enc.add_argument("--coarse-stride", type=int, default=8, choices=(4, 8, 16), help="Coarse latent grid downsample stride (default: 8)")
    p_enc.add_argument("--steps", type=int, default=160, help="Optimization steps (default: 160)")
    p_enc.add_argument("--lr", type=float, default=0.025, help="Initial Adam learning rate (default: 0.025)")
    p_enc.add_argument("--backend", choices=("auto", "torch", "numpy"), default="auto", help="Training backend")
    p_enc.add_argument("--clamp", action="store_true", help="Use clamp UV addressing instead of seamless wrap")
    p_enc.add_argument("--no-mips", action="store_true", help="Disable mip generation flag in archive header")
    p_enc.add_argument("--albedo-alpha", action="store_true", help="Encode 4-channel Albedo RGBA instead of RGB")
    p_enc.add_argument("--normal-xy", action="store_true", default=True, help="Encode 2-channel XY normal with GPU Z reconstruction (default)")
    p_enc.add_argument("--normal-xyz", dest="normal_xy", action="store_false", help="Encode full 3-channel XYZ normal")
    p_enc.set_defaults(func=cmd_encode)

    p_dec = sub.add_parser("decode", help="Decode a .rntc archive into PNG maps using the reference CPU decoder.")
    p_dec.add_argument("input", help="Input .rntc archive path")
    p_dec.add_argument("-o", "--out-prefix", required=True, help="Output file path prefix (writes <prefix>_<map>.png)")
    p_dec.set_defaults(func=cmd_decode)

    p_info = sub.add_parser("info", help="Inspect header, CRC32 integrity, and compression ratio of a .rntc archive.")
    p_info.add_argument("input", help="Input .rntc archive path")
    p_info.set_defaults(func=cmd_info)

    p_test = sub.add_parser("self-test", help="Run synthetic 4-map PBR encode -> serialize -> parse -> decode PSNR verification.")
    p_test.add_argument("--size", type=int, default=256, help="Synthetic test texture dimension (default: 256)")
    p_test.add_argument("--steps", type=int, default=140, help="Training steps (default: 140)")
    p_test.add_argument("--min-psnr", type=float, default=28.0, help="Minimum passing average PSNR in dB (default: 28.0)")
    p_test.add_argument("--backend", choices=("auto", "torch", "numpy"), default="auto", help="Training backend")
    p_test.set_defaults(func=cmd_self_test)

    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
