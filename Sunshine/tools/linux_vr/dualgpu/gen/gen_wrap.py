#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
"""由系統的 vk.xml 產生 DXVK 會用到的裝置層級函式包裝（第 2a 階段）。

用法：gen_wrap.py <vk.xml> <vulkan_core.h> <layer 原始碼目錄> <dxvk 函式名清單>
產出（都在 layer 原始碼目錄）：
  viple_gen_tx.inc     結構複製並把 handle 換成第二張卡的版本
  viple_gen_fn.inc     每個函式的包裝
  viple_gen_hooks.inc  名字 → 包裝 的對照表
  gen/CLASSES.md       三張清單：鏡像／只走 A／停用分眼

分類：
  鏡像      第一張卡照原樣呼叫，第二張卡換成自己的 handle 再呼叫一次
  只走 A    結果只需要第一張卡的（query、時間戳記、除錯標籤、present 相關）
  停用分眼  第二張卡做不到一致結果：呼叫到就讓這個裝置退成單卡直通
手寫的包裝（viple_layer.cpp 的 kHooks、viple_layer_dx.inc 的 kDxHooks）優先，這裡跳過。
"""
import re, sys
import xml.etree.ElementTree as ET
from collections import OrderedDict

XML, HDR, SRC, NAMES = sys.argv[1:5]
# 第 5 個參數：產生的檔放哪裡（建置目錄）；沒給就放 SRC（舊用法）
OUT = sys.argv[5] if len(sys.argv) > 5 else SRC
root = ET.parse(XML).getroot()
hdr = open(HDR, encoding='utf-8').read()
dxvk = set(open(NAMES).read().split())
manual = set()
for f in ('viple_layer.cpp', 'viple_layer_dx.inc'):
    manual |= set(re.findall(r'\{"(vk\w+)", \(PFN_vkVoidFunction\)', open('%s/%s' % (SRC, f), encoding='utf-8').read()))


def api_ok(e):
    a = e.get('api')
    return a is None or 'vulkan' in a.split(',')


handles = {}
structs = OrderedDict()
for t in root.find('types'):
    if not api_ok(t):
        continue
    cat = t.get('category')
    if cat == 'handle' and t.find('name') is not None:
        handles[t.find('name').text] = t.find('type').text
    elif cat in ('struct', 'union') and t.get('alias') is None and t.get('name') in hdr:
        structs[t.get('name')] = t
    if cat == 'handle' and t.get('alias'):
        handles[t.get('name')] = 'alias'
alias_t = {t.get('name'): t.get('alias') for t in root.find('types') if t.get('alias')}
canon = lambda n: alias_t.get(n, n)


class Var:
    def __init__(self, e):
        self.type = canon(e.find('type').text)
        self.name = e.find('name').text
        txt = ''.join(e.itertext())
        if e.find('comment') is not None:
            txt = txt.replace(''.join(e.find('comment').itertext()), '')
        self.ptr = txt.count('*')
        self.arr = '[' in txt
        self.len = (e.get('len') or '').split(',')[0]
        self.values = e.get('values')
        self.decl = re.sub(r'\s+', ' ', txt).strip()


members = {n: [Var(m) for m in s.findall('member') if api_ok(m)] for n, s in structs.items()}

# 第二張卡上有對應物件的 handle → 查表的寫法；NULL_OK 的在第二張卡上給空值即可
MAP = {'VkBuffer': 'g.buffers', 'VkSampler': 'g.samplers', 'VkDescriptorSet': 'g.sets', 'VkDescriptorSetLayout': 'g.dsls', 'VkPipelineLayout': 'g.playouts',
       'VkPipeline': 'g.pipes', 'VkRenderPass': 'g.rps', 'VkShaderModule': 'g.shaders', 'VkDescriptorPool': 'g.dpools',
       'VkImage': 'img', 'VkImageView': 'view', 'VkFramebuffer': 'fb', 'VkQueryPool': 'qp', 'VkDeviceMemory': 'mem',
       'VkBufferView': 'g.gen_obj[0]', 'VkEvent': 'g.gen_obj[1]', 'VkSamplerYcbcrConversion': 'g.gen_obj[2]'}
NULL_OK = {'VkPipelineCache', 'VkDeferredOperationKHR', 'VkPrivateDataSlot', 'VkValidationCacheEXT'}

need_memo = {}


def need(n, st=()):
    """這個結構有沒有 handle 或 pNext 要處理"""
    n = canon(n)
    if n in handles:
        return True
    if n not in members or n in st:
        return False
    if n not in need_memo:
        need_memo[n] = any(m.name == 'pNext' or need(m.type, st + (n,)) for m in members[n])
    return need_memo[n]


def bad_struct(n, seen=None):
    """含有翻不了的 handle（加速結構等）或 union 裡有 handle"""
    seen = seen or set()
    if n in seen or n not in members:
        return False
    seen.add(n)
    for m in members[n]:
        if m.type in handles:
            if m.type not in MAP and m.type not in NULL_OK:
                return True
            if structs[n].get('category') == 'union' or m.arr or m.ptr > 1:
                return True
        elif m.type in members and m.type != n and bad_struct(m.type, seen):
            return True
    return False


reach = OrderedDict()


def visit(n):
    n = canon(n)
    if n in reach or n not in members or not need(n):
        return
    reach[n] = 1
    for m in members[n]:
        if m.type in members:
            visit(m.type)


cmds = OrderedDict()
aliases = {}
for c in root.find('commands'):
    if not api_ok(c):
        continue
    if c.get('alias'):
        aliases.setdefault(c.get('alias'), []).append(c.get('name'))
        continue
    cmds[c.find('proto/name').text] = c

DRAW = {'vkCmdDrawIndirect', 'vkCmdDrawIndexedIndirect', 'vkCmdDrawIndirectCount', 'vkCmdDrawIndexedIndirectCount', 'vkCmdDrawMultiEXT', 'vkCmdDrawMultiIndexedEXT',
        'vkCmdDrawIndirectByteCountEXT'}
DISP = {'vkCmdDispatchIndirect', 'vkCmdDispatchBase'}
CREATE = {'vkCreateBufferView': 'g.gen_obj[0]', 'vkCreateEvent': 'g.gen_obj[1]', 'vkCreateSamplerYcbcrConversion': 'g.gen_obj[2]', 'vkCreateRenderPass2': 'g.rps'}
DESTROY = {'vkDestroyBufferView': 'g.gen_obj[0]', 'vkDestroyEvent': 'g.gen_obj[1]', 'vkDestroySamplerYcbcrConversion': 'g.gen_obj[2]'}
HOST_BOTH = {'vkResetEvent'}
BQ_SPECIAL = {'vkCmdBindVertexBuffers2': 'bq_vb2(f, ', 'vkCmdSetDepthBias2EXT': 'bq_info1(f, '}
A_ONLY = {'vkCmdWriteTimestamp2', 'vkCmdBeginDebugUtilsLabelEXT', 'vkCmdEndDebugUtilsLabelEXT', 'vkCmdInsertDebugUtilsLabelEXT',
          'vkCmdSetCheckpointNV', 'vkCmdDebugMarkerBeginEXT', 'vkCmdDebugMarkerEndEXT', 'vkCmdDebugMarkerInsertEXT', 'vkCmdWriteBufferMarkerAMD', 'vkCmdWriteBufferMarker2AMD'}
# DXVK 的清單以外、但很普通又翻得過去的
MORE = {'vkCmdSetDeviceMask', 'vkCmdDispatchBase', 'vkCmdSetRenderingAttachmentLocations', 'vkCmdSetRenderingInputAttachmentIndices', 'vkCmdSetPatchControlPointsEXT',
        'vkCmdSetLogicOpEXT', 'vkCmdSetVertexInputEXT', 'vkCmdSetColorWriteEnableEXT', 'vkCmdSetColorBlendAdvancedEXT', 'vkCmdSetProvokingVertexModeEXT', 'vkCmdSetLineStipple',
        'vkCmdSetLineStippleEnableEXT', 'vkCmdSetDepthClipNegativeOneToOneEXT', 'vkCmdSetDepthClampRangeEXT', 'vkCmdSetAttachmentFeedbackLoopEnableEXT', 'vkCmdSetFragmentShadingRateKHR',
        'vkCmdPushConstants2', 'vkCmdPushDescriptorSet'}
# 第一個參數是取樣倍數：第二張卡要跟它的影像一樣套上限（VIPLE_MIRROR_ASYM_MSAA）
MS_ARG = {'vkCmdSetRasterizationSamplesEXT', 'vkCmdSetSampleMaskEXT'}
DISABLE = {'vkCmdBindDescriptorBufferEmbeddedSamplers2EXT', 'vkCmdBindDescriptorBufferEmbeddedSamplersEXT', 'vkCmdBindDescriptorBuffersEXT', 'vkCmdBindResourceHeapEXT', 'vkCmdBindSamplerHeapEXT',
           'vkCmdPushDataEXT', 'vkCmdSetDescriptorBufferOffsets2EXT', 'vkCmdSetDescriptorBufferOffsetsEXT',
           'vkQueueBindSparse', 'vkCopyMemoryToImage', 'vkCopyImageToMemory', 'vkCopyImageToImage', 'vkTransitionImageLayout', 'vkGetDescriptorEXT',
           'vkWriteResourceDescriptorsEXT', 'vkWriteSamplerDescriptorsEXT', 'vkGetImageViewHandleNVX', 'vkGetImageViewAddressNVX',
           'vkCmdBeginConditionalRenderingEXT', 'vkCmdEndConditionalRenderingEXT'}
# 呼叫完兩張卡之後要多做的事（影像屬主、layout 等）
EXTRA = {
    'vkCmdPushDescriptorSet': 'note_push_imgs(commandBuffer, descriptorWriteCount, pDescriptorWrites);',
    # mvs_note_resolve：resolve 進每眼各自的單層 XR swapchain（或先 resolve 到單層中間貼圖）時認眼睛陣列（viple_layer_mvx.inc）
    'vkCmdResolveImage': 'for (uint32_t i = 0; pRegions && i < regionCount; i++) {\n    img_note_copy_ext(srcImage, dstImage, pRegions[i].srcSubresource, pRegions[i].dstSubresource, pRegions[i].srcOffset, pRegions[i].dstOffset, pRegions[i].extent);\n    mvs_note_resolve(srcImage, dstImage, pRegions[i].srcSubresource, pRegions[i].dstSubresource);\n    ei_xfer(c, srcImage, dstImage, pRegions[i].srcSubresource, pRegions[i].dstSubresource, pRegions[i].extent.width, pRegions[i].extent.height);\n  }\n  s1_note_present_src(srcImage, dstImage);',
    'vkCmdResolveImage2': 'for (uint32_t i = 0; i < pResolveImageInfo->regionCount; i++) {\n    const VkImageResolve2 &r = pResolveImageInfo->pRegions[i];\n    img_note_copy_ext(pResolveImageInfo->srcImage, pResolveImageInfo->dstImage, r.srcSubresource, r.dstSubresource, r.srcOffset, r.dstOffset, r.extent);\n    mvs_note_resolve(pResolveImageInfo->srcImage, pResolveImageInfo->dstImage, r.srcSubresource, r.dstSubresource);\n    ei_xfer(c, pResolveImageInfo->srcImage, pResolveImageInfo->dstImage, r.srcSubresource, r.dstSubresource, r.extent.width, r.extent.height);\n  }\n  s1_note_present_src(pResolveImageInfo->srcImage, pResolveImageInfo->dstImage);',
    'vkCmdClearDepthStencilImage': 'img_cleared(image, rangeCount, pRanges);\n  note_img_layout(image, imageLayout);',
}

# 只在 Cb 上記一個狀態（不多拿鎖）
STATE = {
    'vkCmdSetDepthBoundsTestEnable': 'if (c) c->ei_dbounds = depthBoundsTestEnable ? 2 : 1;  // §EYE-INTER',
}

fns, rows, lists = [], [], {'mirror': [], 'a': [], 'off': []}
idx = 0
tab = []


def conv(v, plist):
    """參數 → 第二張卡要用的運算式；None＝翻不了"""
    if v.type in handles:
        if v.type not in MAP and v.type not in NULL_OK:
            return None
        if v.ptr == 0:
            return 't.h(%s)' % v.name
        if v.ptr == 1 and v.len:
            return 't.arr(%s, %s)' % (v.name, v.len)
        return None
    if v.type in members and need(v.type) and v.ptr == 1:
        if bad_struct(v.type):
            return None
        visit(v.type)
        return 't.arr(%s, %s)' % (v.name, v.len if v.len and v.len != 'null-terminated' else '1')
    if v.type in members and need(v.type):
        return None
    return v.name


for name, c in cmds.items():
    allnames = [name] + aliases.get(name, [])
    live = [n for n in allnames if ('PFN_' + n + ')') in hdr]
    if not live or (set(allnames) & manual):
        continue
    ps = [Var(p) for p in c.findall('param') if api_ok(p)]
    if ps[0].type not in ('VkDevice', 'VkQueue', 'VkCommandBuffer'):
        continue
    iscmd = name.startswith('vkCmd')
    used = bool(set(allnames) & dxvk)
    if name in CREATE or name in DESTROY or name in HOST_BOTH:
        kind = 'mirror'
    elif name in DISABLE:
        kind = 'off'
    elif name in A_ONLY or not iscmd:
        kind = 'a'
    elif used or name in MORE:
        kind = 'mirror'
    else:
        kind = 'off'
    args = [conv(p, ps) for p in ps[1:]] if kind == 'mirror' and iscmd else []
    if name in MS_ARG and args:
        args[0] = 'asym_ms(%s)' % args[0]
    if None in args:
        kind = 'off'
    if kind == 'a' and not iscmd:
        if used:
            lists['a'].append(name)
        continue  # 直接交給下一層，不必包
    ret = c.find('proto/type').text
    sig = ', '.join(p.decl for p in ps)
    call = ', '.join(p.name for p in ps)
    h0 = ps[0].name
    fn = 'gx_' + name[2:]
    pfn = live[0]
    b = ['VKAPI_ATTR %s VKAPI_CALL %s(%s) {' % (ret, fn, sig)]
    R = 'return ' if ret != 'void' else ''
    A = '((PFN_%s) gen_a(%d))' % (pfn, idx)
    B = '(PFN_%s) gen_b(%d)' % (pfn, idx)
    if kind == 'off':
        b += ['  hit("%s");' % name, '  split_disable("%s");' % name]
        if iscmd:
            b += ['  {', '    std::lock_guard lk(g.mu);', '    bind_flush(cb_of(%s), true, false);' % h0, '  }']  # 還沒送的 descriptor 綁定
        b += ['  %s%s(%s);' % (R, A, call)]
    elif kind == 'a':
        b += ['  hit("%s");' % name, '  %s%s(%s);' % (R, A, call)]
    elif name in CREATE:
        ci, ac, out = ps[1].name, ps[2].name, ps[3].name
        visit(ps[1].type)
        b += ['  std::lock_guard lk(g.mu);', '  hit("%s");' % name, '  ensure_b();', '  VkResult r = %s(%s);' % (A, call),
              '  if (r == VK_SUCCESS) { obj_new(3, K(*%s)); cs_note_bv(K(*%s), %s); }' % (out, out, ci) if name == 'vkCreateBufferView' else '',
              '  if (r == VK_SUCCESS && g.nvk_log) nvk_note_rp2(K(*%s), %s);' % (out, ci) if name == 'vkCreateRenderPass2' else '',  # 原生 Vulkan 引擎：記下 render pass 的內容（viple_layer_nvk.inc）
              '  if (r == VK_SUCCESS && g.dev_b) {', '    GenTx t;', '    %s bh = VK_NULL_HANDLE;' % ps[3].type, '    auto *bi = t.arr(%s, 1);' % ci, '    auto f = %s;' % B,
              '    if (t.ok && f && f(g.dev_b, bi, nullptr, &bh) == VK_SUCCESS) %s[K(*%s)] = K(bh);' % (CREATE[name], out), '    else miss("%s");' % name, '  }', '  return r;']
    elif name in DESTROY:
        o = ps[1]
        m = DESTROY[name]
        b += ['  std::lock_guard lk(g.mu);', '  hit("%s");' % name, '  auto it = %s.find(K(%s));' % (m, o.name),
              '  if (it != %s.end()) {' % m, '    if (auto f = %s) s1b_defer([f, d = g.dev_b, b = as_h<%s>(it->second)] { f(d, b, nullptr); });' % (B, o.type), '    %s.erase(it);' % m, '  }',
              '  obj_dead(3, K(%s));\n  cs_forget_bv(K(%s));' % (o.name, o.name) if name == 'vkDestroyBufferView' else '',
              '  %s(%s);' % (A, call)]
    elif name in HOST_BOTH:
        b += ['  std::lock_guard lk(g.mu);', '  hit("%s");' % name, '  GenTx t;', '  auto bh = t.h(%s);' % ps[1].name, '  auto f = %s;' % B, '  if (t.ok && bh && f) f(g.dev_b, bh);', '  return %s(%s);' % (A, call)]
    else:
        bcall = ', '.join(['c->b'] + args)
        tr = any(a.startswith('t.') for a in args)
        # 第二張卡的錄製在另一條執行緒：參數全是數值或 handle 就編進佇列，有指標的先等佇列做完再直接呼叫（少數常用的另外寫）
        plain = all(p.ptr == 0 and '[' not in p.decl for p in ps[1:])
        bq = BQ_SPECIAL.get(name, 'bq_call(f, ' if plain else 'bq_drain(), f(')
        if name in DRAW:
            b += ['  std::unique_lock lk(g.mu);', '  hit("%s");' % name, '  Cb *c = cb_of(%s);' % h0, '  split_prepare_read(lk, c, %s, VK_NULL_HANDLE);' % h0, '  bool to_a = true, to_b = false;',
                  '  split_draw_flags(c, &to_a, &to_b);', '  if (c) c->rp_draws++;', '  if (to_b) {']
        elif name in DISP:
            d_kind = 1 if name == 'vkCmdDispatchIndirect' else 2
            gx_e, gy_e, gz_e = ('0', '0', '0') if d_kind == 1 else (ps[4].name, ps[5].name, ps[6].name)
            b += ['  std::unique_lock lk(g.mu);', '  hit("%s");' % name, '  Cb *c = cb_of(%s);' % h0, '  split_prepare_read(lk, c, %s, VK_NULL_HANDLE);' % h0,
                  '  bool from_cs_split = false;',
                  '  int eye = c ? cs_dispatch_route(c, %d, %s, %s, %s, &from_cs_split) : 2;' % (d_kind, gx_e, gy_e, gz_e),
                  '  if (eye == 2 && c) eye = cs_eye(c, %s);' % gx_e,
                  '  img_note_dispatch(c, eye);',
                  '  const bool to_a = eye != 1;',
                  '  bind_flush(c, to_a, eye != 0);',
                  '  bool did_b = false;',
                  '  const uint8_t rp_s = (eye != 0 && c && c->b_recording && c->b_ok && (PFN_%s) gen_b(%d)) ? (uint8_t) (eye == 1 ? 1 : 2) : 0;' % (pfn, idx),
                  '  if (eye != 0 && c && c->b_recording && c->b_ok) {']
        else:
            hot = name not in EXTRA and 'PushDescriptor' not in name
            b += (['  Cb *c = cb_hot(%s);' % h0] + (['  HotLock lk(g.mu);'] if tr else []) + ['  hit("%s");' % name] + (['  ' + STATE[name]] if name in STATE else []) if hot else ['  std::lock_guard lk(g.mu);', '  hit("%s");' % name, '  Cb *c = cb_of(%s);' % h0]) + (['  bind_flush(c, true, true);'] if 'PushDescriptor' in name else []) + ([] if name in ('vkCmdResolveImage', 'vkCmdResolveImage2') else ['  if (c && c->b_recording) {'])
        if name in ('vkCmdResolveImage', 'vkCmdResolveImage2'):
            if name == 'vkCmdResolveImage':
                src_e, dst_e, reg_n = 'srcImage', 'dstImage', 'regionCount'
                sz_b = ['    if (rptime_cfg()) {', '      rpk = rptime_copy_key(c, K(srcImage), K(dstImage), 6);',
                        '      if (regionCount && pRegions) { rpw = pRegions[0].extent.width; rph = pRegions[0].extent.height; rpl = pRegions[0].dstSubresource.layerCount ? pRegions[0].dstSubresource.layerCount : 1; }',
                        '    }']
            else:
                src_e, dst_e, reg_n = 'pResolveImageInfo->srcImage', 'pResolveImageInfo->dstImage', 'pResolveImageInfo->regionCount'
                sz_b = ['    if (rptime_cfg() && pResolveImageInfo) {', '      rpk = rptime_copy_key(c, K(pResolveImageInfo->srcImage), K(pResolveImageInfo->dstImage), 6);',
                        '      if (pResolveImageInfo->regionCount && pResolveImageInfo->pRegions) { rpw = pResolveImageInfo->pRegions[0].extent.width; rph = pResolveImageInfo->pRegions[0].extent.height; rpl = pResolveImageInfo->pRegions[0].dstSubresource.layerCount ? pResolveImageInfo->pRegions[0].dstSubresource.layerCount : 1; }',
                        '    }']
            b += ['  EiGenHold ei_hold;  // §EYE-INTER', '  uint64_t rpk = 0; uint32_t rpw = 0, rph = 0, rpl = 1;', '  bool rp_b = false;'] + sz_b
            b += ['  if (c && c->b_recording) {', '    auto f = %s;' % B, '    GenTx t;']
            names = []
            for k, a in enumerate(args):
                if a.startswith('t.'):
                    b += ['    auto v%d = %s;' % (k, a)]
                    names.append('v%d' % k)
                else:
                    names.append(a)
            b += ['    if (t.skip) vs_gen_skip("%s");' % name,
                  '    else if (t.ok && f) { rp_b = true; if (rptime_cfg()) rptime_copy_begin(c, 1, rpk, rpw, rph, rpl, %s, 2); bq_drain(); f(%s); if (rptime_cfg()) rptime_copy_end(c, 1); }' % (reg_n, ', '.join(['c->b'] + names)),
                  '    else b_state_bad(c, "%s");' % name, '  }']
            b += ['  if (rptime_cfg()) rptime_copy_begin(c, 0, rpk, rpw, rph, rpl, %s, rp_b ? 2 : 0);' % reg_n,
                  '  %s(%s);' % (A, call),
                  '  if (rptime_cfg()) rptime_copy_end(c, 0);']
        else:
            b += ['    auto f = %s;' % B]
            if tr:
                b += ['    GenTx t;']
                names = []
                for k, a in enumerate(args):
                    if a.startswith('t.'):
                        b += ['    auto v%d = %s;' % (k, a)]
                        names.append('v%d' % k)
                    else:
                        names.append(a)
                # t.skip：用到只有第一張卡需要、B 上沒配置的影像（viple_layer_vsave.inc），B 上整筆跳過，不算狀態不完整
                if name in DISP:
                    b += ['    if (t.skip) vs_gen_skip("%s");' % name,
                          '    else if (t.ok && f) { if (rptime_cfg()) rptime_disp_pre(c, 1, c->cs_pipe, rp_s, %s, %s, %s); %s%s); did_b = true; }' % (gx_e, gy_e, '1' if d_kind == 1 else gz_e, bq, ', '.join(['c->b'] + names)),
                          '    else b_state_bad(c, "%s");' % name]
                else:
                    b += ['    if (t.skip) vs_gen_skip("%s");' % name, '    else if (t.ok && f) %s%s);' % (bq, ', '.join(['c->b'] + names)), '    else b_state_bad(c, "%s");' % name]
            else:
                if name in DISP:
                    b += ['    if (f) { if (rptime_cfg()) rptime_disp_pre(c, 1, c->cs_pipe, rp_s, %s, %s, %s); %s%s); did_b = true; }' % (gx_e, gy_e, '1' if d_kind == 1 else gz_e, bq, bcall),
                          '    else b_state_bad(c, "%s");' % name]
                else:
                    b += ['    if (f) %s%s);' % (bq, bcall), '    else b_state_bad(c, "%s");' % name]
            b += ['  }']
            if name in DISP:
                b += ['  if (!to_a && !did_b) bind_flush(c, true, false);',
                      '  const int cs_re = did_b ? eye : (to_a ? 0 : 2);',
                      '  if (cs_re >= 0 && cs_re <= 2) g.cs_n[cs_re]++;',
                      '  if (from_cs_split && (eye == 0 || (eye == 1 && did_b))) g_mp.n_cs_half.fetch_add(1, std::memory_order_relaxed);',
                      '  if (to_a || !did_b) {',
                      '    if (rptime_cfg() && c) rptime_disp_pre(c, 0, c->cs_pipe, did_b ? (uint8_t) (eye == 1 ? 1 : 2) : 0, %s, %s, %s);' % (gx_e, gy_e, '1' if d_kind == 1 else gz_e),
                      '    %s(%s);' % (A, call),
                      '  }']
            else:
                b += [('  if (to_a) ' if name in DRAW else '  ') + '%s(%s);' % (A, call)]
    if name in EXTRA:
        b += ['  ' + EXTRA[name]]
    b += ['}', '']
    fns += b
    tab.append('  {"%s"},' % '", "'.join(live))
    for n in live:
        rows.append('    {"%s", (PFN_vkVoidFunction) Ent<%s>::call},' % (n, fn))
    if used or kind != 'off':
        lists[{'a': 'a', 'off': 'off', 'mirror': 'mirror'}[kind]].append(name)
    idx += 1

for r in ('VkPushConstantsInfo', 'VkPushDescriptorSetInfo', 'VkBindDescriptorSetsInfo', 'VkDescriptorSetLayoutCreateInfo'):  # 手寫的包裝要用的
    visit(r)
# 掛在 pNext 上的結構：只收能接在用得到的結構後面、而且翻得過去的
chain = OrderedDict()
changed = True
while changed:
    changed = False
    for n, s in structs.items():
        ext = (s.get('structextends') or '').split(',')
        st = next((m.values for m in members[n] if m.name == 'sType'), None)
        if n in chain or not st or st not in hdr or not set(map(canon, ext)) & set(reach) or bad_struct(n):
            continue
        chain[n] = st
        visit(n)
        changed = True

tx = ['// SPDX-License-Identifier: GPL-3.0-only', '// 由 gen/gen_wrap.py 產生，不要手改', '#define GEN_FN_COUNT %d' % idx, 'static const char *const kGenNames[GEN_FN_COUNT][3] = {'] + tab + ['};', '']
MANUAL_TX = {'VkWriteDescriptorSet', 'VkDescriptorSetLayoutBinding'}  # 指標有沒有效要看 descriptorType，手寫在 viple_layer_dx.inc
decl = ['// SPDX-License-Identifier: GPL-3.0-only', '// 由 gen/gen_wrap.py 產生，不要手改'] + ['void gtx(GenTx &t, %s &s);' % n for n in reach]
tx += ['', 'size_t gen_chain_size(VkStructureType st) {', '  switch (st) {'] + ['    case %s: return sizeof(%s);' % (st, n) for n, st in chain.items()] + ['    default: return 0;', '  }', '}']
tx += ['void gen_chain_tx(GenTx &t, VkBaseOutStructure *p) {', '  switch (p->sType) {']
tx += ['    case %s: gtx(t, *(%s *) p); break;' % (st, n) for n, st in chain.items() if any(m.name != 'pNext' and need(m.type) for m in members[n])]
tx += ['    default: break;', '  }', '}', '']
for n in reach:
    if n in MANUAL_TX:
        continue
    o = []
    for m in members[n]:
        if m.name == 'pNext':
            o.append('  s.pNext = t.chain(s.pNext);')
        elif m.type in handles and not m.arr:
            if m.ptr == 0:
                o.append('  s.%s = t.h(s.%s);' % (m.name, m.name))
            elif m.ptr == 1 and m.len and re.match(r'^\w+$', m.len):
                o.append('  s.%s = t.arr(s.%s, s.%s);' % (m.name, m.name, m.len))
            else:
                o.append('  t.ok = false;')
        elif m.type in members and need(m.type) and m.type in reach:
            if m.ptr == 0 and not m.arr:
                o.append('  gtx(t, s.%s);' % m.name)
            elif m.ptr == 1:
                ln = 's.' + m.len if m.len and re.match(r'^\w+$', m.len) else '1'
                o.append('  s.%s = t.arr(s.%s, %s);' % (m.name, m.name, ln))
            else:
                o.append('  t.ok = false;')
    if bad_struct(n) or structs[n].get('category') == 'union':
        o = ['  t.ok = false;  // 含有第二張卡翻不了的 handle']
    tx += ['void gtx(GenTx &t, %s &s) {' % n] + (o or ['  (void) t, (void) s;']) + ['}']
W = lambda f, x: open('%s/%s' % (OUT, f), 'w', encoding='utf-8', newline='\n').write(x)
W('viple_gen_decl.inc', '\n'.join(decl) + '\n')
W('viple_gen_tx.inc', '\n'.join(tx) + '\n')
W('viple_gen_fn.inc', '// SPDX-License-Identifier: GPL-3.0-only\n// 由 gen/gen_wrap.py 產生，不要手改\n' + '\n'.join(fns))
W('viple_gen_hooks.inc', '// SPDX-License-Identifier: GPL-3.0-only\n// 由 gen/gen_wrap.py 產生，不要手改\n' + '\n'.join(rows) + '\n')
md = ['# DXVK 會用到的裝置層級函式（由 gen_wrap.py 產生）', '', '手寫的包裝另外列：' + '、'.join(sorted(manual & (dxvk | {n for n in manual if n.startswith('vkCmd')}))), '']
for k, t in (('mirror', '鏡像到第二張卡（產生的包裝）'), ('a', '只走第一張卡'), ('off', '碰到就停用分眼')):
    md += ['## %s：%d 個' % (t, len(lists[k])), '', '、'.join(sorted(lists[k])), '']
# §REVIEW-1215 R030：不修——W() 自己會接 OUT，'CLASSES.md' 本來就寫進輸出目錄；再接一次 OUT 會開不到檔、整個產生步驟失敗
W('gen/CLASSES.md' if OUT == SRC else 'CLASSES.md', '\n'.join(md))
print('包裝 %d 個；鏡像 %d、只走 A %d、停用分眼 %d；結構 %d、pNext %d' % (idx, len(lists['mirror']), len(lists['a']), len(lists['off']), len(reach), len(chain)))
