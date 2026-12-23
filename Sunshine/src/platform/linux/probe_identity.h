/**
 * @file src/platform/linux/probe_identity.h
 * @brief §PROBE-CACHE-2D（Linux）：2D 編碼器探測快取用的「卡的身分」字串（display_t::probe_adapter_identity()）。
 * VR 編碼器探測快取（video.cpp 的 vr_probe_cache_key）也用同一份。
 *
 * Windows 的身分取自 DXGI（LUID＋廠商／型號／子系統／修訂版＋UMD 驅動版本）。Linux 沒有對應的單一 API，
 * 2.1.46 以前所有擷取後端都回空字串，快取永遠存不進去，每次 /launch 都完整探測一次。
 *
 * 編碼裝置在哪張卡，由擷取後端與擷取卡一起決定：
 * - KMS：NVENC 開擷取那張卡的 CUDA 裝置（§CUDA-CAPTURE-GPU，2.1.49 起），VAAPI 開擷取那張卡的 render node；
 * - 其他後端（PipeWire＝portal 與 KWin 虛擬螢幕、wlroots、X11、NvFBC）：NVENC 開第 0 個 CUDA 裝置，
 *   VAAPI 開 adapter_name 指的 render node 或預設的那一個；Vulkan 不論後端都是這樣。adapter_name 已經在快取鍵的設定欄位裡。
 * 身分不去猜「編碼在哪張卡」，而是把會影響探測結果的東西全部放進去：
 * - 擷取後端（kms、pipewire、wlr、x11、nvfbc）與編碼裝置型別（mem_type）；
 * - KMS：擷取的畫面實際在哪張卡（PCI 位址）。其他後端說不出畫面在哪張卡，記 `cap=-`，
 *   另外記編碼裝置怎麼拿到畫面（via：dmabuf、mem、cuda）——走哪條路會換另一種編碼裝置；
 * - 系統上每一張 DRM 顯示卡：PCI 位址、廠商:型號、子系統、修訂版、核心驅動名稱與版本。
 *
 * 失效規則（任何一項不同，字串就不同，快取比對不中、改跑完整探測）：
 * - 插拔顯示卡、換插槽、卡換綁另一個驅動（例如 nouveau 換 nvidia）；
 * - 核心驅動模組換版（/sys/module/<驅動>/version，NVIDIA 專屬驅動有這個檔；重載模組後就會變）；
 *   沒有版本檔的驅動（i915、amdgpu、xe 這類隨核心出的）改用核心版本；
 * - 擷取的螢幕換到另一張卡、擷取後端或編碼裝置型別換了。
 *
 * 不同後端的字串一定不同，不會互相沿用；同一個行程裡輪流用兩種後端時，快取各存一筆（video_probe_cache_2d.h 的 entries_t）。
 *
 * 說不出來就回空字串（＝不快取，行為和以前一樣）：列不到任何顯示卡、KMS 擷取的那張卡不在清單裡、
 * 有綁了驅動的卡說不出穩定的位址、或驅動版本與核心版本都讀不到。
 *
 * 管不到的：使用者空間的驅動（Mesa、libnvidia-encode）在 server 執行中被套件更新換掉。快取只在行程內，
 * 命中後一定再用宣稱的最高規格真的編一張（video.cpp 的 desktop_probe_cache_try），編不出來就丟掉重探；
 * 「更新後多了一種 codec」要到 server 重啟才看得到（更新套件後本來就要重啟服務）。
 * VR 那份會存成檔案（vr/vr_probe_store.h，最多 14 天），重啟 server 也會沿用；靠鍵裡的核心驅動版本、server 版號與設定檔
 * 時間作廢，命中後一樣用 VR 的形狀真的開一次編碼器。
 *
 * 這個標頭只用標準函式庫、不含平台標頭；sysfs／procfs 的根目錄可以換成假的目錄樹，
 * 單元測試在 tests/unit/test_probe_identity_linux.cpp（Windows 也能跑）。
 */
#pragma once

// standard includes
#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace platf::probe_identity {

  /// 一張 DRM 顯示卡（/sys/class/drm/card<N>）
  struct gpu_t {
    std::string node;  ///< "card1"
    std::string slot;  ///< 穩定的位址：PCI_SLOT_NAME；沒有（非 PCI 裝置）用 OF_FULLNAME，再沒有用 MODALIAS；空＝說不出來
    std::string ids;  ///< "10DE:2182/1458:3FBE"（PCI_ID／PCI_SUBSYS_ID）；非 PCI 裝置可能是空的
    std::string revision;  ///< device/revision 的內容（例如 "0xa1"）；讀不到是空的
    std::string driver;  ///< 綁定的核心驅動（uevent 的 DRIVER=）；沒綁是空的
    std::string driver_version;  ///< /sys/module/<驅動>/version；沒有這個檔是空的
  };

  struct inputs_t {
    std::string backend;  ///< 擷取後端："kms"、"pipewire"…
    std::string mem_type;  ///< 編碼裝置型別（platf::mem_type_e 的數值轉字串）
    std::string capture_node;  ///< 擷取的畫面在哪個節點："card1"
    bool capture_card_known = true;  ///< 這個後端說得出擷取卡（KMS）；false＝說不出來，capture_node 不看、改記 via
    std::string via;  ///< capture_card_known 為 false 時必填：編碼裝置怎麼拿到畫面（"dmabuf"、"mem"、"cuda"）
    std::string kernel_release;  ///< /proc/sys/kernel/osrelease；讀不到是空的
    std::vector<gpu_t> gpus;
  };

  struct result_t {
    std::string id;  ///< 身分字串；空＝說不出來（不快取）
    std::string why;  ///< id 是空的時候的原因（英文，給 log 用）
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

    /// 欄位裡不可以有分隔字元、空白與控制字元（換成 '_'）；長度封頂，免得奇怪的 sysfs 內容把 log 行撐爆
    inline std::string clean(std::string_view s) {
      constexpr std::size_t k_max_field = 96;
      s = trim(s);
      std::string out;
      out.reserve(std::min(s.size(), k_max_field));
      for (const char ch : s) {
        if (out.size() >= k_max_field) {
          break;
        }
        const auto u = static_cast<unsigned char>(ch);
        out.push_back((u <= 0x20 || u == 0x7f || ch == '|' || ch == ';' || ch == ',' || ch == '=') ? '_' : ch);
      }
      return out;
    }

    /// 讀整個小檔（sysfs 屬性）；讀不到回空字串。封頂 64 KB。
    inline std::string read_small_file(const std::filesystem::path &path) {
      std::ifstream in(path, std::ios::binary);
      if (!in) {
        return {};
      }
      std::string data;
      char buf[4096];
      while (in.read(buf, sizeof(buf)) || in.gcount() > 0) {
        data.append(buf, static_cast<std::size_t>(in.gcount()));
        if (data.size() >= 64 * 1024) {
          break;
        }
      }
      return data;
    }
  }  // namespace detail

  /// "card0"、"card12" 才是顯示卡節點；"card1-DP-2"（接頭）、"renderD128"、"version" 都不是
  inline bool is_card_node(std::string_view name) {
    constexpr std::string_view prefix {"card"};
    if (name.size() <= prefix.size() || name.substr(0, prefix.size()) != prefix) {
      return false;
    }
    const auto digits = name.substr(prefix.size());
    return std::all_of(digits.begin(), digits.end(), [](char c) {
      return c >= '0' && c <= '9';
    });
  }

  /// 取 uevent 內容裡某個鍵的值（"KEY=value" 一行一筆）；沒有回空字串
  inline std::string uevent_value(std::string_view uevent, std::string_view key) {
    std::size_t pos = 0;
    while (pos <= uevent.size()) {
      auto end = uevent.find('\n', pos);
      if (end == std::string_view::npos) {
        end = uevent.size();
      }
      const auto line = uevent.substr(pos, end - pos);
      if (line.size() > key.size() && line.substr(0, key.size()) == key && line[key.size()] == '=') {
        return std::string {detail::trim(line.substr(key.size() + 1))};
      }
      pos = end + 1;
    }
    return {};
  }

  /**
   * @brief 把 /sys/class/drm/card<N>/device/uevent 的內容解成一張卡（node、revision、driver_version 由呼叫端另外填）
   *
   * PCI 顯示卡的 uevent 長這樣：
   *   DRIVER=nvidia
   *   PCI_CLASS=30000
   *   PCI_ID=10DE:2182
   *   PCI_SUBSYS_ID=1458:3FBE
   *   PCI_SLOT_NAME=0000:01:00.0
   *   MODALIAS=pci:v000010DEd00002182sv…
   */
  inline gpu_t parse_uevent(std::string_view uevent) {
    gpu_t g;
    g.driver = uevent_value(uevent, "DRIVER");
    g.slot = uevent_value(uevent, "PCI_SLOT_NAME");
    if (g.slot.empty()) {
      g.slot = uevent_value(uevent, "OF_FULLNAME");
    }
    if (g.slot.empty()) {
      g.slot = uevent_value(uevent, "MODALIAS");
    }
    const auto pci_id = uevent_value(uevent, "PCI_ID");
    const auto subsys = uevent_value(uevent, "PCI_SUBSYS_ID");
    if (!pci_id.empty() || !subsys.empty()) {
      g.ids = pci_id + '/' + subsys;
    }
    return g;
  }

  /// 核心驅動名稱對應的模組目錄名稱（模組名稱裡的 '-' 在 /sys/module 一律是 '_'）
  inline std::string module_dir_name(std::string_view driver) {
    std::string out {driver};
    std::replace(out.begin(), out.end(), '-', '_');
    return out;
  }

  /**
   * @brief 組身分字串（純函式）。卡的順序不影響結果（依 slot 排序）。
   *
   * 格式：`<backend>|mem=<mem_type>|cap=<擷取卡 slot>|<slot>,<ids>,<rev>,<driver>,<版本>;<下一張>…`
   * 說不出擷取卡的後端：`<backend>|mem=<mem_type>|cap=-|via=<via>|<slot>…`
   * 版本欄：有模組版本就是它；沒有就是 `k:<核心版本>`。
   */
  inline result_t compose(const inputs_t &in) {
    result_t r;
    if (in.backend.empty() || in.mem_type.empty()) {
      r.why = "capture backend or encode device type missing";
      return r;
    }
    if (in.capture_card_known && in.capture_node.empty()) {
      r.why = "capture card unknown";
      return r;
    }
    if (!in.capture_card_known && in.via.empty()) {
      r.why = "frame path to the encoder missing";
      return r;
    }
    if (in.gpus.empty()) {
      r.why = "no DRM cards listed in sysfs";
      return r;
    }

    struct row_t {
      std::string slot;
      std::string text;
    };
    std::vector<row_t> rows;
    std::string capture_slot;
    const auto kernel = detail::clean(in.kernel_release);
    for (const auto &g : in.gpus) {
      const auto slot = detail::clean(g.slot);
      if (slot.empty()) {
        r.why = "card " + detail::clean(g.node) + " has no stable address in its uevent";
        return r;
      }
      auto version = detail::clean(g.driver_version);
      if (version.empty()) {
        if (kernel.empty()) {
          r.why = "no driver version for card " + detail::clean(g.node) + " and the kernel release is unreadable";
          return r;
        }
        version = "k:" + kernel;
      }
      if (in.capture_card_known && g.node == in.capture_node) {
        capture_slot = slot;
      }
      rows.push_back({slot, slot + ',' + detail::clean(g.ids) + ',' + detail::clean(g.revision) + ',' + detail::clean(g.driver) + ',' + version});
    }
    if (in.capture_card_known && capture_slot.empty()) {
      r.why = "capture card " + detail::clean(in.capture_node) + " is not among the DRM cards in sysfs";
      return r;
    }

    std::sort(rows.begin(), rows.end(), [](const row_t &a, const row_t &b) {
      return a.text < b.text;
    });
    rows.erase(std::unique(rows.begin(), rows.end(), [](const row_t &a, const row_t &b) {
                 return a.text == b.text;
               }),
               rows.end());

    r.id = detail::clean(in.backend) + "|mem=" + detail::clean(in.mem_type) + "|cap=" +
           (in.capture_card_known ? capture_slot : "-|via=" + detail::clean(in.via)) + '|';
    for (std::size_t i = 0; i < rows.size(); ++i) {
      if (i) {
        r.id += ';';
      }
      r.id += rows[i].text;
    }
    return r;
  }

  /**
   * @brief 從 sysfs／procfs 讀出系統上的 DRM 顯示卡與核心版本（backend、mem_type、capture_node 由呼叫端填）
   * @param sys_root 正式環境是 "/sys"
   * @param proc_root 正式環境是 "/proc"
   *
   * 只讀檔、不開裝置節點，不需要任何權限。讀不到的欄位留空，由 compose() 決定算不算數。
   */
  inline inputs_t collect(const std::filesystem::path &sys_root, const std::filesystem::path &proc_root) {
    namespace fs = std::filesystem;
    inputs_t in;
    in.kernel_release = std::string {detail::trim(detail::read_small_file(proc_root / "sys" / "kernel" / "osrelease"))};

    std::error_code ec;
    const auto drm_dir = sys_root / "class" / "drm";
    for (fs::directory_iterator it {drm_dir, ec}, end; !ec && it != end; it.increment(ec)) {
      const auto node = it->path().filename().generic_string();
      if (!is_card_node(node)) {
        continue;
      }
      const auto device_dir = it->path() / "device";
      auto g = parse_uevent(detail::read_small_file(device_dir / "uevent"));
      g.node = node;
      if (g.slot.empty() && g.driver.empty()) {
        // 沒有實體裝置的虛擬卡（讀不到 uevent）：不是擷取或編碼會用到的卡，但它出現或消失仍算「卡的組成變了」
        g.slot = "nodev:" + node;
      }
      g.revision = std::string {detail::trim(detail::read_small_file(device_dir / "revision"))};
      if (!g.driver.empty()) {
        g.driver_version = std::string {detail::trim(detail::read_small_file(sys_root / "module" / module_dir_name(g.driver) / "version"))};
      }
      in.gpus.push_back(std::move(g));
    }
    return in;
  }

  /// collect()＋compose()：某個擷取後端在某張卡上的身分
  inline result_t for_capture(std::string_view backend, int mem_type, std::string_view capture_node, const std::filesystem::path &sys_root = "/sys", const std::filesystem::path &proc_root = "/proc") {
    auto in = collect(sys_root, proc_root);
    in.backend = std::string {backend};
    in.mem_type = std::to_string(mem_type);
    in.capture_node = std::string {capture_node};
    return compose(in);
  }

  /// collect()＋compose()：說不出擷取卡的後端（只用整組顯示卡當鍵）
  inline result_t for_backend(std::string_view backend, int mem_type, std::string_view via, const std::filesystem::path &sys_root = "/sys", const std::filesystem::path &proc_root = "/proc") {
    auto in = collect(sys_root, proc_root);
    in.backend = std::string {backend};
    in.mem_type = std::to_string(mem_type);
    in.capture_card_known = false;
    in.via = std::string {via};
    return compose(in);
  }

}  // namespace platf::probe_identity
