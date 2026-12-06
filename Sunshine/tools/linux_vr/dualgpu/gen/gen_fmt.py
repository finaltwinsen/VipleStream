#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""由系統的 vk.xml 產生格式大小表（viple_fmt_gen.inc）。用法：gen_fmt.py <vk.xml> <輸出>
多平面格式（每個 plane 大小不同）不列，layer 會走「不認得」的保守路徑。"""
import sys
import xml.etree.ElementTree as ET
root = ET.parse(sys.argv[1]).getroot()
hdr = open('/usr/include/vulkan/vulkan_core.h', encoding='utf-8').read() if len(sys.argv) < 4 else open(sys.argv[3], encoding='utf-8').read()
out, n = ['// SPDX-License-Identifier: GPL-3.0-only', '// 由 gen/gen_fmt.py 產生，不要手改'], 0
by = {}
for f in root.find('formats'):
    name = f.get('name')
    if f.findall('plane') or (name + ' =') not in hdr:
        continue
    w, h = 1, 1
    if f.get('blockExtent'):
        w, h = (int(x) for x in f.get('blockExtent').split(',')[:2])
    by.setdefault((int(f.get('blockSize')), w, h), []).append(name)
for (b, w, h), names in sorted(by.items()):
    for x in names:
        out.append('    case %s:' % x)
        n += 1
    out.append('      return {%d, %d, %d};' % (b, w, h))
open(sys.argv[2], 'w', newline='\n', encoding='utf-8').write('\n'.join(out) + '\n')
print('格式', n)
