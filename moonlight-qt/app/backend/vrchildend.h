#pragma once

// §VR-LAUNCHER：串流子行程結束之後要給使用者看哪一句話（VrLauncher::processEnded 與啟動失敗用）。
// 純邏輯、不連 Qt，單元測試在 tests/vr_child_end。
//
// 子行程有兩種串流：VR 串流（--display-target pcvr，網路測試也是）與 2D 串流的 XR 虛擬螢幕（xr-desktop）。
// 2D 那一種失敗時不可以寫「VR 串流」：使用者開的是平面遊戲，看到「VR 串流因錯誤而結束」會以為開錯模式。
//
// 原文放在這裡讓 lupdate 掃得到（context 是 VrLauncher）；VrLauncher 用 tr(sourceText(...)) 取翻譯。

// 這個檔在沒有 Qt 的測試裡也要編得過。定義跟 Qt 的一模一樣，先後 include 都不會有重複定義的警告
#ifndef QT_TRANSLATE_NOOP
#define QT_TRANSLATE_NOOP(scope, x) x
#endif

namespace vrchildend {

enum class Kind {
    VrStream,       // VR 串流、網路測試
    DesktopStream,  // 2D 串流（XR 虛擬螢幕）
};

enum class End {
    Ok,            // 正常結束，不顯示
    StartFailed,   // 子行程開不起來
    Crashed,       // 當掉或被強制結束
    AppRunning,    // 結束碼 2：主機上在跑別的 app（main.cpp 的 appQuitRequired）
    ChildMessage,  // 子行程自己印了給使用者看的錯誤（"Stream failed: …" 等），直接用那一句
    ErrorCode,     // 其他非 0 的結束碼、沒有訊息：原文帶 %1（結束碼）
};

inline End classify(bool crashed, int exitCode, bool hasChildMessage)
{
    if (crashed) {
        return End::Crashed;
    }
    if (exitCode == 2) {
        return End::AppRunning;
    }
    if (exitCode != 0) {
        return hasChildMessage ? End::ChildMessage : End::ErrorCode;
    }
    return End::Ok;
}

// 回傳 nullptr＝這個結果沒有固定的句子（Ok、ChildMessage）
inline const char* sourceText(Kind kind, End end)
{
    const bool desktop = kind == Kind::DesktopStream;
    switch (end) {
    case End::StartFailed:
        return desktop ? QT_TRANSLATE_NOOP("VrLauncher", "Could not start the stream.")
                       : QT_TRANSLATE_NOOP("VrLauncher", "Could not start the VR stream.");
    case End::Crashed:
        return desktop ? QT_TRANSLATE_NOOP("VrLauncher", "The stream stopped unexpectedly.")
                       : QT_TRANSLATE_NOOP("VrLauncher", "The VR stream stopped unexpectedly.");
    case End::AppRunning:
        return desktop ? QT_TRANSLATE_NOOP("VrLauncher", "Another app is running on the host. Quit it first, then try again.")
                       : QT_TRANSLATE_NOOP("VrLauncher", "Another app is running on the host. Quit it first, then start the VR app again.");
    case End::ErrorCode:
        return desktop ? QT_TRANSLATE_NOOP("VrLauncher", "The stream ended with an error (code %1).")
                       : QT_TRANSLATE_NOOP("VrLauncher", "The VR stream ended with an error (code %1).");
    case End::Ok:
    case End::ChildMessage:
        break;
    }
    return nullptr;
}

}  // namespace vrchildend
