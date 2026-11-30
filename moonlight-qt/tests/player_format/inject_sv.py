#!/usr/bin/env python3
# VipleStream 2.0 §VR-PLAYER-DETECT（2026-12-01）：在 FFmpeg 產生的 mp4（moov 在檔尾、沒有 faststart）裡加上 Google 的 360°／立體
# 中繼資料，給格式自動判斷的離線測試用。
#   v2：視訊 sample entry（avc1）裡加 st3d（立體）＋ sv3d（svhd＋proj（prhd＋equi））——Spherical Video V2 RFC
#   v1：trak 裡加 uuid 盒（ffcc8263-f855-4a93-8814-587a02521fdd）＋ GSpherical XMP——Spherical Video V1
# moov 在 mdat 之後，所以改 moov 內的大小不必改 stco 的位移。
# 用法：inject_sv.py v1|v2 <輸入.mp4> <輸出.mp4> mono|left-right|top-bottom 360|180
import struct
import sys

CONTAINERS = {b'moov', b'trak', b'mdia', b'minf', b'stbl', b'stsd'}


def box(t, payload):
    return struct.pack('>I', 8 + len(payload)) + t + payload


def fullbox(t, ver, flags, payload):
    return box(t, struct.pack('>I', (ver << 24) | flags) + payload)


def st3d(mode):
    return fullbox(b'st3d', 0, 0, bytes([{'mono': 0, 'top-bottom': 1, 'left-right': 2}[mode]]))


def sv3d(deg):
    svhd = fullbox(b'svhd', 0, 0, b'viple-test\x00')
    prhd = fullbox(b'prhd', 0, 0, struct.pack('>iii', 0, 0, 0))
    quarter = 0x40000000 if deg == 180 else 0
    equi = fullbox(b'equi', 0, 0, struct.pack('>IIII', 0, 0, quarter, quarter))
    return box(b'sv3d', svhd + box(b'proj', prhd + equi))


def v1xml(mode, deg):
    x = ('<?xml version="1.0"?><rdf:SphericalVideo xmlns:rdf="http://www.w3.org/1999/02/22-rdf-syntax-ns#" '
         'xmlns:GSpherical="http://ns.google.com/videos/1.0/spherical/">'
         '<GSpherical:Spherical>true</GSpherical:Spherical><GSpherical:Stitched>true</GSpherical:Stitched>'
         '<GSpherical:StitchingSoftware>viple-test</GSpherical:StitchingSoftware>'
         '<GSpherical:ProjectionType>equirectangular</GSpherical:ProjectionType>')
    if mode != 'mono':
        x += '<GSpherical:StereoMode>%s</GSpherical:StereoMode>' % mode
    x += '</rdf:SphericalVideo>'
    return box(b'uuid', bytes.fromhex('ffcc8263f8554a938814587a02521fdd') + x.encode())


def children(data, start, end):
    out = []
    p = start
    while p + 8 <= end:
        size, t = struct.unpack('>I4s', data[p:p + 8])
        if size < 8:
            break
        out.append((p, size, t))
        p += size
    return out


def rebuild(data, start, end, path, insert):
    # 回傳 [start,end) 這一段的新內容；path＝要往下走的盒子類型；insert(t, body) 在最後一層回傳新的 body
    res = b''
    for p, size, t in children(data, start, end):
        body_start = p + 8
        if path and t == path[0]:
            if t == b'stsd':
                # stsd：FullBox（4）＋entry_count（4），再來才是 sample entry
                head = data[body_start:body_start + 8]
                inner = rebuild(data, body_start + 8, p + size, path[1:], insert)
                res += box(t, head + inner)
            elif t in (b'avc1', b'hvc1', b'hev1') and len(path) == 1:
                body = data[body_start:p + size]
                res += box(t, insert(t, body))
            elif t == b'trak' and len(path) == 1:
                body = data[body_start:p + size]
                res += box(t, insert(t, body))
            else:
                res += box(t, rebuild(data, body_start, p + size, path[1:], insert))
        else:
            res += data[p:p + size]
    return res


def main():
    ver, src, dst, mode, deg = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5])
    data = open(src, 'rb').read()
    top = children(data, 0, len(data))
    out = b''
    moov_seen_after_mdat = False
    mdat_seen = False
    for p, size, t in top:
        if t == b'mdat':
            mdat_seen = True
        if t == b'moov':
            if not mdat_seen:
                sys.exit('moov before mdat (faststart) - not supported')
            moov_seen_after_mdat = True
            if ver == 'v2':
                newbody = rebuild(data, p + 8, p + size, [b'trak', b'mdia', b'minf', b'stbl', b'stsd', b'avc1'],
                                  lambda t, body: body + st3d(mode) + sv3d(deg))
            else:
                newbody = rebuild(data, p + 8, p + size, [b'trak'], lambda t, body: body + v1xml(mode, deg))
            out += box(b'moov', newbody)
        else:
            out += data[p:p + size]
    if not moov_seen_after_mdat:
        sys.exit('no moov')
    open(dst, 'wb').write(out)


if __name__ == '__main__':
    main()
