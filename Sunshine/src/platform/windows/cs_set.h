/**
 * @file src/platform/windows/cs_set.h
 * @brief 協力補幀用的 compute shader：整個行程共用的編譯結果，在背景編。
 *
 * 一組 shader 編一次要 2～3 秒，而編碼器每次重建（開場、遊戲切全螢幕、視窗失去焦點）都要重新建立 shader。原本在影像轉換
 * 執行緒上當場編，畫面每次都停 2 秒以上（2026-12-04 稽核）。現在 server 啟動時就在背景編好，編碼器只拿結果建立 shader；
 * 還沒編好時那幾張畫面先不附向量，絕不等待。
 */
#pragma once

// standard includes
#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// platform includes
#include <d3d11.h>

namespace platf::dxgi {
  class cs_set_t {
  public:
    /// tag：log 前綴。file：HLSL 完整路徑（UTF-8）。entries：要編的進入點
    cs_set_t(std::string tag, std::string file, std::vector<std::string> entries);

    /// 編完了沒有（成功或失敗都算）。還沒開始就在背景開始，只會編一次。馬上回傳，影像轉換執行緒可以每張都問
    bool done();

    /// 用編好的結果建立 shader。還沒編完、編譯失敗或裝置建立失敗都回 nullptr；呼叫端負責 Release
    ID3D11ComputeShader *create(ID3D11Device *device, const std::string &entry) const;

    /// 在目前的執行緒編譯；別的執行緒已經在編（或編完了）就什麼都不做
    void compile();

  private:
    enum state_e : int {
      idle,
      compiling,
      finished
    };

    const std::string tag_;
    const std::string file_;
    const std::vector<std::string> entries_;
    std::atomic<int> state_ {idle};
    std::map<std::string, std::vector<std::uint8_t>> code_;  ///< state_ 是 finished 之後才可以讀，之後不再改
  };

  /// 平面串流（flat_mv_cs.hlsl）與 VR（vr_mv_cs.hlsl）各一組。行程結束時不解構：背景執行緒可能還在編
  cs_set_t &flat_mv_shaders();
  cs_set_t &vr_mv_shaders();

  /// server 啟動時呼叫一次：在背景把兩組都編好，第一場就用得到
  void prewarm_cs_sets();
}  // namespace platf::dxgi
