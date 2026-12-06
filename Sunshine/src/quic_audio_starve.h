/**
 * @file src/quic_audio_starve.h
 * @brief §AUDIO-QSTARVE 2026-12-06：偵測「音訊 datagram 一直入隊、卻一個也沒離開 picoquic 佇列」。
 *
 * 背景：多路徑時影像走 per-path 佇列、音訊走連線層佇列；picoquic §5d 以前讓 per-path 佇列嚴格優先，
 * 影像路徑塞住時 §Q-STALE 讓 per-path 佇列一直維持在門檻深度，音訊永遠排不到，§AUD-Q-TRIM 只是一直淘汰舊音訊
 * （client 端看到音訊計數停住、影像照跑）。picoquic §DG-FAIR 已改成兩個佇列輪流；這裡是防線：
 * 若還有別的原因讓音訊出不去，host log 要看得到。
 *
 * 純邏輯、無相依，方便單元測試（tests/unit/test_quic_audio_starve.cpp）。呼叫端（IO 執行緒）每次 drain 後餵累計數字，
 * 這裡自己控制取樣間隔與 log 頻率。
 */
#pragma once

#include <cstdint>

namespace quic_server {

  struct AudioStarveVerdict {
    enum Kind { NONE, STARVING, RECOVERED };
    Kind kind = NONE;
    uint64_t stalledUs = 0;  ///< 距離上一次有音訊離開佇列多久
    uint64_t queuedSince = 0;  ///< 這段期間入隊的音訊數
    uint64_t trimmedSince = 0;  ///< 這段期間被 §AUD-Q-TRIM 淘汰的音訊數
    uint64_t inQueue = 0;  ///< 目前還在佇列裡的音訊數
  };

  class AudioStarveDetector {
  public:
    static constexpr uint64_t SAMPLE_US = 1000000;  ///< 每秒最多取樣一次（取樣時呼叫端要走訪佇列）
    static constexpr uint64_t STARVE_US = 5000000;  ///< 5 秒沒有任何音訊離開佇列才算
    static constexpr uint64_t MIN_QUEUED = 50;  ///< 期間至少入隊這麼多（正常約 150～300 個／秒），排除沒有音訊的時段
    static constexpr uint64_t RELOG_US = 30000000;  ///< 持續飢餓時每 30 秒再印一次

    /// 是否該取樣（呼叫端據此決定要不要走訪佇列數 inQueue）。
    bool due(uint64_t nowUs) const {
      return !_init || nowUs - _lastSampleUs >= SAMPLE_US;
    }

    /// queuedTotal／trimmedTotal 是累計值；inQueue 是目前佇列裡的音訊數。
    AudioStarveVerdict sample(uint64_t nowUs, uint64_t queuedTotal, uint64_t trimmedTotal, uint64_t inQueue) {
      AudioStarveVerdict v;
      v.inQueue = inQueue;
      if (!_init) {
        _init = true;
        reset(nowUs, queuedTotal, trimmedTotal, inQueue);
        return v;
      }
      _lastSampleUs = nowUs;
      const int64_t dq = (int64_t) (queuedTotal - _prevQueued);
      const int64_t dt = (int64_t) (trimmedTotal - _prevTrimmed);
      // 離開佇列（交給 picoquic 送出）的數量＝入隊－淘汰－佇列增量
      const int64_t left = dq - dt - ((int64_t) inQueue - (int64_t) _prevInQueue);
      _prevQueued = queuedTotal;
      _prevTrimmed = trimmedTotal;
      _prevInQueue = inQueue;

      if (left > 0 || (dq == 0 && inQueue == 0)) {
        // 有音訊送出去了，或根本沒有音訊在等：重新計時
        if (_starving) {
          v.kind = AudioStarveVerdict::RECOVERED;
          v.stalledUs = nowUs - _progressUs;
          v.queuedSince = _queuedSince + (uint64_t) (dq > 0 ? dq : 0);
          v.trimmedSince = _trimmedSince + (uint64_t) (dt > 0 ? dt : 0);
        }
        _starving = false;
        _progressUs = nowUs;
        _queuedSince = 0;
        _trimmedSince = 0;
        return v;
      }

      _queuedSince += (uint64_t) (dq > 0 ? dq : 0);
      _trimmedSince += (uint64_t) (dt > 0 ? dt : 0);
      const uint64_t stalled = nowUs - _progressUs;
      if (stalled >= STARVE_US && _queuedSince >= MIN_QUEUED &&
          (!_starving || nowUs - _lastLogUs >= RELOG_US)) {
        _starving = true;
        _lastLogUs = nowUs;
        v.kind = AudioStarveVerdict::STARVING;
        v.stalledUs = stalled;
        v.queuedSince = _queuedSince;
        v.trimmedSince = _trimmedSince;
      }
      return v;
    }

    bool starving() const {
      return _starving;
    }

  private:
    void reset(uint64_t nowUs, uint64_t queuedTotal, uint64_t trimmedTotal, uint64_t inQueue) {
      _lastSampleUs = nowUs;
      _progressUs = nowUs;
      _prevQueued = queuedTotal;
      _prevTrimmed = trimmedTotal;
      _prevInQueue = inQueue;
      _queuedSince = 0;
      _trimmedSince = 0;
      _starving = false;
    }

    bool _init = false;
    bool _starving = false;
    uint64_t _lastSampleUs = 0;
    uint64_t _progressUs = 0;
    uint64_t _lastLogUs = 0;
    uint64_t _prevQueued = 0;
    uint64_t _prevTrimmed = 0;
    uint64_t _prevInQueue = 0;
    uint64_t _queuedSince = 0;
    uint64_t _trimmedSince = 0;
  };

}  // namespace quic_server
