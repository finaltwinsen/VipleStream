/**
 * @file src/platform/windows/cs_set.cpp
 * @brief 協力補幀用的 compute shader 編譯結果（說明見 cs_set.h）。
 */
// standard includes
#include <chrono>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

// platform includes
#include <d3dcompiler.h>

// local includes
#include "cs_set.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/utf_utils.h"
#include "src/utility.h"
#include "utf_utils.h"

#if !defined(SUNSHINE_SHADERS_DIR)
  #define SUNSHINE_SHADERS_DIR SUNSHINE_ASSETS_DIR "/shaders/directx"
#endif

using namespace std::literals;

namespace platf::dxgi {
  cs_set_t::cs_set_t(std::string tag, std::string file, std::vector<std::string> entries):
      tag_ {std::move(tag)},
      file_ {std::move(file)},
      entries_ {std::move(entries)} {
  }

  void cs_set_t::compile() {
    int expected = idle;
    if (!state_.compare_exchange_strong(expected, compiling, std::memory_order_acq_rel)) {
      return;
    }
    // §REVIEW-1213 U048#1：契約是「編譯失敗也算完成、場次照常、只是不附向量」。以前任何例外（bytecode 複製、
    // map 插入、BOOST_LOG 的配置失敗）都會跳過下面把 state_ 設成 finished 的那行，狀態永遠停在 compiling，
    // 這一輪行程的協力補幀就關掉了；在 std::thread 裡沒接住還會 std::terminate 整個 host。
    // 現在每個 blob 用 RAII 釋放、整段包 try，無論如何都走到 finished。
    auto mark_finished = util::fail_guard([this]() {
      state_.store(finished, std::memory_order_release);
    });
    const auto t0 = std::chrono::steady_clock::now();
    std::size_t failed = 0;
    try {
    const auto path = utf_utils::from_utf8(file_);
    for (const auto &entry : entries_) {
      ID3DBlob *code = nullptr;
      ID3DBlob *msg = nullptr;
      auto release_blobs = util::fail_guard([&code, &msg]() {
        if (msg) {
          msg->Release();
        }
        if (code) {
          code->Release();
        }
      });
      const DWORD flags = D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_OPTIMIZATION_LEVEL3;
      const HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, D3D_COMPILE_STANDARD_FILE_INCLUDE, entry.c_str(), "cs_5_0", flags, 0, &code, &msg);
      if (msg) {
        std::string_view text {static_cast<const char *>(msg->GetBufferPointer()), msg->GetBufferSize()};
        while (!text.empty() && (text.back() == '\0' || text.back() == '\n')) {
          text.remove_suffix(1);
        }
        // 編譯成功時的訊息只是編譯器的提醒（每次啟動都一樣），放 debug；失敗時才是使用者要看的
        if (FAILED(hr) || !code) {
          BOOST_LOG(warning) << tag_ << " shader "sv << entry << ": "sv << text;
        } else {
          BOOST_LOG(debug) << tag_ << " shader "sv << entry << ": "sv << text;
        }
      }
      if (FAILED(hr) || !code) {
        BOOST_LOG(error) << tag_ << " compile "sv << entry << " failed: 0x"sv << util::hex(hr).to_string_view();
        ++failed;
      } else {
        const auto *bytes = static_cast<const std::uint8_t *>(code->GetBufferPointer());
        code_[entry].assign(bytes, bytes + code->GetBufferSize());
      }
    }
    } catch (const std::exception &e) {
      failed = entries_.size();
      try {
        BOOST_LOG(error) << tag_ << " shader compile aborted: "sv << e.what();
      } catch (...) {
      }
      return;  // mark_finished 仍會把狀態設成 finished
    } catch (...) {
      failed = entries_.size();
      return;
    }
    mark_finished.disable();
    state_.store(finished, std::memory_order_release);
    BOOST_LOG(info) << tag_ << " motion shaders compiled in the background: "sv << (entries_.size() - failed) << '/' << entries_.size() << " in "sv
                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms"sv;
  }

  bool cs_set_t::done() {
    const int state = state_.load(std::memory_order_acquire);
    if (state == idle) {
      try {
        std::thread([this]() {
          try {
            compile();
          } catch (...) {
            // §REVIEW-1213 U048#1：compile() 已自己接住；這層防止 std::thread 本體丟例外直接 terminate
          }
        }).detach();
      } catch (const std::exception &e) {
        // 開不了執行緒：下一張畫面再試，場次照常。
        // §REVIEW-1213 U048#1：MSVC 的 std::thread 先配置 callable，失敗丟的是 bad_alloc 而不是 system_error，
        // 以前只接 system_error，bad_alloc 會從影像轉換執行緒穿出去。
        BOOST_LOG(warning) << tag_ << " could not start compiling shaders: "sv << utf_utils::acp_to_utf8(e.what());
      }
    }
    return state == finished;
  }

  ID3D11ComputeShader *cs_set_t::create(ID3D11Device *device, const std::string &entry) const {
    if (!device || state_.load(std::memory_order_acquire) != finished) {
      return nullptr;
    }
    const auto it = code_.find(entry);
    if (it == code_.end()) {
      return nullptr;
    }
    ID3D11ComputeShader *shader = nullptr;
    const HRESULT hr = device->CreateComputeShader(it->second.data(), it->second.size(), nullptr, &shader);
    if (FAILED(hr)) {
      BOOST_LOG(error) << tag_ << " CreateComputeShader("sv << entry << ") failed: 0x"sv << util::hex(hr).to_string_view();
      return nullptr;
    }
    return shader;
  }

  cs_set_t &flat_mv_shaders() {
    static auto *set = new cs_set_t {
      "[VIPLE-FRUC-SRV]",
      SUNSHINE_SHADERS_DIR "/flat_mv_cs.hlsl",
      {"cs_luma", "cs_down", "cs_search", "cs_refine", "cs_final", "cs_pack"}
    };
    return *set;
  }

  cs_set_t &vr_mv_shaders() {
    static auto *set = new cs_set_t {
      "[VIPLE-VR-FRUC-SRV]",
      SUNSHINE_SHADERS_DIR "/vr_mv_cs.hlsl",
      {"cs_luma_down4", "cs_down2", "cs_search_l4", "cs_refine_l3", "cs_filter_pack", "cs_filter_pack_l3"}
    };
    return *set;
  }

  void prewarm_cs_sets() {
    // 設定關掉的那一組不必先編；之後真的有場次要用，done() 會在第一次被問到時補編
    const bool flat = config::video.flat_fruc_srv;
    const bool vr = config::vr.fruc_srv != config::vr_t::fruc_srv_e::disabled;
    if (!flat && !vr) {
      return;
    }
    try {
      std::thread([flat, vr]() {
        try {
          SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
          if (flat) {
            flat_mv_shaders().compile();
          }
          if (vr) {
            vr_mv_shaders().compile();
          }
        } catch (...) {
          // §REVIEW-1213 U048#1：執行緒本體不可讓例外跑出去（std::terminate）
        }
      }).detach();
    } catch (const std::exception &e) {  // §REVIEW-1213 U048#1：含 bad_alloc
      BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] could not start compiling shaders: "sv << utf_utils::acp_to_utf8(e.what());
    }
  }
}  // namespace platf::dxgi
