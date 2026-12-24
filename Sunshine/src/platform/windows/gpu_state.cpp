/**
 * @file src/platform/windows/gpu_state.cpp
 * @brief VipleStream 2.0 §VR-GPU-STATE：用 Windows 事件記錄 API（wevtapi，執行期 GetProcAddress）
 *        查開機以來 nvlddmkm 或 Display 4101 的事件筆數、最後一筆時間與最常見的三種 ID。
 *
 * 只讀 System 通道裡符合條件的系統事件，不記事件內文。查詢在背景執行緒跑，最多看 k_max_events 筆、
 * 最多 k_query_budget_ms 毫秒。不能讓事件記錄服務的延遲卡住擷取或編碼執行緒。
 */
// local includes (先拉平台標頭，再拉函式庫裡面的東西)
#include "gpu_state.h"

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <map>
#include <thread>
#include <utility>
#include <vector>

// platform includes
#include <windows.h>
#include <winevt.h>

namespace platf::gpu_state {

  namespace {
    using evt_query_fn = EVT_HANDLE(WINAPI *)(EVT_HANDLE, LPCWSTR, LPCWSTR, DWORD);
    using evt_next_fn = BOOL(WINAPI *)(EVT_HANDLE, DWORD, EVT_HANDLE *, DWORD, DWORD, PDWORD);
    using evt_context_fn = EVT_HANDLE(WINAPI *)(DWORD, LPCWSTR *, DWORD);
    using evt_render_fn = BOOL(WINAPI *)(EVT_HANDLE, EVT_HANDLE, DWORD, DWORD, PVOID, PDWORD, PDWORD);
    using evt_close_fn = BOOL(WINAPI *)(EVT_HANDLE);

    template<class F>
    void load_sym(HMODULE lib, const char *name, F &out) {
      out = reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(lib, name)));
    }

    uint64_t filetime_u64(const FILETIME &ft) {
      return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    }

    host_state_t query_now() {
      host_state_t out;
      const uint64_t uptime_ms = GetTickCount64();
      out.uptime_hours = static_cast<double>(uptime_ms) / 3600000.0;
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(k_query_budget_ms);

      HMODULE lib = LoadLibraryExW(L"wevtapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (!lib) {
        return out;
      }
      evt_query_fn query = nullptr;
      evt_next_fn next = nullptr;
      evt_context_fn create_context = nullptr;
      evt_render_fn render = nullptr;
      evt_close_fn close_evt = nullptr;
      load_sym(lib, "EvtQuery", query);
      load_sym(lib, "EvtNext", next);
      load_sym(lib, "EvtCreateRenderContext", create_context);
      load_sym(lib, "EvtRender", render);
      load_sym(lib, "EvtClose", close_evt);
      const auto free_lib = [&] {
        FreeLibrary(lib);
      };
      if (!query || !next || !create_context || !render || !close_evt) {
        free_lib();
        return out;
      }

      // 開機的牆鐘時間：現在（UTC）減去 GetTickCount64 的開機毫秒數
      FILETIME now_ft {};
      GetSystemTimeAsFileTime(&now_ft);
      const uint64_t now100 = filetime_u64(now_ft);
      const uint64_t uptime100 = uptime_ms * 10000ULL;
      const uint64_t boot100 = now100 > uptime100 ? now100 - uptime100 : 0;
      FILETIME boot_ft {};
      boot_ft.dwLowDateTime = static_cast<DWORD>(boot100 & 0xffffffffULL);
      boot_ft.dwHighDateTime = static_cast<DWORD>(boot100 >> 32);
      SYSTEMTIME boot_st {};
      if (!FileTimeToSystemTime(&boot_ft, &boot_st)) {
        free_lib();
        return out;
      }
      wchar_t boot_text[48] {};
      std::swprintf(boot_text, static_cast<int>(sizeof(boot_text) / sizeof(boot_text[0])), L"%04u-%02u-%02uT%02u:%02u:%02u.000Z", boot_st.wYear, boot_st.wMonth,
                    boot_st.wDay, boot_st.wHour, boot_st.wMinute, boot_st.wSecond);
      const std::wstring xpath = L"*[System[((Provider[@Name='nvlddmkm']) or (Provider[@Name='Display'] and EventID=4101)) and TimeCreated[@SystemTime>='" +
                                 std::wstring(boot_text) + L"']]]";

      EVT_HANDLE hq = query(nullptr, L"System", xpath.c_str(), EvtQueryChannelPath | EvtQueryReverseDirection);
      if (!hq) {
        free_lib();
        return out;
      }
      // EvtRenderEventValues 一定要有 context（只有 XML 與書籤可以傳空的），不然每一筆都讀不到
      const EVT_HANDLE context = create_context(0, nullptr, EvtRenderContextSystem);
      if (!context) {
        close_evt(hq);
        free_lib();
        return out;
      }
      out.query_ok = true;

      std::map<uint32_t, uint32_t> freq;
      uint64_t last_ft = 0;
      std::vector<EVT_VARIANT> buf;
      constexpr DWORD k_batch = 32;
      bool stop = false;
      while (!stop && out.events < k_max_events) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          break;
        }
        const auto remain_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        DWORD wait_ms = static_cast<DWORD>(std::min<int64_t>(remain_ms > 0 ? remain_ms : 1, 100));
        if (wait_ms == 0) {
          wait_ms = 1;
        }
        DWORD returned = 0;
        EVT_HANDLE events[k_batch] {};
        if (!next(hq, k_batch, events, wait_ms, 0, &returned)) {
          const DWORD err = GetLastError();
          if (err == ERROR_NO_MORE_ITEMS) {
            break;
          }
          if (err == ERROR_TIMEOUT || err == WAIT_TIMEOUT) {
            continue;
          }
          out.query_ok = false;
          break;
        }
        for (DWORD i = 0; i < returned; ++i) {
          EVT_HANDLE ev = events[i];
          if (stop || out.events >= k_max_events || std::chrono::steady_clock::now() >= deadline) {
            stop = true;
            if (ev) {
              close_evt(ev);
            }
            continue;
          }
          DWORD used = 0;
          DWORD prop_count = 0;
          render(context, ev, EvtRenderEventValues, 0, nullptr, &used, &prop_count);
          if (used == 0) {
            if (ev) {
              close_evt(ev);
            }
            continue;
          }
          const size_t need = (static_cast<size_t>(used) + sizeof(EVT_VARIANT) - 1) / sizeof(EVT_VARIANT);
          if (buf.size() < need) {
            buf.resize(need);
          }
          DWORD used2 = 0;
          DWORD prop_count2 = 0;
          const DWORD cap_bytes = static_cast<DWORD>(buf.size() * sizeof(EVT_VARIANT));
          if (!render(context, ev, EvtRenderEventValues, cap_bytes, buf.data(), &used2, &prop_count2) ||
              prop_count2 <= static_cast<DWORD>(EvtSystemTimeCreated)) {
            if (ev) {
              close_evt(ev);
            }
            continue;
          }
          if (ev) {
            close_evt(ev);
          }

          const auto type_of = [](const EVT_VARIANT &v) {
            return v.Type & EVT_VARIANT_TYPE_MASK;
          };
          uint32_t event_id = 0;
          const EVT_VARIANT &id_v = buf[EvtSystemEventID];
          switch (type_of(id_v)) {
            case EvtVarTypeUInt16:
              event_id = id_v.UInt16Val;
              break;
            case EvtVarTypeUInt32:
              event_id = id_v.UInt32Val;
              break;
            case EvtVarTypeInt32:
              event_id = static_cast<uint32_t>(id_v.Int32Val);
              break;
            default:
              continue;
          }
          const EVT_VARIANT &provider_v = buf[EvtSystemProviderName];
          const wchar_t *provider = type_of(provider_v) == EvtVarTypeString ? provider_v.StringVal : nullptr;
          const bool from_nvlddmkm = provider && _wcsicmp(provider, L"nvlddmkm") == 0;
          const bool from_display = provider && _wcsicmp(provider, L"Display") == 0 && event_id == 4101;
          if (!from_nvlddmkm && !from_display) {
            continue;
          }
          const EVT_VARIANT &time_v = buf[EvtSystemTimeCreated];
          const uint64_t ft = type_of(time_v) == EvtVarTypeFileTime ? time_v.FileTimeVal : 0;
          ++out.events;
          ++freq[event_id];
          if (ft > last_ft) {
            last_ft = ft;
          }
        }
      }
      close_evt(context);
      close_evt(hq);
      free_lib();

      if (!out.query_ok) {
        out.events = 0;
        out.has_last = false;
        out.last_age_min = 0.0;
        out.ids = {};
        out.id_count = 0;
        return out;
      }
      if (last_ft != 0) {
        FILETIME end_ft {};
        GetSystemTimeAsFileTime(&end_ft);
        const uint64_t end100 = filetime_u64(end_ft);
        out.has_last = true;
        out.last_age_min = end100 > last_ft ? static_cast<double>(end100 - last_ft) / 600000000.0 : 0.0;
      }
      std::vector<std::pair<uint32_t, uint32_t>> ranked;
      ranked.reserve(freq.size());
      for (const auto &[id, count] : freq) {
        ranked.emplace_back(id, count);
      }
      std::sort(ranked.begin(), ranked.end(), [](const auto &a, const auto &b) {
        if (a.second != b.second) {
          return a.second > b.second;
        }
        return a.first < b.first;
      });
      const size_t top = std::min<size_t>(ranked.size(), out.ids.size());
      for (size_t i = 0; i < top; ++i) {
        out.ids[i] = ranked[i].first;
      }
      out.id_count = static_cast<uint8_t>(top);
      return out;
    }
  }  // namespace

  void query_async(std::function<void(host_state_t)> done) {
    const auto failed_state = [] {
      host_state_t failed;
      failed.uptime_hours = static_cast<double>(GetTickCount64()) / 3600000.0;
      return failed;
    };
    std::function<void(host_state_t)> fallback = done;
    try {
      std::thread([done = std::move(done)]() mutable {
        host_state_t state;
        try {
          state = query_now();
        } catch (...) {
          state = {};
          state.uptime_hours = static_cast<double>(GetTickCount64()) / 3600000.0;
        }
        if (done) {
          done(state);
        }
      }).detach();
    } catch (...) {
      // 開不了執行緒（資源不足）：照查詢失敗回報，不在擷取執行緒上查
      if (fallback) {
        fallback(failed_state());
      }
    }
  }

}  // namespace platf::gpu_state
