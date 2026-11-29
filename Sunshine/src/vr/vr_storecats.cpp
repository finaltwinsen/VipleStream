/**
 * @file src/vr/vr_storecats.cpp
 * @brief §VR-PADMODE／§VR-UNIFY：Steam 商店分類的快取與背景查詢。
 *
 * 快取檔仍是 appdata/vr_padmode.json，格式向後相容：
 * {"store": {"<appid>": {"tracked": true|false, "vrOnly": true|false, "t": <unix 秒>}}, "manual": {"<key>": true|false}}
 * 舊檔沒有 vrOnly。tracked 照舊能讀；vr_only() 把它當未知，排進背景補查，下一次清單才用得到。
 *
 * 背景一次只查一款。失敗的 10 分鐘內不再排。/applist 的執行緒只讀快取、最多把 appid 放進佇列，不呼叫 curl。
 *
 * 分類 54 出處不確定，需要實測。依 Steam 商店 appdetails 的 categories：
 * 52＝Tracked Controller Support、53＝VR Supported、54＝VR Only。
 */
#include "vr_storecats.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include "src/logging.h"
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
    std::set<std::string> g_inflight;  ///< 已在佇列或正在查的 appid。applist 重複呼叫不會再排一次
    std::map<std::string, int64_t> g_retry_after;  ///< appid → 失敗後下一次可以重查的時間（unix 秒）
    bool g_worker_running = false;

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
      const auto tmp = p.string() + ".tmp";
      {
        std::ofstream f(tmp, std::ios::trunc);
        if (!f) {
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] cannot write " << tmp;
          return;
        }
        f << g_db.dump(2);
      }
      std::error_code ec;
      std::filesystem::rename(tmp, p, ec);
      if (ec) {
        BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] cannot replace " << p.string() << ": " << ec.message();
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
    };

    /// @return 查到的兩個分類；nullopt＝連網或 JSON 失敗（稍後重試，不寫快取）。
    ///         商店沒有這款、或沒有 categories：tracked=true、vr_only=false（寫進快取，不要一直重查）。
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
        // 商店沒有這個 app（下架、地區限制）：手把維持 VR（tracked=true）。vrOnly 記 false，否則每次 applist 都重查
        *why = "not in store";
        return fetched_t {true, false};
      }
      const auto data = e.find("data");
      if (data == e.end() || !data->is_object()) {
        *why = "no categories";
        return fetched_t {true, false};
      }
      const auto cats = data->find("categories");
      if (cats == data->end() || !cats->is_array()) {
        *why = "no categories";
        return fetched_t {true, false};
      }
      fetched_t out {false, false};
      for (const auto &c : *cats) {
        if (!c.is_object()) {
          continue;
        }
        // 52＝Tracked Controller Support。54＝VR Only（出處不確定，見檔頭）
        const int id = c.value("id", 0);
        if (id == 52) {
          out.tracked = true;
        }
        if (id == 54) {
          out.vr_only = true;
        }
      }
      if (!out.tracked) {
        *why = "store has no category 52";
      }
      return out;
    }

    void worker() {
      for (;;) {
        std::string appid;
        {
          std::lock_guard lk(g_mtx);
          if (g_queue.empty()) {
            // 跟 enqueue 同一把鎖。先標成沒在跑，再看一次佇列，避免「看到空的、對方已排入、我們卻結束」把那一款留在佇列裡沒人查
            g_worker_running = false;
            if (g_queue.empty()) {
              return;
            }
            g_worker_running = true;
          }
          appid = std::move(g_queue.front());
          g_queue.pop_front();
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
        g_inflight.erase(appid);
        if (!fetched) {
          g_retry_after[appid] = unix_now() + 600;
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] store lookup for " << appid << " failed (" << why << "), retry in 10 min";
          continue;
        }
        BOOST_LOG(info) << "[VIPLE-VR-PADMODE] store lookup " << appid
                        << ": tracked=" << (fetched->tracked ? "yes" : "no")
                        << " vrOnly=" << (fetched->vr_only ? "yes" : "no")
                        << (why.empty() ? "" : " (" + why + ")");
        reload_locked();
        if (!g_db.is_object()) {
          g_db = nlohmann::json::object();
        }
        if (!g_db.contains("store") || !g_db["store"].is_object()) {
          g_db["store"] = nlohmann::json::object();
        }
        g_db["store"][appid] = {{"tracked", fetched->tracked}, {"vrOnly", fetched->vr_only}, {"t", unix_now()}};
        g_retry_after.erase(appid);
        save_locked();
      }
    }

    /// 呼叫端已持有 g_mtx。已在查、或還在失敗冷卻，就不排
    void enqueue_locked(const std::string &appid) {
      if (g_inflight.count(appid) != 0) {
        return;
      }
      if (const auto it = g_retry_after.find(appid); it != g_retry_after.end() && unix_now() < it->second) {
        return;
      }
      g_inflight.insert(appid);
      g_queue.push_back(appid);
      if (!g_worker_running) {
        g_worker_running = true;
        try {
          std::thread(worker).detach();
        } catch (const std::exception &e) {
          // 建不出執行緒時不要把 appid 留在佇列裡、又標成已經有人在查
          g_worker_running = false;
          g_queue.pop_back();
          g_inflight.erase(appid);
          g_retry_after[appid] = unix_now() + 600;
          BOOST_LOG(warning) << "[VIPLE-VR-PADMODE] store lookup thread for " << appid << " was not started (" << e.what() << ")";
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

  std::optional<bool> vr_only(const std::string &appid) {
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
    enqueue_locked(appid);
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
