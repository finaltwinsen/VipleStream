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
    const auto t0 = std::chrono::steady_clock::now();
    const auto path = utf_utils::from_utf8(file_);
    std::size_t failed = 0;
    for (const auto &entry : entries_) {
      ID3DBlob *code = nullptr;
      ID3DBlob *msg = nullptr;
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
        msg->Release();
      }
      if (FAILED(hr) || !code) {
        BOOST_LOG(error) << tag_ << " compile "sv << entry << " failed: 0x"sv << util::hex(hr).to_string_view();
        ++failed;
      } else {
        const auto *bytes = static_cast<const std::uint8_t *>(code->GetBufferPointer());
        code_[entry].assign(bytes, bytes + code->GetBufferSize());
      }
      if (code) {
        code->Release();
      }
    }
    state_.store(finished, std::memory_order_release);
    BOOST_LOG(info) << tag_ << " motion shaders compiled in the background: "sv << (entries_.size() - failed) << '/' << entries_.size() << " in "sv
                    << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count() << " ms"sv;
  }

  bool cs_set_t::done() {
    const int state = state_.load(std::memory_order_acquire);
    if (state == idle) {
      try {
        std::thread([this]() {
          compile();
        }).detach();
      } catch (const std::system_error &e) {
        // 開不了執行緒：下一張畫面再試，場次照常
        BOOST_LOG(warning) << tag_ << " could not start compiling shaders: "sv << e.what();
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
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
        if (flat) {
          flat_mv_shaders().compile();
        }
        if (vr) {
          vr_mv_shaders().compile();
        }
      }).detach();
    } catch (const std::system_error &e) {
      BOOST_LOG(warning) << "[VIPLE-FRUC-SRV] could not start compiling shaders: "sv << e.what();
    }
  }
}  // namespace platf::dxgi
