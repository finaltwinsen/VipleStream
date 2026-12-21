/**
 * @file src/vr/vr_storecats.cpp
 * @brief §VR-PADMODE／§VR-UNIFY：Steam 商店分類的快取與背景查詢。
 *
 * 快取檔仍是 appdata/vr_padmode.json，格式向後相容：
 * {"store": {"<appid>": {"tracked": true|false, "vrOnly": true|false, "t": <unix 秒>}}, "manual": {"<key>": true|false}}
 * 舊檔沒有 vrOnly。tracked 照舊能讀；vr_only() 把它當未知，排進背景補查，下一次清單才用得到。
 *
 * 背景一次只查一款。失敗的 10 分鐘內不再排。/applist 的執行緒只讀快取、最多把 appid 放進佇列，不呼叫 curl。
 * §VR-LIST-FRESH：佇列分兩條。一般的（VR 啟動時要知道手把種類、清單上的 VR 遊戲）先查；不急的（整個收藏庫逐款
 * 補查是不是 VR Only）排後面，兩次之間至少隔 k_background_gap_ms。
 *
 * 分類 54 出處不確定，需要實測。依 Steam 商店 appdetails 的 categories：
 * 52＝Tracked Controller Support、53＝VR Supported、54＝VR Only。
 */
#include "vr_storecats.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <system_error>
#include <thread>

#ifdef _WIN32
  // 不帶進舊的 winsock.h：後面 curl 會引入 winsock2.h
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #include <windows.h>
#endif

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "src/logging.h"
#include "src/utf_utils.h"
#include "src/platform/common.h"
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
  #include "src/platform/linux/portable.h"
#endif

namespace vr::storecats {
  namespace {
    std::mutex g_mtx;
    bool g_loaded = false;
    nlohmann::json g_db = nlohmann::json::object();
    std::deque<std::string> g_queue;
    std::deque<std::string> g_queue_bg;  ///< §VR-LIST-FRESH：不急的查詢
    constexpr int k_background_gap_ms = 1500;  ///< 商店的上限大約是 5 分鐘 200 次；1.5 秒一次留有餘裕
    std::set<std::string> g_inflight;  ///< 已在佇列或正在查的 appid。applist 重複呼叫不會再排一次
    std::map<std::string, int64_t> g_retry_after;  ///< appid → 失敗後下一次可以重查的時間（unix 秒）
    bool g_worker_running = false;
    /// §VR-LIST-FRESH：不急的查詢連不上商店之後，到這個時間（unix 秒）之前不再排。主機沒有網路時，整個收藏庫
    /// 逐款等逾時、逐款印警告、10 分鐘後全部重來，log 會被洗掉
    int64_t g_background_hold_until = 0;
    constexpr int64_t k_background_hold_s = 1800;

    /// §REVIEW-1215 R029：背景 worker 不再 detached；宣告在可變靜態物件之後，解構時先停 worker 並 join，
    /// 避免 worker 在 g_mtx／g_db 被靜態解構之後才醒來存取已釋放的記憶體。
    struct worker_lifecycle_t {
      std::thread thread;
      std::condition_variable cv;
      std::atomic<bool> stop {false};

      ~worker_lifecycle_t() {
        {
          std::lock_guard lk(g_mtx);
          stop.store(true);
        }
        cv.notify_all();
        if (thread.joinable()) {
          thread.join();
        }
      }
    } g_lifecycle;

    bool replace_file(const std::filesystem::path &tmp, const std::filesystem::path &p, std::error_code &ec) {
#ifdef _WIN32
      if (::MoveFileExW(tmp.c_str(), p.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ec.clear();
        return true;
      }
      ec = std::error_code(static_cast<int>(::GetLastError()), std::system_category());
      return false;
#else
      std::filesystem::rename(tmp, p, ec);
      return !ec;
#endif
    }

    int curl_abort_on_shutdown(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
      return g_lifecycle.stop.load() ? 1 : 0;
    }

    int64_t unix_now() {
      return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    }

    std::filesystem::path db_path() {
      return platf::appdata() / "vr_padmode.json";
    }

    void load_locked() {
      if (g_loaded) {
        return;
      }
      g_loaded = true;
      std::ifstream f(db_path());
      if (!f) {
        return;
      }
      auto j = nlohmann::json::parse(f, nullptr, false);
      if (!j.is_discarded() && j.is_object()) {
        g_db = std::move(j);
      } else {
        BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] vr_padmode.json is malformed, starting over";
      }
    }

    /// 改之前重讀一次：使用者手動改過檔案時，以檔案為準再套用這次的變更
    void reload_locked() {
      g_loaded = false;
      g_db = nlohmann::json::object();
      load_locked();
    }

    void save_locked() {
      const auto p = db_path();
      auto tmp = p;
      tmp += ".tmp";
      {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] cannot write " << tmp.string();
          return;
        }
        f << g_db.dump(2);
        // §REVIEW-1215 R029：檢查寫入／flush 狀態，磁碟滿時不可把不完整的 .tmp 換成正式檔
        f.flush();
        if (!f) {
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] cannot write " << tmp.string();
          return;
        }
      }
      std::error_code ec;
      replace_file(tmp, p, ec);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] cannot replace " << p.string() << ": " << utf_utils::errmsg(ec);
      }
    }

    /// 呼叫端已持有 g_mtx。沒有這筆、或不是物件，回 nullptr
    const nlohmann::json *store_entry_locked(const std::string &appid) {
      if (!g_db.contains("store") || !g_db["store"].is_object() || !g_db["store"].contains(appid)) {
        return nullptr;
      }
      const auto &e = g_db["store"][appid];
      if (!e.is_object()) {
        return nullptr;
      }
      return &e;
    }

    size_t write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
      auto *s = static_cast<std::string *>(ud);
      const size_t n = size * nmemb;
      if (s->size() + n > 1024 * 1024) {
        return 0;  // 商店回應不該超過 1 MB
      }
      s->append(ptr, n);
      return n;
    }

    struct fetched_t {
      bool tracked = true;
      bool vr_only = false;
      bool store_vr = false;  ///< 商店明確有 VR 分類（52/53/54）；查不到或沒有 categories 時為 false
    };

    /// @return 查到的分類；nullopt＝連網或 JSON 失敗（稍後重試，不寫快取）。
    ///         商店沒有這款、或沒有 categories：tracked=true（手把維持 VR）、vr_only=false、store_vr=false（不算 VR 遊戲）。
    std::optional<fetched_t> fetch_store(const std::string &appid, std::string *why) {
      CURL *curl = curl_easy_init();  // NOSONAR
      if (!curl) {
        *why = "curl init failed";
        return std::nullopt;
      }
      std::string body;
      // filters=categories 一次帶回全部分類，52 與 54 不用各打一次
      const std::string url = "https://store.steampowered.com/api/appdetails?appids=" + appid + "&filters=categories";
      curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
      curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
      curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
      curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
      curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_abort_on_shutdown);
      curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
      curl_easy_setopt(curl, CURLOPT_USERAGENT, "VipleStream-Server");
      curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
      curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
#ifdef _WIN32
      curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, (long) CURLSSLOPT_NATIVE_CA);
#endif
#if defined(__linux__) && defined(SUNSHINE_BUILD_PORTABLE)
      platf::apply_portable_ca_info(curl);
#endif
      const CURLcode rc = curl_easy_perform(curl);
      long code = 0;
      curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
      curl_easy_cleanup(curl);
      if (rc != CURLE_OK || code != 200) {
        *why = "HTTP " + std::to_string(code) + " curl=" + curl_easy_strerror(rc);
        return std::nullopt;
      }
      const auto j = nlohmann::json::parse(body, nullptr, false);
      if (j.is_discarded() || !j.is_object() || !j.contains(appid)) {
        *why = "malformed JSON";
        return std::nullopt;
      }
      const auto &e = j[appid];
      if (!e.is_object() || !e.value("success", false)) {
        // 商店沒有這個 app（下架、地區限制、Steam 工具）：手把維持 VR（tracked=true）；store_vr／vrOnly 記 false，避免被當成 VR 遊戲
        *why = "not in store";
        return fetched_t {true, false, false};
      }
      const auto data = e.find("data");
      if (data == e.end() || !data->is_object()) {
        *why = "no categories";
        return fetched_t {true, false, false};
      }
      const auto cats = data->find("categories");
      if (cats == data->end() || !cats->is_array()) {
        *why = "no categories";
        return fetched_t {true, false, false};
      }
      fetched_t out {false, false, false};
      for (const auto &c : *cats) {
        if (!c.is_object()) {
          continue;
        }
        // 52＝Tracked Controller Support、53＝VR Supported、54＝VR Only
        const int id = c.value("id", 0);
        if (id == 52) {
          out.tracked = true;
          out.store_vr = true;
        }
        if (id == 53) {
          out.store_vr = true;
        }
        if (id == 54) {
          out.vr_only = true;
          out.store_vr = true;
        }
      }
      if (!out.tracked) {
        *why = "store has no category 52";
      }
      return out;
    }

    void worker() {
      auto last_background = std::chrono::steady_clock::time_point {};
      for (;;) {
        std::string appid;
        bool from_background = false;
        {
          std::lock_guard lk(g_mtx);
          if (g_lifecycle.stop.load()) {
            g_worker_running = false;
            return;
          }
          if (g_queue.empty() && g_queue_bg.empty()) {
            // 跟 enqueue 同一把鎖，所以這裡看到兩條都空就不會漏掉剛排進來的：對方拿到鎖時 g_worker_running 已經是 false，
            // 會自己再開一條執行緒
            g_worker_running = false;
            return;
          }
          if (!g_queue.empty()) {
            appid = std::move(g_queue.front());
            g_queue.pop_front();
          } else if (std::chrono::steady_clock::now() - last_background >= std::chrono::milliseconds {k_background_gap_ms}) {
            appid = std::move(g_queue_bg.front());
            g_queue_bg.pop_front();
            last_background = std::chrono::steady_clock::now();
            from_background = true;
          }
        }
        if (appid.empty()) {
          // 只剩不急的、而且間隔還沒到：短睡一下再看（中途排進來的一般查詢最多晚 100 ms）
          std::unique_lock lk(g_mtx);
          g_lifecycle.cv.wait_for(lk, std::chrono::milliseconds {100}, [] {
            return g_lifecycle.stop.load();
          });
          if (g_lifecycle.stop.load()) {
            g_worker_running = false;
            return;
          }
          continue;
        }

        std::string why;
        std::optional<fetched_t> fetched;
        // §REVIEW-1111：商店回應的欄位型別不如預期時 nlohmann 會丟例外。這是背景執行緒，例外沒人接就是整個服務結束
        try {
          fetched = fetch_store(appid, &why);
        } catch (const std::exception &e) {
          why = std::string("unexpected response: ") + e.what();
        }

        std::lock_guard lk(g_mtx);
        if (g_lifecycle.stop.load()) {
          g_worker_running = false;
          return;
        }
        g_inflight.erase(appid);
        if (!fetched && from_background) {
          // 不急的那一條：這一款失敗就把剩下的一起放掉，過一陣子由維護迴圈重新排
          g_retry_after[appid] = unix_now() + 600;
          const auto dropped = g_queue_bg.size();
          for (const auto &id : g_queue_bg) {
            g_inflight.erase(id);
          }
          g_queue_bg.clear();
          g_background_hold_until = unix_now() + k_background_hold_s;
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] background store lookup for " << appid << " failed (" << why << "); "
                             << dropped << " more queued lookups dropped, background lookups paused for "
                             << (k_background_hold_s / 60) << " min";
          continue;
        }
        if (!fetched) {
          g_retry_after[appid] = unix_now() + 600;
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] store lookup for " << appid << " failed (" << why << "), retry in 10 min";
          continue;
        }
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] store lookup " << appid
                        << ": tracked=" << (fetched->tracked ? "yes" : "no")
                        << " vrOnly=" << (fetched->vr_only ? "yes" : "no")
                        << " storeVr=" << (fetched->store_vr ? "yes" : "no")
                        << (why.empty() ? "" : " (" + why + ")");
        reload_locked();
        if (!g_db.is_object()) {
          g_db = nlohmann::json::object();
        }
        if (!g_db.contains("store") || !g_db["store"].is_object()) {
          g_db["store"] = nlohmann::json::object();
        }
        g_db["store"][appid] = {{"tracked", fetched->tracked}, {"vrOnly", fetched->vr_only}, {"storeVr", fetched->store_vr}, {"t", unix_now()}};
        g_retry_after.erase(appid);
        save_locked();
      }
    }

    /// 呼叫端已持有 g_mtx。已在查、或還在失敗冷卻，就不排。
    /// background＝不急的那一條；已經排在不急那一條的 appid 又被一般查詢要到時，搬到前面那一條
    void enqueue_locked(const std::string &appid, bool background = false) {
      if (g_inflight.count(appid) != 0) {
        if (!background) {
          if (const auto it = std::find(g_queue_bg.begin(), g_queue_bg.end(), appid); it != g_queue_bg.end()) {
            g_queue_bg.erase(it);
            g_queue.push_back(appid);
          }
        }
        return;
      }
      if (background && unix_now() < g_background_hold_until) {
        return;
      }
      if (const auto it = g_retry_after.find(appid); it != g_retry_after.end() && unix_now() < it->second) {
        return;
      }
      g_inflight.insert(appid);
      auto &queue = background ? g_queue_bg : g_queue;
      queue.push_back(appid);
      if (!g_worker_running) {
        g_worker_running = true;
        try {
          // §REVIEW-1215 R029：上一條 worker 正常結束後留下 joinable thread，先 join 再開新的
          if (g_lifecycle.thread.joinable()) {
            g_lifecycle.thread.join();
          }
          g_lifecycle.thread = std::thread(worker);
        } catch (const std::exception &e) {
          // 建不出執行緒時不要把 appid 留在佇列裡、又標成已經有人在查
          g_worker_running = false;
          queue.pop_back();
          g_inflight.erase(appid);
          g_retry_after[appid] = unix_now() + 600;
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] store lookup thread for " << appid << " was not started (" << utf_utils::acp_to_utf8(e.what()) << ")";
        }
      }
    }
  }  // namespace

  bool app_id_ok(const std::string &appid) {
    return !appid.empty() && appid.size() <= 10 && std::all_of(appid.begin(), appid.end(), [](char c) {
      return c >= '0' && c <= '9';
    });
  }

  std::optional<bool> tracked(const std::string &appid) {
    std::lock_guard lk(g_mtx);
    load_locked();
    if (const auto *e = store_entry_locked(appid)) {
      if (e->contains("tracked") && (*e)["tracked"].is_boolean()) {
        return (*e)["tracked"].get<bool>();
      }
    }
    enqueue_locked(appid);
    return std::nullopt;
  }

  std::optional<bool> vr_only(const std::string &appid, bool background) {
    if (!app_id_ok(appid)) {
      return false;
    }
    std::lock_guard lk(g_mtx);
    load_locked();
    if (const auto *e = store_entry_locked(appid)) {
      if (e->contains("vrOnly") && (*e)["vrOnly"].is_boolean()) {
        return (*e)["vrOnly"].get<bool>();
      }
      // 舊快取只有 tracked：不把缺欄位當成 false（那會把 VR Only 的遊戲一直當 optional，而且不再補查）
    }
    enqueue_locked(appid, background);
    return std::nullopt;
  }

  std::optional<bool> vr_only_cached(const std::string &appid) {
    if (!app_id_ok(appid)) {
      return false;
    }
    std::lock_guard lk(g_mtx);
    load_locked();
    if (const auto *e = store_entry_locked(appid)) {
      if (e->contains("vrOnly") && (*e)["vrOnly"].is_boolean()) {
        return (*e)["vrOnly"].get<bool>();
      }
    }
    return std::nullopt;
  }

  std::optional<bool> store_vr(const std::string &appid, bool background) {
    if (!app_id_ok(appid)) {
      return false;
    }
    std::lock_guard lk(g_mtx);
    load_locked();
    if (const auto *e = store_entry_locked(appid)) {
      if (e->contains("storeVr") && (*e)["storeVr"].is_boolean()) {
        return (*e)["storeVr"].get<bool>();
      }
      // 舊快取已知 vrOnly=true 時直接視為 VR 遊戲，避免已知 VR Only 遊戲在補查完成前掉出清單；
      // 若為舊快取且 vrOnly!=true，無法區分「確實有分類 52」與「當時查不到商店預設 tracked=true」，須排背景重查
      if (e->contains("vrOnly") && (*e)["vrOnly"].is_boolean() && (*e)["vrOnly"].get<bool>()) {
        return true;
      }
    }
    enqueue_locked(appid, background);
    return std::nullopt;
  }

  std::optional<bool> manual_override(const std::string &key) {
    std::lock_guard lk(g_mtx);
    load_locked();
    if (g_db.contains("manual") && g_db["manual"].is_object() && g_db["manual"].contains(key) && g_db["manual"][key].is_boolean()) {
      return g_db["manual"][key].get<bool>();
    }
    return std::nullopt;
  }

  void set_manual_override(const std::string &key, bool pad) {
    std::lock_guard lk(g_mtx);
    reload_locked();
    if (!g_db.is_object()) {
      g_db = nlohmann::json::object();
    }
    if (!g_db.contains("manual") || !g_db["manual"].is_object()) {
      g_db["manual"] = nlohmann::json::object();  // §REVIEW-1111：檔案被改壞時重建這一段
    }
    g_db["manual"][key] = pad;
    save_locked();
  }

}  // namespace vr::storecats
