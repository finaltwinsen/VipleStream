/**
 * @file src/nvenc/nvenc_open_lock.h
 * @brief §REVIEW-1223 R5-2／R6-L4：宣告 NVENC 的 API 版本與開編碼 session 要當成一個動作。
 *
 * 驅動以行程內「最後一次 NvEncodeAPICreateInstance 的函式表版本」為準，跟 session 的 apiVersion 不一致時開 session 回
 * NV_ENC_ERR_INVALID_VERSION。2D（nvenc_base，11／12）與 VR（nvenc_cuda，13.0）在不同執行緒上各自宣告、各自開，兩步之間
 * 被另一邊插進來就失敗。所有會宣告版本的地方都拿同一把鎖；開 session 前在鎖裡重新宣告一次，不沿用先前建好的表。
 *
 * FFmpeg 的 NVENC 在自己的函式庫裡建表與開 session，這把鎖管不到，所以版本不符時仍要重試。
 *
 * 只依賴標準庫（nvenc_cuda.cpp 的獨立測試不能拉進 logging）；測試 tests/unit/test_nvenc_open_lock.cpp。
 */
#pragma once

#include <mutex>

namespace nvenc {
  /// 行程內唯一的一把。持有時只可以呼叫 NvEncodeAPICreateInstance 與 nvEncOpenEncodeSessionEx：
  /// 不載入函式庫、不寫 log、不拆編碼器（那會等 GPU）、不拿別的鎖
  inline std::mutex &version_mutex() {
    static std::mutex mu;
    return mu;
  }

  inline constexpr int k_open_attempts = 3;

  /**
   * @brief 在鎖裡宣告版本、開 session；版本不符就再宣告一次重試，最多 k_open_attempts 次。
   * @param invalid_version 「版本不符」的狀態碼；@param declare 宣告版本，@param open 開 session、回傳狀態碼
   * @return 最後一次 open 的狀態碼
   */
  template<class Status, class Declare, class Open>
  Status declare_and_open(Status invalid_version, Declare &&declare, Open &&open) {
    std::lock_guard lock {version_mutex()};
    Status status = invalid_version;
    for (int attempt = 0; attempt < k_open_attempts && status == invalid_version; ++attempt) {
      declare();
      status = open();
    }
    return status;
  }
}  // namespace nvenc
