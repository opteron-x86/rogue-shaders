#!/usr/bin/env python3
"""Offline Neural Cloud Multi-Scattering MLP Trainer & HLSL FP16 Exporter for PhysicalSky.

Trains a compact 6 -> 16 -> 16 -> 3 (435 parameters, ~870 bytes in FP16) surrogate MLP
approximating 8-octave Henyey-Greenstein volumetric cloud multi-scattering + Beer-Powder
energy conservation + elevation-dependent spectral atmospheric tinting.

Uses PyTorch automatically when installed and falls back cleanly to a vectorized pure-NumPy
Adam + cosine-annealing trainer so zero heavy dependencies are required.

Usage:
    python3 tools/train_neural_cloud_mlp.py self-test
    python3 tools/train_neural_cloud_mlp.py train --out-hlsl cloud_mlp_weights.hlsli
"""

from __future__ import annotations

import argparse
import json
import math
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np

try:
    import torch
    import torch.nn as nn

    HAS_TORCH = True
except ImportError:
    HAS_TORCH = False

# Network topology: 6 -> 16 -> 16 -> 3 (435 parameters)
INPUT_DIM = 6
HIDDEN1_DIM = 16
HIDDEN2_DIM = 16
OUTPUT_DIM = 3
TOTAL_PARAMS = (
    HIDDEN1_DIM * INPUT_DIM
    + HIDDEN1_DIM
    + HIDDEN2_DIM * HIDDEN1_DIM
    + HIDDEN2_DIM
    + OUTPUT_DIM * HIDDEN2_DIM
    + OUTPUT_DIM
)


@dataclass
class MlpWeights:
    """Floating-point weights for the 6 -> 16 -> 16 -> 3 cloud multi-scattering MLP."""

    w0: np.ndarray  # (16, 6)
    b0: np.ndarray  # (16,)
    w1: np.ndarray  # (16, 16)
    b1: np.ndarray  # (16,)
    w2: np.ndarray  # (3, 16)
    b2: np.ndarray  # (3,)
    activation: str = "silu"

    def to_fp16(self) -> "MlpWeights":
        return MlpWeights(
            w0=self.w0.astype(np.float16),
            b0=self.b0.astype(np.float16),
            w1=self.w1.astype(np.float16),
            b1=self.b1.astype(np.float16),
            w2=self.w2.astype(np.float16),
            b2=self.b2.astype(np.float16),
            activation=self.activation,
        )

    def to_fp32(self) -> "MlpWeights":
        return MlpWeights(
            w0=self.w0.astype(np.float32),
            b0=self.b0.astype(np.float32),
            w1=self.w1.astype(np.float32),
            b1=self.b1.astype(np.float32),
            w2=self.w2.astype(np.float32),
            b2=self.b2.astype(np.float32),
            activation=self.activation,
        )


def henyey_greenstein(cos_theta: np.ndarray, g: float) -> np.ndarray:
    """Normalized Henyey-Greenstein phase function (divided by 4*pi, scaled to peak-friendly range)."""
    g2 = g * g
    denom = np.maximum(1.0 + g2 - 2.0 * g * cos_theta, 1e-4)
    return (1.0 - g2) / (4.0 * math.pi * denom * np.sqrt(denom))


def evaluate_ground_truth_multiscatter(features: np.ndarray) -> np.ndarray:
    """Synthetic 8-octave Henyey-Greenstein multi-scattering + Beer-Powder volumetric cloud radiance.

    Input features (N, 6):
      0: cosTheta     in [-1, 1]  dot(viewDir, sunDir)
      1: logTauLight  in [0, 1]   log1p(tauLight) / log1p(32.0)
      2: logTauView   in [0, 1]   log1p(tauView)  / log1p(16.0)
      3: heightFrac   in [0, 1]   normalized altitude inside cloud layer
      4: sunElevation in [0, 1]   saturate(sunDir.z * 0.5 + 0.5)
      5: density      in [0, 1]   normalized local cloud extinction density

    Returns (N, 3) RGB multi-scattering in-scattered radiance factor in [0, 1.5].
    """
    cos_theta = np.clip(features[:, 0], -1.0, 1.0)
    tau_light = np.expm1(np.clip(features[:, 1], 0.0, 1.0) * math.log1p(32.0))
    tau_view = np.expm1(np.clip(features[:, 2], 0.0, 1.0) * math.log1p(16.0))
    height_frac = np.clip(features[:, 3], 0.0, 1.0)
    sun_elev = np.clip(features[:, 4], 0.0, 1.0)
    density = np.clip(features[:, 5], 0.0, 1.0)

    # Dual-lobe Mie cloud phase parameters (Wrenninge 2013 / Schneider 2017 / Hillaire 2020)
    # 8 scattering octaves with wavelength-dependent multiple-scattering albedo (subtle sky-blue
    # deep scatter at noon and warm golden forward scatter at low sun elevation).
    albedo_rgb = np.array([0.96, 0.94, 0.91], dtype=np.float64)
    octave_a = np.array([0.56, 0.55, 0.53], dtype=np.float64)  # luminance persistence per octave
    octave_b = 0.50  # optical depth attenuation per octave
    octave_c = 0.65  # anisotropy decay per octave

    # Mildly damp forward peak singularity to realistic volumetric sun-disc integration
    g_fwd = 0.72
    g_back = -0.28

    scatter_rgb = np.zeros((features.shape[0], 3), dtype=np.float64)
    b_pow = 1.0
    c_pow = 1.0
    a_pow = np.ones(3, dtype=np.float64)

    for _octave in range(8):
        phase_fwd = henyey_greenstein(cos_theta, g_fwd * c_pow)
        phase_back = henyey_greenstein(cos_theta, g_back * c_pow)
        phase = 0.75 * phase_fwd + 0.25 * phase_back
        # Soft-compress extreme forward Mie spike (~1.0) for smooth HDR surrogate representation
        phase_norm = np.log1p(phase * 4.0 * math.pi) * 0.32

        beer = np.exp(-tau_light * b_pow)
        # Sugar-powder dark edge effect modulated by cloud height & density
        powder = 1.0 - 0.55 * np.exp(-tau_light * (1.8 * b_pow) - 0.15) * (1.0 - 0.45 * height_frac)
        energy = beer * powder * phase_norm

        scatter_rgb += energy[:, None] * a_pow[None, :]
        a_pow = a_pow * octave_a
        b_pow *= octave_b
        c_pow *= octave_c

    # View-depth multiple-scattering saturation & height-dependent ambient sky fill
    view_trans = 1.0 - np.exp(-np.maximum(tau_view, 0.02) * (0.65 + 0.75 * density))
    ambient_height = 0.12 + 0.28 * height_frac
    # Spectral solar tint: warm orange-gold near horizon (sun_elev ~ 0.5), crisp white-blue high noon
    elev_factor = np.clip((sun_elev - 0.45) / 0.45, 0.0, 1.0)
    sun_tint = np.stack(
        [
            0.95 + 0.05 * elev_factor,
            0.68 + 0.30 * elev_factor,
            0.46 + 0.50 * elev_factor,
        ],
        axis=-1,
    )
    sky_ambient_tint = np.stack(
        [
            0.42 + 0.18 * elev_factor,
            0.52 + 0.22 * elev_factor,
            0.72 + 0.24 * elev_factor,
        ],
        axis=-1,
    )

    direct_ms = scatter_rgb * albedo_rgb[None, :] * sun_tint * (0.45 + 0.55 * view_trans[:, None])
    ambient_ms = ambient_height[:, None] * (0.35 + 0.65 * (1.0 - np.exp(-tau_view[:, None] * 0.4))) * sky_ambient_tint * (0.35 + 0.65 * density[:, None])

    total = np.clip(direct_ms + ambient_ms * 0.35, 0.0, 2.0)
    return total.astype(np.float32)


def sample_cloud_dataset(num_samples: int, seed: int) -> tuple[np.ndarray, np.ndarray]:
    """Generates a well-stratified Latin/uniform training/validation dataset across cloud regimes."""
    rng = np.random.default_rng(seed)
    x = np.empty((num_samples, INPUT_DIM), dtype=np.float32)
    x[:, 0] = rng.uniform(-1.0, 1.0, size=num_samples)  # cosTheta
    x[:, 1] = rng.uniform(0.0, 1.0, size=num_samples)  # logTauLight
    x[:, 2] = rng.uniform(0.0, 1.0, size=num_samples)  # logTauView
    x[:, 3] = rng.uniform(0.0, 1.0, size=num_samples)  # heightFrac
    x[:, 4] = rng.uniform(0.0, 1.0, size=num_samples)  # sunElevation
    x[:, 5] = rng.uniform(0.0, 1.0, size=num_samples)  # density
    y = evaluate_ground_truth_multiscatter(x)
    return x, y


def activate_np(z: np.ndarray, kind: str) -> tuple[np.ndarray, np.ndarray]:
    """Forward activation and derivative for NumPy trainer."""
    if kind == "silu":
        zc = np.clip(z, -20.0, 20.0)
        sig = 1.0 / (1.0 + np.exp(-zc))
        out = z * sig
        deriv = sig * (1.0 + z * (1.0 - sig))
        return out, deriv
    if kind == "leaky_relu":
        out = np.where(z > 0.0, z, 0.1 * z)
        deriv = np.where(z > 0.0, 1.0, 0.1).astype(np.float32)
        return out, deriv
    out = np.maximum(z, 0.0)
    deriv = (z > 0.0).astype(np.float32)
    return out, deriv


def infer_numpy(weights: MlpWeights, x: np.ndarray, emulate_fp16: bool = False) -> np.ndarray:
    """Evaluates the 6 -> 16 -> 16 -> 3 MLP in FP32 or emulated IEEE-754 FP16."""
    if emulate_fp16:
        w = weights.to_fp16()
        h = x.astype(np.float16).astype(np.float32)
        w0, b0 = w.w0.astype(np.float32), w.b0.astype(np.float32)
        w1, b1 = w.w1.astype(np.float32), w.b1.astype(np.float32)
        w2, b2 = w.w2.astype(np.float32), w.b2.astype(np.float32)
    else:
        w = weights.to_fp32()
        h = x.astype(np.float32)
        w0, b0, w1, b1, w2, b2 = w.w0, w.b0, w.w1, w.b1, w.w2, w.b2

    z0 = h @ w0.T + b0
    h0, _ = activate_np(z0, weights.activation)
    if emulate_fp16:
        h0 = h0.astype(np.float16).astype(np.float32)

    z1 = h0 @ w1.T + b1
    h1, _ = activate_np(z1, weights.activation)
    if emulate_fp16:
        h1 = h1.astype(np.float16).astype(np.float32)

    out = h1 @ w2.T + b2
    return np.maximum(out, 0.0).astype(np.float32)


def train_numpy(
    x_train: np.ndarray,
    y_train: np.ndarray,
    epochs: int,
    batch_size: int,
    lr: float,
    activation: str,
    seed: int,
) -> MlpWeights:
    """Vectorized pure-NumPy Adam + cosine-annealing trainer (zero external ML dependencies)."""
    rng = np.random.default_rng(seed)

    def xavier(fan_out: int, fan_in: int) -> np.ndarray:
        limit = math.sqrt(6.0 / (fan_in + fan_out))
        return rng.uniform(-limit, limit, size=(fan_out, fan_in)).astype(np.float32)

    params = [
        xavier(HIDDEN1_DIM, INPUT_DIM),
        np.zeros((HIDDEN1_DIM,), dtype=np.float32),
        xavier(HIDDEN2_DIM, HIDDEN1_DIM),
        np.zeros((HIDDEN2_DIM,), dtype=np.float32),
        xavier(OUTPUT_DIM, HIDDEN2_DIM),
        np.mean(y_train, axis=0).astype(np.float32),
    ]
    m_state = [np.zeros_like(p) for p in params]
    v_state = [np.zeros_like(p) for p in params]

    beta1 = 0.9
    beta2 = 0.999
    eps = 1e-8
    n = x_train.shape[0]
    step = 0

    for epoch in range(epochs):
        perm = rng.permutation(n)
        # Cosine annealing down to 2% of base LR for crisp final convergence
        cos_mult = 0.02 + 0.98 * 0.5 * (1.0 + math.cos(math.pi * epoch / max(1, epochs - 1)))
        cur_lr = lr * cos_mult

        for start in range(0, n, batch_size):
            idx = perm[start : start + batch_size]
            xb = x_train[idx]
            yb = y_train[idx]
            bs = float(xb.shape[0])

            w0, b0, w1, b1, w2, b2 = params
            z0 = xb @ w0.T + b0
            h0, d_act0 = activate_np(z0, activation)
            z1 = h0 @ w1.T + b1
            h1, d_act1 = activate_np(z1, activation)
            pred = h1 @ w2.T + b2

            diff = pred - yb
            d_pred = (2.0 / (bs * OUTPUT_DIM)) * diff

            gw2 = d_pred.T @ h1
            gb2 = np.sum(d_pred, axis=0)
            dh1 = d_pred @ w2
            dz1 = dh1 * d_act1

            gw1 = dz1.T @ h0
            gb1 = np.sum(dz1, axis=0)
            dh0 = dz1 @ w1
            dz0 = dh0 * d_act0

            gw0 = dz0.T @ xb
            gb0 = np.sum(dz0, axis=0)

            grads = [gw0, gb0, gw1, gb1, gw2, gb2]
            step += 1
            bc1 = 1.0 - beta1**step
            bc2 = 1.0 - beta2**step

            for p, m, v, g in zip(params, m_state, v_state, grads):
                m *= beta1
                m += (1.0 - beta1) * g
                v *= beta2
                v += (1.0 - beta2) * (g * g)
                p -= cur_lr * (m / bc1) / (np.sqrt(v / bc2) + eps)

    return MlpWeights(
        w0=params[0],
        b0=params[1],
        w1=params[2],
        b1=params[3],
        w2=params[4],
        b2=params[5],
        activation=activation,
    )


def train_torch(
    x_train: np.ndarray,
    y_train: np.ndarray,
    epochs: int,
    batch_size: int,
    lr: float,
    activation: str,
    seed: int,
) -> MlpWeights:
    """PyTorch trainer used automatically when torch is installed."""
    torch.manual_seed(seed)
    device = torch.device("cuda" if torch.cuda.is_available() else "cpu")

    if activation == "silu":
        act_cls: Any = nn.SiLU
    elif activation == "leaky_relu":
        act_cls = lambda: nn.LeakyReLU(0.1)
    else:
        act_cls = nn.ReLU

    model = nn.Sequential(
        nn.Linear(INPUT_DIM, HIDDEN1_DIM),
        act_cls(),
        nn.Linear(HIDDEN1_DIM, HIDDEN2_DIM),
        act_cls(),
        nn.Linear(HIDDEN2_DIM, OUTPUT_DIM),
    ).to(device)

    x_t = torch.from_numpy(x_train).to(device)
    y_t = torch.from_numpy(y_train).to(device)
    opt = torch.optim.Adam(model.parameters(), lr=lr)
    sched = torch.optim.lr_scheduler.CosineAnnealingLR(opt, T_max=max(1, epochs), eta_min=lr * 0.02)

    n = x_train.shape[0]
    for _epoch in range(epochs):
        perm = torch.randperm(n, device=device)
        for start in range(0, n, batch_size):
            idx = perm[start : start + batch_size]
            opt.zero_grad(set_to_none=True)
            pred = model(x_t[idx])
            loss = torch.mean((pred - y_t[idx]) ** 2)
            loss.backward()
            opt.step()
        sched.step()

    lin0 = model[0]
    lin1 = model[2]
    lin2 = model[4]
    return MlpWeights(
        w0=lin0.weight.detach().cpu().numpy().astype(np.float32),
        b0=lin0.bias.detach().cpu().numpy().astype(np.float32),
        w1=lin1.weight.detach().cpu().numpy().astype(np.float32),
        b1=lin1.bias.detach().cpu().numpy().astype(np.float32),
        w2=lin2.weight.detach().cpu().numpy().astype(np.float32),
        b2=lin2.bias.detach().cpu().numpy().astype(np.float32),
        activation=activation,
    )


def compute_metrics(y_true: np.ndarray, y_pred: np.ndarray) -> dict[str, float]:
    """Computes MSE, RMSE, MAE, R^2, and PSNR (relative to signal dynamic range)."""
    diff = y_pred.astype(np.float64) - y_true.astype(np.float64)
    mse = float(np.mean(diff * diff))
    rmse = math.sqrt(mse)
    mae = float(np.mean(np.abs(diff)))
    ss_res = float(np.sum(diff * diff))
    mean_y = np.mean(y_true.astype(np.float64), axis=0, keepdims=True)
    ss_tot = float(np.sum((y_true.astype(np.float64) - mean_y) ** 2))
    r2 = 1.0 - (ss_res / max(ss_tot, 1e-12))
    peak = max(float(np.max(y_true)), 1.0)
    psnr = 20.0 * math.log10(peak) - 10.0 * math.log10(max(mse, 1e-12))
    return {"mse": mse, "rmse": rmse, "mae": mae, "r2": r2, "psnr_db": psnr}


def pack_fp16_to_uint32(arr: np.ndarray) -> list[int]:
    """Packs a flattened float array as pairs of IEEE-754 float16 values inside uint32 words."""
    flat = arr.reshape(-1).astype(np.float16)
    if flat.size % 2 != 0:
        flat = np.concatenate([flat, np.zeros(1, dtype=np.float16)])
    u16 = flat.view(np.uint16).astype(np.uint32)
    packed = (u16[0::2] | (u16[1::2] << 16)).tolist()
    return [int(v) for v in packed]


def unpack_uint32_to_fp16(words: list[int], count: int) -> np.ndarray:
    """Round-trip unpacker verifying exact HLSL f16tof32 decoding parity."""
    u32 = np.array(words, dtype=np.uint32)
    lo = (u32 & 0xFFFF).astype(np.uint16)
    hi = ((u32 >> 16) & 0xFFFF).astype(np.uint16)
    interleaved = np.empty(u32.size * 2, dtype=np.uint16)
    interleaved[0::2] = lo
    interleaved[1::2] = hi
    return interleaved[:count].view(np.float16)


def format_uint_array(name: str, values: list[int], cols: int = 8) -> str:
    lines = [f"static const uint {name}[{len(values)}] = {{"]
    for i in range(0, len(values), cols):
        chunk = ", ".join(f"0x{v:08X}u" for v in values[i : i + cols])
        comma = "," if i + cols < len(values) else ""
        lines.append(f"\t{chunk}{comma}")
    lines.append("};")
    return "\n".join(lines)


def export_hlsl(weights: MlpWeights, metrics_fp16: dict[str, float]) -> str:
    """Generates a compact ready-to-paste HLSL FP16 header for PhysicalSky cloud lighting."""
    w0_u = pack_fp16_to_uint32(weights.w0)
    b0_u = pack_fp16_to_uint32(weights.b0)
    w1_u = pack_fp16_to_uint32(weights.w1)
    b1_u = pack_fp16_to_uint32(weights.b1)
    w2_u = pack_fp16_to_uint32(weights.w2)
    b2_u = pack_fp16_to_uint32(weights.b2)

    if weights.activation == "silu":
        act_body = "\treturn x * rcp(1.0 + exp(-clamp(x, -16.0, 16.0)));"
    elif weights.activation == "leaky_relu":
        act_body = "\treturn (x > 0.0) ? x : (0.1 * x);"
    else:
        act_body = "\treturn max(x, 0.0);"

    parts = [
        "// Auto-generated by tools/train_neural_cloud_mlp.py — DO NOT HAND-EDIT WEIGHTS.",
        "// Compact 6 -> 16 -> 16 -> 3 Multi-Scattering Cloud In-Scattering Surrogate MLP for PhysicalSky.",
        f"// Parameters: {TOTAL_PARAMS} FP16 weights (~{TOTAL_PARAMS * 2} bytes) | Activation: {weights.activation}",
        f"// Verified FP16 Held-Out Accuracy: R^2 = {metrics_fp16['r2'] * 100.0:.2f}%, PSNR = {metrics_fp16['psnr_db']:.2f} dB",
        "// Copyright (c) Rogue Shaders contributors — GPL-3.0 Clean-Room Implementation.",
        "",
        "#ifndef __PHYSICAL_SKY_NEURAL_CLOUD_MLP_HLSLI__",
        "#define __PHYSICAL_SKY_NEURAL_CLOUD_MLP_HLSLI__",
        "",
        format_uint_array("kNeuralCloudW0", w0_u),
        "",
        format_uint_array("kNeuralCloudB0", b0_u),
        "",
        format_uint_array("kNeuralCloudW1", w1_u),
        "",
        format_uint_array("kNeuralCloudB1", b1_u),
        "",
        format_uint_array("kNeuralCloudW2", w2_u),
        "",
        format_uint_array("kNeuralCloudB2", b2_u),
        "",
        "float2 NeuralCloudUnpackHalf2(uint packed)",
        "{",
        "\treturn float2(f16tof32(packed & 0xFFFFu), f16tof32(packed >> 16u));",
        "}",
        "",
        "float NeuralCloudActivate(float x)",
        "{",
        act_body,
        "}",
        "",
        "// Evaluates the compact 6 -> 16 -> 16 -> 3 multi-scattering cloud in-scattering surrogate.",
        "// Inputs: cosTheta [-1..1], tauLight >= 0, tauView >= 0, heightFrac [0..1], sunElevation [0..1], density [0..1].",
        "float3 EvaluateNeuralCloudMultiScatter(float cosTheta, float tauLight, float tauView, float heightFrac, float sunElevation, float density)",
        "{",
        "\tfloat x[6];",
        "\tx[0] = clamp(cosTheta, -1.0, 1.0);",
        "\tx[1] = saturate(log(1.0 + max(tauLight, 0.0)) * (1.0 / 3.49650756));  // 1 / ln(33)",
        "\tx[2] = saturate(log(1.0 + max(tauView, 0.0)) * (1.0 / 2.83321334));   // 1 / ln(17)",
        "\tx[3] = saturate(heightFrac);",
        "\tx[4] = saturate(sunElevation);",
        "\tx[5] = saturate(density);",
        "",
        "\t// Layer 0: 6 -> 16",
        "\tfloat h0[16];",
        "\t[unroll] for (uint j = 0u; j < 16u; ++j)",
        "\t{",
        "\t\tfloat2 bPair = NeuralCloudUnpackHalf2(kNeuralCloudB0[j >> 1u]);",
        "\t\tfloat acc = ((j & 1u) == 0u) ? bPair.x : bPair.y;",
        "\t\tuint rowWord = j * 3u;",
        "\t\tfloat2 w01 = NeuralCloudUnpackHalf2(kNeuralCloudW0[rowWord + 0u]);",
        "\t\tfloat2 w23 = NeuralCloudUnpackHalf2(kNeuralCloudW0[rowWord + 1u]);",
        "\t\tfloat2 w45 = NeuralCloudUnpackHalf2(kNeuralCloudW0[rowWord + 2u]);",
        "\t\tacc += w01.x * x[0] + w01.y * x[1] + w23.x * x[2] + w23.y * x[3] + w45.x * x[4] + w45.y * x[5];",
        "\t\th0[j] = NeuralCloudActivate(acc);",
        "\t}",
        "",
        "\t// Layer 1: 16 -> 16",
        "\tfloat h1[16];",
        "\t[unroll] for (uint k = 0u; k < 16u; ++k)",
        "\t{",
        "\t\tfloat2 bPair = NeuralCloudUnpackHalf2(kNeuralCloudB1[k >> 1u]);",
        "\t\tfloat acc = ((k & 1u) == 0u) ? bPair.x : bPair.y;",
        "\t\tuint rowWord = k * 8u;",
        "\t\t[unroll] for (uint p1 = 0u; p1 < 8u; ++p1)",
        "\t\t{",
        "\t\t\tfloat2 wp = NeuralCloudUnpackHalf2(kNeuralCloudW1[rowWord + p1]);",
        "\t\t\tacc += wp.x * h0[p1 * 2u] + wp.y * h0[p1 * 2u + 1u];",
        "\t\t}",
        "\t\th1[k] = NeuralCloudActivate(acc);",
        "\t}",
        "",
        "\t// Layer 2: 16 -> 3",
        "\tfloat2 b2_01 = NeuralCloudUnpackHalf2(kNeuralCloudB2[0]);",
        "\tfloat2 b2_2p = NeuralCloudUnpackHalf2(kNeuralCloudB2[1]);",
        "\tfloat b2Arr[3] = { b2_01.x, b2_01.y, b2_2p.x };",
        "\tfloat3 outRGB;",
        "\t[unroll] for (uint c = 0u; c < 3u; ++c)",
        "\t{",
        "\t\tfloat acc = b2Arr[c];",
        "\t\tuint rowWord = c * 8u;",
        "\t\t[unroll] for (uint p2 = 0u; p2 < 8u; ++p2)",
        "\t\t{",
        "\t\t\tfloat2 wp = NeuralCloudUnpackHalf2(kNeuralCloudW2[rowWord + p2]);",
        "\t\t\tacc += wp.x * h1[p2 * 2u] + wp.y * h1[p2 * 2u + 1u];",
        "\t\t}",
        "\t\toutRGB[c] = max(acc, 0.0);",
        "\t}",
        "\treturn outRGB;",
        "}",
        "",
        "#endif  // __PHYSICAL_SKY_NEURAL_CLOUD_MLP_HLSLI__",
        "",
    ]
    return "\n".join(parts)


def run_training(
    samples: int,
    test_samples: int,
    epochs: int,
    batch_size: int,
    lr: float,
    activation: str,
    backend: str,
    seed: int,
) -> tuple[MlpWeights, dict[str, float], dict[str, float], str, float]:
    t0 = time.monotonic()
    x_train, y_train = sample_cloud_dataset(samples, seed=seed)
    x_test, y_test = sample_cloud_dataset(test_samples, seed=seed + 1337)

    use_torch = (backend == "torch") or (backend == "auto" and HAS_TORCH)
    if backend == "torch" and not HAS_TORCH:
        raise RuntimeError("PyTorch backend requested (--backend torch) but torch is not installed.")

    used_backend = "torch" if use_torch else "numpy"
    if use_torch:
        weights = train_torch(x_train, y_train, epochs, batch_size, lr, activation, seed)
    else:
        weights = train_numpy(x_train, y_train, epochs, batch_size, lr, activation, seed)

    elapsed = time.monotonic() - t0
    pred_fp32 = infer_numpy(weights, x_test, emulate_fp16=False)
    pred_fp16 = infer_numpy(weights, x_test, emulate_fp16=True)

    metrics_fp32 = compute_metrics(y_test, pred_fp32)
    metrics_fp16 = compute_metrics(y_test, pred_fp16)
    return weights, metrics_fp32, metrics_fp16, used_backend, elapsed


def cmd_self_test(args: argparse.Namespace) -> int:
    weights, m32, m16, used_backend, elapsed = run_training(
        samples=args.samples,
        test_samples=args.test_samples,
        epochs=args.epochs,
        batch_size=args.batch_size,
        lr=args.lr,
        activation=args.activation,
        backend=args.backend,
        seed=args.seed,
    )

    # Verify bit-exact FP16 packing/unpacking round-trip across every weight tensor
    w16 = weights.to_fp16()
    for name, arr in (
        ("W0", w16.w0),
        ("B0", w16.b0),
        ("W1", w16.w1),
        ("B1", w16.b1),
        ("W2", w16.w2),
        ("B2", w16.b2),
    ):
        packed = pack_fp16_to_uint32(arr)
        unpacked = unpack_uint32_to_fp16(packed, arr.size).reshape(arr.shape)
        if not np.array_equal(arr.view(np.uint16), unpacked.view(np.uint16)):
            print(f"[FAIL] FP16 pack/unpack mismatch on {name}", file=sys.stderr)
            return 1

    hlsl_code = export_hlsl(weights, m16)
    if "EvaluateNeuralCloudMultiScatter" not in hlsl_code or "kNeuralCloudW0" not in hlsl_code:
        print("[FAIL] Exported HLSL missing expected symbols", file=sys.stderr)
        return 1

    print(
        f"[NeuralCloudMLP self-test] backend={used_backend} arch={INPUT_DIM}->{HIDDEN1_DIM}->{HIDDEN2_DIM}->{OUTPUT_DIM} "
        f"params={TOTAL_PARAMS} ({TOTAL_PARAMS * 2}B FP16) time={elapsed:.2f}s"
    )
    print(
        f"  FP32 test: R^2 = {m32['r2'] * 100.0:.3f}% | PSNR = {m32['psnr_db']:.2f} dB | RMSE = {m32['rmse']:.5f} | MAE = {m32['mae']:.5f}"
    )
    print(
        f"  FP16 test: R^2 = {m16['r2'] * 100.0:.3f}% | PSNR = {m16['psnr_db']:.2f} dB | RMSE = {m16['rmse']:.5f} | MAE = {m16['mae']:.5f}"
    )
    print(f"  HLSL export: {len(hlsl_code)} bytes verified bit-exact FP16 round-trip")

    if m32["r2"] < 0.95 or m16["r2"] < 0.95:
        print(f"[FAIL] R^2 below 95% threshold (fp32={m32['r2']:.4f}, fp16={m16['r2']:.4f})", file=sys.stderr)
        return 1
    if m32["psnr_db"] < 30.0 or m16["psnr_db"] < 30.0:
        print(f"[FAIL] PSNR below 30 dB threshold (fp32={m32['psnr_db']:.2f}, fp16={m16['psnr_db']:.2f})", file=sys.stderr)
        return 1

    if args.out_hlsl:
        out_path = Path(args.out_hlsl)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(hlsl_code, encoding="utf-8")
        print(f"  Wrote HLSL header: {out_path}")

    print("[PASS] NeuralCloudMLP self-test passed (>95% R^2 and >30 dB PSNR in both FP32 and FP16).")
    return 0


def cmd_train(args: argparse.Namespace) -> int:
    weights, m32, m16, used_backend, elapsed = run_training(
        samples=args.samples,
        test_samples=args.test_samples,
        epochs=args.epochs,
        batch_size=args.batch_size,
        lr=args.lr,
        activation=args.activation,
        backend=args.backend,
        seed=args.seed,
    )

    hlsl_code = export_hlsl(weights, m16)
    print(
        f"[NeuralCloudMLP train] backend={used_backend} params={TOTAL_PARAMS} time={elapsed:.2f}s "
        f"FP32(R^2={m32['r2'] * 100.0:.2f}%, PSNR={m32['psnr_db']:.2f} dB) "
        f"FP16(R^2={m16['r2'] * 100.0:.2f}%, PSNR={m16['psnr_db']:.2f} dB)"
    )

    if args.out_hlsl:
        out_path = Path(args.out_hlsl)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_text(hlsl_code, encoding="utf-8")
        print(f"Wrote HLSL FP16 weight table to {out_path}")
    else:
        print(hlsl_code)

    if args.out_json:
        out_j = Path(args.out_json)
        out_j.parent.mkdir(parents=True, exist_ok=True)
        payload = {
            "architecture": [INPUT_DIM, HIDDEN1_DIM, HIDDEN2_DIM, OUTPUT_DIM],
            "total_params": TOTAL_PARAMS,
            "activation": weights.activation,
            "backend": used_backend,
            "metrics_fp32": m32,
            "metrics_fp16": m16,
            "weights_fp16_packed_u32": {
                "W0": pack_fp16_to_uint32(weights.w0),
                "B0": pack_fp16_to_uint32(weights.b0),
                "W1": pack_fp16_to_uint32(weights.w1),
                "B1": pack_fp16_to_uint32(weights.b1),
                "W2": pack_fp16_to_uint32(weights.w2),
                "B2": pack_fp16_to_uint32(weights.b2),
            },
        }
        out_j.write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")
        print(f"Wrote JSON checkpoint to {out_j}")

    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Offline 6->16->16->3 neural cloud multi-scattering MLP trainer & HLSL FP16 exporter."
    )
    sub = parser.add_subparsers(dest="command", required=True)

    def add_common(p: argparse.ArgumentParser, default_samples: int, default_epochs: int) -> None:
        p.add_argument("--samples", type=int, default=default_samples, help="Training sample count")
        p.add_argument("--test-samples", type=int, default=4096, help="Held-out test sample count")
        p.add_argument("--epochs", type=int, default=default_epochs, help="Training epochs")
        p.add_argument("--batch-size", type=int, default=256, help="Mini-batch size")
        p.add_argument("--lr", type=float, default=0.015, help="Initial Adam learning rate")
        p.add_argument("--activation", choices=("silu", "leaky_relu", "relu"), default="silu")
        p.add_argument("--backend", choices=("auto", "torch", "numpy"), default="auto")
        p.add_argument("--seed", type=int, default=20260303, help="Deterministic PRNG seed")
        p.add_argument("--out-hlsl", type=str, default="", help="Optional path to write exported HLSL header")

    p_test = sub.add_parser("self-test", help="Train on synthetic multi-scattering clouds and assert >95%% R^2 / >30 dB PSNR")
    add_common(p_test, default_samples=16384, default_epochs=60)
    p_test.set_defaults(func=cmd_self_test)

    p_train = sub.add_parser("train", help="Train surrogate MLP and export compact HLSL FP16 weight tables")
    add_common(p_train, default_samples=32768, default_epochs=100)
    p_train.add_argument("--out-json", type=str, default="", help="Optional JSON weight/metrics output path")
    p_train.set_defaults(func=cmd_train)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
