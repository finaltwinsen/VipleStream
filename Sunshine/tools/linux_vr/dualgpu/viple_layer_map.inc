// SPDX-License-Identifier: GPL-3.0-only
// 第 2b 階段：handle 對照表。每個 draw 要查好幾次，std::unordered_map 的除法與跳節點太慢，改成開放定址（線性探測、倒退刪除）。
// 介面照用到的部分做得和 std::unordered_map 一樣。注意：插入會搬動元素，不可以跨插入保留參照。
template <class V>
struct HMapT {
  struct Kv {
    uint64_t first = ~0ull;
    V second {};
  };
  using iterator = Kv *;
  static constexpr uint64_t kEmpty = ~0ull;  // Vulkan handle 不會是這個值

  struct It {
    Kv *p, *e;
    void skip() {
      while (p != e && p->first == kEmpty) ++p;
    }
    It &operator++() {
      ++p;
      skip();
      return *this;
    }
    Kv &operator*() const { return *p; }
    Kv *operator->() const { return p; }
    bool operator!=(const It &o) const { return p != o.p; }
    bool operator==(const It &o) const { return p == o.p; }
  };

  std::vector<Kv> t;
  size_t n = 0;
  size_t mask = 0;
  static uint64_t mix(uint64_t k) { return (k * 0x9E3779B97F4A7C15ull) >> 20; }

  size_t slot(uint64_t k) const {  // t 不可以是空的
    size_t i = mix(k) & mask;
    while (t[i].first != k && t[i].first != kEmpty) i = (i + 1) & mask;
    return i;
  }
  void prefetch(uint64_t k) const {
    if (t.empty()) return;
    const char *p = (const char *) &t[mix(k) & mask];
    __builtin_prefetch(p, 1);
    __builtin_prefetch(p + sizeof(Kv) - 1, 1);
  }
  It end() const { return {(Kv *) t.data() + t.size(), (Kv *) t.data() + t.size()}; }
  It begin() const {
    It i {(Kv *) t.data(), (Kv *) t.data() + t.size()};
    i.skip();
    return i;
  }
  It find(uint64_t k) const {
    if (t.empty()) return end();
    size_t i = slot(k);
    if (t[i].first != k || k == kEmpty) return end();
    return {(Kv *) t.data() + i, (Kv *) t.data() + t.size()};
  }
  V *get(uint64_t k) const {
    if (t.empty()) return nullptr;
    size_t i = slot(k);
    return t[i].first == k ? (V *) &t[i].second : nullptr;
  }
  size_t count(uint64_t k) const { return get(k) ? 1 : 0; }
  size_t size() const { return n; }
  bool empty() const { return n == 0; }
  void clear() {
    t.clear();
    n = mask = 0;
  }
  void grow() {
    std::vector<Kv> o;
    o.swap(t);
    t.resize(o.empty() ? 64 : o.size() * 2);
    mask = t.size() - 1;
    for (auto &kv : o)
      if (kv.first != kEmpty) t[slot(kv.first)] = std::move(kv);
  }
  V &operator[](uint64_t k) {
    if (t.empty() || (n + 1) * 10 > t.size() * 6) {
      if (V *v = get(k)) return *v;
      grow();
    }
    size_t i = slot(k);
    if (t[i].first != k) t[i].first = k, t[i].second = V {}, n++;
    return t[i].second;
  }
  size_t erase(uint64_t k) {
    if (t.empty()) return 0;
    size_t i = slot(k);
    if (t[i].first != k) return 0;
    for (size_t j = (i + 1) & mask; t[j].first != kEmpty; j = (j + 1) & mask) {
      size_t h = mix(t[j].first) & mask;
      if (((j - h) & mask) >= ((j - i) & mask)) t[i] = std::move(t[j]), i = j;
    }
    t[i].first = kEmpty;
    t[i].second = V {};
    n--;
    return 1;
  }
  void erase(It i) { erase(i->first); }
};
using HMap = HMapT<uint64_t>;
