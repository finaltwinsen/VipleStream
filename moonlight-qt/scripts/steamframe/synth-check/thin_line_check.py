# -*- coding: utf-8 -*-
# §VR-SYNTH-LINE（2.1.187 起）離線核對：桌面中線這種比 1/8 網格還細的線，補出來的那一格會不會斷成一截一截。
#
# 場景：頭部平移（可同時轉頭），前方一張深色桌面，中間一條 5 mm 的淺色線往遠處延伸。位移場與合成用 synth_model.py 的
# 重做版本（頭盔自己估計的那條路；主機向量的比對方式相同，成因也相同）。沿著線逐列量「補出來的線」和「理想的線」
# 差幾個像素；相鄰兩點差距跳動超過 0.7 像素算一個斷點。每個情境比 重複顯示／舊規則（small_px=0）／目前的規則。
# 用法：python thin_line_check.py    斷點總數沒有減少四分之一以上、或畫質退步時回傳 1。需要 numpy；有 OpenCV 會快很多。
import math
import sys

import numpy as np

import synth_model as M

TILE, SS, P = 1440, 2, 1.0 / 72.0
TABLE_Y, LINE_W = -0.80, 0.005
#       頭部速度（m/s）、轉頭（yaw, pitch 度/秒）
CASES = {'side 0.3 m/s': ((0.3, 0, 0), (0, 0)), 'side 1.0 m/s': ((1.0, 0, 0), (0, 0)), 'walk + turn': ((0.4, 0.25, -0.3), (60, 15))}


def render(fov, bg, pos, q):
    n = TILE * SS
    c = (np.arange(n, dtype=np.float32) + 0.5) / n
    eyes = []
    for eye in (0, 1):
        tx, ty = np.meshgrid((c - fov.cx[eye]) * fov.tan_w, -(c - fov.cy) * fov.tan_h)
        r = np.stack([M.q_rot(q, np.eye(3)[i]) for i in range(3)], axis=1)
        d = [(r[i, 0] * tx + r[i, 1] * ty - r[i, 2]).astype(np.float32) for i in range(3)]
        o = np.asarray(pos) + M.q_rot(q, np.array([(-0.5 if eye == 0 else 0.5) * 0.064, 0, 0]))
        with np.errstate(all='ignore'):
            t = (-4 - o[2]) / d[2]
            img = 0.6 * M.tex(bg, np.mod((o[0] + t * d[0]) * 0.12 + 0.3, 1).astype(np.float32),
                              np.clip(0.5 - (o[1] + t * d[1]) * 0.2, 0, 1).astype(np.float32))
            t = (TABLE_Y - o[1]) / d[1]
            x, z = o[0] + t * d[0], o[2] + t * d[2]
            table = (d[1] < 0) & (np.abs(x) < 0.76) & (z < -0.13) & (z > -2.87)
            img = np.where(table, np.where(np.abs(x) < LINE_W / 2, 0.85, 0.22), img)
        eyes.append(M.box_down(img.astype(np.float32), SS))
    return np.concatenate(eyes, axis=1)


def line_offsets(img, truth, fov, pos, q):
    # 左眼：沿著中線每一點取一段水平剖面，找補出來的那一段要平移幾個像素才和理想的最像
    o = np.asarray(pos) + M.q_rot(q, np.array([-0.032, 0, 0]))
    qi = np.array([-q[0], -q[1], -q[2], q[3]])
    x = np.arange(29)
    shifts = np.arange(-6, 6.01, 0.1)
    out = []
    for iz in np.linspace(1 / 1.45, 1 / 0.75, 160):
        d = M.q_rot(qi, np.array([0, TABLE_Y, -1 / iz]) - o)
        px = int((d[0] / -d[2] / fov.tan_w + fov.cx[0]) * TILE)
        py = int((-d[1] / -d[2] / fov.tan_h + fov.cy) * TILE)
        if not (20 < px < TILE - 20 and 20 < py < TILE - 20):
            continue
        a, b = img[py, px - 14:px + 15], truth[py, px - 14:px + 15]
        out.append(shifts[int(np.argmin([np.abs(np.interp(x + s, x, a)[8:21] - b[8:21]).sum() for s in shifts]))])
    return np.array(out)


def main():
    fov = M.Fov()
    bg = M.make_textures()['bg']
    total = {'old': 0, 'new': 0}
    worse = False
    print('%-14s %-7s %8s %7s %7s' % ('case', 'variant', 'err(px)', 'breaks', 'PSNR'))
    for name, (vel, rot) in CASES.items():
        def pose(t, v=np.array(vel, dtype=np.float64), r=rot):
            return v * t, M.q_from_ypr(math.radians(r[0]) * t, math.radians(r[1]) * t, 0)
        p2, p1, p0 = pose(-2 * P), pose(-P), pose(0.0)
        f2, f1, f0 = (render(fov, bg, *p) for p in (p2, p1, p0))
        mid = (pose(0.5 * P)[0], p0[1])
        truth = render(fov, bg, *mid)
        fl, _, _, g = M.estimate_flow(f1, f0, 2 * M.q_delta(p1[1], p0[1])[:3], fov, edge=True)
        flp, _, _, _ = M.estimate_flow(f2, f1, 2 * M.q_delta(p2[1], p1[1])[:3], fov, edge=True)
        fl = M.flow_clean(M.flow_temporal(fl, g, flp))
        psnr = {}
        for variant, img in (('repeat', f0), ('old', M.synth(f0, fl, 0.5, small_px=0.0)[0]), ('new', M.synth(f0, fl, 0.5)[0])):
            e = line_offsets(img, truth, fov, *mid)
            breaks = int((np.abs(np.diff(e)) > 0.7).sum())
            psnr[variant] = M.psnr(img, truth)
            if variant in total:
                total[variant] += breaks
            print('%-14s %-7s %8.2f %7d %7.2f' % (name, variant, np.abs(e).mean(), breaks, psnr[variant]), flush=True)
        worse = worse or psnr['new'] < psnr['old'] - 0.4  # 整張的差距通常在正負 0.3 dB 內
    ok = total['new'] * 4 <= total['old'] * 3 and not worse
    print('%s breaks along the line: %d -> %d%s' % ('PASS ' if ok else 'FAIL ', total['old'], total['new'], ', PSNR got worse' if worse else ''))
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
