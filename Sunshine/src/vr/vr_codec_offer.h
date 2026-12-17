/**
 * @file src/vr/vr_codec_offer.h
 * @brief §VR-DUAL-OFFER（2026-12-09）：VR /launch 的格式提議與 server 的格式選擇（純邏輯，單元測試在
 *        tests/unit/test_vr_codec_offer.cpp）。只依賴 VipleVr.h，不碰 Boost、config、平台。
 *
 * client 帶來的三個欄位：
 *   - vrCodecs（必填）：client 這一場想用的格式。目前的 client 只帶一位（AV1、HEVC 或 H.264；選了 PyroWave 時是 PyroWave）。
 *   - vrDual=1（§VR-DUAL-EYE，選填）：client 只在 vrCodecs 是 HEVC 時才帶，意思是「HEVC 解得了一幀兩張」。
 *   - vrDualCodecs=<遮罩>（§VR-DUAL-OFFER，選填，新）：vrCodecs 選了別的格式（AV1）時另外提「這些格式我也解得了，而且
 *     解得了一幀兩張」。目前只認 HEVC（0x02），其他位元略過（以後的 client 加了別的位元，這版 server 不會回 400）。
 *     解得了一幀兩張的 client 一定也解得了一幀一張，所以它同時是「AV1 這次不能用」時的退路（§VR-AV1-DEFAULT）。
 *
 * 為什麼另開 vrDualCodecs，而不是把 vrCodecs 改成 AV1|HEVC 再帶 vrDual=1：舊 server 只看 vrCodecs 與 vrDual。另開一個鍵時，
 * 舊 server 收到的 vrCodecs、vrDual 跟以前一字不差（不認得的鍵直接略過），選格式的結果一定跟以前一樣；改 vrCodecs 的話，
 * 每一版舊 server 遇到兩位元的 vrCodecs 怎麼選、遇到 AV1＋vrDual=1 怎麼判一卡一眼，都要逐版確認。
 *
 * server 的選擇：
 *   1. first_choice：照 vrCodecs 挑（PyroWave、AV1、HEVC、H.264 的順序，跟改版前的 vr_negotiate 一樣）。
 *   2. fallback_choice（§VR-AV1-DEFAULT，2026-12-17）：第一步沒有共同格式、而 client 要的是 AV1、又以 vrDualCodecs 提了 HEVC、
 *      server 有 HEVC → 用 HEVC，不回 400。AV1 變成預設之後，「client 手上的 /serverinfo 是舊的、這次 AV1 卻不能用」
 *      （換了編碼卡、驅動問題讓 AV1 探測失敗、剛把 AV1 關掉）每個人都可能碰到，回 400 的話 client 不會重試、整場開不起來。
 *   3. switch_to_hevc：第一步選了 AV1、client 提了 HEVC 的一幀兩張（dual_mask）、server 有 HEVC，而且改成 HEVC 這一場
 *      就會一卡一眼（呼叫端以「假設是 HEVC」問過 vr_dualgpu_decision.h 的 decide()）→ 改用 HEVC。
 *      GTX 1660 Ti 這類卡沒有 AV1 編碼器，一卡一眼一律 HEVC。
 * 回應照舊是 <VipleStreamVRSession> 的 codec=…;dual=1：新 client 看到 codec 跟自己送的 vrCodecs 不同就照它重設解碼格式。
 */
#pragma once

// standard includes
#include <cstdint>

// lib includes
#include <moonlight-common-c/src/VipleVr.h>

namespace vr::codec_offer {

  /// server 這一場編得了哪些 VR 格式
  struct server_codecs_t {
    bool pyrowave = false;
    bool av1 = false;  ///< vr_av1_policy.h 的 av1_allowed()
    bool hevc = false;
  };

  /// 照 vrCodecs 挑格式，回傳 VIPLE_VR_CODEC_* 的一位；0＝沒有共同格式（呼叫端接著問 fallback_choice，再沒有才回 400 CODEC_LIMIT）。
  /// H.264 不看 server：每台 server 都編得了 H.264（跟改版前一樣）
  inline uint32_t first_choice(uint32_t codecs, const server_codecs_t &server) {
    if ((codecs & VIPLE_VR_CODEC_PYROWAVE) && server.pyrowave) {
      return VIPLE_VR_CODEC_PYROWAVE;
    }
    if ((codecs & VIPLE_VR_CODEC_AV1) && server.av1) {
      return VIPLE_VR_CODEC_AV1;
    }
    if ((codecs & VIPLE_VR_CODEC_HEVC) && server.hevc) {
      return VIPLE_VR_CODEC_HEVC;
    }
    if (codecs & VIPLE_VR_CODEC_H264) {
      return VIPLE_VR_CODEC_H264;
    }
    return 0;
  }

  /// first_choice 回 0 時的退路：client 要 AV1、AV1 這次不能用、而 client 以 vrDualCodecs 提了 HEVC、server 有 HEVC → HEVC。
  /// 其他情況回 0（呼叫端回 400）。2.1.1 起的 client 看到回應的 codec=hevc 就在 RTSP 之前換解碼格式，有沒有 dual=1 都一樣
  inline uint32_t fallback_choice(uint32_t codecs, uint32_t dual_codecs, const server_codecs_t &server) {
    if ((codecs & VIPLE_VR_CODEC_AV1) && !server.av1 && (dual_codecs & VIPLE_VR_CODEC_HEVC) && server.hevc) {
      return VIPLE_VR_CODEC_HEVC;
    }
    return 0;
  }

  /// client 解得了「一幀兩張」的格式（VIPLE_VR_CODEC_* 遮罩，目前只會有 HEVC）。
  /// vrDual=1 只在 vrCodecs 有 HEVC 時算數（舊 client 的意思就是 HEVC 解得了兩路）；vrDualCodecs 只取 HEVC 那一位
  inline uint32_t dual_mask(uint32_t codecs, bool dual, uint32_t dual_codecs) {
    uint32_t mask = dual_codecs & VIPLE_VR_CODEC_HEVC;
    if (dual && (codecs & VIPLE_VR_CODEC_HEVC)) {
      mask |= VIPLE_VR_CODEC_HEVC;
    }
    return mask;
  }

  /// client 收得了「HEVC＋一幀兩張」
  inline bool dual_hevc(uint32_t codecs, bool dual, uint32_t dual_codecs) {
    return (dual_mask(codecs, dual, dual_codecs) & VIPLE_VR_CODEC_HEVC) != 0;
  }

  /// 第一步選了 chosen（VIPLE_VR_CODEC_*）之後，要不要為了一卡一眼改成 HEVC。dual_if_hevc＝改成 HEVC 這一場就會一卡一眼
  /// （/resume 接回一卡一眼的那一場時也是 true）
  inline bool switch_to_hevc(uint32_t chosen, uint32_t client_dual_mask, bool server_hevc, bool dual_if_hevc) {
    return chosen == VIPLE_VR_CODEC_AV1 && (client_dual_mask & VIPLE_VR_CODEC_HEVC) != 0 && server_hevc && dual_if_hevc;
  }

  /// log 用：不改 HEVC 的原因（switch_to_hevc 回 false、而且 dual_if_hevc 是 true 時才有意義）
  inline const char *keep_reason(uint32_t client_dual_mask, bool server_hevc) {
    if (!(client_dual_mask & VIPLE_VR_CODEC_HEVC)) {
      return "the client did not offer HEVC with two pictures per frame";
    }
    if (!server_hevc) {
      return "this server has no HEVC encoder";
    }
    return "";
  }

}  // namespace vr::codec_offer
