/**
 * @file src/platform/linux/vr_pcie_sysfs.h
 * @brief §VR-PCIE-LINK：從 Linux sysfs（/sys/bus/pci/devices/<BDF>）沿 parent 往上爬到 root port，
 *        讀取每一段鏈路的 current/max 速度與寬度、找出路徑上最窄一段（以 max 計算，避免 GPU 閒置省電降速誤判），
 *        並判斷 GPU 是否接在晶片組或 PCIe switch 後面。純函式實作，方便單元測試以假 sysfs 目錄樹驗證。
 */
#pragma once

// standard includes
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

// local includes
#include "src/vr/vr_dualgpu_decision.h"

namespace platf::linux_vr::pcie_sysfs {

  struct hop_t {
    std::string bdf;
    uint32_t vendor = 0;
    uint32_t device = 0;
    uint32_t pci_class = 0;
    uint32_t cur_gen = 0;
    uint32_t cur_width = 0;
    uint32_t max_gen = 0;
    uint32_t max_width = 0;

    bool is_bridge() const {
      // PCI Base Class 0x06 (Bridge), Subclass 0x04 (PCI-to-PCI Bridge)
      return (pci_class >> 8) == 0x0604u;
    }
  };

  struct result_t {
    uint32_t cur_gen = 0;
    uint32_t cur_width = 0;
    uint32_t max_gen = 0;
    uint32_t max_width = 0;
    uint32_t narrowest_gen = 0;
    uint32_t narrowest_width = 0;
    ::vr::dualgpu::chipset_e chipset = ::vr::dualgpu::chipset_e::unknown;
    double narrowest_bw_gbps = 0.0;
    std::vector<hop_t> path;  ///< index 0 是 GPU 本身，接著依序往上到 root port
  };

  namespace detail {
    inline std::string_view trim(std::string_view s) {
      const auto first = s.find_first_not_of(" \t\r\n");
      if (first == std::string_view::npos) {
        return {};
      }
      const auto last = s.find_last_not_of(" \t\r\n");
      return s.substr(first, last - first + 1);
    }

    inline std::optional<std::string> read_text(const std::filesystem::path &p) {
      std::error_code ec;
      if (!std::filesystem::is_regular_file(p, ec)) {
        return std::nullopt;
      }
      std::ifstream in(p, std::ios::in);
      if (!in.is_open()) {
        return std::nullopt;
      }
      std::string line;
      std::getline(in, line);
      return std::string(trim(line));
    }

    inline bool is_hex_str(std::string_view s) {
      if (s.empty()) {
        return false;
      }
      for (const char ch : s) {
        if (!std::isxdigit(static_cast<unsigned char>(ch))) {
          return false;
        }
      }
      return true;
    }

    inline bool parse_hex_part(std::string_view s, uint32_t &out) {
      if (!is_hex_str(s)) {
        return false;
      }
      uint32_t v = 0;
      const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
      if (ec != std::errc {} || ptr != s.data() + s.size()) {
        return false;
      }
      out = v;
      return true;
    }
  }  // namespace detail

  /// 解析 sysfs 十六進位屬性（如 "0x10de"、"0x060400"）
  inline std::optional<uint32_t> parse_hex_u32(std::string_view s) {
    s = detail::trim(s);
    if (s.starts_with("0x") || s.starts_with("0X")) {
      s.remove_prefix(2);
    }
    uint32_t v = 0;
    if (!detail::parse_hex_part(s, v)) {
      return std::nullopt;
    }
    return v;
  }

  /// 解析 sysfs current_link_speed / max_link_speed（如 "8.0 GT/s PCIe"）為 PCIe 世代（1..6；失敗回 0）
  inline uint32_t parse_pcie_speed_gen(std::string_view s) {
    s = detail::trim(s);
    if (s.empty()) {
      return 0;
    }
    // 手動解析開頭正數（不受 C locale 小數點差異影響）
    double val = 0.0;
    double frac = 0.1;
    bool seen_digit = false;
    bool seen_dot = false;
    for (const char ch : s) {
      if (ch >= '0' && ch <= '9') {
        seen_digit = true;
        if (!seen_dot) {
          val = val * 10.0 + static_cast<double>(ch - '0');
        } else {
          val += static_cast<double>(ch - '0') * frac;
          frac *= 0.1;
        }
      } else if (ch == '.' && !seen_dot) {
        seen_dot = true;
      } else {
        break;
      }
    }
    if (!seen_digit) {
      return 0;
    }
    if (val >= 56.0) {
      return 6;  // 64.0 GT/s
    }
    if (val >= 28.0) {
      return 5;  // 32.0 GT/s
    }
    if (val >= 14.0) {
      return 4;  // 16.0 GT/s
    }
    if (val >= 7.0) {
      return 3;  // 8.0 GT/s
    }
    if (val >= 4.0) {
      return 2;  // 5.0 GT/s
    }
    if (val >= 2.0) {
      return 1;  // 2.5 GT/s
    }
    return 0;
  }

  /// 解析 sysfs current_link_width / max_link_width（如 "16"、"8"、"x8"；無效或 255 回 0）
  inline uint32_t parse_pcie_width(std::string_view s) {
    s = detail::trim(s);
    if (s.starts_with("x") || s.starts_with("X")) {
      s.remove_prefix(1);
    }
    if (s.empty()) {
      return 0;
    }
    uint32_t w = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), w, 10);
    if (ec != std::errc {} || ptr != s.data() + s.size()) {
      return 0;
    }
    if (w == 0 || w > 64) {
      return 0;
    }
    return w;
  }

  /// 解析標準 PCI BDF 目錄名稱（如 "0000:01:00.0" 或 "00000000:01:00.0"）
  inline bool parse_bdf(std::string_view name, uint32_t &domain, uint32_t &bus, uint32_t &dev, uint32_t &fn) {
    const size_t c1 = name.find(':');
    if (c1 == std::string_view::npos || c1 < 4 || c1 > 8) {
      return false;
    }
    const size_t c2 = name.find(':', c1 + 1);
    if (c2 == std::string_view::npos || c2 - c1 - 1 != 2) {
      return false;
    }
    const size_t dot = name.find('.', c2 + 1);
    if (dot == std::string_view::npos || dot - c2 - 1 != 2 || name.size() - dot - 1 != 1) {
      return false;
    }
    return detail::parse_hex_part(name.substr(0, c1), domain) &&
           detail::parse_hex_part(name.substr(c1 + 1, 2), bus) &&
           detail::parse_hex_part(name.substr(c2 + 1, 2), dev) &&
           detail::parse_hex_part(name.substr(dot + 1, 1), fn);
  }

  inline std::string format_bdf(uint32_t domain, uint32_t bus, uint32_t dev, uint32_t fn) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%04x:%02x:%02x.%x", domain, bus, dev, fn);
    return std::string(buf);
  }

  /**
   * @brief 以路徑上每一段的最高能力（max_link_*）填目前／最高鏈路並找出最窄一段。
   *        只看 max、不看 current：GPU 與 root port 閒置時會省電降到 Gen1，用 current 會把正常主機誤判成不合格。
   *        index 0 是 GPU 本身；沒有 max 資訊的段直接跳過（不知道就不要拿降速值猜）。
   */
  inline void analyze_path(result_t &res) {
    if (res.path.empty()) {
      return;
    }
    res.cur_gen = res.path[0].cur_gen;
    res.cur_width = res.path[0].cur_width;
    res.max_gen = res.path[0].max_gen;
    res.max_width = res.path[0].max_width;

    for (const auto &h : res.path) {
      if (h.max_gen == 0 || h.max_width == 0) {
        continue;
      }
      const double bw = ::vr::dualgpu::pcie_bandwidth_gbps(h.max_gen, h.max_width);
      if (bw > 0.0 && (res.narrowest_bw_gbps <= 0.0 || bw < res.narrowest_bw_gbps)) {
        res.narrowest_bw_gbps = bw;
        res.narrowest_gen = h.max_gen;
        res.narrowest_width = h.max_width;
      }
    }
  }

  /// bus 0 上是否有 Intel PCH 的 LPC/eSPI bridge（00:1f.0、vendor 0x8086、class 0x0601xx）
  inline bool intel_lpc_on_bus0(const std::filesystem::path &root_complex_dir) {
    if (root_complex_dir.empty()) {
      return false;
    }
    // 從 pci0000:00 這種目錄名取 PCI 網域（多網域主機很少，但不要寫死 0）
    uint32_t domain = 0;
    const std::string root_name = root_complex_dir.filename().string();
    if (root_name.starts_with("pci")) {
      const auto colon = root_name.find(':');
      if (colon != std::string::npos) {
        domain = parse_hex_u32(std::string_view(root_name).substr(3, colon - 3)).value_or(0);
      }
    }
    const auto lpc_dir = root_complex_dir / format_bdf(domain, 0, 0x1fu, 0);
    const auto vendor = detail::read_text(lpc_dir / "vendor");
    const auto pci_class = detail::read_text(lpc_dir / "class");
    return vendor && pci_class && parse_hex_u32(*vendor).value_or(0) == 0x8086u &&
           (parse_hex_u32(*pci_class).value_or(0) >> 8) == 0x0601u;
  }

  /**
   * @brief 依 GPU 上層路徑（index 0 是 GPU）判斷是否在晶片組後面。純函式，單元測試直接組 hop 陣列。
   *
   * 判斷依據與限制：
   *   1. 路徑上兩層以上 PCI-to-PCI bridge：chipset=yes。涵蓋 AMD 的 Promontory／ASMedia 晶片組
   *      （CPU GPP root port → 晶片組上游埠 → 晶片組下游埠）、主機板上的 PCIe switch（PLX/Broadcom/ASMedia）
   *      與 Thunderbolt 外接擴充槽；這些都會多一跳、並共享上行頻寬，對跨卡搬畫面同樣不利。
   *   2. 只有一層 bridge（＝直接掛在 root complex 下的 root port）時，依 vendor 與 BDF 的 device 編號分類：
   *      - Intel（0x8086）00:01.0–00:03.x：CPU 的 PEG／root port → no；
   *      - Intel（0x8086）00:1b.x／00:1c.x／00:1d.x，且 bus 0 上有 00:1f.0 的 LPC/eSPI bridge（PCH 的必備裝置）
   *        → yes。這是 Intel PCH 下游埠的標準 BDF 位置；沒有 LPC bridge（伺服器主機板、VM）時改回 unknown；
   *      - AMD（0x1022）00:01.x–00:07.x：CPU 的 GPP root port → no；00:08.1 是往 Promontory 的內部上游埠，
   *        掛在它後面 → yes；
   *      - ASMedia（0x1b21）的 bridge → yes（只出現在主機板／晶片組側）；
   *      - 其他 vendor／device，或 root port 不在 bus 0 → unknown（不猜）。
   *   3. 路徑上沒有任何 PCI bridge（例如虛擬機直通隱藏上層拓撲）→ unknown。
   * 限制：獨立 PCIe switch 會因 >= 2 層 bridge 被判為 yes（實務上同樣共享上行頻寬，算保守）；少數特殊
   *        BIOS／VM 拓撲或未來更換 BDF 配置的晶片組可能得到 unknown——unknown 不影響配對，只表示沒有可靠答案。
   */
  inline ::vr::dualgpu::chipset_e classify_chipset(const std::vector<hop_t> &path, bool lpc_on_bus0) {
    using ::vr::dualgpu::chipset_e;
    std::vector<const hop_t *> bridges;
    for (size_t i = 1; i < path.size(); ++i) {
      const auto &h = path[i];
      if (h.is_bridge() || h.pci_class == 0) {
        bridges.push_back(&h);
      }
    }

    if (bridges.empty()) {
      return chipset_e::unknown;
    }
    if (bridges.size() >= 2) {
      // 晶片組上下游埠、主機板 PCIe switch、Thunderbolt 擴充槽
      return chipset_e::yes;
    }

    const hop_t *rp = bridges[0];
    uint32_t rp_dom = 0, rp_bus = 0, rp_dev = 0, rp_fn = 0;
    const bool bdf_ok = parse_bdf(rp->bdf, rp_dom, rp_bus, rp_dev, rp_fn);
    // root complex 的 root port 一定在 bus 0；不在 bus 0 的單一 bridge 無法可靠歸類
    if (!bdf_ok || rp_bus != 0) {
      return chipset_e::unknown;
    }
    if (rp->vendor == 0x8086u) {
      if (rp_dev >= 0x01u && rp_dev <= 0x03u) {
        return chipset_e::no;  // Intel CPU 的 PEG／root port
      }
      if (rp_dev == 0x1bu || rp_dev == 0x1cu || rp_dev == 0x1du) {
        return lpc_on_bus0 ? chipset_e::yes : chipset_e::unknown;
      }
      return chipset_e::unknown;
    }
    if (rp->vendor == 0x1022u) {
      if (rp_dev == 0x08u) {
        return chipset_e::yes;  // 往 Promontory 的內部上游埠，後面就是晶片組側
      }
      if (rp_dev >= 0x01u && rp_dev <= 0x07u) {
        return chipset_e::no;  // AMD CPU 的 GPP root port
      }
      return chipset_e::unknown;
    }
    if (rp->vendor == 0x1b21u) {
      return chipset_e::yes;  // ASMedia 的 PCIe bridge 只出現在主機板／晶片組側
    }
    return chipset_e::unknown;
  }

  /**
   * @brief 從已解開的 GPU sysfs 裝置目錄（例如 /sys/devices/pci0000:00/0000:00:01.0/0000:01:00.0）
   *        沿 parent_path() 一路往上走到 root port，蒐集每段鏈路與晶片組判斷所需資訊。
   *        鏈路與晶片組的判斷本體在 analyze_path()／classify_chipset()（純函式，可單元測試）。
   */
  inline result_t probe_device_dir(const std::filesystem::path &device_dir) {
    result_t res;
    std::error_code ec;
    std::filesystem::path cur = std::filesystem::weakly_canonical(device_dir, ec);
    if (ec || cur.empty()) {
      cur = device_dir;
    }

    std::filesystem::path root_complex_dir;
    while (!cur.empty()) {
      const std::string name = cur.filename().string();
      uint32_t dom = 0, bus = 0, dev = 0, fn = 0;
      if (!parse_bdf(name, dom, bus, dev, fn)) {
        root_complex_dir = cur;
        break;
      }

      hop_t hop;
      hop.bdf = format_bdf(dom, bus, dev, fn);
      if (const auto v = detail::read_text(cur / "vendor"); v) {
        hop.vendor = parse_hex_u32(*v).value_or(0);
      }
      if (const auto d = detail::read_text(cur / "device"); d) {
        hop.device = parse_hex_u32(*d).value_or(0);
      }
      if (const auto c = detail::read_text(cur / "class"); c) {
        hop.pci_class = parse_hex_u32(*c).value_or(0);
      }
      if (const auto s = detail::read_text(cur / "current_link_speed"); s) {
        hop.cur_gen = parse_pcie_speed_gen(*s);
      }
      if (const auto w = detail::read_text(cur / "current_link_width"); w) {
        hop.cur_width = parse_pcie_width(*w);
      }
      if (const auto s = detail::read_text(cur / "max_link_speed"); s) {
        hop.max_gen = parse_pcie_speed_gen(*s);
      }
      if (const auto w = detail::read_text(cur / "max_link_width"); w) {
        hop.max_width = parse_pcie_width(*w);
      }
      res.path.push_back(std::move(hop));

      const std::filesystem::path parent = cur.parent_path();
      if (parent == cur) {
        break;
      }
      cur = parent;
    }

    if (res.path.empty()) {
      return res;
    }

    analyze_path(res);
    res.chipset = classify_chipset(res.path, intel_lpc_on_bus0(root_complex_dir));

    return res;
  }

  /**
   * @brief 從 sysfs 根目錄（預設 "/sys"）依 BDF 查 GPU 拓撲。
   *        優先走 `<sysfs_root>/bus/pci/devices/<bdf>` symlink（真實 Linux）；
   *        若測試環境無法建 symlink，亦可退回在 `<sysfs_root>/devices` 下搜尋同名 `<bdf>` 目錄。
   */
  inline result_t probe_sysfs(const std::filesystem::path &sysfs_root, std::string_view bdf) {
    uint32_t dom = 0, bus = 0, dev = 0, fn = 0;
    if (!parse_bdf(bdf, dom, bus, dev, fn)) {
      return {};
    }
    const std::string norm_bdf = format_bdf(dom, bus, dev, fn);
    const std::filesystem::path bus_entry = sysfs_root / "bus" / "pci" / "devices" / norm_bdf;
    std::error_code ec;
    if (std::filesystem::exists(bus_entry, ec)) {
      const auto resolved = std::filesystem::weakly_canonical(bus_entry, ec);
      if (!ec && std::filesystem::is_directory(resolved, ec)) {
        return probe_device_dir(resolved);
      }
    }
    const std::filesystem::path devices_root = sysfs_root / "devices";
    std::error_code dir_ec;
    if (std::filesystem::is_directory(devices_root, dir_ec)) {
      // 只在 pci0000:xx 這層下面找，避免在整個 /sys/devices 做遞迴掃描
      // §REVIEW-1215 R086：range-for 的 ++ 是會拋出例外的多載，遇到權限不足／I/O 錯誤會丟 std::filesystem_error。
      // 改用 increment(ec) 的非拋出式手動迴圈，掃到錯就停在該樹、視為找不到裝置。
      std::error_code outer_ec;
      for (std::filesystem::directory_iterator it(devices_root, outer_ec), end; !outer_ec && it != end; it.increment(outer_ec)) {
        const std::string domain_name = it->path().filename().string();
        if (!domain_name.starts_with("pci")) {
          continue;
        }
        std::error_code rec_ec;
        for (std::filesystem::recursive_directory_iterator rit(it->path(), rec_ec), rend; !rec_ec && rit != rend; rit.increment(rec_ec)) {
          if (rit->is_directory(rec_ec) && rit->path().filename().string() == norm_bdf) {
            return probe_device_dir(rit->path());
          }
        }
      }
    }
    return {};
  }

}  // namespace platf::linux_vr::pcie_sysfs
