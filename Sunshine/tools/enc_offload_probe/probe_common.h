// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Marcelo Guibout
// 本檔的跨卡共享 heap／fence 與「只處理最新一格」排程部分，概念移植自
// neural-coprocessor 的 src/gpu0_stage.cpp、src/gpu1_context.cpp、src/dx11_producer.cpp
//（MIT License）。修改：抽離成獨立探測程式、移除 ReShade／NGX／mgpu.ini／diag，
// 縮成 64 B 的 slot 標頭，並改寫成本程式的 QPC 量測與 JSON 輸出。
/**
 * @file probe_common.h
 * @brief enc_offload_probe 共用型別、錯誤處理、QPC 與統計工具。
 */
#pragma once

#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif

#include <windows.h>

#include <d3d11.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace probe {

  inline uint64_t qpc_now() {
    LARGE_INTEGER v;
    QueryPerformanceCounter(&v);
    return static_cast<uint64_t>(v.QuadPart);
  }

  inline uint64_t qpc_freq() {
    static const uint64_t f = [] {
      LARGE_INTEGER v;
      QueryPerformanceFrequency(&v);
      return static_cast<uint64_t>(v.QuadPart);
    }();
    return f;
  }

  /// QPC 差值換成毫秒
  inline double qpc_ms(uint64_t delta) {
    return static_cast<double>(delta) * 1000.0 / static_cast<double>(qpc_freq());
  }

  inline void sleep_ms(int ms) {
    if (ms > 0) {
      Sleep(static_cast<DWORD>(ms));
    }
  }

  class probe_error: public std::runtime_error {
  public:
    probe_error(const std::string &what, HRESULT hr):
        std::runtime_error(what),
        hr(hr) {}

    HRESULT hr;
  };

  inline std::string hr_hex(HRESULT hr) {
    char buf[16];
    std::snprintf(buf, sizeof(buf), "0x%08X", static_cast<unsigned>(hr));
    return buf;
  }

  inline void throw_if_failed(HRESULT hr, const char *what) {
    if (FAILED(hr)) {
      throw probe_error(std::string(what) + " failed, hr=" + hr_hex(hr), hr);
    }
  }

  /// 極簡 COM 指標（MinGW 沒有 WRL ComPtr，也不需要完整功能）
  template<class T>
  class com_ptr {
  public:
    com_ptr() = default;
    ~com_ptr() {
      reset();
    }

    com_ptr(const com_ptr &) = delete;
    com_ptr &operator=(const com_ptr &) = delete;

    com_ptr(com_ptr &&other) noexcept:
        p(other.p) {
      other.p = nullptr;
    }

    com_ptr &operator=(com_ptr &&other) noexcept {
      if (this != &other) {
        reset();
        p = other.p;
        other.p = nullptr;
      }
      return *this;
    }

    void reset() {
      if (p) {
        p->Release();
        p = nullptr;
      }
    }

    T *get() const {
      return p;
    }

    T **put() {
      reset();
      return &p;
    }

    T *operator->() const {
      return p;
    }

    explicit operator bool() const {
      return p != nullptr;
    }

  private:
    T *p = nullptr;
  };

  /// 每格前面的 64 B 標頭（設計 §4.4）
  struct alignas(64) slot_header {
    uint32_t magic;  ///< kSlotMagic
    uint32_t frame_index;  ///< 低 32 位幀號
    uint64_t qpc_submit;  ///< 強卡送出這一格搬移時的 QPC
    uint32_t width;
    uint32_t height;
    uint32_t format;  ///< 0 = BGRA8、1 = NV12
    uint32_t row_pitch;
    uint32_t slot_index;
    uint32_t size_bytes;
    uint32_t qpc_freq;
    uint32_t header_crc;  ///< 前 44 bytes 的 xor 校驗
    uint64_t frame_index64;
    uint32_t reserved0;
    uint32_t reserved1;
  };

  static_assert(sizeof(slot_header) == 64, "slot header must be 64 bytes");

  /// magic = "VEOF"
  constexpr uint32_t kSlotMagic = 0x464F4556u;

  /// D3D12 要求 texture 的 placed footprint 位移是 512 對齊，所以標頭佔每格前 512 B、只用到 64 B
  constexpr uint32_t kSlotHeaderArea = 512;

  inline uint32_t header_crc(const slot_header &h) {
    const uint8_t *b = reinterpret_cast<const uint8_t *>(&h);
    // 前 11 個欄位（到 header_crc 之前）共 44 B
    uint32_t x = 0;
    for (size_t i = 0; i < offsetof(slot_header, header_crc); ++i) {
      x = (x << 1 | x >> 31) ^ b[i];
    }
    return x;
  }

  struct stats {
    size_t n = 0;
    double mean = 0;
    double p50 = 0;
    double p95 = 0;
    double p99 = 0;
    double max = 0;
  };

  inline stats compute_stats(std::vector<double> v) {
    stats s;
    if (v.empty()) {
      return s;
    }
    std::sort(v.begin(), v.end());
    s.n = v.size();
    double sum = 0;
    for (double x : v) {
      sum += x;
    }
    s.mean = sum / static_cast<double>(v.size());
    auto pick = [&](double q) {
      size_t idx = static_cast<size_t>(std::ceil(q * static_cast<double>(v.size()))) ;
      if (idx == 0) {
        idx = 1;
      }
      if (idx > v.size()) {
        idx = v.size();
      }
      return v[idx - 1];
    };
    s.p50 = pick(0.50);
    s.p95 = pick(0.95);
    s.p99 = pick(0.99);
    s.max = v.back();
    return s;
  }

  inline std::string json_escape(const std::string &in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
      switch (c) {
        case '"':
          out += "\\\"";
          break;
        case '\\':
          out += "\\\\";
          break;
        case '\n':
          out += "\\n";
          break;
        case '\r':
          out += "\\r";
          break;
        case '\t':
          out += "\\t";
          break;
        default:
          if (static_cast<unsigned char>(c) < 0x20) {
            char b[8];
            std::snprintf(b, sizeof(b), "\\u%04x", c);
            out += b;
          }
          else {
            out += c;
          }
      }
    }
    return out;
  }

  inline std::string narrow(const wchar_t *w) {
    if (!w) {
      return {};
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (need <= 1) {
      return {};
    }
    std::string out(static_cast<size_t>(need - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), need, nullptr, nullptr);
    return out;
  }

  /// 量測結果的一行摘要
  inline std::string stat_line(const char *name, const stats &s) {
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%s n=%zu mean=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f",
                  name, s.n, s.mean, s.p50, s.p95, s.p99, s.max);
    return buf;
  }

}
