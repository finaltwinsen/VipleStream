#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""ANR 研究的離線原型（不改正式補幀）。

對照的是同一支 torch 區塊比對（16 px 網格、L3 搜尋 ±16），不是 D3D11 shader 的逐位元復刻。
兩個做法都只使用我們已有的兩張原始畫面，不讀 ANR／OptiScaler 的程式或權重：

- uihold：畫面座標上幾乎沒變的像素直接留真實幀（靜態介面／靜態文字的近似，沒有 HUD 緩衝）。
- oneside：六候選軟混合照舊；勝出候選的兩側顏色差很大時，改畫較銳的那一側，不再平均（遮擋鬼影）。
- dilate：低解釋力的格子改採「更能對上亮度」的鄰格向量，再量化（動態向量膨脹／修補，頻寬仍是同一條向量）。
- blurbias：兩張高頻能量差很多時，把內插時間偏向較銳的那張（運動模糊不對稱；快甩的假說）。

F1 已試過的逐像素雙向一致性門檻與 8 px 預設，這裡不重做。
"""
import argparse
import json
import os
import sys
import time
from pathlib import Path

import numpy as np
import torch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts" / "benchmark"))
import srvfruc_proto as P  # noqa: E402
import fruc_metrics as FM  # noqa: E402

P.GRID = 16  # 正式平面協力是 16 px；8 px 是 F1 已放棄的預設
# repeat 用來跟「不補幀」比；其餘是候選。偶數真幀不存，寫 VMAF 時直接用原圖。
VMAF_METHODS = ("repeat", "base", "ui8", "oneside08", "dilate", "blurbias")
VMAF_STORE = tuple(m for m in VMAF_METHODS if m != "repeat")


def low_priority():
    cores = os.cpu_count() or 8
    torch.set_num_threads(max(1, cores // 2))
    try:
        # §REVIEW-1215 R085：沒宣告型別時 HANDLE 被截成 32 位元，SetPriorityClass 一直失敗（優先權沒降）。
        # 用自己的 WinDLL，不改到共用的 windll.kernel32 的函式原型。
        ct = __import__("ctypes")
        k = ct.WinDLL("kernel32")
        k.GetCurrentProcess.restype = ct.c_void_p
        k.SetPriorityClass.argtypes = [ct.c_void_p, ct.c_uint]
        k.SetPriorityClass.restype = ct.c_int
        k.SetPriorityClass(k.GetCurrentProcess(), 0x00004000)  # BELOW_NORMAL
    except Exception:
        pass


def to_gpu(u8):
    t = torch.from_numpy(np.array(u8, dtype=np.uint8, copy=True))
    return t.to(P.DEV).permute(2, 0, 1).contiguous().float().div_(255.0)


def to_u8(x):
    return (x.detach().clamp(0, 1) * 255.0 + 0.5).byte().permute(1, 2, 0).cpu().numpy()


def load_pngs(folder: Path):
    files = sorted(folder.glob("*.png"))
    from PIL import Image
    frames = [np.asarray(Image.open(f).convert("RGB")) for f in files]
    return frames


def hf_energy(rgb):
    y = P.luma(rgb)
    blur = P.F.avg_pool2d(y, 5, 1, 2)
    return (y - blur).abs().mean()


def bias_t(prev, cur):
    e_a = float(hf_energy(prev))
    e_b = float(hf_energy(cur))
    bal = (e_a - e_b) / (e_a + e_b + 1e-8)  # 正：上一張比較銳
    if abs(bal) < 0.08:
        return 0.5, bal
    t = 0.5 - 0.35 * bal
    return max(0.15, min(0.85, t)), bal


def uihold(prev, cur, base, thr):
    diff = (prev - cur).abs().mean(0)
    mask = diff < (thr / 255.0)
    return torch.where(mask.unsqueeze(0), prev, base)


def dilate_mv(mv, prev_rgb, cur_rgb):
    """邊界一圈不動。內部只在鄰格的 L1 視窗代價明顯更低時才換向量。
    roll 會把對側向量包進來，那些格子不參與比較。"""
    gh, gw = mv.shape[1:]
    l1c = P.down(P.luma(cur_rgb), 2)
    l1p = P.down(P.luma(prev_rgb), 2)
    jj, ii = torch.meshgrid(
        torch.arange(gw, device=P.DEV, dtype=torch.float32),
        torch.arange(gh, device=P.DEV, dtype=torch.float32), indexing="xy")
    fcx = (jj * P.GRID + P.GRID / 2.0) / 2.0
    fcy = (ii * P.GRID + P.GRID / 2.0) / 2.0
    xs, ys, valid = [], [], []
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            xs.append(torch.roll(mv[0], shifts=(dy, dx), dims=(0, 1)) / 2.0)
            ys.append(torch.roll(mv[1], shifts=(dy, dx), dims=(0, 1)) / 2.0)
            m = torch.ones((gh, gw), device=P.DEV, dtype=torch.bool)
            if dy > 0:
                m[:dy, :] = False
            elif dy < 0:
                m[dy:, :] = False
            if dx > 0:
                m[:, :dx] = False
            elif dx < 0:
                m[:, dx:] = False
            valid.append(m)
    cost = P.window_cost(l1c, l1p, fcx, fcy, torch.stack(xs), torch.stack(ys), 8)
    cost = cost.masked_fill(~torch.stack(valid), 1.0e6)
    best = cost.argmin(0)
    own = cost[4]
    chosen = cost.gather(0, best.unsqueeze(0))[0]
    sel_x = torch.stack(xs).gather(0, best.unsqueeze(0))[0] * 2.0
    sel_y = torch.stack(ys).gather(0, best.unsqueeze(0))[0] * 2.0
    interior = torch.ones_like(best, dtype=torch.bool)
    interior[0, :] = False
    interior[-1, :] = False
    interior[:, 0] = False
    interior[:, -1] = False
    take = interior & (best != 4) & (chosen + 0.002 < own)
    out = mv.clone()
    out[0] = torch.where(take, sel_x, mv[0])
    out[1] = torch.where(take, sel_y, mv[1])
    return out, float(take.float().mean())


def grad_at(y, x, yy):
    dx = (P.sample(y, x + 1.0, yy) - P.sample(y, x - 1.0, yy)).abs()
    dy = (P.sample(y, x, yy + 1.0) - P.sample(y, x, yy - 1.0)).abs()
    return (dx + dy)[0]


def warp_soft_oneside(prev_rgb, cur_rgb, mv, t=0.5, sigma=0.03):
    """回傳 (軟混合, 最佳候選的兩側, 最佳誤差, 兩側取樣座標)。"""
    _, h, w = cur_rgb.shape
    a_img = prev_rgb.unsqueeze(0)
    b_img = cur_rgb.unsqueeze(0)
    ah = P.F.avg_pool2d(P.luma(prev_rgb), 2, 2)
    bh = P.F.avg_pool2d(P.luma(cur_rgb), 2, 2)
    ys, xs = torch.meshgrid(
        torch.arange(h, device=P.DEV, dtype=torch.float32) + 0.5,
        torch.arange(w, device=P.DEV, dtype=torch.float32) + 0.5, indexing="ij")
    vb = P.upsample_field(mv, h, w)
    gh, gw = mv.shape[1:]
    gx = xs / P.GRID - 0.5
    gy = ys / P.GRID - 0.5
    x0 = gx.floor().clamp(0, gw - 1).long()
    y0 = gy.floor().clamp(0, gh - 1).long()
    x1 = (x0 + 1).clamp(0, gw - 1)
    y1 = (y0 + 1).clamp(0, gh - 1)
    cands = [vb]
    for yy, xx in ((y0, x0), (y0, x1), (y1, x0), (y1, x1)):
        cands.append(torch.stack([mv[0][yy, xx], mv[1][yy, xx]]))
    cands.append(torch.zeros_like(vb))
    acc = None
    wsum = None
    best_err = None
    best_a = best_b = None
    best_ax = best_ay = best_bx = best_by = None
    for m in cands:
        ax = xs + t * m[0]
        ay = ys + t * m[1]
        bx = xs - (1.0 - t) * m[0]
        by = ys - (1.0 - t) * m[1]
        ea = P.sample(ah, ax / 2.0, ay / 2.0)[0]
        eb = P.sample(bh, bx / 2.0, by / 2.0)[0]
        err = (ea - eb).abs()
        a = P.sample(a_img, ax, ay)
        b = P.sample(b_img, bx, by)
        mix = (1.0 - t) * a + t * b
        weight = torch.exp(-err.clamp(min=0) / sigma)
        acc = weight.unsqueeze(0) * mix if acc is None else acc + weight.unsqueeze(0) * mix
        wsum = weight if wsum is None else wsum + weight
        if best_err is None:
            best_err, best_a, best_b = err, a, b
            best_ax, best_ay, best_bx, best_by = ax, ay, bx, by
        else:
            take = err < best_err
            best_err = torch.where(take, err, best_err)
            tu = take.unsqueeze(0)
            best_a = torch.where(tu, a, best_a)
            best_b = torch.where(tu, b, best_b)
            best_ax = torch.where(take, ax, best_ax)
            best_ay = torch.where(take, ay, best_ay)
            best_bx = torch.where(take, bx, best_bx)
            best_by = torch.where(take, by, best_by)
    soft = (acc / wsum.clamp(min=1e-6).unsqueeze(0)).clamp(0, 1)
    return soft, best_a, best_b, best_err, best_ax, best_ay, best_bx, best_by


def oneside_from(prev_rgb, cur_rgb, best_a, best_b, best_err, ax, ay, bx, by, tau):
    g_a = grad_at(P.luma(prev_rgb), ax, ay)
    g_b = grad_at(P.luma(cur_rgb), bx, by)
    sharp = torch.where((g_a >= g_b).unsqueeze(0), best_a, best_b)
    # 呼叫端再跟 soft 混合；這裡只回傳「該用單側」的顏色與遮罩比例
    return sharp.clamp(0, 1), float((best_err > tau).float().mean())


def score_u8(gt, dist):
    p = FM.psnr(gt, dist)
    if p == float("inf"):
        p = 99.0
    return p, FM.ssim(gt, dist)


def vmaf_files(ref_path, dis_path, w, h, fps, ffmpeg, log_path, idx_set):
    """回傳 (整段 pooled mean, 補幀幀平均)。整段含偶數真幀，數字會比只看補幀幀高。
    log_path 用相對 ROOT 的路徑，避免濾鏡字串把 Windows 磁碟機代號的冒號切開。"""
    # §REVIEW-1215 R085：不修——--tmp 指到 repo 外時這裡丟 ValueError、整支中止。改用絕對路徑要處理濾鏡字串裡磁碟機
    # 代號的冒號跳脫，得實際跑 ffmpeg＋libvmaf 才驗得了；--tmp 請放在 repo 底下、從哪裡啟動都給絕對路徑。
    lp = log_path.resolve().relative_to(ROOT.resolve()).as_posix()
    cores = max(1, (os.cpu_count() or 8) // 2)
    filt = ("[0:v]format=yuv420p,setpts=PTS-STARTPTS[dis];"
            "[1:v]format=yuv420p,setpts=PTS-STARTPTS[ref];"
            f"[dis][ref]libvmaf=n_threads={min(4, cores)}:log_fmt=json:log_path={lp}")
    cmd = [ffmpeg, "-hide_banner", "-nostdin", "-loglevel", "error",
           "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{w}x{h}", "-r", str(fps), "-i", str(dis_path),
           "-f", "rawvideo", "-pix_fmt", "rgb24", "-s", f"{w}x{h}", "-r", str(fps), "-i", str(ref_path),
           "-lavfi", filt, "-f", "null", "-"]
    import subprocess
    r = subprocess.run(cmd, capture_output=True, text=True, timeout=900, cwd=str(ROOT))
    try:
        data = json.loads(log_path.read_text(encoding="utf-8"))
        pooled = float(data["pooled_metrics"]["vmaf"]["mean"])
        sel = []
        for fr in data.get("frames") or []:
            num = fr.get("frameNum", fr.get("frame_num"))
            if num in idx_set:
                sel.append(float(fr["metrics"]["vmaf"]))
        interp = float(np.mean(sel)) if sel else float("nan")
        return pooled, interp
    except Exception:
        err = (r.stderr or r.stdout or "")[-400:]
        print(f"VMAF_FAIL {log_path.name} rc={r.returncode} {err}", flush=True)
        return float("nan"), float("nan")


def run_segment(name, frames, pair_limit, tmp: Path, do_vmaf, ffmpeg):
    n = len(frames)
    h, w = frames[0].shape[:2]
    idxs = list(range(3, n - 1, 2))
    if pair_limit:
        idxs = idxs[:pair_limit]
    methods = ["repeat", "blend", "base", "ui4", "ui8", "ui12",
               "oneside08", "oneside12", "dilate", "blurbias"]
    acc = {m: [] for m in methods}
    ssim_acc = {m: [] for m in methods}
    wires = []
    wires_d = []
    dilate_frac = []
    oneside_frac = []
    blur_bal = []
    match_ms = []
    warp_ms = []
    # 災難幀診斷：repeat 是否贏過 base，以及模糊不對稱
    diag = []
    raw = {}
    if do_vmaf:
        tmp.mkdir(parents=True, exist_ok=True)
        ref_p = tmp / f"{name}_ref.rgb"
        raw["ref"] = open(ref_p, "wb")
        for m in VMAF_METHODS:
            raw[m] = open(tmp / f"{name}_{m}.rgb", "wb")
    synth = {m: {} for m in VMAF_STORE}
    try:
        for n_done, i in enumerate(idxs):
            gt = frames[i]
            a_u8, b_u8 = frames[i - 1], frames[i + 1]
            a = to_gpu(a_u8)
            b = to_gpu(b_u8)
            if P.DEV.type == "cuda":
                torch.cuda.synchronize()
            t0 = time.perf_counter()
            mv, conf, _ = P.srvbm(a, b, {"R3": 16})
            if P.DEV.type == "cuda":
                torch.cuda.synchronize()
            match_ms.append((time.perf_counter() - t0) * 1000.0)
            mv_d, frac = dilate_mv(mv, a, b)
            dilate_frac.append(frac)
            mvq, _, q = P.quantize_mv(mv, conf, w, h)
            mvqd, _, qd = P.quantize_mv(mv_d, conf, w, h)
            wires.append(P.wire_bytes(q))
            wires_d.append(P.wire_bytes(qd))
            if P.DEV.type == "cuda":
                torch.cuda.synchronize()
            t1 = time.perf_counter()
            soft, ba, bb, berr, ax, ay, bx, by = warp_soft_oneside(a, b, mvq)
            sharp, ofrac = oneside_from(a, b, ba, bb, berr, ax, ay, bx, by, 0.08)
            oneside_frac.append(ofrac)
            one12 = torch.where((berr > 0.12).unsqueeze(0), sharp, soft).clamp(0, 1)
            one08 = torch.where((berr > 0.08).unsqueeze(0), sharp, soft).clamp(0, 1)
            base = soft
            t_bias, bal = bias_t(a, b)
            blur_bal.append(bal)
            bias = P.warp_interp_v2(a, b, mvq, conf, variant="soft", t=t_bias)
            dil = P.warp_interp_v2(a, b, mvqd, conf, variant="soft", t=0.5)
            if P.DEV.type == "cuda":
                torch.cuda.synchronize()
            warp_ms.append((time.perf_counter() - t1) * 1000.0)
            outs = {
                "repeat": a,
                "blend": (0.5 * (a + b)),
                "base": base,
                "ui4": uihold(a, b, base, 4),
                "ui8": uihold(a, b, base, 8),
                "ui12": uihold(a, b, base, 12),
                "oneside08": one08,
                "oneside12": one12,
                "dilate": dil,
                "blurbias": bias,
            }
            gt_t = to_gpu(gt)
            rep_p = float(((a - gt_t) ** 2).mean())
            base_p = float(((base - gt_t) ** 2).mean())
            diag.append({"i": i, "repeat_mse": rep_p, "base_mse": base_p, "blur_bal": bal,
                         "repeat_wins": rep_p + 1e-8 < base_p})
            del gt_t
            for m, img in outs.items():
                u8 = to_u8(img)
                p, s = score_u8(gt, u8)
                acc[m].append(p)
                ssim_acc[m].append(s)
                if m in synth:
                    synth[m][i] = u8
            del a, b, outs
            if n_done == 0 or (n_done + 1) % 8 == 0:
                print(f"  {name} {n_done + 1}/{len(idxs)}", flush=True)
        if do_vmaf:
            held = frames[0]
            for i in range(n):
                raw["ref"].write(np.ascontiguousarray(frames[i]).tobytes())
                if i % 2 == 1 and i > 0:
                    held = frames[i - 1]
                for m in VMAF_METHODS:
                    if i % 2 == 0:
                        img = frames[i]
                    elif m == "repeat":
                        img = held
                    else:
                        img = synth[m].get(i, held)
                    raw[m].write(np.ascontiguousarray(img).tobytes())
    finally:
        for f in raw.values():
            f.close()
    row = {}
    for m in methods:
        row[m] = {
            "psnr": float(np.mean(acc[m])) if acc[m] else None,
            "ssim": float(np.mean(ssim_acc[m])) if ssim_acc[m] else None,
            "n": len(acc[m]),
        }
    if do_vmaf and ffmpeg:
        ref_p = tmp / f"{name}_ref.rgb"
        idx_set = set(idxs)
        for m in VMAF_METHODS:
            print(f"VMAF {name} {m}", flush=True)
            logp = tmp / f"{name}_{m}_vmaf.json"
            seq, interp = vmaf_files(ref_p, tmp / f"{name}_{m}.rgb", w, h, 120, ffmpeg, logp, idx_set)
            row[m]["vmaf_seq"] = seq
            row[m]["vmaf_interp"] = interp
            (tmp / f"{name}_{m}.rgb").unlink(missing_ok=True)
        ref_p.unlink(missing_ok=True)
    disaster = [d for d in diag if d["repeat_wins"]]
    good = [d for d in diag if not d["repeat_wins"]]
    row["_cost"] = {
        "match_ms_mean": float(np.mean(match_ms)) if match_ms else None,
        "warp_ms_mean": float(np.mean(warp_ms)) if warp_ms else None,
        "wire_kbps_base_60": float(np.mean(wires)) * 8 * 60 / 1000.0 if wires else None,
        "wire_kbps_dilate_60": float(np.mean(wires_d)) * 8 * 60 / 1000.0 if wires_d else None,
        "dilate_cell_frac": float(np.mean(dilate_frac)) if dilate_frac else None,
        "oneside_px_frac_tau08": float(np.mean(oneside_frac)) if oneside_frac else None,
        "blur_bal_mean": float(np.mean(blur_bal)) if blur_bal else None,
        "repeat_wins_frames": len(disaster),
        "blur_bal_repeat_wins_med": float(np.median([d["blur_bal"] for d in disaster])) if disaster else None,
        "blur_bal_base_wins_med": float(np.median([d["blur_bal"] for d in good])) if good else None,
    }
    return row


def run_vr(path: Path, pairs, tmp, do_metrics_only=True):
    """左眼、縮到 720。rawdump 沒有姿態，不扣頭部旋轉。"""
    w_full, h_full = 2880, 1440
    nbytes = w_full * h_full * 4
    n = path.stat().st_size // nbytes
    from PIL import Image
    frames = []
    with path.open("rb") as f:
        for i in range(n):
            buf = np.frombuffer(f.read(nbytes), dtype=np.uint8).reshape(h_full, w_full, 4)
            left = buf[:, :1440, 2::-1]  # BGRA → RGB，左眼
            im = Image.fromarray(left, "RGB").resize((720, 720), Image.BILINEAR)
            frames.append(np.asarray(im))
    # 重用平面流程，但不跑 VMAF（解析度與取樣都不同）
    return run_segment(path.stem, frames, pairs, tmp, False, None), n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seqroot", default=str(ROOT / "temp" / "fruc_srv" / "seq"))
    ap.add_argument("--segments", default="particles,slowpan,pan,fastpan,flick,text,cut")
    ap.add_argument("--pairs", type=int, default=0, help="每段最多幾張補幀；0 表示全用")
    ap.add_argument("--no-vmaf", action="store_true")
    ap.add_argument("--vr", action="store_true")
    ap.add_argument("--vr-pairs", type=int, default=12)
    ap.add_argument("--json", default=str(ROOT / "tools" / "fruc_anr_proto_results.json"))
    ap.add_argument("--tmp", default=str(ROOT / "temp" / "agents" / "1201" / "anr1"))
    args = ap.parse_args()
    low_priority()
    if P.DEV.type != "cuda":
        print("NO_CUDA", P.DEV, flush=True)
    ffmpeg = None if args.no_vmaf else FM.resolve_ffmpeg()
    tmp = Path(args.tmp)
    tmp.mkdir(parents=True, exist_ok=True)
    out = {"device": str(P.DEV), "grid": P.GRID, "r3": 16, "segments": {}}
    t_all = time.perf_counter()
    for seg in args.segments.split(","):
        if not seg:
            continue
        folder = Path(args.seqroot) / seg
        if not folder.exists():
            print(f"MISSING {folder}", flush=True)
            continue
        print(f"START {seg}", flush=True)
        frames = load_pngs(folder)
        row = run_segment(seg, frames, args.pairs, tmp, not args.no_vmaf, ffmpeg)
        out["segments"][seg] = row
        cost = row["_cost"]
        vi = row["base"].get("vmaf_interp")
        extra = f" base_vmaf_i={vi:.2f}" if isinstance(vi, float) else ""
        print(f"DONE {seg} base={row['base']['psnr']:.3f} ui8={row['ui8']['psnr']:.3f} "
              f"one={row['oneside08']['psnr']:.3f} dil={row['dilate']['psnr']:.3f} "
              f"blur={row['blurbias']['psnr']:.3f} rep={row['repeat']['psnr']:.3f} "
              f"match={cost['match_ms_mean']:.0f}ms warp={cost['warp_ms_mean']:.0f}ms{extra}", flush=True)
        Path(args.json).write_text(json.dumps(out, indent=1), encoding="utf-8")
        del frames
    if args.vr:
        vr_root = ROOT / "temp" / "agents" / "1201" / "r1" / "offline"
        out["vr"] = {"note": "左眼 720，未扣頭部旋轉，不能跟 R2 的 VMAF 直接比"}
        for name in ("tt_still", "tt_sine2"):
            p = vr_root / f"{name}_rawdump_2880x1440_121f.bgra"
            if not p.exists():
                print(f"MISSING {p}", flush=True)
                continue
            print(f"START VR {name}", flush=True)
            row, n = run_vr(p, args.vr_pairs, tmp)
            row["_frames"] = n
            out["vr"][name] = row
            print(f"DONE VR {name} n={n} base={row['base']['psnr']:.3f} "
                  f"ui8={row['ui8']['psnr']:.3f} one={row['oneside08']['psnr']:.3f} "
                  f"rep={row['repeat']['psnr']:.3f}", flush=True)
            Path(args.json).write_text(json.dumps(out, indent=1), encoding="utf-8")
    out["wall_s"] = time.perf_counter() - t_all
    Path(args.json).write_text(json.dumps(out, indent=1), encoding="utf-8")
    print(f"WROTE {args.json} wall={out['wall_s']:.1f}s", flush=True)


if __name__ == "__main__":
    main()
