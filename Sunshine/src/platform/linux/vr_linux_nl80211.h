/**
 * @file src/platform/linux/vr_linux_nl80211.h
 * @brief §HOTSPOT-5G-FALLBACK（2026-12-22）：向 nl80211 問「這張無線網卡能不能用某個 6 GHz 頻道」的訊息組裝與解析（純邏輯）。
 *
 * 背景（2026-12-22 實測）：Steam Frame 的 6 GHz 熱點宣告法規功率類型 VLP（very low power）。Intel AX210 在 Linux 的 6 GHz 頻道
 * 帶 NO_6GHZ_VLP_CLIENT（「這個頻道不可以連 VLP 的 AP」），核心收得到信標、但標成不能用，不列進掃描結果，NetworkManager 永遠看不到。
 * 先問頻道旗標就能馬上知道連不了，不必試 40 秒。
 *
 * 只處理 bytes、不碰 socket：收送在 vr_linux_hotspot.cpp（不連結 libnl）。單元測試（tests/linux_vr/test_hotspot.cpp）直接 include 這個檔，
 * 也不 include 核心標頭，在別的平台上一樣編得過。查詢不需要 root。
 */
#pragma once

// standard includes
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace platf::linux_hotspot::nl {
  // 數值抄自核心的 include/uapi/linux/{netlink,genetlink,nl80211}.h（uapi 的編號不會變）。不用建置環境的標頭：
  // NO_6GHZ_VLP_CLIENT 是較新的名字（舊標頭叫 NO_UHB_VLP_CLIENT，同一個值；更舊的沒有），而且是 enum，沒辦法用 #ifdef 判斷有沒有。
  constexpr std::size_t kNlHdr = 16;  ///< sizeof(nlmsghdr)：len u32、type u16、flags u16、seq u32、pid u32
  constexpr std::size_t kGenlHdr = 4;  ///< sizeof(genlmsghdr)
  constexpr std::size_t kAttrHdr = 4;  ///< sizeof(nlattr)
  constexpr std::uint16_t kNlmsgError = 2;
  constexpr std::uint16_t kNlmsgDone = 3;
  constexpr std::uint16_t kNlmFRequest = 0x001;
  constexpr std::uint16_t kNlmFDump = 0x300;
  constexpr std::uint16_t kNlmFDumpIntr = 0x010;
  constexpr std::uint16_t kAttrTypeMask = 0x3FFF;  ///< 去掉 NLA_F_NESTED／NLA_F_NET_BYTEORDER

  constexpr std::uint16_t kGenlIdCtrl = 16;
  constexpr std::uint8_t kCtrlCmdGetFamily = 3;
  constexpr std::uint16_t kCtrlAttrFamilyId = 1;
  constexpr std::uint16_t kCtrlAttrFamilyName = 2;

  constexpr std::uint8_t kCmdGetWiphy = 1;
  constexpr std::uint16_t kAttrIfindex = 3;
  constexpr std::uint16_t kAttrWiphyBands = 22;
  constexpr std::uint16_t kAttrSplitWiphyDump = 174;
  constexpr std::uint16_t kBandAttrFreqs = 1;
  constexpr std::uint16_t kFreqAttrFreq = 1;  ///< u32，MHz
  constexpr std::uint16_t kFreqAttrDisabled = 2;  ///< 旗標（沒有內容）
  /// 旗標：這個頻道不可以連 VLP 的 AP。enum nl80211_frequency_attr 從 0 數：…PSD＝28、DFS_CONCURRENT＝29、NO_6GHZ_VLP_CLIENT＝30、
  /// NO_6GHZ_AFC_CLIENT＝31、CAN_MONITOR＝32（2026-12-22 用 torvalds/linux master 的標頭逐項數過）
  constexpr std::uint16_t kFreqAttrNo6GhzVlpClient = 30;

  struct bytes_t {
    const std::uint8_t *p = nullptr;
    std::size_t n = 0;
  };

  template<class T>
  T rd(const std::uint8_t *p) {
    T v;
    std::memcpy(&v, p, sizeof(v));
    return v;
  }

  /// 走訪屬性。長度欄位不合理（小於標頭、超出範圍）就停下來回 false，不讀界外
  template<class F>
  bool for_attrs(bytes_t b, F &&f) {
    std::size_t i = 0;
    while (b.n - i >= kAttrHdr) {
      const std::size_t len = rd<std::uint16_t>(b.p + i);
      const auto type = static_cast<std::uint16_t>(rd<std::uint16_t>(b.p + i + 2) & kAttrTypeMask);
      if (len < kAttrHdr || len > b.n - i) {
        return false;
      }
      f(type, bytes_t {b.p + i + kAttrHdr, len - kAttrHdr});
      const std::size_t step = (len + 3) & ~std::size_t {3};
      if (step >= b.n - i) {
        return true;  // 最後一個屬性可以沒有補齊
      }
      i += step;
    }
    return i == b.n;
  }

  struct chan_t {
    std::uint32_t mhz = 0;
    bool disabled = false;
    bool no_vlp_client = false;
  };

  /// 一次查詢累積的結果（一個 dump 會分成好幾個 datagram）
  struct reply_t {
    std::uint16_t family_id = 0;  ///< GETFAMILY 的回答
    std::vector<chan_t> chans;  ///< GET_WIPHY 的回答
    bool done = false;  ///< dump 完整結束（NLMSG_DONE、沒有錯誤）
    bool failed = false;  ///< 核心回錯誤、訊息壞掉或截斷、dump 途中設定變了：整份不可信
  };

  namespace detail {
    inline bool parse_bands(bytes_t bands, reply_t &out) {
      bool ok = true;
      ok = for_attrs(bands, [&](std::uint16_t, bytes_t band) {
        ok = for_attrs(band, [&](std::uint16_t t, bytes_t freqs) {
          if (t != kBandAttrFreqs) {
            return;
          }
          ok = for_attrs(freqs, [&](std::uint16_t, bytes_t one) {
            chan_t c;
            ok = for_attrs(one, [&](std::uint16_t a, bytes_t v) {
              if (a == kFreqAttrFreq && v.n >= 4) {
                c.mhz = rd<std::uint32_t>(v.p);
              } else if (a == kFreqAttrDisabled) {
                c.disabled = true;
              } else if (a == kFreqAttrNo6GhzVlpClient) {
                c.no_vlp_client = true;
              }
            }) && ok;
            if (c.mhz != 0) {
              out.chans.push_back(c);
            }
          }) && ok;
        }) && ok;
      }) && ok;
      return ok;
    }
  }  // namespace detail

  /**
   * @brief 解析一個 netlink datagram，累積到 out。
   * @param family 期待的訊息類型：kGenlIdCtrl（GETFAMILY）或 nl80211 的 family id（GET_WIPHY）
   * @param seq 我們送出的序號；別的序號（上一次查詢的殘留）略過
   */
  inline void parse_datagram(bytes_t b, std::uint16_t family, std::uint32_t seq, reply_t &out) {
    std::size_t i = 0;
    while (i < b.n) {
      if (b.n - i < kNlHdr) {
        out.failed = true;
        return;
      }
      const std::uint8_t *h = b.p + i;
      const std::size_t len = rd<std::uint32_t>(h);
      const auto type = rd<std::uint16_t>(h + 4);
      const auto flags = rd<std::uint16_t>(h + 6);
      if (len < kNlHdr || len > b.n - i) {
        out.failed = true;
        return;
      }
      const bytes_t body {h + kNlHdr, len - kNlHdr};
      if (rd<std::uint32_t>(h + 8) == seq) {
        if (flags & kNlmFDumpIntr) {
          out.failed = true;
        }
        if (type == kNlmsgError || type == kNlmsgDone) {
          // 內容的第一個 int 是錯誤碼（0＝成功；DONE 可能沒有內容）
          if (body.n >= 4 ? rd<std::int32_t>(body.p) != 0 : type == kNlmsgError) {
            out.failed = true;
          }
          if (type == kNlmsgDone) {
            out.done = true;
          }
        } else if (type == family) {
          if (body.n < kGenlHdr) {
            out.failed = true;
            return;
          }
          bool ok = true;
          ok = for_attrs({body.p + kGenlHdr, body.n - kGenlHdr}, [&](std::uint16_t t, bytes_t v) {
            if (family == kGenlIdCtrl) {
              if (t == kCtrlAttrFamilyId && v.n >= 2) {
                out.family_id = rd<std::uint16_t>(v.p);
              }
            } else if (t == kAttrWiphyBands) {
              ok = detail::parse_bands(v, out) && ok;
            }
          }) && ok;
          if (!ok) {
            out.failed = true;
          }
        }
      }
      const std::size_t step = (len + 3) & ~std::size_t {3};
      if (step >= b.n - i) {
        return;
      }
      i += step;
    }
  }

  namespace detail {
    inline void put(std::vector<std::uint8_t> &m, const void *p, std::size_t n) {
      const auto *b = static_cast<const std::uint8_t *>(p);
      m.insert(m.end(), b, b + n);
    }

    template<class T>
    void put_v(std::vector<std::uint8_t> &m, T v) {
      put(m, &v, sizeof(v));
    }
  }  // namespace detail

  inline void put_attr(std::vector<std::uint8_t> &m, std::uint16_t type, const void *p, std::size_t n) {
    detail::put_v<std::uint16_t>(m, static_cast<std::uint16_t>(kAttrHdr + n));
    detail::put_v<std::uint16_t>(m, type);
    detail::put(m, p, n);
    m.resize((m.size() + 3) & ~std::size_t {3});
  }

  inline std::vector<std::uint8_t> request(std::uint16_t family, std::uint8_t cmd, bool dump, std::uint32_t seq, const std::vector<std::uint8_t> &attrs) {
    std::vector<std::uint8_t> m;
    detail::put_v<std::uint32_t>(m, static_cast<std::uint32_t>(kNlHdr + kGenlHdr + attrs.size()));
    detail::put_v<std::uint16_t>(m, family);
    detail::put_v<std::uint16_t>(m, static_cast<std::uint16_t>(kNlmFRequest | (dump ? kNlmFDump : 0)));
    detail::put_v<std::uint32_t>(m, seq);
    detail::put_v<std::uint32_t>(m, 0);  // pid：核心自己填
    const std::uint8_t genl[kGenlHdr] = {cmd, 1, 0, 0};
    detail::put(m, genl, sizeof(genl));
    m.insert(m.end(), attrs.begin(), attrs.end());
    return m;
  }

  /// 問 nl80211 的 generic netlink family id
  inline std::vector<std::uint8_t> request_family(std::uint32_t seq) {
    static constexpr char name[] = "nl80211";
    std::vector<std::uint8_t> a;
    put_attr(a, kCtrlAttrFamilyName, name, sizeof(name));  // 含結尾的 0
    return request(kGenlIdCtrl, kCtrlCmdGetFamily, false, seq, a);
  }

  /// 問一張介面所屬 wiphy 的能力。要用分段的 dump：不分段時核心不附 VLP 之類較新的頻道旗標；ifindex 讓核心只回這一張
  inline std::vector<std::uint8_t> request_wiphy(std::uint16_t family, std::uint32_t seq, std::uint32_t ifindex) {
    std::vector<std::uint8_t> a;
    put_attr(a, kAttrIfindex, &ifindex, sizeof(ifindex));
    put_attr(a, kAttrSplitWiphyDump, nullptr, 0);
    return request(family, kCmdGetWiphy, true, seq, a);
  }

  /// 這張網卡能不能連熱點的 6 GHz 頻道
  enum class six_ghz_e : std::uint8_t {
    unknown,  ///< 沒問、問不到、回答不完整：照舊連連看
    ok,
    no_channel,  ///< 網卡沒有這個頻道（或整個 6 GHz）
    disabled,  ///< 法規把這個頻道關掉
    vlp_not_allowed,  ///< 這個頻道不可以連 VLP 的 AP
  };

  inline bool six_ghz_blocked(six_ghz_e s) {
    return s == six_ghz_e::no_channel || s == six_ghz_e::disabled || s == six_ghz_e::vlp_not_allowed;
  }

  inline const char *six_ghz_name(six_ghz_e s) {
    switch (s) {
      case six_ghz_e::unknown:
        return "unknown";
      case six_ghz_e::ok:
        return "ok";
      case six_ghz_e::no_channel:
        return "the card has no such 6 GHz channel";
      case six_ghz_e::disabled:
        return "the 6 GHz channel is disabled by the regulatory rules";
      case six_ghz_e::vlp_not_allowed:
        return "the driver does not allow joining a very-low-power (VLP) access point on this 6 GHz channel";
    }
    return "?";
  }

  /**
   * @brief 由頻道旗標判斷。
   * @param mhz 熱點的頻率；0＝不知道（client 沒送頻道）：整個 6 GHz 沒有任何一個能用的頻道才算不能用
   * @details 頭盔的熱點實測都宣告 VLP，但協定沒有帶這一項，這裡也不可能事先知道。萬一熱點其實不是 VLP（例如室內低功率 LPI），
   *          帶 VLP 旗標的網卡本來連得上，也會被算成不能用、改走 5 GHz：代價是少了 6 GHz 的頻寬，不是連不上。
   *          核心太舊沒有 VLP 這個屬性時分不出來，頻道存在、沒關掉就回 ok（照舊連）。
   */
  inline six_ghz_e judge_6ghz(const reply_t &r, std::uint32_t mhz) {
    if (r.failed || !r.done || r.chans.empty()) {
      return six_ghz_e::unknown;
    }
    auto worst = six_ghz_e::no_channel;
    for (const auto &c : r.chans) {
      if (mhz != 0 ? c.mhz != mhz : (c.mhz < 5925 || c.mhz > 7125)) {
        continue;
      }
      if (!c.disabled && !c.no_vlp_client) {
        return six_ghz_e::ok;
      }
      worst = !c.disabled ? six_ghz_e::vlp_not_allowed : worst == six_ghz_e::no_channel ? six_ghz_e::disabled : worst;
    }
    return worst;
  }
}  // namespace platf::linux_hotspot::nl
