#pragma once

#include <QByteArray>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

#include "SDL_compat.h"
#include <SDL_ttf.h>

namespace Overlay {

enum OverlayType {
    OverlayDebug,
    OverlayStatusUpdate,
    OverlayMax
};

class IOverlayRenderer
{
public:
    virtual ~IOverlayRenderer() = default;

    virtual void notifyOverlayUpdated(OverlayType type) = 0;
};

// Cross-platform read-only memory-mapped file. Used by OverlayManager to
// keep the system CJK font (~15-20 MB) out of heap — the mapping lives
// for the manager's lifetime so SDL_ttf can hold a pointer into it.
// Platform HANDLE / fd are stored as void*/int so this header doesn't
// have to drag in <windows.h> or <fcntl.h>.
class MappedFile
{
public:
    MappedFile() noexcept;
    ~MappedFile();
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
    MappedFile(MappedFile&& other) noexcept;
    MappedFile& operator=(MappedFile&& other) noexcept;

    bool open(const QString& path);
    void close();
    bool isValid() const { return m_data != nullptr && m_size > 0; }
    const char* data() const { return m_data; }
    qint64 size() const { return m_size; }

private:
#ifdef _WIN32
    void* m_file;       // HANDLE; nullptr when closed.
    void* m_mapping;    // HANDLE; nullptr when closed.
#else
    int m_fd;           // -1 when closed.
#endif
    const char* m_data;
    qint64 m_size;
};

class OverlayManager
{
public:
    OverlayManager();
    ~OverlayManager();

    bool isOverlayEnabled(OverlayType type);
    char* getOverlayText(OverlayType type);
    void updateOverlayText(OverlayType type, const char* text);
    int getOverlayMaxTextLength();
    void setOverlayTextUpdated(OverlayType type);
    void setOverlayState(OverlayType type, bool enabled);
    // §REVIEW-1127 qt_stream #3：文字仍是 expected 才收掉（比對與收掉在同一把 slot 鎖裡）。
    // 共用 slot 的倒數收掉用這個，避免收到別的功能剛寫進去的提示。回傳是否收掉。
    bool hideOverlayIfText(OverlayType type, const char* expected);
    SDL_Color getOverlayColor(OverlayType type);
    int getOverlayFontSize(OverlayType type);
    SDL_Surface* getUpdatedOverlaySurface(OverlayType type);

    void setOverlayRenderer(IOverlayRenderer* renderer);

private:
    // §REVIEW-1127 qt_stream #3：原本的 notifyOverlayUpdated 拆成兩段：
    // 在 slot 鎖裡畫 surface（*Locked），鎖外才通知 renderer（避免和 renderer 自己的鎖交叉卡死）。
    bool buildOverlaySurfaceLocked(OverlayType type);
    bool setOverlayStateLocked(OverlayType type, bool enabled);
    void notifyRenderer(OverlayType type);

    // §OVERLAY-ASYNC：統計文字搬到空檔排字：TTF 排版（buildPerfHudSurface / TTF_RenderUTF8_Blended_Wrapped）
    // 從解碼執行緒移到這裡自己的背景執行緒。呼叫端（解碼執行緒）只複製文字、遞增 buildSeq、喚醒 worker 就返回；
    // renderer 在背景執行緒排版完成後才收到通知，呈現執行緒照舊只拿現成的 SDL_Surface 上傳。
    // 所有 TTF_Font 的開與用都只在 worker（fallback 同步路徑除外），關閉時先停 worker 再關字型。
    bool ensureOverlayFontLocked(OverlayType type, TTF_Font** outFont);
    SDL_Surface* composeOverlaySurface(OverlayType type, TTF_Font* font,
                                       const char* text, SDL_Color color);
    void scheduleOverlayBuildLocked(OverlayType type);
    void buildThreadProc();
    void stopBuildThread();

    struct {
        // §REVIEW-1215 R070：isOverlayEnabled() 不拿 slot 鎖（繪製執行緒每幀在問，不能等鎖），改成原子讀寫；
        // SDL_atomic_t 是單純的 int 結構，建構子的 memset 照樣可用。寫入仍只在 slot 鎖裡。
        SDL_atomic_t enabled;
        int fontSize;
        SDL_Color color;
        char text[2048];

        TTF_Font* font;
        SDL_Surface* surface;
        // §OVERLAY-ASYNC：這兩個欄位受 m_SlotLock[type] 保護；buildSeq 在每次要重排時加一，
        // worker 排完回來發現序號變了就丟掉舊的結果重排。
        uint64_t buildSeq;
        bool buildPending;
    } m_Overlays[OverlayMax];
    // §REVIEW-1127 qt_stream #3：每個 slot 一把鎖（SDL_mutex 可重入），涵蓋寫文字、切換狀態與重畫 surface。
    // 同一個 slot 會被主、解碼、呈現執行緒同時寫；同一個 TTF_Font 不能兩條執行緒同時用。
    // 不共用一把：解碼執行緒每秒畫一次 debug HUD 要幾毫秒，不能擋住其他 slot。
    SDL_mutex* m_SlotLock[OverlayMax];
    // §REVIEW-1127 qt_stream #3：TTF_OpenFontRW 會動到共用的 FreeType library，兩個 slot 同時第一次開字型時要排隊
    SDL_mutex* m_FontOpenLock;
    IOverlayRenderer* m_Renderer;
    MappedFile m_MappedFont;        // primary: mmap'd system CJK font.
    QByteArray m_FallbackFont;      // fallback: embedded ModeSeven.ttf.

    // §OVERLAY-ASYNC：背景排版執行緒。m_BuildMutex/m_BuildCv 只保護停止與喚醒旗標；
    // 每個 slot 的文字、序號、字型指標仍由各自的 m_SlotLock 保護。
    std::mutex m_BuildMutex;
    std::condition_variable m_BuildCv;
    std::thread m_BuildThread;
    std::atomic<bool> m_BuildStop { false };
    bool m_BuildWake = false;

    // §OVERLAY-ASYNC：renderer 指標的擁有權。通知前在鎖內複製指標並計數，setOverlayRenderer
    // 換指標（尤其設 nullptr 準備關閉 renderer）時先擋住新通知並等已進行的通知返回。
    std::mutex m_RendererMutex;
    std::condition_variable m_RendererCv;
    int m_NotifyInFlight = 0;
};

}
