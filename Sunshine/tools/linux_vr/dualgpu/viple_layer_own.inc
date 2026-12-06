// SPDX-License-Identifier: GPL-3.0-only
// 第 1c 階段：每塊 VkDeviceMemory 一張「資料屬於哪張卡」的區間表，跟著記憶體的位元組範圍走。
//   0＝沒有 GPU 寫過（CPU 上傳的資料，兩邊各有一份）
//   1＝只有 A 的內容是對的（query 結果、眼睛 RT 左半拷出來的列段）
//   2＝只有 B 的內容是對的（眼睛 RT 右半拷出來的列段）
//   3＝GPU 寫過、兩邊各自都算出同一份（fill、update、一般 copy）
// 只在持有 g.mu 時使用；在「提交」的順序上更新（錄製時只記操作，送出時才套用），
// 所以會沿著中間的 buffer、跨 command buffer、跨提交傳下去。
void own_set(OwnMap &m, uint64_t a, uint64_t b, uint8_t o) {
  if (a >= b) return;
  auto it = m.lower_bound(a);
  if (it != m.begin()) {
    auto p = std::prev(it);
    if (p->second.end > a) {
      OwnSeg old = p->second;
      p->second.end = a;
      if (old.end > b) m.emplace(b, old);
    }
  }
  it = m.lower_bound(a);
  while (it != m.end() && it->first < b) {
    OwnSeg s = it->second;
    it = m.erase(it);
    if (s.end > b) {
      m.emplace(b, s);
      break;
    }
  }
  if (o == OWN_CPU) return;
  it = m.lower_bound(b);
  if (it != m.end() && it->first == b && it->second.o == o) {
    b = it->second.end;
    m.erase(it);
  }
  it = m.lower_bound(a);
  if (it != m.begin()) {
    auto p = std::prev(it);
    if (p->second.end == a && p->second.o == o) {
      p->second.end = b;
      return;
    }
  }
  m[a] = {b, o};
}

// 依序列出 [a,b) 的每一段（含沒登記的 OWN_CPU 段）
template <class F>
void own_each(const OwnMap *m, uint64_t a, uint64_t b, F fn) {
  if (a >= b) return;
  if (!m || m->empty()) {
    fn(a, b, (uint8_t) OWN_CPU);
    return;
  }
  uint64_t p = a;
  auto it = m->upper_bound(a);
  if (it != m->begin()) --it;
  for (; it != m->end() && it->first < b; ++it) {
    if (it->second.end <= p) continue;
    uint64_t s = std::max(p, it->first), e = std::min(b, it->second.end);
    if (s > p) fn(p, s, (uint8_t) OWN_CPU);
    fn(s, e, it->second.o);
    p = e;
    if (p >= b) return;
  }
  if (p < b) fn(p, b, (uint8_t) OWN_CPU);
}

const OwnMap *own_find(uint64_t mem) {
  auto it = g.own.find(mem);
  return it == g.own.end() ? nullptr : &it->second;
}
