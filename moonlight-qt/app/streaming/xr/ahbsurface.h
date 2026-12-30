// VipleStream §QUEST-XR／§VR-PLAYER-AHB — AImageReader surface 的共用小封裝：
// PCVR 串流（XrAhbBackend）與 Quest 影片播放器（mediapipeline）都要把 MediaCodec 的輸出
// 導到同一個 surface，reader／listener／window／Java surface 的建立與拆除只寫一份。
// 實作在 xrrenderer.cpp（跟 XrAhbBackend 同一個 TU）。只在 Android 有內容；別的平台這份標頭是空的。
//
// 生命週期：create() 成功後，呼叫端是唯一取得 AImage 的人；銷毀順序由呼叫端決定
// （播放器是先停解碼執行緒、放掉所有 AImage、關 codec，最後才刪這個物件）。影像的配對規則
// 不在這一層：串流走「留最新一張」，播放器走 playerahb.h 的 FIFO 配對，各自在呼叫端處理。

#pragma once

#ifdef Q_OS_ANDROID

#include <cstdint>

struct AImageReader;
struct AImage;
struct ANativeWindow;

class AhbSurface {
public:
    AhbSurface();
    ~AhbSurface();
    AhbSurface(const AhbSurface&) = delete;
    AhbSurface& operator=(const AhbSurface&) = delete;

    // 建立 reader（maxImages 張）、裝上影像可用通知、取出 window 並轉成 Java surface。
    // 失敗時把已建立的東西收乾淨再回 false（不留半成品給呼叫端）。
    bool create(int32_t width, int32_t height, int32_t maxImages);
    bool ready() const
    {
        return m_Reader != nullptr;
    }
    // 給 av_mediacodec_default_init 的 Java surface（jobject，呼叫端不用認得 JNI 型別）
    void* surface() const
    {
        return m_Surface;
    }

    // 影像可用通知的序號（每多一張影像 +1）。等待前先抄一份，waitForAvailable 才知道等的是哪一張。
    uint64_t availableSeq() const;
    // 等序號改變（有新影像進來）、timeoutMs 到、或 stopAndWake() 之後回來；回傳 true＝序號有變
    bool waitForAvailable(uint64_t sinceSeq, int timeoutMs);
    // 從現在起等下一張（sinceSeq 現抄）。影像已經在佇列裡時呼叫端應先 acquireNext() 試一次。
    bool waitForImage(int timeoutMs)
    {
        return waitForAvailable(availableSeq(), timeoutMs);
    }

    // 取佇列裡最舊的一張（FIFO）；沒有回 nullptr。取到的 AImage 由呼叫端負責 AImage_delete。
    AImage* acquireNext();

    // 不再等任何影像：叫醒正在 waitForAvailable 的執行緒。本物件解構子也會做一次。
    void stopAndWake();

private:
    struct WaitState;
    void teardown();

    AImageReader* m_Reader = nullptr;
    ANativeWindow* m_Window = nullptr;
    void* m_Surface = nullptr;  // 全域參照的 Java surface（jobject）
    WaitState* m_Wait = nullptr;
};

#endif  // Q_OS_ANDROID
