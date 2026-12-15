#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# 產生 viple_feat_size.inc：建第二張卡的 VkDevice 時要複製應用程式的 pNext 鏈，得知道每個結構的大小。
# 收 vk.xml 裡 structextends 含 VkPhysicalDeviceFeatures2 或 VkDeviceCreateInfo 的結構（加上 VkPhysicalDeviceFeatures2 本身），
# 而且只收這台建置機的 vulkan_core.h 真的有宣告的（2026-12-07：以前手存一份 CachyOS 新標頭產生的，Ubuntu 26.04 的標頭
# 沒有其中幾個新擴充，發佈容器編不過）。
# 用法：gen_feat.py <vk.xml> <vulkan_core.h> <輸出檔>
import re
import sys
import xml.etree.ElementTree as ET

xml_path, hdr_path, out_path = sys.argv[1:4]
root = ET.parse(xml_path).getroot()
hdr = open(hdr_path, encoding='utf-8').read()
# VK_ENABLE_BETA_EXTENSIONS 包住的（測試中的擴充）layer 不開，當成沒有（Ubuntu 26.04 的標頭把
# VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_METERING_FEATURES_NV 包在裡面）
# §REVIEW-1215 R030：逐一追蹤巢狀 #if／#endif，未來 beta 區塊內出現巢狀前置條件時不會只切到內層 #endif
lines, kept, depth = hdr.splitlines(keepends=True), [], 0
for line in lines:
    s = line.lstrip()
    if depth > 0:
        if re.match(r'#\s*(?:if|ifdef|ifndef)\b', s):
            depth += 1
        elif re.match(r'#\s*endif\b', s):
            depth -= 1
        continue
    if re.match(r'#\s*ifdef\s+VK_ENABLE_BETA_EXTENSIONS\b', s):
        depth = 1
        continue
    kept.append(line)
hdr = ''.join(kept)
declared = set(re.findall(r'\}\s*(Vk\w+)\s*;', hdr))  # typedef struct Vk... { ... } VkName;
enum_names = set(re.findall(r'\b(VK_STRUCTURE_TYPE_\w+)\s*=', hdr))

rows, seen = [], set()
for t in root.find('types').findall('type'):
    if t.get('category') != 'struct' or t.get('alias'):
        continue
    name = t.get('name')
    ext = (t.get('structextends') or '').split(',')
    # 另外收名稱是「…Features」的結構（以前手存的那份有 VkValidationFeaturesEXT、接在別的功能結構後面的
    # VkPhysicalDeviceClusterCullingShaderVrsFeaturesHUAWEI）：多收不影響，少收會讓 pNext 鏈複製不到
    feature_name = re.search(r'Features[A-Z]*$', name) is not None
    if name != 'VkPhysicalDeviceFeatures2' and 'VkPhysicalDeviceFeatures2' not in ext and 'VkDeviceCreateInfo' not in ext and not feature_name:
        continue
    stype = None
    for m in t.findall('member'):
        if m.findtext('name') == 'sType' and m.get('values'):
            stype = m.get('values')
    if not stype or name not in declared or stype not in enum_names or stype in seen:
        continue
    seen.add(stype)
    rows.append('    case %s: return sizeof(%s);' % (stype, name))

out = ['// SPDX-License-Identifier: GPL-3.0-only', '// 由 gen/gen_feat.py 產生，不要手改'] + rows
open(out_path, 'w', encoding='utf-8', newline='\n').write('\n'.join(out) + '\n')
print('功能結構 %d' % len(rows))
