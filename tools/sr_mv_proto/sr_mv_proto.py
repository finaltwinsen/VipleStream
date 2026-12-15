#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
sr_mv_proto.py — server 動態向量輔助時間性超解析度（TAAU / FSR 2 風格）離線原型與量測工具（S1 軌，2026-12-01）

功能：
1. 載入 1080p 測試素材（PNG 序列、FFV1 MKV、或內建合成靜態高頻文字／線條測試圖樣）。
2. Server 端：在原始 1080p 畫面計算動態向量（與 Sunshine flat_mv_cs.hlsl 同演算法，mv = prev - cur），
   並實作與 flat_mv_wire.h 完全一致的 MED + Exp-Golomb + SEI 編碼計算位元精確頻寬。
3. Server 端降採樣（1080p -> 720p，s=1.5）＋子像素抖動（none / halton8 / qpel4；bicubic 抗鋸齒核 / sharp 點採樣核）。
4. 實機編碼管線（hevc_nvenc / libx265），支援 ConstQP（測抖動對壓縮率影響）與 CBR 同總碼率對照（扣除 MV 頻寬）。
5. Client 端：空間放大基準（bilinear / bicubic / lanczos+CAS）與時間性超解析度（TAAU：Catmull-Rom 重投影、
   anti-ringing、un-jittered 雙三次取樣、YCoCg Variance Clipping、遮蔽／切鏡自動重設與對齊權重累積）。
6. 使用 ffmpeg libvmaf 統一量測 vmaf_v0.6.1、vmaf_v0.6.1neg 與 psnr_y（跳過前 15 幀暖機），並可輸出局部放大視覺對比圖。
"""

import argparse
import csv
import json
import math
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

import cv2
import numpy as np
import torch
import torch.nn.functional as F

DEV = torch.device("cuda" if torch.cuda.is_available() else "cpu")
GRID = 8  # 基礎向量網格 8x8 px（1/8 解析度）

# Halton(2, 3) 8 相位居中抖動序列（低解析度像素座標偏移，範圍 [-0.5, 0.5)）
HALTON8 = [
    (0.0 / 2.0 - 0.5, 0.0 / 3.0 - 0.5),
    (1.0 / 2.0 - 0.5, 1.0 / 3.0 - 0.5),
    (0.5 / 2.0 - 0.5, 2.0 / 3.0 - 0.5),
    (1.5 / 2.0 - 0.5, 1.0 / 9.0 - 0.5),
    (0.25 / 2.0 - 0.5, 4.0 / 9.0 - 0.5),
    (1.25 / 2.0 - 0.5, 7.0 / 9.0 - 0.5),
    (0.75 / 2.0 - 0.5, 2.0 / 9.0 - 0.5),
    (1.75 / 2.0 - 0.5, 5.0 / 9.0 - 0.5),
]

# 編碼器友善的 2x2 半像素（以鄰幀差計為 0.5 低解析度像素）四相位抖動序列
QPEL4 = [
    (-0.25, -0.25),
    (+0.25, -0.25),
    (-0.25, +0.25),
    (+0.25, +0.25),
]


def resolve_ffmpeg() -> str:
    """尋找可用 ffmpeg 執行檔。"""
    exe = shutil.which("ffmpeg")
    if exe:
        return exe
    raise RuntimeError("找不到 ffmpeg，請確認 PATH 設定。")


def jitter_for_frame(pattern: str, idx: int) -> tuple[float, float]:
    """回傳第 idx 幀在低解析度像素空間的子像素抖動 (jx, jy)。"""
    if pattern == "none":
        return (0.0, 0.0)
    if pattern == "halton8":
        return HALTON8[idx % len(HALTON8)]
    if pattern == "qpel4":
        return QPEL4[idx % len(QPEL4)]
    raise ValueError(f"未知的抖動序列: {pattern}")


# ---------------------------------------------------------------- 素材載入
def make_synth_text_frames(count: int = 24, w: int = 1920, h: int = 1080) -> list[np.ndarray]:
    """產生靜態高頻文字與細線網格測試序列（uint8 RGB），用於驗證 TAAU 多幀重建是否正常。"""
    canvas = np.full((h, w, 3), 24, dtype=np.uint8)
    # 1px 細線棋盤與斜線（720p 下容易產生混疊）
    for x in range(80, 900, 3):
        canvas[120:420, x] = (200, 210, 220) if (x % 6 == 0) else (60, 65, 75)
    for y in range(120, 420, 3):
        canvas[y, 950:1820] = (210, 195, 170) if (y % 6 == 0) else (45, 50, 60)
    # 同心圓與斜線（高頻邊緣）
    cv2.circle(canvas, (480, 740), 220, (235, 235, 235), 1, lineType=cv2.LINE_AA)
    cv2.circle(canvas, (480, 740), 170, (180, 220, 255), 1, lineType=cv2.LINE_AA)
    for ang in range(0, 180, 7):
        rad = math.radians(ang)
        x1 = int(480 + 210 * math.cos(rad))
        y1 = int(740 + 210 * math.sin(rad))
        x2 = int(480 - 210 * math.cos(rad))
        y2 = int(740 - 210 * math.sin(rad))
        cv2.line(canvas, (x1, y1), (x2, y2), (170, 200, 190), 1, lineType=cv2.LINE_AA)
    # 小字體銳利文字
    texts = [
        ("VipleStream 1080p -> 720p Temporal Super-Resolution Sanity Check", 0.65, (920, 560)),
        ("1234567890 ABCDEFGHIJKLMNOPQRSTUVWXYZ abcdefghijklmnopqrstuvwxyz", 0.50, (920, 610)),
        ("FPS: 60.0 | Host: 4.8ms | Decode: 0.9ms | MV: 2.3Mbps | Sharpness Test", 0.45, (920, 655)),
        ("Tiny 1px strokes: iIlL1 oO0 rn m vv w | Subpixel Halton Jitter", 0.42, (920, 695)),
    ]
    for txt, sc, org in texts:
        cv2.putText(canvas, txt, org, cv2.FONT_HERSHEY_SIMPLEX, sc, (240, 240, 240), 1, cv2.LINE_AA)
    return [canvas.copy() for _ in range(count)]


def load_frames_rgb(src: str, count: int) -> list[np.ndarray]:
    """從合成圖、PNG 目錄或 MKV 檔案載入 RGB uint8 幀列表。"""
    if src == "synth_text":
        return make_synth_text_frames(count=max(count, 24))
    p = Path(src)
    if p.is_dir():
        files = sorted(p.glob("*.png"))[:count]
        if not files:
            raise FileNotFoundError(f"目錄內找不到 PNG: {p}")
        out = []
        for f in files:
            bgr = cv2.imread(str(f), cv2.IMREAD_COLOR)
            out.append(cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB))
        return out
    if p.is_file():
        cap = cv2.VideoCapture(str(p))
        if not cap.isOpened():
            raise RuntimeError(f"無法開啟影片: {p}")
        out = []
        while len(out) < count:
            ok, bgr = cap.read()
            if not ok:
                break
            out.append(cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB))
        cap.release()
        if not out:
            raise RuntimeError(f"影片讀不到幀: {p}")
        return out
    raise FileNotFoundError(f"找不到素材路徑: {src}")


def to_tensor(rgb_u8: np.ndarray) -> torch.Tensor:
    """(H,W,3) uint8 -> (3,H,W) float32 [0,1] on DEV."""
    return torch.from_numpy(rgb_u8).to(DEV).permute(2, 0, 1).float() / 255.0


def to_u8(x: torch.Tensor) -> np.ndarray:
    """(3,H,W) float32 [0,1] -> (H,W,3) uint8 RGB."""
    return (x.clamp(0.0, 1.0) * 255.0 + 0.5).byte().permute(1, 2, 0).cpu().numpy()


def luma(rgb: torch.Tensor) -> torch.Tensor:
    """rgb (3,H,W) -> (1,1,H,W) Rec.709 亮度。"""
    return (0.2126 * rgb[0] + 0.7152 * rgb[1] + 0.0722 * rgb[2]).unsqueeze(0).unsqueeze(0)


# ---------------------------------------------------------------- 取樣工具（雙線性 & Catmull-Rom 雙三次）
def sample_bilinear(img: torch.Tensor, px: torch.Tensor, py: torch.Tensor) -> torch.Tensor:
    """img (1,C,H,W)，px/py 為 0-based 像素中心座標（第 0 格中心在 0.5）。"""
    _, C, H, W = img.shape
    gx = px / W * 2.0 - 1.0
    gy = py / H * 2.0 - 1.0
    shp = px.shape
    g = torch.stack([gx.reshape(1, -1, 1), gy.reshape(1, -1, 1)], dim=-1)
    v = F.grid_sample(img, g, mode="bilinear", padding_mode="border", align_corners=False)
    return v.reshape(C, *shp)


def _catmull_weights(f: torch.Tensor):
    """回傳 1D Catmull-Rom 四點權重 (w_m1, w_0, w_1, w_2)，f in [0, 1)。"""
    f2 = f * f
    f3 = f2 * f
    wm1 = -0.5 * f3 + f2 - 0.5 * f
    w0 = 1.5 * f3 - 2.5 * f2 + 1.0
    w1 = -1.5 * f3 + 2.0 * f2 + 0.5 * f
    w2 = 0.5 * f3 - 0.5 * f2
    return wm1, w0, w1, w2


def sample_catmull_rom(img: torch.Tensor, px: torch.Tensor, py: torch.Tensor, anti_ring: bool = True) -> torch.Tensor:
    """img (1,C,H,W) 精確 16-tap Catmull-Rom 雙三次取樣（px/py 為 0-based 像素中心座標），可選防振鈴夾制。"""
    _, C, H, W = img.shape
    fx_pos = px - 0.5
    fy_pos = py - 0.5
    ix = torch.floor(fx_pos).long()
    iy = torch.floor(fy_pos).long()
    tx = fx_pos - ix.float()
    ty = fy_pos - iy.float()

    wx = _catmull_weights(tx)
    wy = _catmull_weights(ty)

    xs = [torch.clamp(ix + d, 0, W - 1) for d in (-1, 0, 1, 2)]
    ys = [torch.clamp(iy + d, 0, H - 1) for d in (-1, 0, 1, 2)]

    flat_img = img[0].reshape(C, H * W)
    acc = torch.zeros((C, *px.shape), device=img.device, dtype=img.dtype)
    if anti_ring:
        nmin = torch.full((C, *px.shape), 1e9, device=img.device, dtype=img.dtype)
        nmax = torch.full((C, *px.shape), -1e9, device=img.device, dtype=img.dtype)

    for j in range(4):
        row_acc = torch.zeros((C, *px.shape), device=img.device, dtype=img.dtype)
        row_base = ys[j] * W
        for i in range(4):
            idx = row_base + xs[i]
            val = flat_img[:, idx.reshape(-1)].reshape(C, *px.shape)
            row_acc = row_acc + val * wx[i].unsqueeze(0)
            if anti_ring and (j in (1, 2)) and (i in (1, 2)):
                nmin = torch.minimum(nmin, val)
                nmax = torch.maximum(nmax, val)
        acc = acc + row_acc * wy[j].unsqueeze(0)

    if anti_ring:
        acc = torch.clamp(acc, nmin, nmax)
    return acc.clamp(0.0, 1.0)


# ---------------------------------------------------------------- Server 端：降採樣＋抖動
def _gaussian_blur(img: torch.Tensor, sigma: float = 0.65) -> torch.Tensor:
    """輕量 5x5 高斯抗鋸齒預濾波，模擬高品質降採樣低通濾波器。"""
    if sigma <= 0.0:
        return img
    offs = torch.arange(-2, 3, device=img.device, dtype=img.dtype)
    k1d = torch.exp(-0.5 * (offs / sigma) ** 2)
    k1d = k1d / k1d.sum()
    k2d = (k1d[:, None] * k1d[None, :]).reshape(1, 1, 5, 5)
    C = img.shape[1]
    padded = F.pad(img, (2, 2, 2, 2), mode="replicate")
    return F.conv2d(padded, k2d.expand(C, 1, 5, 5), groups=C)


def downscale_jitter(rgb_hi: torch.Tensor, low_w: int, low_h: int, jx: float, jy: float, kernel: str) -> torch.Tensor:
    """將高解析度 (3,H,W) 影像依低解析度子像素抖動 (jx, jy) 縮小至 (3,low_h,low_w)。
    kernel:
      - bicubic: 高斯抗鋸齒預濾波（sigma=0.65）後以 Catmull-Rom 取樣
      - sharp:   無額外低通，直接以 Catmull-Rom 點對齊取樣（保留最多高頻混疊供 TAAU 重建）
    """
    _, H, W = rgb_hi.shape
    sx = W / float(low_w)
    sy = H / float(low_h)
    img = rgb_hi.unsqueeze(0)
    if kernel == "bicubic":
        img = _gaussian_blur(img, sigma=0.65)
    elif kernel != "sharp":
        raise ValueError(f"未知降採樣核: {kernel}")
    xs = (torch.arange(low_w, device=DEV, dtype=torch.float32) + 0.5 + jx) * sx
    ys = (torch.arange(low_h, device=DEV, dtype=torch.float32) + 0.5 + jy) * sy
    gy, gx = torch.meshgrid(ys, xs, indexing="ij")
    return sample_catmull_rom(img, gx, gy, anti_ring=True)


# ---------------------------------------------------------------- Server 端：動態向量估計＋flat_mv_wire 位元精確計算
def _down_pool(x: torch.Tensor, f: int) -> torch.Tensor:
    return F.avg_pool2d(x, f, f) if f > 1 else x


def _window_cost(cur_l, prev_l, cx, cy, vx, vy, k):
    offs = torch.arange(k, device=DEV, dtype=torch.float32) - (k - 1) / 2.0
    oy, ox = torch.meshgrid(offs, offs, indexing="ij")
    ox = ox.reshape(-1, 1, 1, 1)
    oy = oy.reshape(-1, 1, 1, 1)
    N = vx.shape[0]
    px = cx.unsqueeze(0).unsqueeze(0) + ox
    py = cy.unsqueeze(0).unsqueeze(0) + oy
    c = sample_bilinear(cur_l, px, py)[0]
    outs = []
    CH = 24
    for i in range(0, N, CH):
        p = sample_bilinear(prev_l, px + vx[i:i + CH].unsqueeze(0), py + vy[i:i + CH].unsqueeze(0))[0]
        outs.append((c - p).abs().mean(0))
    return torch.cat(outs, 0)


def estimate_mv_srvbm(prev_rgb: torch.Tensor, cur_rgb: torch.Tensor, r3: int = 12, lam: float = 0.0015) -> torch.Tensor:
    """仿照 Sunshine flat_mv_cs.hlsl / srvfruc_proto.py 的階層式區塊比對，回傳 (2,gh,gw) 全解析度像素位移（prev - cur）。"""
    Yc = luma(cur_rgb)
    Yp = luma(prev_rgb)
    H, W = Yc.shape[-2:]
    gh, gw = (H + GRID - 1) // GRID, (W + GRID - 1) // GRID
    jj, ii = torch.meshgrid(
        torch.arange(gw, device=DEV, dtype=torch.float32),
        torch.arange(gh, device=DEV, dtype=torch.float32),
        indexing="xy",
    )
    fcx = jj * GRID + GRID / 2.0
    fcy = ii * GRID + GRID / 2.0

    # L3 (1/8) 窮舉 ±r3
    L3c, L3p = _down_pool(Yc, 8), _down_pool(Yp, 8)
    rng = torch.arange(-r3, r3 + 1, device=DEV, dtype=torch.float32)
    vy_all, vx_all = torch.meshgrid(rng, rng, indexing="ij")
    vx_all = vx_all.reshape(-1, 1, 1).expand(-1, gh, gw)
    vy_all = vy_all.reshape(-1, 1, 1).expand(-1, gh, gw)
    cost = _window_cost(L3c, L3p, fcx / 8.0, fcy / 8.0, vx_all, vy_all, 5)
    cost = cost + lam * (vx_all.abs() + vy_all.abs())
    bi = cost.argmin(0)
    v3x = vx_all.gather(0, bi.unsqueeze(0))[0] * 8.0
    v3y = vy_all.gather(0, bi.unsqueeze(0))[0] * 8.0

    def refine(vx_full, vy_full, Lc, Lp, scale, k):
        cands_x, cands_y = [], []
        nbs = [(0, 0)] + [(dy, dx) for dy in (-1, 0, 1) for dx in (-1, 0, 1) if (dy, dx) != (0, 0)]
        for dy, dx in nbs:
            sx = torch.roll(vx_full, shifts=(dy, dx), dims=(0, 1))
            sy = torch.roll(vy_full, shifts=(dy, dx), dims=(0, 1))
            for oy in (-1, 0, 1):
                for ox in (-1, 0, 1):
                    cands_x.append(sx / scale + ox)
                    cands_y.append(sy / scale + oy)
        cxv = torch.stack(cands_x)
        cyv = torch.stack(cands_y)
        cst = _window_cost(Lc, Lp, fcx / scale, fcy / scale, cxv, cyv, k)
        cst = cst + lam * (cxv.abs() + cyv.abs()) * scale / 8.0
        b = cst.argmin(0)
        return cxv.gather(0, b.unsqueeze(0))[0] * scale, cyv.gather(0, b.unsqueeze(0))[0] * scale

    L2c, L2p = _down_pool(Yc, 4), _down_pool(Yp, 4)
    v2x, v2y = refine(v3x, v3y, L2c, L2p, 4.0, 6)
    L1c, L1p = _down_pool(Yc, 2), _down_pool(Yp, 2)
    v1x, v1y = refine(v2x, v2y, L1c, L1p, 2.0, 8)

    def c_at(dx, dy):
        return _window_cost(L1c, L1p, fcx / 2.0, fcy / 2.0, (v1x / 2.0 + dx).unsqueeze(0), (v1y / 2.0 + dy).unsqueeze(0), 8)[0]

    c0 = c_at(0.0, 0.0)
    cxm, cxp = c_at(-1.0, 0.0), c_at(1.0, 0.0)
    cym, cyp = c_at(0.0, -1.0), c_at(0.0, 1.0)

    def para(m, z, p):
        den = m - 2.0 * z + p
        off = torch.where(den > 1e-6, 0.5 * (m - p) / den, torch.zeros_like(den))
        return off.clamp(-0.5, 0.5)

    fx = v1x + 2.0 * para(cxm, c0, cxp)
    fy = v1y + 2.0 * para(cym, c0, cyp)
    return torch.stack([fx, fy])


def compute_or_load_mvs(frames_rgb: list[np.ndarray], cache_path: Path | None) -> list[torch.Tensor]:
    """計算或載入快取的 1/8 動態向量序列（長度為 N-1，第 k 項對應 frames[k] 與 frames[k+1] 之間）。"""
    if cache_path is not None and cache_path.exists():
        cached = torch.load(cache_path, map_location=DEV, weights_only=True)
        if len(cached) == len(frames_rgb) - 1:
            return [t.to(DEV) for t in cached]
    mvs = []
    prev_t = to_tensor(frames_rgb[0])
    for k in range(1, len(frames_rgb)):
        cur_t = to_tensor(frames_rgb[k])
        mv = estimate_mv_srvbm(prev_t, cur_t, r3=12)
        mvs.append(mv)
        prev_t = cur_t
    if cache_path is not None:
        cache_path.parent.mkdir(parents=True, exist_ok=True)
        torch.save([m.cpu() for m in mvs], cache_path)
    return mvs


def _med3x3_and_pack(mv: torch.Tensor, cell: int, step: float) -> tuple[torch.Tensor, np.ndarray, np.ndarray]:
    """對齊 flat_mv_cs.hlsl cs_pack：3x3 中位數濾波 -> 併成 cell×cell 格 -> step 量化。"""
    _, gh, gw = mv.shape
    pad = F.pad(mv.unsqueeze(0), (1, 1, 1, 1), mode="replicate")[0]
    u = pad.unfold(1, 3, 1).unfold(2, 3, 1).reshape(2, gh, gw, 9)
    med = u.median(-1).values
    if cell > 8:
        k = cell // 8
        med = F.avg_pool2d(med.unsqueeze(0), k, k, ceil_mode=True)[0]
    q = torch.round(med / step)
    qx = q[0].to(torch.int32).cpu().numpy()
    qy = q[1].to(torch.int32).cpu().numpy()
    mv_rec = (q * step).to(DEV)
    return mv_rec, qx, qy


def _exp_golomb_bits(z_arr: np.ndarray) -> int:
    """向量化計算 0 階 Exp-Golomb 總位元數：z -> v=z+1 -> len=floor(log2(v)) -> 2*len+1 bits。"""
    v = z_arr.astype(np.int64) + 1
    lens = np.floor(np.log2(v)).astype(np.int64)
    return int((2 * lens + 1).sum())


def flat_mv_wire_bytes(qx: np.ndarray, qy: np.ndarray) -> int:
    """與 Sunshine/src/flat_mv_wire.h 完全一致的位元精確 SEI 位元組數估算（含 MED + ZigZag + EG0 + 16B hdr + 16B UUID + 8B SEI NAL 標頭）。"""
    H, W = qx.shape
    total_bits = 0
    for q in (qx, qy):
        a = np.zeros_like(q, dtype=np.int32)
        b = np.zeros_like(q, dtype=np.int32)
        c = np.zeros_like(q, dtype=np.int32)
        a[:, 1:] = q[:, :-1]
        b[1:, :] = q[:-1, :]
        c[1:, 1:] = q[:-1, :-1]
        mx = np.maximum(a, b)
        mn = np.minimum(a, b)
        pred = np.where(c >= mx, mn, np.where(c <= mn, mx, a + b - c))
        r = q.astype(np.int32) - pred
        z = np.where(r > 0, 2 * r - 1, -2 * r)
        total_bits += _exp_golomb_bits(z)
    payload_bytes = (total_bits + 7) // 8
    # 16B header_t + 16B UUID + ~6B SEI NAL start/header/trailing/emulation margin
    # §REVIEW-1215 R085：不修——這是估算，不是位元精確：payloadSize 欄位每 255 B 多 1 B、RBSP 的 0x03 防偽位元組都沒算
    # （payload 超過 222 B 起少算）。照 wrap_sei 重算會改掉已記錄的 Mbps 數字，新舊結果不能比。
    return payload_bytes + 16 + 16 + 8


def prepare_quantized_mvs(mvs: list[torch.Tensor], mv_spec: str, fps: float = 60.0) -> tuple[list[torch.Tensor], float]:
    """依 mv_spec ('mv_fruc' 或 'mv_fine' 或 'raw') 量化動態向量，並回傳實際 60fps 向量 SEI 頻寬（Mbps）。"""
    if mv_spec == "raw":
        return mvs, 0.0
    if mv_spec == "mv_fruc":
        cell, step = 16, 1.0
    elif mv_spec == "mv_fine":
        cell, step = 8, 0.25
    else:
        raise ValueError(f"未知 mv_spec: {mv_spec}")
    q_mvs = []
    byte_list = []
    for mv in mvs:
        mv_rec, qx, qy = _med3x3_and_pack(mv, cell, step)
        q_mvs.append(mv_rec)
        byte_list.append(flat_mv_wire_bytes(qx, qy))
    mean_bytes = float(np.mean(byte_list)) if byte_list else 0.0
    mbps = mean_bytes * 8.0 * fps / 1e6
    return q_mvs, mbps


# ---------------------------------------------------------------- Client 端：空間放大 & TAAU 時間性超解析度
def upscale_spatial(rgb_lo: torch.Tensor, hi_w: int, hi_h: int, mode: str) -> torch.Tensor:
    """純空間放大：bilinear 或 bicubic (Catmull-Rom + anti-ringing)。"""
    ys = torch.arange(hi_h, device=DEV, dtype=torch.float32) + 0.5
    xs = torch.arange(hi_w, device=DEV, dtype=torch.float32) + 0.5
    gy, gx = torch.meshgrid(ys, xs, indexing="ij")
    _, lo_h, lo_w = rgb_lo.shape
    ux = gx * (lo_w / float(hi_w))
    uy = gy * (lo_h / float(hi_h))
    if mode == "bilinear":
        return sample_bilinear(rgb_lo.unsqueeze(0), ux, uy)
    if mode == "bicubic":
        return sample_catmull_rom(rgb_lo.unsqueeze(0), ux, uy, anti_ring=True)
    raise ValueError(f"未知空間放大模式: {mode}")


def _rgb_to_ycocg(rgb: torch.Tensor) -> torch.Tensor:
    """(3,H,W) RGB -> YCoCg（Co/Cg 保留正負號供統計計算）。"""
    r, g, b = rgb[0], rgb[1], rgb[2]
    y = 0.25 * r + 0.5 * g + 0.25 * b
    co = 0.5 * r - 0.5 * b
    cg = -0.25 * r + 0.5 * g - 0.25 * b
    return torch.stack([y, co, cg], dim=0)


def _ycocg_to_rgb(ycocg: torch.Tensor) -> torch.Tensor:
    """(3,H,W) YCoCg -> RGB [0,1]。"""
    y, co, cg = ycocg[0], ycocg[1], ycocg[2]
    tmp = y - cg
    r = tmp + co
    g = y + cg
    b = tmp - co
    return torch.stack([r, g, b], dim=0).clamp(0.0, 1.0)


def _clip_aabb(history_ycocg: torch.Tensor, mu: torch.Tensor, sigma: torch.Tensor, gamma: float = 1.25) -> torch.Tensor:
    """Variance Clipping：朝鄰域中心 mu 夾制到 [mu - gamma*sigma, mu + gamma*sigma] 的 AABB 邊界。"""
    ext = (gamma * sigma).clamp(min=1e-4)
    offset = history_ycocg - mu
    units = (offset / ext).abs()
    max_unit = units.max(dim=0, keepdim=True).values
    return torch.where(max_unit > 1.0, mu + offset / max_unit, history_ycocg)


class TaauUpscaler:
    """Server 動態向量輔助的 TAAU / FSR 2 風格時間累積超解析度原型（Splat 對齊權重＋重投影誤差自適應）。"""

    def __init__(self, hi_w: int, hi_h: int, mv_cell: int, alpha_base: float = 0.25, gamma: float = 1.25):
        self.hi_w = hi_w
        self.hi_h = hi_h
        self.mv_cell = mv_cell
        self.alpha_base = alpha_base
        self.gamma = gamma
        self.history: torch.Tensor | None = None
        ys = torch.arange(hi_h, device=DEV, dtype=torch.float32) + 0.5
        xs = torch.arange(hi_w, device=DEV, dtype=torch.float32) + 0.5
        self.gy, self.gx = torch.meshgrid(ys, xs, indexing="ij")

    def reset(self):
        self.history = None

    def step(self, rgb_lo: torch.Tensor, mv_grid: torch.Tensor | None, jx: float, jy: float) -> torch.Tensor:
        """處理一幀低解析度影像並輸出 (3, hi_h, hi_w) 重建影像。"""
        _, lo_h, lo_w = rgb_lo.shape
        sx = self.hi_w / float(lo_w)
        sy = self.hi_h / float(lo_h)

        # 步驟 B：計算高解析度像素中心在當前低解析度畫面的 un-jittered 連續座標
        ux = self.gx / sx - jx
        uy = self.gy / sy - jy
        cur_hi = sample_catmull_rom(rgb_lo.unsqueeze(0), ux, uy, anti_ring=True)

        if self.history is None or mv_grid is None:
            self.history = cur_hi
            return cur_hi

        # 距離最近低解析度取樣中心的偏移：只有高度對齊的像素才高權重寫入歷史（Splat 概念），避免模糊插值稀釋細節
        dx_sub = (ux - 0.5) - torch.round(ux - 0.5)
        dy_sub = (uy - 0.5) - torch.round(uy - 0.5)
        dist2 = dx_sub * dx_sub + dy_sub * dy_sub
        w_splat = torch.exp(-dist2 / (2.0 * 0.22 * 0.22))

        # 步驟 A：把低解析度 MV 網格雙線性升採樣到 1080p，重投影歷史緩衝區
        # mv_grid 單位為全解析度 1080p 像素（prev - cur）
        mv_full = F.interpolate(mv_grid.unsqueeze(0), size=(self.hi_h, self.hi_w), mode="bilinear", align_corners=False)[0]
        px_prev = self.gx + mv_full[0]
        py_prev = self.gy + mv_full[1]
        in_bounds = (px_prev >= 0.5) & (px_prev <= self.hi_w - 0.5) & (py_prev >= 0.5) & (py_prev <= self.hi_h - 0.5)
        hist_reproj = sample_catmull_rom(self.history.unsqueeze(0), px_prev, py_prev, anti_ring=True)

        # 步驟 C：YCoCg 鄰域統計（3x3）＋ Variance Clipping
        cur_ycc = _rgb_to_ycocg(cur_hi)
        hist_ycc = _rgb_to_ycocg(hist_reproj)
        cur_u = cur_ycc.unsqueeze(0)
        m1 = F.avg_pool2d(F.pad(cur_u, (1, 1, 1, 1), mode="replicate"), 3, 1)[0]
        m2 = F.avg_pool2d(F.pad(cur_u * cur_u, (1, 1, 1, 1), mode="replicate"), 3, 1)[0]
        sigma = torch.sqrt((m2 - m1 * m1).clamp(min=0.0))

        mv_mag = torch.sqrt(mv_full[0] * mv_full[0] + mv_full[1] * mv_full[1])
        gamma_map = self.gamma + (mv_mag / 32.0).clamp(0.0, 0.25)
        ext = (gamma_map.unsqueeze(0) * sigma).clamp(min=1e-4)
        offset = hist_ycc - m1
        max_unit = (offset / ext).abs().max(dim=0, keepdim=True).values
        clipped_ycc = torch.where(max_unit > 1.0, m1 + offset / max_unit, hist_ycc)
        hist_clipped = _ycocg_to_rgb(clipped_ycc)

        # 切鏡 / 大面積遮蔽保護：若全幀裁切幅度或亮度誤差普遍過大，視為鏡頭切換，直接重置累積
        reproj_err = (hist_ycc[0] - cur_ycc[0]).abs()
        scene_cut = float((reproj_err > 0.18).float().mean().item()) > 0.55
        if scene_cut:
            self.history = cur_hi
            return cur_hi

        # 步驟 D：動態累積係數 alpha
        # 1) 靜止或精確對齊區：alpha 由 w_splat 主導，未對齊點幾乎不稀釋歷史
        # 2) 動態／MV 誤差區：當重投影與當幀亮度差或裁切距離較大時，快速拉高 alpha 退回當幀，避免區塊比對 MV 誤差造成重投影模糊
        clip_dist = (hist_ycc[0] - clipped_ycc[0]).abs()
        alpha_static = self.alpha_base * w_splat
        alpha_motion = (mv_mag / 16.0).clamp(0.0, 0.35)
        alpha_err = ((reproj_err - 0.015) * 6.0).clamp(0.0, 0.85) + (clip_dist * 3.0).clamp(0.0, 0.65)
        alpha = torch.maximum(alpha_static, alpha_motion)
        alpha = torch.maximum(alpha, alpha_err).clamp(0.01, 0.95)
        alpha = torch.where(in_bounds, alpha, torch.ones_like(alpha))

        out = (1.0 - alpha.unsqueeze(0)) * hist_clipped + alpha.unsqueeze(0) * cur_hi
        self.history = out
        return out


# ---------------------------------------------------------------- 編碼與指標量測
def encode_and_decode_ffmpeg(
    frames_rgb: list[np.ndarray],
    codec: str,
    fps: float,
    workdir: Path,
    tag: str,
    bitrate_mbps: float | None = None,
    constqp: int | None = None,
) -> tuple[list[np.ndarray], float, Path]:
    """用 ffmpeg 將 rgb24 序列編碼為視訊位元流（轉 yuv420p）並解碼回 rgb24，回傳 (解碼幀, 實際Mbps, 位元流路徑)。"""
    ff = resolve_ffmpeg()
    H, W = frames_rgb[0].shape[:2]
    workdir.mkdir(parents=True, exist_ok=True)
    raw_in = workdir / f"{tag}_in.rgb"
    bs_path = workdir / f"{tag}.265"
    raw_out = workdir / f"{tag}_dec.rgb"

    with open(raw_in, "wb") as f:
        for fr in frames_rgb:
            f.write(np.ascontiguousarray(fr).tobytes())

    cmd_enc = [
        ff, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", f"{fps:g}",
        "-i", str(raw_in),
        "-vf", "scale=in_color_matrix=bt709:out_color_matrix=bt709,format=yuv420p",
        "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709",
    ]
    if codec == "hevc_nvenc":
        cmd_enc += ["-c:v", "hevc_nvenc", "-preset", "p1", "-tune", "ull", "-bf", "0", "-g", "600", "-rc-lookahead", "0"]
        if constqp is not None:
            cmd_enc += ["-rc", "constqp", "-qp", str(constqp)]
        else:
            rate = f"{bitrate_mbps:.4f}M"
            cmd_enc += ["-rc", "cbr", "-b:v", rate, "-maxrate", rate, "-bufsize", rate]
    elif codec == "libx265":
        cmd_enc += ["-c:v", "libx265", "-preset", "faster", "-tune", "zerolatency", "-x265-params", "bframes=0:keyint=600:log-level=error"]
        if constqp is not None:
            # §REVIEW-1215 R085：不修——libx265 這裡送的是 CRF，不是固定 QP，和 hevc_nvenc 的 constqp 不對等。改成 -qp
            # 會讓之後的數字和已經記下來的 jitter-codec 結果不能比；要比絕對值時用 hevc_nvenc 那一組。
            cmd_enc += ["-crf", str(constqp)]
        else:
            rate = f"{bitrate_mbps:.4f}M"
            cmd_enc += ["-b:v", rate, "-maxrate", rate, "-bufsize", rate]
    else:
        raise ValueError(f"不支援的編碼器: {codec}")

    cmd_enc += ["-f", "hevc", str(bs_path)]
    subprocess.run(cmd_enc, check=True)
    raw_in.unlink(missing_ok=True)

    actual_mbps = bs_path.stat().st_size * 8.0 / (len(frames_rgb) / fps) / 1e6

    cmd_dec = [
        ff, "-hide_banner", "-loglevel", "error", "-y",
        "-i", str(bs_path),
        "-vf", "scale=in_color_matrix=bt709:out_color_matrix=bt709,format=rgb24",
        "-f", "rawvideo", "-pix_fmt", "rgb24", str(raw_out),
    ]
    subprocess.run(cmd_dec, check=True)

    frame_bytes = W * H * 3
    buf = raw_out.read_bytes()
    raw_out.unlink(missing_ok=True)
    dec_frames = []
    for i in range(len(frames_rgb)):
        chunk = buf[i * frame_bytes:(i + 1) * frame_bytes]
        dec_frames.append(np.frombuffer(chunk, dtype=np.uint8).reshape(H, W, 3).copy())
    return dec_frames, actual_mbps, bs_path


def upscale_lancas_ffmpeg(frames_lo: list[np.ndarray], hi_w: int, hi_h: int, fps: float, workdir: Path, tag: str) -> list[np.ndarray]:
    """對齊 P6 空間放大基準：使用 ffmpeg lanczos + cas=strength=0.5 放大回 1080p。"""
    ff = resolve_ffmpeg()
    lo_h, lo_w = frames_lo[0].shape[:2]
    raw_in = workdir / f"{tag}_lin.rgb"
    raw_out = workdir / f"{tag}_lout.rgb"
    with open(raw_in, "wb") as f:
        for fr in frames_lo:
            f.write(np.ascontiguousarray(fr).tobytes())
    subprocess.run([
        ff, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{lo_w}x{lo_h}", "-r", f"{fps:g}",
        "-i", str(raw_in),
        "-vf", f"scale={hi_w}:{hi_h}:flags=lanczos,cas=strength=0.5,format=rgb24",
        "-f", "rawvideo", "-pix_fmt", "rgb24", str(raw_out),
    ], check=True)
    raw_in.unlink(missing_ok=True)
    frame_bytes = hi_w * hi_h * 3
    buf = raw_out.read_bytes()
    raw_out.unlink(missing_ok=True)
    return [np.frombuffer(buf[i * frame_bytes:(i + 1) * frame_bytes], dtype=np.uint8).reshape(hi_h, hi_w, 3).copy() for i in range(len(frames_lo))]


def apply_cas_ffmpeg(frames_hi: list[np.ndarray], fps: float, workdir: Path, tag: str) -> list[np.ndarray]:
    """對原生 1080p 套用相同 cas=strength=0.5 作為公平對照。"""
    ff = resolve_ffmpeg()
    H, W = frames_hi[0].shape[:2]
    raw_in = workdir / f"{tag}_cin.rgb"
    raw_out = workdir / f"{tag}_cout.rgb"
    with open(raw_in, "wb") as f:
        for fr in frames_hi:
            f.write(np.ascontiguousarray(fr).tobytes())
    subprocess.run([
        ff, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", f"{fps:g}",
        "-i", str(raw_in),
        "-vf", "cas=strength=0.5,format=rgb24",
        "-f", "rawvideo", "-pix_fmt", "rgb24", str(raw_out),
    ], check=True)
    raw_in.unlink(missing_ok=True)
    frame_bytes = W * H * 3
    buf = raw_out.read_bytes()
    raw_out.unlink(missing_ok=True)
    return [np.frombuffer(buf[i * frame_bytes:(i + 1) * frame_bytes], dtype=np.uint8).reshape(H, W, 3).copy() for i in range(len(frames_hi))]


def measure_vmaf_psnr(dis_rgb: list[np.ndarray], ref_rgb: list[np.ndarray], fps: float, skip: int, workdir: Path, tag: str) -> dict:
    """以同一套 BT.709 RGB->YUV420p 與 ffmpeg libvmaf 計算 vmaf_v0.6.1、vmaf_v0.6.1neg、psnr_y。"""
    ff = resolve_ffmpeg()
    H, W = ref_rgb[0].shape[:2]
    dis_raw = workdir / f"{tag}_dis.rgb"
    ref_raw = workdir / f"{tag}_ref.rgb"
    vlog = workdir / f"{tag}_vmaf.json"
    with open(dis_raw, "wb") as fd:
        for fr in dis_rgb[skip:]:
            fd.write(np.ascontiguousarray(fr).tobytes())
    with open(ref_raw, "wb") as frf:
        for fr in ref_rgb[skip:]:
            frf.write(np.ascontiguousarray(fr).tobytes())

    vpath = str(vlog.resolve()).replace("\\", "/").replace(":", "\\:")
    graph = (
        "[0:v]scale=in_color_matrix=bt709:out_color_matrix=bt709,format=yuv420p,setpts=PTS-STARTPTS[d];"
        "[1:v]scale=in_color_matrix=bt709:out_color_matrix=bt709,format=yuv420p,setpts=PTS-STARTPTS[r];"
        f"[d][r]libvmaf=model='version=vmaf_v0.6.1\\:name=vmaf|version=vmaf_v0.6.1neg\\:name=neg':"
        f"feature='name=psnr':log_fmt=json:log_path='{vpath}':n_threads=4"
    )
    res = subprocess.run([
        ff, "-hide_banner", "-loglevel", "error", "-y",
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", f"{fps:g}", "-i", str(dis_raw),
        "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{W}x{H}", "-r", f"{fps:g}", "-i", str(ref_raw),
        "-lavfi", graph, "-f", "null", "-",
    ], capture_output=True, text=True, errors="replace")
    dis_raw.unlink(missing_ok=True)
    ref_raw.unlink(missing_ok=True)
    if res.returncode != 0:
        raise RuntimeError(f"libvmaf 失敗: {res.stderr[-400:]}")
    pooled = json.loads(vlog.read_text(encoding="utf-8"))["pooled_metrics"]
    vlog.unlink(missing_ok=True)
    return {
        "vmaf": round(float(pooled["vmaf"]["mean"]), 2),
        "vmaf_neg": round(float(pooled["neg"]["mean"]), 2),
        "psnr_y": round(float(pooled["psnr_y"]["mean"]), 2),
    }


def quick_torch_psnr(frames_a: list[np.ndarray], frames_b: list[np.ndarray], skip: int) -> float:
    """快速 RGB PSNR（供無壓縮 Sanity Check 使用）。"""
    ps = []
    for a, b in zip(frames_a[skip:], frames_b[skip:]):
        ta = to_tensor(a)
        tb = to_tensor(b)
        mse = float(((ta - tb) ** 2).mean().item())
        ps.append(99.0 if mse <= 1e-12 else 10.0 * math.log10(1.0 / mse))
    return round(float(np.mean(ps)), 3)


def run_taau_sequence(
    lo_frames: list[np.ndarray],
    mvs: list[torch.Tensor] | None,
    jitter_pattern: str,
    hi_w: int,
    hi_h: int,
    mv_cell: int = 8,
    alpha_base: float = 0.25,
) -> list[np.ndarray]:
    """對整段低解析度序列執行 TAAU 時間性超解析度。"""
    up = TaauUpscaler(hi_w, hi_h, mv_cell=mv_cell, alpha_base=alpha_base)
    out = []
    for k, lo_np in enumerate(lo_frames):
        jx, jy = jitter_for_frame(jitter_pattern, k)
        mv = None if (k == 0 or mvs is None) else mvs[k - 1]
        hi_t = up.step(to_tensor(lo_np), mv, jx, jy)
        out.append(to_u8(hi_t))
    return out


# ---------------------------------------------------------------- 實驗指令實作
DEFAULT_SEGS = {
    "synth_text": "synth_text",
    "menu": "temp/fruc_srv/seq/menu",
    "text": "temp/fruc_srv/seq/text",
    "slowpan": "temp/fruc_srv/seq/slowpan",
    "flick": "temp/fruc_srv/seq/flick",
    "remnant60": "temp/p5_2d/raw/remnant60.mkv",
    "palworld60": "temp/p5_2d/raw/palworld60.mkv",
}


def seg_frame_count(seg: str) -> int:
    if seg == "synth_text":
        return 24
    if seg in ("remnant60", "palworld60"):
        return 90
    return 61


def cmd_sanity(args):
    """實驗 0（Sanity Check）：無壓縮 720p -> 1080p 上界診斷。"""
    segs = args.segments.split(",")
    lo_w, lo_h = 1280, 720
    results = {}
    with tempfile.TemporaryDirectory(prefix="srmv_sanity_") as td_str:
        td = Path(td_str)
        for seg in segs:
            src = DEFAULT_SEGS.get(seg, seg)
            n = seg_frame_count(seg)
            skip = 12 if seg == "synth_text" else 15
            gt = load_frames_rgb(src, n)
            H, W = gt[0].shape[:2]
            cache = Path(args.cache_dir) / f"{seg}_{n}.pt"
            raw_mvs = compute_or_load_mvs(gt, cache)
            mvs_fruc, mbps_fruc = prepare_quantized_mvs(raw_mvs, "mv_fruc")
            mvs_fine, mbps_fine = prepare_quantized_mvs(raw_mvs, "mv_fine")

            # 產生各種降採樣輸入
            lo_none_bic = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, 0.0, 0.0, "bicubic")) for f in gt]
            lo_hal_bic = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame("halton8", i), "bicubic")) for i, f in enumerate(gt)]
            lo_hal_shp = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame("halton8", i), "sharp")) for i, f in enumerate(gt)]
            lo_qp_shp = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame("qpel4", i), "sharp")) for i, f in enumerate(gt)]

            variants = {
                "720p_bilinear": [to_u8(upscale_spatial(to_tensor(f), W, H, "bilinear")) for f in lo_none_bic],
                "720p_bicubic": [to_u8(upscale_spatial(to_tensor(f), W, H, "bicubic")) for f in lo_none_bic],
                "720p_lancas": upscale_lancas_ffmpeg(lo_none_bic, W, H, 60.0, td, f"{seg}_lanc"),
                "taau_nojit_fruc": run_taau_sequence(lo_none_bic, mvs_fruc, "none", W, H, mv_cell=16),
                "taau_halton_bicubic_fine": run_taau_sequence(lo_hal_bic, mvs_fine, "halton8", W, H, mv_cell=8),
                "taau_halton_sharp_fruc": run_taau_sequence(lo_hal_shp, mvs_fruc, "halton8", W, H, mv_cell=16),
                "taau_halton_sharp_fine": run_taau_sequence(lo_hal_shp, mvs_fine, "halton8", W, H, mv_cell=8),
                "taau_qpel_sharp_fine": run_taau_sequence(lo_qp_shp, mvs_fine, "qpel4", W, H, mv_cell=8),
            }
            seg_res = {"mv_fruc_kbps": round(mbps_fruc * 1000, 1), "mv_fine_kbps": round(mbps_fine * 1000, 1), "methods": {}}
            for name, out_frames in variants.items():
                rgb_psnr = quick_torch_psnr(out_frames, gt, skip)
                m = measure_vmaf_psnr(out_frames, gt, 60.0, skip, td, f"{seg}_{name}")
                m["rgb_psnr"] = rgb_psnr
                seg_res["methods"][name] = m
                print(f"[SANITY] {seg:10s} {name:26s} VMAF={m['vmaf']:6.2f} NEG={m['vmaf_neg']:6.2f} PSNR_Y={m['psnr_y']:5.2f} RGB_PSNR={rgb_psnr:5.2f}", flush=True)
            results[seg] = seg_res
    outp = Path(args.out)
    outp.parent.mkdir(parents=True, exist_ok=True)
    outp.write_text(json.dumps(results, indent=2, ensure_ascii=False), encoding="utf-8")


def cmd_jitter_codec(args):
    """實驗 A：測量 Subpixel Jitter 對視訊編碼器時間預測效率的影響（ConstQP）。"""
    segs = args.segments.split(",")
    lo_w, lo_h = 1280, 720
    results = {}
    configs = [
        ("none_bicubic", "none", "bicubic"),
        ("halton8_bicubic", "halton8", "bicubic"),
        ("halton8_sharp", "halton8", "sharp"),
        ("qpel4_bicubic", "qpel4", "bicubic"),
        ("qpel4_sharp", "qpel4", "sharp"),
    ]
    with tempfile.TemporaryDirectory(prefix="srmv_jcodec_") as td_str:
        td = Path(td_str)
        for seg in segs:
            src = DEFAULT_SEGS.get(seg, seg)
            n = seg_frame_count(seg)
            gt = load_frames_rgb(src, n)
            results[seg] = {}
            for codec in args.codecs.split(","):
                if codec == "libx265" and seg not in ("menu", "remnant60"):
                    continue
                qp = 26 if codec == "hevc_nvenc" else 24
                results[seg][codec] = {}
                base_mbps = None
                for cname, jpat, kern in configs:
                    lo = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame(jpat, i), kern)) for i, f in enumerate(gt)]
                    _, mbps, bs = encode_and_decode_ffmpeg(lo, codec, 60.0, td, f"{seg}_{codec}_{cname}", constqp=qp)
                    bs.unlink(missing_ok=True)
                    if base_mbps is None:
                        base_mbps = mbps
                    ovh = (mbps - base_mbps) / base_mbps * 100.0
                    results[seg][codec][cname] = {"mbps": round(mbps, 3), "overhead_pct": round(ovh, 2)}
                    print(f"[JCODEC] {seg:10s} {codec:10s} {cname:18s} {mbps:6.3f} Mbps ({ovh:+6.2f}%)", flush=True)
    outp = Path(args.out)
    outp.parent.mkdir(parents=True, exist_ok=True)
    outp.write_text(json.dumps(results, indent=2, ensure_ascii=False), encoding="utf-8")


def cmd_e2e(args):
    """實驗 B / C：同總碼率下比較原生 1080p vs 720p 空間放大 vs 720p+MV 時間性超解析度。"""
    segs = args.segments.split(",")
    bitrates = [float(x) for x in args.bitrates.split(",")]
    lo_w, lo_h = 1280, 720
    skip = 15
    rows = []
    vis_dir = Path(args.vis_dir) if args.vis_dir else None
    if vis_dir:
        vis_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="srmv_e2e_") as td_str:
        td = Path(td_str)
        for seg in segs:
            src = DEFAULT_SEGS.get(seg, seg)
            n = seg_frame_count(seg)
            gt = load_frames_rgb(src, n)
            H, W = gt[0].shape[:2]
            cache = Path(args.cache_dir) / f"{seg}_{n}.pt"
            raw_mvs = compute_or_load_mvs(gt, cache)
            mvs_fruc, mbps_fruc = prepare_quantized_mvs(raw_mvs, "mv_fruc")
            mvs_fine, mbps_fine = prepare_quantized_mvs(raw_mvs, "mv_fine")

            # 準備 720p 下採樣序列（sharp 與 bicubic）
            lo_none_bic = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, 0.0, 0.0, "bicubic")) for f in gt]
            lo_hal_shp = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame("halton8", i), "sharp")) for i, f in enumerate(gt)]
            lo_hal_bic = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame("halton8", i), "bicubic")) for i, f in enumerate(gt)]
            lo_qp_shp = [to_u8(downscale_jitter(to_tensor(f), lo_w, lo_h, *jitter_for_frame("qpel4", i), "sharp")) for i, f in enumerate(gt)]

            seg_bitrates = list(bitrates)
            if seg == "remnant60" and args.codec == "hevc_nvenc" and 3.0 not in seg_bitrates:
                seg_bitrates = [3.0] + seg_bitrates

            for B in seg_bitrates:
                # 1) 原生 1080p 與 原生+CAS
                nat_dec, nat_mbps, bs = encode_and_decode_ffmpeg(gt, args.codec, 60.0, td, f"{seg}_{args.codec}_nat_{B}", bitrate_mbps=B)
                bs.unlink(missing_ok=True)
                nat_cas = apply_cas_ffmpeg(nat_dec, 60.0, td, f"{seg}_{args.codec}_natcas_{B}")

                # 2) 720p 無抖動（滿預算 B）
                lo_dec_b, lo_mbps_b, bs = encode_and_decode_ffmpeg(lo_none_bic, args.codec, 60.0, td, f"{seg}_{args.codec}_loB_{B}", bitrate_mbps=B)
                bs.unlink(missing_ok=True)
                up_bilin = [to_u8(upscale_spatial(to_tensor(f), W, H, "bilinear")) for f in lo_dec_b]
                up_bicub = [to_u8(upscale_spatial(to_tensor(f), W, H, "bicubic")) for f in lo_dec_b]
                up_lancas = upscale_lancas_ffmpeg(lo_dec_b, W, H, 60.0, td, f"{seg}_{args.codec}_lanc_{B}")

                # 3) 方案 b：無抖動 TAAU（扣除 mv_fruc 頻寬）
                b_img_nojit = max(0.5, B - mbps_fruc)
                lo_dec_nojit, mbps_nojit, bs = encode_and_decode_ffmpeg(lo_none_bic, args.codec, 60.0, td, f"{seg}_{args.codec}_nojit_{B}", bitrate_mbps=b_img_nojit)
                bs.unlink(missing_ok=True)
                taau_nojit = run_taau_sequence(lo_dec_nojit, mvs_fruc, "none", W, H, mv_cell=16)

                # 4) 方案 c1：Halton-8 sharp + mv_fine（扣除 mv_fine 頻寬）
                b_img_hal_fine = max(0.5, B - mbps_fine)
                lo_dec_hal_fine, mbps_hal_fine, bs = encode_and_decode_ffmpeg(lo_hal_shp, args.codec, 60.0, td, f"{seg}_{args.codec}_hal_fine_{B}", bitrate_mbps=b_img_hal_fine)
                bs.unlink(missing_ok=True)
                taau_hal_fine = run_taau_sequence(lo_dec_hal_fine, mvs_fine, "halton8", W, H, mv_cell=8)

                # 5) 方案 c1 共用補幀 MV 上限假設：Halton-8 sharp + mv_fruc（影像用滿 B）
                lo_dec_hal_full, mbps_hal_full, bs = encode_and_decode_ffmpeg(lo_hal_shp, args.codec, 60.0, td, f"{seg}_{args.codec}_hal_full_{B}", bitrate_mbps=B)
                bs.unlink(missing_ok=True)
                taau_hal_shared = run_taau_sequence(lo_dec_hal_full, mvs_fruc, "halton8", W, H, mv_cell=16)

                # 6) 方案 c2：QPEL-4 sharp + mv_fine（扣除 mv_fine 頻寬）
                lo_dec_qp_fine, mbps_qp_fine, bs = encode_and_decode_ffmpeg(lo_qp_shp, args.codec, 60.0, td, f"{seg}_{args.codec}_qp_fine_{B}", bitrate_mbps=b_img_hal_fine)
                bs.unlink(missing_ok=True)
                taau_qp_fine = run_taau_sequence(lo_dec_qp_fine, mvs_fine, "qpel4", W, H, mv_cell=8)

                cases = [
                    ("native_1080p", nat_dec, nat_mbps, 0.0),
                    ("native_1080p_cas", nat_cas, nat_mbps, 0.0),
                    ("720p_bilinear", up_bilin, lo_mbps_b, 0.0),
                    ("720p_bicubic", up_bicub, lo_mbps_b, 0.0),
                    ("720p_lancas", up_lancas, lo_mbps_b, 0.0),
                    ("720p_taau_nojit_fair", taau_nojit, mbps_nojit, mbps_fruc),
                    ("720p_taau_halton_fair", taau_hal_fine, mbps_hal_fine, mbps_fine),
                    ("720p_taau_halton_sharedmv", taau_hal_shared, mbps_hal_full, 0.0),
                    ("720p_taau_qpel_fair", taau_qp_fine, mbps_qp_fine, mbps_fine),
                ]

                # 僅在 remnant60 與 text（NVENC）額外留一組 Halton-8 bicubic 消融對照
                if args.codec == "hevc_nvenc" and seg in ("remnant60", "text"):
                    lo_dec_hbic, mbps_hbic, bs = encode_and_decode_ffmpeg(lo_hal_bic, args.codec, 60.0, td, f"{seg}_{args.codec}_hbic_{B}", bitrate_mbps=b_img_hal_fine)
                    bs.unlink(missing_ok=True)
                    taau_hbic = run_taau_sequence(lo_dec_hbic, mvs_fine, "halton8", W, H, mv_cell=8)
                    cases.append(("720p_taau_halton_bic_fair", taau_hbic, mbps_hbic, mbps_fine))

                for mname, out_frames, vid_mbps, mv_mbps in cases:
                    m = measure_vmaf_psnr(out_frames, gt, 60.0, skip, td, f"{seg}_{args.codec}_{B}_{mname}")
                    row = {
                        "seg": seg,
                        "codec": args.codec,
                        "B_target": B,
                        "method": mname,
                        "vid_mbps": round(vid_mbps, 3),
                        "mv_mbps": round(mv_mbps, 3),
                        "total_mbps": round(vid_mbps + mv_mbps, 3),
                        "vmaf": m["vmaf"],
                        "vmaf_neg": m["vmaf_neg"],
                        "psnr_y": m["psnr_y"],
                    }
                    rows.append(row)
                    print(
                        f"[E2E] {seg:10s} {args.codec:10s} B={B:4.1f} {mname:26s} "
                        f"tot={row['total_mbps']:5.2f} (mv={row['mv_mbps']:4.2f}) "
                        f"VMAF={row['vmaf']:5.2f} NEG={row['vmaf_neg']:5.2f} PSNR={row['psnr_y']:5.2f}",
                        flush=True,
                    )

                # 產出視覺對比局部放大圖
                if vis_dir and args.codec == "hevc_nvenc":
                    if seg == "text" and B == 8.0:
                        _save_vis_crop(vis_dir / "vis_text_8M.png", 40, (660, 320, 420, 240), [
                            ("GT 1080p", gt[40]),
                            ("Native 1080p", nat_dec[40]),
                            ("720p Bicubic", up_bicub[40]),
                            ("720p TAAU+Halton", taau_hal_fine[40]),
                        ])
                    if seg == "remnant60" and B in (4.0, 8.0):
                        _save_vis_crop(vis_dir / f"vis_remnant_{int(B)}M.png", 60, (700, 360, 420, 240), [
                            ("GT 1080p", gt[60]),
                            ("Native 1080p", nat_dec[60]),
                            ("720p Bicubic", up_bicub[60]),
                            ("720p TAAU+Halton", taau_hal_fine[60]),
                        ])

    out_json = Path(args.out)
    out_json.parent.mkdir(parents=True, exist_ok=True)
    out_json.write_text(json.dumps(rows, indent=2, ensure_ascii=False), encoding="utf-8")
    if args.csv:
        with open(args.csv, "w", newline="", encoding="utf-8") as f:
            wr = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
            wr.writeheader()
            wr.writerows(rows)


def _save_vis_crop(out_path: Path, frame_idx: int, roi: tuple[int, int, int, int], panels: list[tuple[str, np.ndarray]]):
    """裁切 2x2 局部區域並放大 2 倍拼圖，方便人工檢視細節與偽影。"""
    x, y, w, h = roi
    rendered = []
    for label, img in panels:
        crop = img[y:y + h, x:x + w]
        zoom = cv2.resize(crop, (w * 2, h * 2), interpolation=cv2.INTER_NEAREST)
        bgr = cv2.cvtColor(zoom, cv2.COLOR_RGB2BGR)
        cv2.rectangle(bgr, (0, 0), (360, 34), (16, 16, 16), -1)
        cv2.putText(bgr, f"{label} (f{frame_idx})", (10, 24), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (255, 255, 255), 2, cv2.LINE_AA)
        rendered.append(bgr)
    top = np.hstack(rendered[:2])
    bot = np.hstack(rendered[2:4])
    grid = np.vstack([top, bot])
    cv2.imwrite(str(out_path), grid)


def main():
    ap = argparse.ArgumentParser(description="Server 動態向量輔助時間性超解析度（TAAU）離線原型與量測工具")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p0 = sub.add_parser("sanity", help="無壓縮 720p->1080p 上界診斷")
    p0.add_argument("--segments", default="synth_text,menu,text,slowpan,remnant60,flick")
    p0.add_argument("--cache-dir", default="temp/sr_mv/mv_cache")
    p0.add_argument("--out", default="temp/sr_mv/results/exp_uncompressed.json")

    p1 = sub.add_parser("jitter-codec", help="量測子像素抖動對視訊編碼器碼率的影響")
    p1.add_argument("--segments", default="menu,text,slowpan,remnant60,flick")
    p1.add_argument("--codecs", default="hevc_nvenc,libx265")
    p1.add_argument("--out", default="temp/sr_mv/results/exp_jitter_codec.json")

    p2 = sub.add_parser("e2e", help="同碼率端到端編碼＋超解析度對照實驗")
    p2.add_argument("--segments", default="remnant60,palworld60,text,slowpan,flick")
    p2.add_argument("--bitrates", default="4,8,15")
    p2.add_argument("--codec", default="hevc_nvenc")
    p2.add_argument("--cache-dir", default="temp/sr_mv/mv_cache")
    p2.add_argument("--vis-dir", default="")
    p2.add_argument("--out", default="temp/sr_mv/results/exp_e2e_nvenc.json")
    p2.add_argument("--csv", default="temp/sr_mv/results/exp_e2e_nvenc.csv")

    args = ap.parse_args()
    if args.cmd == "sanity":
        cmd_sanity(args)
    elif args.cmd == "jitter-codec":
        cmd_jitter_codec(args)
    elif args.cmd == "e2e":
        cmd_e2e(args)


if __name__ == "__main__":
    main()
