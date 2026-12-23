# -*- coding: utf-8 -*-
# 2026-12-05（§VR-SYNTH 離線模型）：不靠頭盔、不靠 GPU，核對「VR 半速補幀」這條路的數學。
#
# 做的事：
#   1. 用 numpy 算圖一個合成場景（無限遠的有紋理背景、有限距離的地板、幾個會動的球＝手與手把），兩眼各一張
#      （不對稱視角，和 Steam Frame 的量級相同），頭部可以轉動、平移。算出連續兩張串流幀（t−P、t）與「理想的中間格」
#      （t＋P/2 的場景，用第二張的頭部方向算圖——頭盔的重投影會把它從那個方向轉到顯示時的方向，所以補出來的那一格
#      應該長這樣；頭部位置用 t＋P/2 的，因為注視點分塊的場次 projection 不做位置補償）。
#   2. 照 xrvideo.cpp 的 shader 逐式重做一遍：1/8、1/16 灰階縮圖（kTilesDownBody）→ 兩層區塊比對（kFlowBody，
#      含頭部轉動的逐像素扣除）→ 挑向量（kSynthMvSelect）→ 往前推半格（kTilesSynthHead）。
#   3. 量補出來的那一格對理想中間格的誤差（PSNR、動的物體周圍的 PSNR、誤差超過門檻的像素比例），和「不補、重複顯示
#      第二張」比；每個情境再比幾種改法（--variants）。
#
# 這支只算全視野那一塊（分塊畫面的上排）；注視點那一塊用的是同一張位移場，只差取樣的來源。
# 變體：repeat＝不補、norot＝不扣頭部轉動（對照）、base＝2.0.430 的做法、new＝2026-12-05 採用的組合
# （§VR-SYNTH-EDGE＋TEMPORAL＋CLEAN）、gap-repeat／new-gap＝中間少一張（§VR-SYNTH-GAP）；其餘是試過沒採用的。
# 用法：python synth_model.py [--tile 1440] [--scenes all] [--variants repeat,base,new] [--dump <資料夾>] [--selftest]
# 需要 numpy；--dump 另外要 Pillow。
import argparse
import math
import os
import sys

import numpy as np

try:
    import cv2
except ImportError:  # 沒有 OpenCV 也能跑，只是慢
    cv2 = None

F32 = np.float32


# ---------- 小工具：四元數（x, y, z, w；OpenXR 座標：x 右、y 上、−z 前） ----------
def q_mul(a, b):
    ax, ay, az, aw = a
    bx, by, bz, bw = b
    return np.array([aw * bx + ax * bw + ay * bz - az * by,
                     aw * by - ax * bz + ay * bw + az * bx,
                     aw * bz + ax * by - ay * bx + az * bw,
                     aw * bw - ax * bx - ay * by - az * bz], dtype=np.float64)


def q_axis(axis, ang):
    s = math.sin(ang * 0.5)
    return np.array([axis[0] * s, axis[1] * s, axis[2] * s, math.cos(ang * 0.5)], dtype=np.float64)


def q_from_ypr(yaw, pitch, roll):
    # 先 yaw（繞 +y，往左轉為正）、再 pitch（繞 +x，抬頭為正）、再 roll（繞 −z 的反向＝繞 +z）
    return q_mul(q_mul(q_axis((0, 1, 0), yaw), q_axis((1, 0, 0), pitch)), q_axis((0, 0, 1), roll))


def q_rot(q, v):
    # v：(..., 3)
    x, y, z, w = q
    r = np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                  [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                  [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])
    return v @ r.T


def q_delta(prev, cur):
    # 同 XrVideo::synthPair：d＝q_prev⁻¹·q_cur，正規化成 w ≥ 0
    a = np.array([-prev[0], -prev[1], -prev[2], prev[3]])
    d = q_mul(a, cur)
    return -d if d[3] < 0 else d


# ---------- 取樣（GL 的雙線性、邊緣夾住；uv 是 0..1，texel 中心在 (i+0.5)/N） ----------
def tex(img, u, v):
    h, w = img.shape[:2]
    if cv2 is not None and np.ndim(u) == 2 and u.size > 4096:
        # 同樣的雙線性（邊緣夾住），大圖用 OpenCV 快很多；沒裝就走下面的 numpy
        return cv2.remap(img, np.clip(np.asarray(u, F32) * w - 0.5, 0.0, w - 1.0).astype(F32),
                         np.clip(np.asarray(v, F32) * h - 0.5, 0.0, h - 1.0).astype(F32), cv2.INTER_LINEAR,
                         borderMode=cv2.BORDER_REPLICATE)
    x = np.clip(u * w - 0.5, 0.0, w - 1.0)
    y = np.clip(v * h - 0.5, 0.0, h - 1.0)
    x0 = np.floor(x).astype(np.int32)
    y0 = np.floor(y).astype(np.int32)
    x1 = np.minimum(x0 + 1, w - 1)
    y1 = np.minimum(y0 + 1, h - 1)
    fx = (x - x0).astype(F32)
    fy = (y - y0).astype(F32)
    if img.ndim == 3:
        fx = fx[..., None]
        fy = fy[..., None]
    a = img[y0, x0] * (1 - fx) + img[y0, x1] * fx
    b = img[y1, x0] * (1 - fx) + img[y1, x1] * fx
    return a * (1 - fy) + b * fy


# ---------- 場景 ----------
class Fov:
    # 每眼的視角（度，取絕對值）：左、右、上、下。右眼左右對調
    def __init__(self, left=62.0, right=53.5, up=52.4, down=63.0):
        self.tl = [math.tan(math.radians(left)), math.tan(math.radians(right))]
        self.tr = [math.tan(math.radians(right)), math.tan(math.radians(left))]
        self.tu = math.tan(math.radians(up))
        self.td = math.tan(math.radians(down))
        self.tan_w = self.tl[0] + self.tr[0]
        self.tan_h = self.tu + self.td
        self.cx = [self.tl[0] / self.tan_w, self.tl[1] / self.tan_w]
        self.cy = self.tu / self.tan_h


def make_textures(seed=7):
    rng = np.random.default_rng(seed)

    def noise(h, w, scales):
        acc = np.zeros((h, w), F32)
        for s, amp in scales:
            small = rng.random((max(2, h // s), max(2, w // s))).astype(F32)
            yy = (np.arange(h) + 0.5) / h
            xx = (np.arange(w) + 0.5) / w
            acc += amp * tex(small, xx[None, :].repeat(h, 0), yy[:, None].repeat(w, 1))
        return acc

    # 背景：多尺度雜訊＋幾十個亮暗矩形（有邊緣、有平坦區，像室內場景）
    bh, bw = 1024, 2048
    bg = 0.25 + 0.5 * noise(bh, bw, [(128, 0.5), (32, 0.3), (8, 0.15), (2, 0.05)])
    for _ in range(140):
        x0 = int(rng.integers(0, bw - 40))
        y0 = int(rng.integers(0, bh - 40))
        ww = int(rng.integers(8, 120))
        hh = int(rng.integers(8, 90))
        bg[y0:y0 + hh, x0:x0 + ww] = 0.15 + 0.7 * rng.random()
    # 一塊細直條紋（重複圖樣：區塊比對最容易配錯的地方）
    bg[380:640, 900:1160] = 0.3 + 0.4 * ((np.arange(260)[None, :] // 6) % 2)
    floor = 0.2 + 0.5 * noise(512, 512, [(64, 0.5), (16, 0.3), (4, 0.2)])
    floor[(np.arange(512)[:, None] // 32 + np.arange(512)[None, :] // 32) % 2 == 0] *= 0.6
    ball = 0.25 + 0.5 * noise(128, 256, [(32, 0.5), (8, 0.3), (2, 0.2)])
    ball[(np.arange(128)[:, None] // 16 + np.arange(256)[None, :] // 16) % 2 == 0] += 0.25
    return {'bg': np.clip(bg, 0, 1).astype(F32), 'floor': np.clip(floor, 0, 1).astype(F32),
            'ball': np.clip(ball, 0, 1).astype(F32)}


class Scene:
    # head(t) → (位置, 四元數)；balls＝[(中心函式 c(t)→(3,), 半徑, 亮度偏移)]
    def __init__(self, name, head, balls, note=''):
        self.name = name
        self.head = head
        self.balls = balls
        self.note = note


def render_eye(scene, textures, fov, eye, t, size, head_pos, head_q, ipd=0.064):
    # 回傳這一眼的亮度（size×size）。head_pos／head_q＝算圖用的頭部姿態（可以和 scene.head(t) 不同：理想中間格
    # 用第二張的方向）
    w = h = size
    u = (np.arange(w, dtype=np.float64) + 0.5) / w
    v = (np.arange(h, dtype=np.float64) + 0.5) / h
    tx = (u[None, :] - fov.cx[eye]) * fov.tan_w
    ty = -(v[:, None] - fov.cy) * fov.tan_h
    d = np.stack([np.broadcast_to(tx, (h, w)), np.broadcast_to(ty, (h, w)), -np.ones((h, w))], axis=-1)
    d = q_rot(head_q, d)
    o = np.asarray(head_pos, dtype=np.float64) + q_rot(head_q, np.array([(-0.5 if eye == 0 else 0.5) * ipd, 0.0, 0.0]))
    dn = d / np.linalg.norm(d, axis=-1, keepdims=True)
    # 背景（無限遠）：經緯度貼圖
    lon = np.arctan2(dn[..., 0], -dn[..., 2])
    lat = np.arcsin(np.clip(dn[..., 1], -1, 1))
    img = tex(textures['bg'], (lon / (2 * math.pi) + 0.5).astype(F32), (0.5 - lat / math.pi).astype(F32)).astype(F32)
    depth = np.full((h, w), 1e9)
    # 地板 y＝−1.5
    with np.errstate(divide='ignore', invalid='ignore'):
        tf = (-1.5 - o[1]) / dn[..., 1]
    hit = (dn[..., 1] < -1e-4) & (tf > 0) & (tf < 30.0)
    px = o[0] + tf * dn[..., 0]
    pz = o[2] + tf * dn[..., 2]
    fl = tex(textures['floor'], np.mod(px * 0.125, 1.0).astype(F32), np.mod(pz * 0.125, 1.0).astype(F32))
    img = np.where(hit, fl, img)
    depth = np.where(hit, tf, depth)
    # 球
    for cfun, rad, bias in scene.balls:
        c = np.asarray(cfun(t), dtype=np.float64)
        oc = o - c
        b = dn @ oc
        cc = oc @ oc - rad * rad
        disc = b * b - cc
        ok = disc > 0
        tb = -b - np.sqrt(np.where(ok, disc, 0.0))
        ok &= (tb > 0) & (tb < depth)
        n = (o + tb[..., None] * dn - c) / rad
        bu = (np.arctan2(n[..., 0], n[..., 2]) / (2 * math.pi) + 0.5).astype(F32)
        bv = (0.5 - np.arcsin(np.clip(n[..., 1], -1, 1)) / math.pi).astype(F32)
        col = np.clip(tex(textures['ball'], bu, bv) + bias, 0, 1)
        img = np.where(ok, col, img)
        depth = np.where(ok, tb, depth)
    return img.astype(F32)


def render_sbs(scene, textures, fov, t, size, pose=None):
    pos, q = scene.head(t) if pose is None else pose
    return np.concatenate([render_eye(scene, textures, fov, e, t, size, pos, q) for e in (0, 1)], axis=1)


# ---------- shader 的重做 ----------
def box_down(img, f):
    h, w = img.shape
    return img.reshape(h // f, f, w // f, f).mean(axis=(1, 3)).astype(F32)


def frag_uv(w, h):
    u = ((np.arange(w, dtype=F32) + 0.5) / w)[None, :].repeat(h, 0)
    v = ((np.arange(h, dtype=F32) + 0.5) / h)[:, None].repeat(w, 1)
    return u, v


def head_g(u, v, sz, wvec, fov):
    # kFlowBody 的 g（分塊的上排：a＝1、沒有分段曲線 → slope＝1）。回傳這一層的格數
    right = u >= 0.5
    ex = np.where(right, u - 0.5, u) * 2.0
    cx = np.where(right, fov.cx[1], fov.cx[0])
    tx = (ex - cx) * fov.tan_w
    ty = -(v - fov.cy) * fov.tan_h
    wx, wy, wz = wvec
    dtx = wy * (1 + tx * tx) + wz * ty - wx * tx * ty
    dty = -wx * (1 + ty * ty) - wz * tx + wy * tx * ty
    return (-0.5 * dtx / fov.tan_w * sz[0]).astype(F32), (dty / fov.tan_h * sz[1]).astype(F32)


def flow_pass(cur, prev, init, radius, wvec, fov, zero_gate=0.13, edge=False, resid=0.0):
    # kFlowBody（灰階版）。回傳 (rx, ry)（UV 單位）與 best、czero
    h, w = cur.shape
    u, v = frag_uv(w, h)
    pxx, pxy = 1.0 / w, 1.0 / h
    xmin = np.where(u < 0.5, 0.0, 0.5) + 0.5 * pxx
    xmax = xmin + 0.5 - pxx
    gx, gy = head_g(u, v, (w, h), wvec, fov)
    c0 = []
    for j in (-1, 0, 1):
        for i in (-1, 0, 1):
            c0.append(tex(cur, np.clip(u + i * 1.5 * pxx, xmin, xmax), v + j * 1.5 * pxy))

    def cost(ox, oy):
        c = np.zeros((h, w), F32)
        n = 0
        for j in (-1, 0, 1):
            for i in (-1, 0, 1):
                c += np.abs(c0[n] - tex(prev, np.clip(u + (i * 1.5 + ox) * pxx, xmin, xmax), v + (j * 1.5 + oy) * pxy))
                n += 1
        return c

    czero = cost(gx, gy)
    search = czero > zero_gate
    if edge:
        # §VR-SYNTH-EDGE：扣掉頭部轉動之後，這一格在上一張裡的位置落在這一眼的影像外面（頭轉動時從邊緣進來的那一條）
        # ＝上一張沒有這塊內容，比對只會對到被夾住的邊緣像素、得到假的位移 → 這一格不估（位移 0）
        ex0 = np.where(u < 0.5, 0.0, 0.5)
        mx = np.minimum(np.abs(gx), 1.5) * pxx
        my = np.minimum(np.abs(gy), 1.5) * pxy
        rx_ = u + gx * pxx
        ry_ = v + gy * pxy
        search &= ~((rx_ < ex0 + mx) | (rx_ > ex0 + 0.5 - mx) | (ry_ < my) | (ry_ > 1.0 - my))
    ix = np.zeros((h, w), F32)
    iy = np.zeros((h, w), F32)
    if init is not None:
        fi = tex(init, u, v)
        ix = np.where(search, fi[..., 0] * w, 0).astype(F32)
        iy = np.where(search, fi[..., 1] * h, 0).astype(F32)
    best = czero.copy()
    bdx = np.zeros((h, w), F32)
    bdy = np.zeros((h, w), F32)
    for dy in range(-radius, radius + 1):
        for dx in range(-radius, radius + 1):
            ddx = ix + dx
            ddy = iy + dy
            c = cost(gx + ddx, gy + ddy) + 0.004 * np.hypot(ddx, ddy)
            m = search & (c < best)
            best = np.where(m, c, best)
            bdx = np.where(m, ddx, bdx)
            bdy = np.where(m, ddy, bdy)
    ok = search & (czero - best > 0.4 * czero + 0.08)
    if resid > 0:
        # §VR-SYNTH-RESID：最好的位置本身也要夠像（9 個取樣點的絕對差總和 ≤ resid）。被物體讓出來的背景在上一張裡是那個
        # 物體，「不動」的成本很大，隨便一個位置都能好過 40% 而過關，得到的是假的位移（物體後面拖一條亂掉的尾巴）
        ok &= best <= resid
    cxm = cost(gx + bdx - 1, gy + bdy)
    cxp = cost(gx + bdx + 1, gy + bdy)
    cym = cost(gx + bdx, gy + bdy - 1)
    cyp = cost(gx + bdx, gy + bdy + 1)
    bc = cost(gx + bdx, gy + bdy)
    denx = cxm - 2 * bc + cxp
    deny = cym - 2 * bc + cyp
    subx = np.where(denx > 1e-5, np.clip(0.5 * (cxm - cxp) / np.where(denx > 1e-5, denx, 1), -0.5, 0.5), 0)
    suby = np.where(deny > 1e-5, np.clip(0.5 * (cym - cyp) / np.where(deny > 1e-5, deny, 1), -0.5, 0.5), 0)
    rx = np.where(ok, bdx + subx, 0) * pxx
    ry = np.where(ok, bdy + suby, 0) * pxy
    return np.stack([rx, ry], axis=-1).astype(F32), best, czero, (gx, gy)


def estimate_flow(prev_y, cur_y, wvec, fov, edge=False, resid=0.0):
    # 1/8、1/16 灰階縮圖 → 兩層區塊比對。回傳 1/8 的位移場（SBS UV；上一張的位置 − 這一張的位置 − 頭部轉動）
    s_cur, s_prev = box_down(cur_y, 8), box_down(prev_y, 8)
    m_cur, m_prev = box_down(s_cur, 2), box_down(s_prev, 2)
    fc, _, _, _ = flow_pass(m_cur, m_prev, None, 6, wvec, fov, edge=edge, resid=resid)
    fl, best, czero, g = flow_pass(s_cur, s_prev, fc, 3, wvec, fov, edge=edge, resid=resid)
    return fl, best, czero, g


def flow_temporal(fl, g, fl_prev):
    # §VR-SYNTH-TEMPORAL：這一格的位移要和「同一塊內容在上一張的位移」差不多才採用。fl＝這一張對上一張估的（未過濾），
    # fl_prev＝上一張對上上張估的（未過濾，上一張的影像座標）；內容在上一張的位置＝uv＋頭部轉動 g＋位移。
    # 真的在動的東西連續兩張的位移相近；疊紋、被讓出來的背景這類配錯每一張都不一樣。代價：一個東西開始動的第一張不推
    h, w, _ = fl.shape
    u, v = frag_uv(w, h)
    ex0 = np.where(u < 0.5, 0.0, 0.5)
    pu = np.clip(u + g[0] / w + fl[..., 0], ex0 + 0.5 / w, ex0 + 0.5 - 0.5 / w)
    pv = v + g[1] / h + fl[..., 1]
    rp = tex(fl_prev, pu, pv)
    sz = np.array([w, h], F32)
    d = np.hypot(*((rp - fl) * sz).transpose(2, 0, 1))
    ln = np.hypot(*(fl * sz).transpose(2, 0, 1))
    keep = d <= 0.5 * ln + 1.0
    return (fl * keep[..., None]).astype(F32)


def flow_clean(fl):
    # §VR-SYNTH-CLEAN（kFlowCleanBody）：對每一格看同一眼的 8 個鄰格。
    #   1. 自己有位移、鄰格裡沒有任何一格往差不多的方向動（差距 ≤ 自己長度的一半＋半格）＝孤立的配錯 → 歸零。
    #   2. 自己沒有位移、8 個鄰格裡至少 6 格有而且彼此一致（最大與最小的差 ≤ 平均長度的一半＋半格）＝物體中間
    #      紋理太淡沒過門檻的洞 → 填平均。
    h, w, _ = fl.shape
    hw = w // 2
    px = np.array([w, h], F32)
    v = fl * px  # 格數
    out = v.copy()
    xs = np.arange(w)[None, :].repeat(h, 0)
    ys = np.arange(h)[:, None].repeat(w, 1)
    x0 = np.where(xs < hw, 0, hw)
    x1 = x0 + hw - 1
    nb = []
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            if dx == 0 and dy == 0:
                continue
            nb.append(v[np.clip(ys + dy, 0, h - 1), np.clip(xs + dx, x0, x1)])
    nb = np.stack(nb, axis=0)  # 8×h×w×2
    ln = np.hypot(v[..., 0], v[..., 1])
    nln = np.hypot(nb[..., 0], nb[..., 1])
    diff = np.hypot(nb[..., 0] - v[..., 0], nb[..., 1] - v[..., 1])
    support = (diff <= 0.5 * ln[None] + 0.5).sum(axis=0)
    moving = ln > 0.2
    out[moving & (support == 0)] = 0
    act = nln > 0.2
    nact = act.sum(axis=0)
    mean = (nb * act[..., None]).sum(axis=0) / np.maximum(nact, 1)[..., None]
    mlen = np.hypot(mean[..., 0], mean[..., 1])
    dev = np.where(act, np.hypot(nb[..., 0] - mean[None, ..., 0], nb[..., 1] - mean[None, ..., 1]), 0).max(axis=0)
    fill = (~moving) & (nact >= 6) & (dev <= 0.5 * mlen + 0.5)
    out[fill] = mean[fill]
    return (out / px).astype(F32)


def synth(cur_y, fl, k, cap_frac=0.0, occl=False, quiet=False, occl2=False, small_px=12.8):
    # kTilesSynthHead 的全視野那一塊：四點挑向量 → 往前推 k 格。small_px＝最大的位移不到這麼多像素時不挑最大的（§VR-SYNTH-LINE；
    # 0＝2.1.187 以前的做法，給對照用）。cap_frac＞0＝單格的外插距離封頂（每眼高度的比例）。
    # occl＝實驗（沒有採用）：取樣來源那一點的位移和這一點採用的位移差太多＝來源不是同一個東西（物體後緣露出來的
    # 背景被拉伸、或配錯）→ 位移縮到 0（顯示這一張原本的內容，不拉伸）
    h, w = cur_y.shape
    tile = w // 2
    u, v = frag_uv(w, h)
    right = u >= 0.5
    fh, fw = fl.shape[:2]
    fpx, fpy = 0.75 / fw, 0.75 / fh
    fmin = np.where(right, 0.5, 0.0) + fpx
    fmax = fmin + 0.5 - 2 * fpx
    tsz = np.array([w, h], F32)

    def flow_at(qu, qv):
        return tex(fl, np.clip(qu, fmin, fmax), qv)

    taps = [flow_at(u + i * fpx, v + j * fpy) for j in (-1, 1) for i in (-1, 1)]
    mv = sum(taps) * 0.25
    mvmax = np.zeros_like(mv)
    big = np.zeros((h, w), F32)
    for f in taps:
        d2 = (f * f).sum(-1)
        m = d2 > big
        big = np.where(m, d2, big)
        mvmax = np.where(m[..., None], f, mvmax)
    lmax = np.hypot(*(mvmax * tsz).transpose(2, 0, 1))
    edge = (lmax > 1.5 * np.hypot(*(mv * tsz).transpose(2, 0, 1)) + 1.0)
    small = (lmax <= small_px)[..., None]
    ms = flow_at(u + k * mvmax[..., 0], v + k * mvmax[..., 1])
    mc = flow_at(u, v)
    use_max = ((ms * ms).sum(-1) > 0.25 * big) | ((mc * mc).sum(-1) > 0.25 * big)
    mv = np.where(edge[..., None], np.where(use_max[..., None], np.where(small, mv, mvmax), np.where(small, mc, 0)), mv)
    dpx = k * mv * tsz
    if cap_frac > 0:
        ln = np.hypot(dpx[..., 0], dpx[..., 1])
        cap = cap_frac * h
        dpx = dpx * np.where(ln > cap, cap / np.maximum(ln, 1e-6), 1.0)[..., None]
    if occl:
        src = flow_at(u + dpx[..., 0] / w, v + dpx[..., 1] / h)
        dd = np.hypot(*((src - mv) * tsz).transpose(2, 0, 1))
        ml = np.hypot(*(mv * tsz).transpose(2, 0, 1))
        # 0＝一致、1＝完全不是同一個東西；中間線性過渡，避免邊界一條硬線
        bad = np.clip((dd - (0.35 * ml + 1.0)) / (0.35 * ml + 1.0), 0.0, 1.0)
        dpx = dpx * (1.0 - bad)[..., None]
    if occl2:
        # 實驗（沒有採用）：往回取樣的那一點、或這一點自己，至少有一個的位移和採用的 mv 一致才推。
        # 物體後緣（這一點在物體上、來源是背景）與前緣（來源在物體上）都保留；兩邊都不像＝位移只是從鄰格混進來的 → 不推
        src = flow_at(u + dpx[..., 0] / w, v + dpx[..., 1] / h)
        ml = np.hypot(*(mv * tsz).transpose(2, 0, 1))
        lim = 0.35 * ml + 1.0
        a_src = 1.0 - np.clip((np.hypot(*((src - mv) * tsz).transpose(2, 0, 1)) - lim) / lim, 0.0, 1.0)
        a_here = 1.0 - np.clip((np.hypot(*((mc - mv) * tsz).transpose(2, 0, 1)) - lim) / lim, 0.0, 1.0)
        dpx = dpx * np.maximum(a_src, a_here)[..., None]
    if quiet:
        # 實驗：來源那一點與這一點自己都幾乎不動（位移只是從鄰格平均進來的）→ 不推
        src = flow_at(u + dpx[..., 0] / w, v + dpx[..., 1] / h)
        q2 = np.maximum((src * src).sum(-1), (mc * mc).sum(-1))
        dpx = dpx * (q2 >= 0.25 * (mv * mv).sum(-1))[..., None]
    xs = (np.arange(w, dtype=F32) + 0.5)[None, :].repeat(h, 0)
    ys = (np.arange(h, dtype=F32) + 0.5)[:, None].repeat(w, 1)
    tx0 = np.where(right, tile, 0).astype(F32)
    spx = np.clip(xs - tx0 + dpx[..., 0], 0.5, tile - 0.5) + tx0
    spy = np.clip(ys + dpx[..., 1], 0.5, h - 0.5)
    return tex(cur_y, spx / w, spy / h).astype(F32), mv


# ---------- 量測 ----------
def psnr(a, b, mask=None):
    d = (a - b) ** 2
    mse = float(d[mask].mean()) if mask is not None else float(d.mean())
    return 99.0 if mse < 1e-10 else 10.0 * math.log10(1.0 / mse)


def measure(img, truth, cur):
    err = np.abs(img - truth)
    # 「該動的地方」＝理想中間格和第二張差很多的像素（放大 9 px 當鄰域）
    moved = np.abs(truth - cur) > 0.06
    m = moved.copy()
    for _ in range(9):
        m[1:] |= m[:-1]; m[:-1] |= m[1:]; m[:, 1:] |= m[:, :-1]; m[:, :-1] |= m[:, 1:]
    return {'psnr': psnr(img, truth), 'psnr_roi': psnr(img, truth, m) if m.any() else 99.0,
            'bad': 100.0 * float((err > 0.1).mean()), 'bad_static': 100.0 * float((err[~m] > 0.1).mean()) if (~m).any() else 0.0}


# ---------- 情境 ----------
def scenes(fps=72.0):
    P = 1.0 / fps
    still = lambda t: (np.zeros(3), q_from_ypr(0, 0, 0))

    def turning(yaw_dps, pitch_dps=0.0, roll_dps=0.0, vel=(0, 0, 0)):
        return lambda t: (np.asarray(vel, dtype=np.float64) * t,
                          q_from_ypr(math.radians(yaw_dps) * t, math.radians(pitch_dps) * t, math.radians(roll_dps) * t))

    hand = lambda vx, vy=0.0, z=-0.55, r=0.07, x0=0.0, y0=-0.1: (lambda t: (x0 + vx * t, y0 + vy * t, z), r, 0.15)
    out = [
        Scene('still-head_hand-1.5mps', still, [hand(1.5)], '頭不動、手 1.5 m/s'),
        Scene('still-head_hand-3mps', still, [hand(3.0, x0=-0.1)], '頭不動、手 3 m/s（揮拳）'),
        Scene('turn120_static', turning(120.0, 30.0), [], '頭 120°/s 轉、場景靜止（位移場應該是 0）'),
        Scene('turn120_hand-1.5mps', turning(120.0, 30.0), [hand(1.5)], '頭在轉、手在動'),
        Scene('turn200roll60_hand-3mps', turning(-200.0, 20.0, 60.0), [hand(3.0, x0=-0.1), hand(-2.0, 1.0, z=-0.7, x0=0.25, y0=-0.3)],
              '快速轉頭含歪頭、兩隻手'),
        Scene('walk0.6mps_static', turning(0.0, vel=(0.6, 0.0, 0.0)), [hand(0.0, z=-0.8, x0=0.1)], '頭平移 0.6 m/s、近物靜止（視差）'),
        Scene('turn120_two-hands-cross', turning(90.0), [hand(2.0, x0=-0.15, z=-0.5), hand(-2.0, x0=0.2, z=-0.65, y0=-0.05)],
              '兩隻手交錯（遮擋）'),
    ]
    # 加減速：手在 t＝0 前後反向（上一張到這一張往右、之後往左）＝外插一定過頭的情況
    rev = lambda t: ((0.02 + 2.5 * t if t <= 0 else 0.02 - 2.5 * t), -0.1, -0.55)
    out.append(Scene('still-head_hand-reverses', still, [(rev, 0.07, 0.15)], '手在這一張的時刻反向（外插的極限）'))
    return out, P


VARIANTS = {
    'repeat': dict(k=0.0),                         # 不補：重複顯示第二張
    'norot': dict(k=0.5, norot=True),              # 對照：不扣頭部轉動（回答「向量要不要因應時間扭曲」）
    'base': dict(k=0.5, small_px=0.0),             # 2.0.430 的做法（那時還沒有 §VR-SYNTH-LINE）
    'cap': dict(k=0.5, cap=0.011),                 # 外插距離封頂（不分塊那一支已有）
    'clean': dict(k=0.5, clean=True),              # §VR-SYNTH-CLEAN
    'occl': dict(k=0.5, occl=True),                # §VR-SYNTH-OCCL
    'clean+occl': dict(k=0.5, clean=True, occl=True),
    'edge': dict(k=0.5, edge=True),                # §VR-SYNTH-EDGE
    'edge+clean': dict(k=0.5, edge=True, clean=True),
    'edge+occl': dict(k=0.5, edge=True, occl=True),
    'edge+clean+occl': dict(k=0.5, edge=True, clean=True, occl=True),
    'edge+cap': dict(k=0.5, edge=True, cap=0.011),
    'edge+quiet': dict(k=0.5, edge=True, quiet=True),
    'edge+resid0.9': dict(k=0.5, edge=True, resid=0.9),
    'edge+resid0.6': dict(k=0.5, edge=True, resid=0.6),
    'edge+resid0.4': dict(k=0.5, edge=True, resid=0.4),
    'edge+temporal': dict(k=0.5, edge=True, temporal=True),
    'edge+resid0.6+temporal': dict(k=0.5, edge=True, resid=0.6, temporal=True),
    'edge+resid0.6+clean': dict(k=0.5, edge=True, resid=0.6, clean=True),
    'edge+resid0.6+temporal+clean': dict(k=0.5, edge=True, resid=0.6, temporal=True, clean=True),
    'edge+temporal+clean': dict(k=0.5, edge=True, temporal=True, clean=True),
    'edge+temporal+occl': dict(k=0.5, edge=True, temporal=True, occl=True),
    'edge+temporal+clean+occl': dict(k=0.5, edge=True, temporal=True, clean=True, occl=True),
    # §VR-SYNTH-GAP：中間少一張（上一張是 t−2P）。位移場跨兩個週期，往前推的還是半個週期 → k＝0.25
    'gap-repeat': dict(k=0.0, gap=True),
    'edge+clean+gap': dict(k=0.25, edge=True, clean=True, gap=True),
    'edge+clean+occl+gap': dict(k=0.25, edge=True, clean=True, occl=True, gap=True),
    'etc+occl2': dict(k=0.5, edge=True, temporal=True, clean=True, occl2=True),
    # 2026-12-05 採用的組合（xrvideo.cpp：kFlowBody 的 §VR-SYNTH-EDGE、kFlowFilterBody 的 §VR-SYNTH-TEMPORAL＋CLEAN）。
    # occl（來源那一點的位移不一致就不推）沒有採用：靜止區的錯誤少一半，但物體後緣不再往前（揮手的情境物體周圍
    # 的 PSNR 掉 0.7～0.9 dB）；occl2（來源或這一點有一個一致就推）幾乎沒有差別。
    'new': dict(k=0.5, edge=True, temporal=True, clean=True),
    'new-gap': dict(k=0.25, edge=True, temporal=True, clean=True, gap=True),
}


def run(args):
    fov = Fov()
    textures = make_textures()
    scs, P = scenes(args.fps)
    if args.scenes != 'all':
        want = set(args.scenes.split(','))
        scs = [s for s in scs if s.name in want]
    names = args.variants.split(',')
    rows = []
    for sc in scs:
        prev = render_sbs(sc, textures, fov, -P, args.tile)
        cur = render_sbs(sc, textures, fov, 0.0, args.tile)
        pos_mid, _ = sc.head(0.5 * P)
        _, q_cur = sc.head(0.0)
        truth = render_sbs(sc, textures, fov, 0.5 * P, args.tile, pose=(pos_mid, q_cur))
        _, q_prev = sc.head(-P)
        d = q_delta(q_prev, q_cur)
        wvec = (2 * d[0], 2 * d[1], 2 * d[2])
        cache = {}
        prev2 = None
        for name in names:
            v = VARIANTS[name]
            key = (bool(v.get('norot')), bool(v.get('clean')), bool(v.get('edge')), float(v.get('resid', 0.0)), bool(v.get('temporal')),
                   bool(v.get('gap')))
            if key not in cache:
                if key[5]:
                    if prev2 is None:
                        prev2 = render_sbs(sc, textures, fov, -2 * P, args.tile)
                        d2 = q_delta(sc.head(-2 * P)[1], q_prev)
                        wvec2 = (2 * d2[0], 2 * d2[1], 2 * d2[2])
                    dg = q_delta(sc.head(-2 * P)[1], q_cur)
                    fl, _, _, g = estimate_flow(prev2, cur, (2 * dg[0], 2 * dg[1], 2 * dg[2]), fov, edge=key[2], resid=key[3])
                    if key[4]:
                        # 上一組是 t−3P → t−2P（一個週期）；這一組跨兩個週期，上一組的位移乘 2 再比（temporalScale）
                        prev3 = render_sbs(sc, textures, fov, -3 * P, args.tile)
                        d3 = q_delta(sc.head(-3 * P)[1], sc.head(-2 * P)[1])
                        flp, _, _, _ = estimate_flow(prev3, prev2, (2 * d3[0], 2 * d3[1], 2 * d3[2]), fov, edge=key[2], resid=key[3])
                        fl = flow_temporal(fl, g, flp * 2.0)
                else:
                    fl, _, _, g = estimate_flow(prev, cur, (0, 0, 0) if key[0] else wvec, fov, edge=key[2], resid=key[3])
                if key[4] and not key[5]:
                    if prev2 is None:
                        prev2 = render_sbs(sc, textures, fov, -2 * P, args.tile)
                        d2 = q_delta(sc.head(-2 * P)[1], q_prev)
                        wvec2 = (2 * d2[0], 2 * d2[1], 2 * d2[2])
                    flp, _, _, _ = estimate_flow(prev2, prev, wvec2, fov, edge=key[2], resid=key[3])
                    fl = flow_temporal(fl, g, flp)
                if key[1]:
                    fl = flow_clean(fl)
                cache[key] = fl
            fl = cache[key]
            img, mv = synth(cur, fl, v['k'], cap_frac=v.get('cap', 0.0), occl=bool(v.get('occl')), quiet=bool(v.get('quiet')),
                            occl2=bool(v.get('occl2')), small_px=v.get('small_px', 12.8))
            m = measure(img, truth, cur)
            moving = 100.0 * float((np.hypot(fl[..., 0] * fl.shape[1], fl[..., 1] * fl.shape[0]) > 0.2).mean())
            rows.append((sc.name, name, m, moving))
            if args.dump:
                from PIL import Image
                os.makedirs(args.dump, exist_ok=True)
                half = args.tile
                strip = np.concatenate([cur[:, :half], img[:, :half], truth[:, :half],
                                        np.clip(np.abs(img[:, :half] - truth[:, :half]) * 4, 0, 1)], axis=1)
                Image.fromarray((np.clip(strip, 0, 1) * 255).astype(np.uint8)).resize((half * 4 // 2, half // 2)).save(
                    os.path.join(args.dump, '%s__%s.png' % (sc.name, name)))
    print('%-28s %-11s %7s %8s %7s %10s %8s' % ('scene', 'variant', 'PSNR', 'PSNRroi', 'bad%', 'badStatic%', 'moving%'))
    for sname, vname, m, moving in rows:
        print('%-28s %-11s %7.2f %8.2f %7.3f %10.4f %8.2f' % (sname, vname, m['psnr'], m['psnr_roi'], m['bad'], m['bad_static'], moving))
    return rows


def selftest():
    # 1. 純轉頭、靜止場景：扣掉頭部轉動之後位移場必須是 0（＝補出來的那一格和第二張相同）。
    # 2. 不扣（norot）時同一個情境會有大片位移——確認這個測試分得出來。
    # 3. 頭不動、手在動：補出來的那一格在手的周圍要比重複顯示好。
    # 4～6. 12-05 的改法（new）：純轉頭時邊緣那一條不再被拉歪；轉頭＋揮手的情境整張比 2.0.430 的做法好、靜止區被拉歪的
    #       像素更少；少一張（new-gap）仍然比重複顯示好。
    args = argparse.Namespace(tile=720, fps=72.0, scenes='turn120_static,still-head_hand-1.5mps,turn120_two-hands-cross',
                              variants='repeat,norot,base,new,gap-repeat,new-gap', dump='')
    rows = {(s, v): (m, mov) for s, v, m, mov in run(args)}
    ok = True

    def check(cond, what):
        nonlocal ok
        print(('PASS  ' if cond else 'FAIL  ') + what)
        ok = ok and cond

    check(rows[('turn120_static', 'base')][1] < 0.5, 'head turn only: residual flow stays zero (%.2f%% cells moving)' % rows[('turn120_static', 'base')][1])
    check(rows[('turn120_static', 'norot')][1] > 20.0, 'head turn only, rotation not subtracted: flow is not zero (%.2f%%)' % rows[('turn120_static', 'norot')][1])
    # 純轉頭、靜止場景：補出來的那一格應該等於重複顯示。2.0.430 的做法在視野邊緣那一條會被拉歪（720 時約 50 dB），
    # 新的做法（§VR-SYNTH-EDGE＋TEMPORAL）要到 55 dB 以上
    check(rows[('turn120_static', 'new')][0]['psnr'] >= 55.0,
          'head turn only: synthesized frame is (almost) the repeated frame (%.1f dB; 2.0.430: %.1f dB)'
          % (rows[('turn120_static', 'new')][0]['psnr'], rows[('turn120_static', 'base')][0]['psnr']))
    check(rows[('still-head_hand-1.5mps', 'base')][0]['psnr_roi'] > rows[('still-head_hand-1.5mps', 'repeat')][0]['psnr_roi'] + 1.0,
          'moving hand: synthesized frame beats repeating around the hand')
    b, n = rows[('turn120_static', 'base')], rows[('turn120_static', 'new')]
    check(n[0]['bad'] <= 0.5 * b[0]['bad'] + 1e-6, 'head turn only: far fewer wrong pixels than 2.0.430 (%.3f%% -> %.3f%%)' % (b[0]['bad'], n[0]['bad']))
    b, n = rows[('turn120_two-hands-cross', 'base')], rows[('turn120_two-hands-cross', 'new')]
    check(n[0]['psnr'] > b[0]['psnr'] + 1.0, 'turn + crossing hands: PSNR %.2f -> %.2f dB' % (b[0]['psnr'], n[0]['psnr']))
    check(n[0]['bad_static'] < 0.5 * b[0]['bad_static'], 'turn + crossing hands: still areas pulled out of shape %.3f%% -> %.3f%%'
          % (b[0]['bad_static'], n[0]['bad_static']))
    g, r = rows[('still-head_hand-1.5mps', 'new-gap')], rows[('still-head_hand-1.5mps', 'gap-repeat')]
    check(g[0]['psnr_roi'] > r[0]['psnr_roi'] + 1.0, 'one frame missing: synthesizing over the gap still beats repeating around the hand')
    return 0 if ok else 1


if __name__ == '__main__':
    ap = argparse.ArgumentParser()
    ap.add_argument('--tile', type=int, default=1440, help='每眼全視野那一塊的邊長（要是 16 的倍數）')
    ap.add_argument('--fps', type=float, default=72.0, help='串流幀率（半速）')
    ap.add_argument('--scenes', default='all')
    ap.add_argument('--variants', default='repeat,norot,base,new,gap-repeat,new-gap')
    ap.add_argument('--dump', default='', help='把每個情境的 [第二張｜補出來｜理想｜誤差×4] 存成 PNG')
    ap.add_argument('--selftest', action='store_true')
    a = ap.parse_args()
    sys.exit(selftest() if a.selftest else (run(a) and 0))
