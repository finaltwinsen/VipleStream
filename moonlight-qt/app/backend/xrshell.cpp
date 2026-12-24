#include "xrshell.h"

#include "vrlauncher.h"
#include "hostactionflow.h"  // §VR-HOST-ACTION（dev 腳本 hostaction）
#include "computermanager.h"

#include "gui/sdlgamepadkeynavigation.h"

#include "streaming/session.h"
#include "settings/streamingpreferences.h"
#include "cli/startstream.h"

#include <QAnimationDriver>
#include <QCoreApplication>
#include <QDateTime>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QOffscreenSurface>
#include <QOpenGLContext>
#include <QOpenGLExtraFunctions>
#include <QQmlComponent>
#include <QQmlEngine>
#include <QQmlIncubationController>
#include <QQuickGraphicsDevice>
#include <QQuickItem>
#include <QQuickRenderControl>
#include <QQuickRenderTarget>
#include <QQuickWindow>
#include <QSurfaceFormat>
#include <QThread>
#include <QWheelEvent>

#include <algorithm>
#include <chrono>
#include <thread>

#include "SDL_compat.h"

#ifdef HAVE_OPENXR
#include <Limelight.h>

#include "streaming/xr/xrcontext.h"
#endif
#ifdef HAVE_VR_PLAYER
#include "streaming/player/playersession.h"
#include "webresolver.h"
#endif

namespace {

// 結束前送空畫面多久（shutdownXrForExit）
constexpr int kBlankBeforeExitMs = 600;
// 按住時的晃動容許（面板像素；1280 像素寬約 62°，40 像素約 2°）
constexpr qreal kClickSlopPx = 40.0;
// 介面重畫的最小間隔（最多約 30 張／秒）
constexpr uint64_t kMinFrameNs = 33000000ull;
// §VR-SHELL-SMOOTH：捲動期間由 XR 的節拍重畫（smoothTick）；這是節拍沒來時的保險
constexpr uint64_t kSmoothFallbackNs = 40000000ull;
constexpr int kSmoothHoldMs = 250;    // 最後一次捲動之後多久才回到一般的重畫間隔
constexpr int kSmoothFlickMs = 2000;  // 拖動放開之後的滑行（最快 2500 px/s、減速 1500 px/s² ＝約 1.7 秒停）
constexpr int kMaxPendingTicks = 3;   // GUI 執行緒晚了，最多補畫幾格（同 xrcontext.h 的 kShellQueueMax）
// §PERF-1113：影片蓋住介面時兩張之間的間隔（見 scheduleRender）
constexpr uint64_t kCoveredFrameNs = 1000000000ull;
// 介面面板的距離與水平張角（影片模式結束後換回來）
constexpr float kShellDistanceM = 1.5f;
constexpr float kShellFovDeg = 62.0f;
// §VR-SHELL-SCROLL：搖桿一格（120）捲多少面板像素。XrInput 推到底是每秒 10 格 → 每秒 2000 像素（面板 800 高）
constexpr qreal kScrollPxPerNotch = 200.0;

// 面板座標底下最上層的 item。不能用 childAt 一層層往下：QML 的外層容器常常是 0×0（子項目畫在外面），
// childAt 在第一層就停了。這裡照畫的順序（z 大的在上）整棵樹往下找，只有 clip 的項目才用自己的範圍擋
QQuickItem* deepestItemAt(QQuickItem* item, const QPointF& scenePos)
{
    if (!item->isVisible()) {
        return nullptr;
    }
    const QPointF local = item->mapFromScene(scenePos);
    const bool inside = item->contains(local);
    if (item->clip() && !inside) {
        return nullptr;
    }
    QList<QQuickItem*> kids = item->childItems();
    std::stable_sort(kids.begin(), kids.end(), [](QQuickItem* a, QQuickItem* b) { return a->z() < b->z(); });
    for (auto it = kids.crbegin(); it != kids.crend(); ++it) {
        if (QQuickItem* hit = deepestItemAt(*it, scenePos)) {
            return hit;
        }
    }
    // Popup 的圖層（QQuickOverlay）有任何 popup（含 ToolTip）時是整個視窗大小：它本身不算命中，裡面的 popup、
    // modal 的遮罩才算
    if (item->inherits("QQuickOverlay")) {
        return nullptr;
    }
    return inside && item->width() > 0 && item->height() > 0 ? item : nullptr;
}

// 直接改 Flickable 的 contentY。可以上下捲（內容比可視區高）就回 true（到底了也算，不再交給外層）
bool scrollFlickable(QQuickItem* f, qreal dy)
{
    const qreal contentH = f->property("contentHeight").toReal();
    const qreal minY = f->property("originY").toReal() - f->property("topMargin").toReal();
    const qreal maxY = f->property("originY").toReal() + contentH + f->property("bottomMargin").toReal() - f->height();
    if (maxY <= minY + 0.5) {
        return false;
    }
    const qreal cur = f->property("contentY").toReal();
    const qreal next = std::clamp(cur + dy, minY, maxY);
    if (next != cur) {
        QMetaObject::invokeMethod(f, "cancelFlick");
        f->setProperty("contentY", next);
    }
    return true;
}

uint64_t steadyNowNs()
{
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// §VR-SHELL-SMOOTH：自己造的滑鼠事件沒有時間戳，Qt 就算不出拖動的速度，按住拖動清單後放開會當場停住、不滑行
void stampEvent(QMouseEvent& ev)
{
    ev.setTimestamp(steadyNowNs() / 1000000ull);
}

// 虛擬鍵盤送的是 Win32 VK（xrkeyboard.h）；介面要的是 Qt 的按鍵與文字（US 版面，同鍵盤上印的字）
Qt::Key vkToQt(int vk, bool shift, QString* text)
{
    text->clear();
    if (vk >= 0x41 && vk <= 0x5A) {
        const QChar c = QChar(vk);
        *text = shift ? QString(c) : QString(c.toLower());
        return static_cast<Qt::Key>(Qt::Key_A + (vk - 0x41));
    }
    if (vk >= 0x30 && vk <= 0x39) {
        static const char kShifted[] = ")!@#$%^&*(";
        *text = shift ? QString(QChar(kShifted[vk - 0x30])) : QString(QChar(vk));
        return static_cast<Qt::Key>(Qt::Key_0 + (vk - 0x30));
    }
    struct Oem {
        int vk;
        char plain, shifted;
    };
    static const Oem kOem[] = {{0xBA, ';', ':'}, {0xBB, '=', '+'}, {0xBC, ',', '<'}, {0xBD, '-', '_'}, {0xBE, '.', '>'},
                               {0xBF, '/', '?'}, {0xC0, '`', '~'}, {0xDB, '[', '{'}, {0xDC, '\\', '|'}, {0xDD, ']', '}'},
                               {0xDE, '\'', '"'}};
    for (const Oem& o : kOem) {
        if (o.vk == vk) {
            const char c = shift ? o.shifted : o.plain;
            *text = QString(QChar(c));
            // Qt::Key 的可列印字元就是它的 Latin-1 碼（大寫）
            return static_cast<Qt::Key>(QChar(c).toUpper().unicode());
        }
    }
    // 數字鍵盤（虛擬鍵盤的「123」頁）：介面的文字欄位把它當一般數字與符號
    if (vk >= 0x60 && vk <= 0x69) {
        *text = QString(QChar('0' + (vk - 0x60)));
        return static_cast<Qt::Key>(Qt::Key_0 + (vk - 0x60));
    }
    switch (vk) {
    case 0x6A: *text = QStringLiteral("*"); return Qt::Key_Asterisk;
    case 0x6B: *text = QStringLiteral("+"); return Qt::Key_Plus;
    case 0x6D: *text = QStringLiteral("-"); return Qt::Key_Minus;
    case 0x6E: *text = QStringLiteral("."); return Qt::Key_Period;
    case 0x6F: *text = QStringLiteral("/"); return Qt::Key_Slash;
    case 0x90: return Qt::Key_NumLock;
    default: break;
    }
    switch (vk) {
    case 0x08: return Qt::Key_Backspace;
    case 0x09: *text = QStringLiteral("\t"); return Qt::Key_Tab;
    case 0x0D: *text = QStringLiteral("\r"); return Qt::Key_Return;
    case 0x1B: return Qt::Key_Escape;
    case 0x20: *text = QStringLiteral(" "); return Qt::Key_Space;
    case 0x25: return Qt::Key_Left;
    case 0x26: return Qt::Key_Up;
    case 0x27: return Qt::Key_Right;
    case 0x28: return Qt::Key_Down;
    case 0x2E: return Qt::Key_Delete;
    default: return Qt::Key_unknown;
    }
}

}  // namespace

bool XrShell::parseSpec(const QString& spec, Config* out, QString* error)
{
    *out = Config();
    const QStringList parts = spec.split(QLatin1Char(','));
    const QString mode = parts.value(0).trimmed();
    if (mode == QLatin1String("noxr")) {
        out->noXr = true;
    }
    else if (mode == QLatin1String("off")) {
        out->off = true;
    }
    else if (mode != QLatin1String("xr")) {
        *error = QStringLiteral("the first item must be xr, noxr or off");
        return false;
    }
    for (const QString& p : parts.mid(1)) {
        const QString k = p.section(QLatin1Char('='), 0, 0), v = p.section(QLatin1Char('='), 1);
        if (k == QLatin1String("dump")) {
            out->dumpSec = v.section(QLatin1Char(':'), 0, 0).toInt();
            out->dumpPath = v.section(QLatin1Char(':'), 1);
            if (out->dumpSec <= 0 || out->dumpPath.isEmpty()) {
                *error = QStringLiteral("dump=<sec>:<png>");
                return false;
            }
        }
        else if (k == QLatin1String("test")) {
            out->testScript = v;
        }
        else if (k == QLatin1String("childplayer")) {
            out->childPlayer = true;
        }
        else {
            *error = QStringLiteral("unknown item: ") + p;
            return false;
        }
    }
    return true;
}

// §VR-SHELL-SMOOTH（2026-12-22）：平面視窗的 QML 引擎由 ApplicationWindow 裝上 incubation controller，離屏的 QQuickRenderControl
// 沒有。沒有它時，GridView 預先建的格子與 asynchronous 的 Loader 全部變成當場同步建，捲動每露出一列就停一下。
// 這裡自己裝一個：有東西要建時，每 8 ms 建最多 3 ms。捲動中改由 smoothTick() 在每格畫完之後用剩下的時間建（fill()），
// 計時器讓開：144 Hz 一格只有 6.9 ms，夾在兩次重畫中間的 3 ms 會讓下一張來不及
class XrShell::ShellIncubator : public QObject, public QQmlIncubationController
{
public:
    ShellIncubator()
    {
        m_Timer.setTimerType(Qt::PreciseTimer);
        m_Timer.setInterval(8);
        connect(&m_Timer, &QTimer::timeout, this, [this]() {
            if (steadyNowNs() - m_LastFillNs > 30000000ull) {
                incubateFor(3);
            }
        });
    }

    void fill(int ms)
    {
        m_LastFillNs = steadyNowNs();
        if (incubatingObjectCount() > 0) {
            incubateFor(ms);
        }
    }

protected:
    void incubatingObjectCountChanged(int count) override
    {
        if (count > 0) {
            if (!m_Timer.isActive()) {
                m_Timer.start();
            }
        }
        else {
            m_Timer.stop();
        }
    }

private:
    QTimer m_Timer;
    uint64_t m_LastFillNs = 0;
};

// §VR-SHELL-SMOOTH（2026-12-23）：Qt 內建的動畫計時器約 60 Hz，跟頭盔的顯示格沒有關係。拖動放開後的滑行是動畫，在 144 Hz 上
// 每 1～3 格才動一次（量到 45% 的顯示格停在同一個位置），看起來一頓一頓。捲動期間改由 smoothTick() 每格推進一次，
// 時間照顯示時間前進（每格都差一個週期，不受 GUI 執行緒排程的早晚影響）；沒有節拍時照原本的 16 ms。
class XrShell::ShellAnimationDriver : public QAnimationDriver
{
public:
    ShellAnimationDriver()
    {
        m_Timer.setTimerType(Qt::PreciseTimer);
        m_Timer.setInterval(16);
        connect(this, &QAnimationDriver::started, &m_Timer, [this]() { m_Timer.start(); });
        connect(this, &QAnimationDriver::stopped, &m_Timer, [this]() { m_Timer.stop(); });
        connect(&m_Timer, &QTimer::timeout, this, [this]() {
            const uint64_t now = steadyNowNs();
            if (now - m_LastFrameNs > 30000000ull) {
                m_LastDisplayNs = 0;
                m_ElapsedNs += now - m_LastWallNs;
                m_LastWallNs = now;
                advance();
            }
        });
    }

    void frame(int64_t displayTimeNs)
    {
        const uint64_t now = steadyNowNs();
        m_LastFrameNs = now;
        if (!isRunning()) {
            return;
        }
        m_ElapsedNs += m_LastDisplayNs != 0
                           ? static_cast<uint64_t>(std::clamp<int64_t>(displayTimeNs - m_LastDisplayNs, 0, 100000000))
                           : now - m_LastWallNs;
        m_LastDisplayNs = displayTimeNs;
        m_LastWallNs = now;
        advance();
    }

    qint64 elapsed() const override
    {
        return static_cast<qint64>(m_ElapsedNs / 1000000ull);
    }

protected:
    void start() override
    {
        if (!isRunning()) {
            m_ElapsedNs = 0;  // Qt 把這裡的時間當成「從 start() 起算」
            m_LastWallNs = steadyNowNs();
            m_LastDisplayNs = 0;
        }
        QAnimationDriver::start();
    }

private:
    QTimer m_Timer;
    uint64_t m_ElapsedNs = 0;
    uint64_t m_LastWallNs = 0;
    uint64_t m_LastFrameNs = 0;
    int64_t m_LastDisplayNs = 0;
};

XrShell::XrShell(QQmlEngine* engine, const Config& config, QObject* parent)
    : QObject(parent),
      m_Engine(engine),
      m_Config(config)
{
    m_RenderTimer.setSingleShot(true);
    connect(&m_RenderTimer, &QTimer::timeout, this, &XrShell::renderNow);
}

void XrShell::prepareExit()
{
    m_RenderTimer.stop();
    m_TestTimer.stop();
    VrLauncher::setChildHook(nullptr);
    VrLauncher::setPlayerHandler(nullptr);
    VrLauncher::setStreamHandler(nullptr);
    Session::setXrOwnerHook(nullptr);
#ifdef HAVE_VR_PLAYER
    if (m_Player != nullptr) {
        {
            std::lock_guard<std::mutex> lk(m_RouteMutex);
            m_Route = nullptr;
        }
        delete m_Player;  // 要求結束並等它的執行緒（它在用 m_Xr，要先於 shutdownXr）
        m_Player = nullptr;
    }
#endif
}

void XrShell::shutdownXrForExit()
{
#ifdef HAVE_OPENXR
    if (m_Xr != nullptr && m_Xr->isRunning()) {
        m_Xr->setBlank(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(kBlankBeforeExitMs));
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] exit: blanked for %d ms, closing the XR session", kBlankBeforeExitMs);
    }
#endif
    shutdownXr();
}

XrShell::~XrShell()
{
    prepareExit();
    // §PERF-1113 A31：start() 設的旗標還回去。start() 失敗時 main() 會改載入平面視窗，那裡要用手把導覽
    SdlGamepadKeyNavigation::setSuppressed(false);
    if (m_AnimDriver != nullptr) {
        m_AnimDriver->uninstall();  // 還在跑的動畫交還給 Qt 內建的計時器（main() 可能退回平面視窗）
        delete m_AnimDriver;
        m_AnimDriver = nullptr;
    }
    // Qt Quick 的東西要在 GL context 還在的時候拆（render control 要釋放場景圖的 GL 資源）。XR 最後才關（見 shutdownXrForExit）
    if (m_Gl != nullptr && m_Surface != nullptr) {
        m_Gl->makeCurrent(m_Surface);
    }
    delete m_Root;
    m_Root = nullptr;
    if (m_Incubator != nullptr) {
        // 還沒建完的交還給引擎自己處理；main() 退回平面視窗時由 ApplicationWindow 裝它自己的
        if (m_Engine != nullptr && m_Engine->incubationController() == m_Incubator) {
            m_Engine->setIncubationController(nullptr);
        }
        delete m_Incubator;
        m_Incubator = nullptr;
    }
    delete m_Rc;  // 先於視窗（Qt 文件的順序：render control 釋放場景圖，再刪視窗）
    m_Rc = nullptr;
    delete m_Win;
    m_Win = nullptr;
    if (m_Gl != nullptr && m_Surface != nullptr && m_Gl->makeCurrent(m_Surface)) {
        QOpenGLExtraFunctions* f = m_Gl->extraFunctions();
        if (m_Fbo != 0) {
            f->glDeleteFramebuffers(1, &m_Fbo);
        }
        if (m_Tex != 0) {
            f->glDeleteTextures(1, &m_Tex);
        }
        m_Gl->doneCurrent();
    }
    delete m_Gl;
    delete m_Surface;
    shutdownXr();
}

bool XrShell::start(QString* error)
{
    m_StartMs = QDateTime::currentMSecsSinceEpoch();

    // §PERF-1113 A31：VR 介面用 XR 控制器操作（射線、搖桿捲動），離屏視窗沒有人會呼叫 notifyWindowFocus，
    // 手把導覽的輪詢從來不會開始；不關掉的話 AppContent 照樣把手把子系統初始化、解析對應表，
    // 而且整個行程存活期間（含 VR 串流子行程在跑的時候）都開著。要在下面載入 VrShell.qml 之前設
    SdlGamepadKeyNavigation::setSuppressed(true);

    // ── 離屏的 OpenGL 與 Qt Quick ──
    m_Gl = new QOpenGLContext();
#ifdef Q_OS_ANDROID
    // §VIPLE-QUEST-SHELL（P4）：Quest 的沉浸式 Activity 沒有 2D 視窗，Qt 的 Android QPA 只有 GLES；離屏畫面用
    // QOffscreenSurface（QAndroidPlatformOffscreenSurface＝EGL pbuffer）。ES 3.0 才有 GL_RGBA8 framebuffer
    {
        QSurfaceFormat fmt;
        fmt.setRenderableType(QSurfaceFormat::OpenGLES);
        fmt.setProfile(QSurfaceFormat::NoProfile);
        fmt.setVersion(3, 0);
        fmt.setDepthBufferSize(0);
        fmt.setStencilBufferSize(0);
        m_Gl->setFormat(fmt);
    }
#endif
    if (QOpenGLContext::globalShareContext() != nullptr) {
        m_Gl->setShareContext(QOpenGLContext::globalShareContext());  // Qt WebEngine（內建瀏覽器）要共用
    }
    if (!m_Gl->create()) {
        *error = QStringLiteral("could not create an OpenGL context");
        return false;
    }
    m_Surface = new QOffscreenSurface();
    m_Surface->setFormat(m_Gl->format());
    m_Surface->create();
#ifdef Q_OS_ANDROID
    // Android 的 pbuffer 建不起來時 makeCurrent 不一定回 false，先看 isValid
    if (!m_Surface->isValid() || !m_Gl->makeCurrent(m_Surface)) {
        *error = QStringLiteral("could not make the OpenGL context current (offscreen surface invalid)");
        return false;
    }
#else
    if (!m_Gl->makeCurrent(m_Surface)) {
        *error = QStringLiteral("could not make the OpenGL context current");
        return false;
    }
#endif

    m_Rc = new QQuickRenderControl();
    m_Win = new QQuickWindow(m_Rc);
    m_Win->setGraphicsDevice(QQuickGraphicsDevice::fromOpenGLContext(m_Gl));
    m_Win->setGeometry(0, 0, kWidth, kHeight);
    if (!m_Rc->initialize()) {
        *error = QStringLiteral("QQuickRenderControl::initialize failed");
        return false;
    }

    QOpenGLExtraFunctions* f = m_Gl->extraFunctions();
    f->glGenTextures(1, &m_Tex);
    f->glBindTexture(GL_TEXTURE_2D, m_Tex);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    f->glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
#ifndef GL_RGBA8
#define GL_RGBA8 GL_RGBA
#endif
    f->glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, kWidth, kHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    f->glBindTexture(GL_TEXTURE_2D, 0);
    f->glGenFramebuffers(1, &m_Fbo);
    f->glBindFramebuffer(GL_FRAMEBUFFER, m_Fbo);
    f->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_Tex, 0);
    const GLenum fbStatus = f->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    f->glBindFramebuffer(GL_FRAMEBUFFER, m_Gl->defaultFramebufferObject());
    if (fbStatus != GL_FRAMEBUFFER_COMPLETE) {
        *error = QStringLiteral("readback framebuffer incomplete (0x%1)").arg(fbStatus, 0, 16);
        return false;
    }
    m_Win->setRenderTarget(QQuickRenderTarget::fromOpenGLTexture(m_Tex, QSize(kWidth, kHeight)));

    connect(m_Rc, &QQuickRenderControl::renderRequested, this, [this]() { scheduleRender(false); });
    connect(m_Rc, &QQuickRenderControl::sceneChanged, this, [this]() { scheduleRender(true); });
    connect(m_Win, &QQuickWindow::activeFocusItemChanged, this, &XrShell::focusChanged);

    m_AnimDriver = new ShellAnimationDriver();
    m_AnimDriver->install();
    if (m_Engine->incubationController() == nullptr) {
        m_Incubator = new ShellIncubator();
        m_Engine->setIncubationController(m_Incubator);
    }

    // ── 介面：先掛上視窗再完成建立（Component.onCompleted 裡開的對話框要找得到視窗的 overlay）──
    QQmlComponent comp(m_Engine, QUrl(QStringLiteral("qrc:/gui/VrShell.qml")));
    if (comp.isError()) {
        *error = comp.errorString();
        return false;
    }
    QObject* obj = comp.beginCreate(m_Engine->rootContext());
    m_Root = qobject_cast<QQuickItem*>(obj);
    if (m_Root == nullptr) {
        delete obj;
        *error = QStringLiteral("VrShell.qml did not create an Item: ") + comp.errorString();
        return false;
    }
    m_Root->setParentItem(m_Win->contentItem());
    // QQmlApplicationEngine 只在 load() 時把 Qt.quit()／Qt.exit() 接到程式結束；這裡是自己建的元件，要自己接
    // （頭盔 10-20：結束對話框按 Yes 沒反應，log「QQmlEngine::quit() emitted, but no receivers」）
    connect(m_Engine, &QQmlEngine::quit, QCoreApplication::instance(), &QCoreApplication::quit, Qt::QueuedConnection);
    connect(m_Engine, &QQmlEngine::exit, QCoreApplication::instance(), &QCoreApplication::exit, Qt::QueuedConnection);
    comp.completeCreate();
    m_Win->contentItem()->setSize(QSizeF(kWidth, kHeight));
    // 離屏視窗不會被視窗系統啟用；給它焦點，鍵盤事件才會送到有焦點的元件
    QFocusEvent focusIn(QEvent::FocusIn, Qt::ActiveWindowFocusReason);
    QCoreApplication::sendEvent(m_Win, &focusIn);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] UI loaded (%dx%d, GL %d.%d%s)", kWidth, kHeight,
                m_Gl->format().majorVersion(), m_Gl->format().minorVersion(), m_Gl->isOpenGLES() ? " ES" : "");

    // ── XR ──
    if (!m_Config.noXr && !bringUpXr(error)) {
        return false;
    }
    // VR 串流還是子行程。它要自己的 XR session，開之前先把這邊的關掉
    VrLauncher::setChildHook([this](VrLauncher::ChildEvent e) { onChild(static_cast<int>(e)); });
#ifdef Q_OS_ANDROID
    // §VIPLE-QUEST-SHELL：Android 開不了子行程（單一 Activity），介面點的串流改在同一個行程裡開
    VrLauncher::setStreamHandler([this](const VrLauncher::StreamRequest& r) {
        return startStream(r.hostAddress, r.appName, r.takeover, r.desktop);
    });
#endif
    // 桌面模式的串流在這個程式裡，但用它自己的 XrContext（第一次要 XR 時在連線執行緒呼叫，這時主執行緒照常跑事件迴圈）
    Session::setXrOwnerHook([this](bool wantsXr) {
        if (QThread::currentThread() == thread()) {
            lendXr(wantsXr);
        }
        else {
            QMetaObject::invokeMethod(this, [this, wantsXr]() { lendXr(wantsXr); }, Qt::BlockingQueuedConnection);
        }
    });
#ifdef HAVE_VR_PLAYER
    // A2：影片模式在這個 session 裡播
    if (!m_Config.noXr && !m_Config.childPlayer) {
        VrLauncher::setPlayerHandler([this](const VrLauncher::PlayRequest& r) {
            return startPlayer(r.source, r.format, r.title, r.audioSource);
        });
    }
#endif

    m_WinStartNs = steadyNowNs();
    scheduleRender(true);

    if (!m_Config.testScript.isEmpty() || m_Config.dumpSec > 0) {
        connect(&m_TestTimer, &QTimer::timeout, this, &XrShell::runTest);
        m_TestTimer.start(100);
    }
#ifdef Q_OS_ANDROID
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] interface started: panel %dx%d, XR session %s", kWidth,
                kHeight, m_Config.noXr ? "off (noxr)" : "up");
#endif
    return true;
}

bool XrShell::bringUpXr(QString* error)
{
#ifdef HAVE_OPENXR
    XrContext::Options xo;
    xo.player = true;  // 一律 quad、有控制列（A2 的影片模式直接用同一個 session）
    xo.quadDistanceM = kShellDistanceM;
    xo.quadFovDeg = kShellFovDeg;
    xo.shellWidth = kWidth;
    xo.shellHeight = kHeight;
    // 事件在 XR frame thread 產生，轉到 GUI 執行緒再送進介面
    xo.inputSink.pointer = [this](float u, float v) {
        QMetaObject::invokeMethod(this, [this, u, v]() { pointerMoved(u, v); }, Qt::QueuedConnection);
    };
    xo.inputSink.button = [this](int button, bool pressed) {
        const Qt::MouseButton b = button == BUTTON_LEFT ? Qt::LeftButton : Qt::RightButton;
        QMetaObject::invokeMethod(this, [this, b, pressed]() { mouseButton(b, pressed); }, Qt::QueuedConnection);
    };
    xo.inputSink.scroll = [this](int amount) {
        QMetaObject::invokeMethod(this, [this, amount]() { wheel(amount); }, Qt::QueuedConnection);
    };
    xo.inputSink.scrollExact = [this](float amount) {
        QMetaObject::invokeMethod(this, [this, amount]() { wheel(static_cast<double>(amount)); }, Qt::QueuedConnection);
    };
    xo.onShellTick = [this](uint64_t periodNs, int64_t displayTimeNs, double shownScroll) {
        if (m_ScrollMeter.frame(shownScroll, periodNs)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL-SCROLL] %s", m_ScrollMeter.report().c_str());
        }
        const uint64_t now = steadyNowNs();
        if (now >= m_SmoothUntilNs.load(std::memory_order_relaxed)) {
            return;  // 沒有在捲：照 scheduleRender 的計時器（每秒最多 30 張）
        }
        if (now < m_TestScrollUntilNs.load(std::memory_order_relaxed)) {  // dev 腳本 scroll：跟搖桿一樣每格一步
            const double step = m_TestScrollPerSec.load(std::memory_order_relaxed) * static_cast<double>(periodNs) / 1e9;
            QMetaObject::invokeMethod(this, [this, step]() {
                // 真的拿著控制器時射線一直在微動，每格都有一次指標事件：一起模擬
                const double dx = (m_ScrollTestFlip = !m_ScrollTestFlip) ? 1.0 : -1.0;
                pointerMoved(static_cast<float>((m_Pointer.x() + dx) / kWidth), static_cast<float>(m_Pointer.y() / kHeight));
                wheel(step);
            }, Qt::QueuedConnection);
        }
        const uint32_t every = m_TickEvery.load(std::memory_order_relaxed);
        if (++m_TickCount < every) {
            return;
        }
        m_TickCount = 0;
        periodNs *= every;
        if (m_TicksPending.fetch_add(1) >= kMaxPendingTicks) {
            m_TicksPending.fetch_sub(1);
            m_TickSkipped.fetch_add(1, std::memory_order_relaxed);
            return;  // GUI 執行緒停太久：不再堆積
        }
        QMetaObject::invokeMethod(this, [this, periodNs, displayTimeNs]() { smoothTick(periodNs, displayTimeNs); },
                                  Qt::QueuedConnection);
    };
    // §KBD-IME-STATE：第四個參數是送給 host 的 flags。介面的鍵留在本機 Qt，用不到（0xA0 本來就在 key() 裡丟掉）。
    xo.inputSink.key = [this](int vk, bool down, uint8_t mods, uint8_t) {
        QMetaObject::invokeMethod(this, [this, vk, down, mods]() { key(vk, down, mods); }, Qt::QueuedConnection);
    };
    xo.inputSink.back = [this]() { QMetaObject::invokeMethod(this, [this]() { back(); }, Qt::QueuedConnection); };
#ifdef HAVE_VR_PLAYER
    // A2：螢幕換成影片之後，按鍵、搖桿與控制列交給播放器（同 viplestream play 的配置）；之前（載入中）照一般射線滑鼠操作介面
    xo.inputSink.playerActive = [this]() {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        return m_Route != nullptr && m_Route->videoShown();
    };
    xo.inputSink.playerButton = [this](XrInputSink::PlayerButton b) {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        if (m_Route != nullptr) {
            m_Route->inputButton(static_cast<int>(b));
        }
    };
    xo.inputSink.menu = [this]() {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        if (m_Route != nullptr) {
            m_Route->inputMenu();
        }
    };
    xo.inputSink.stick = [this](float x, float y) {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        if (m_Route != nullptr) {
            m_Route->inputStick(x, y);
        }
    };
    xo.inputSink.panel = [this](float u, float v) {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        if (m_Route != nullptr) {
            m_Route->inputPanel(u, v);
        }
    };
    xo.inputSink.panelClick = [this](float u, float v) {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        if (m_Route != nullptr) {
            m_Route->inputPanelClick(u, v);
        }
    };
#else
    xo.inputSink.playerActive = []() { return false; };
#endif
    xo.onEnded = [this](int reason) {
        QMetaObject::invokeMethod(this, [this, reason]() { onXrEnded(reason); }, Qt::QueuedConnection);
    };
    // §VR-SHELL-VIS（2026-12-18）：XR 那一側判斷介面看不看得到（xrshellvis.h），變了才轉到 GUI 執行緒。帶著這個 session 的
    // 代號：上一個 session 排進佇列、晚到的通知不可以套到新的 session 上
    const uint32_t visGen = ++m_XrVisGen;
    xo.onShellVisibility = [this, visGen](bool visible, bool focused) {
        QMetaObject::invokeMethod(
            this,
            [this, visGen, visible, focused]() {
                if (visGen == m_XrVisGen && m_Xr != nullptr) {
                    setXrSessionState(visible, focused);
                }
            },
            Qt::QueuedConnection);
    };
    // 新的 session 從「看得到、在前景」開始（XR 那一側也是，第一次顯示之前不回報）。上一個 session 停在看不到的話，
    // 這裡不清掉就會一直不畫
    setXrSessionState(true, true);
    m_Xr = new XrContext(xo);
    const uint64_t t0 = steadyNowNs();
    if (!m_Xr->bringUp(15000, error)) {
        // §XR-OWNER：bringUp() 失敗前影像 render thread 可能已起跑並在收尾時被放生；那時不可 delete。
        xrexit::OwnerInput ownerIn;
        ownerIn.ownsContext = true;
        ownerIn.bringUpSucceeded = false;
        ownerIn.shutdownDone = true;
        ownerIn.threadDetached = m_Xr->frameThreadDetached();
        const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
        if (ownerPlan.deleteContext) {
            delete m_Xr;
        }
        else if (ownerPlan.keepLeaked) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR-WATCHDOG] keeping the failed XR context alive: a thread was detached during bring-up");
        }
        m_Xr = nullptr;
        return false;
    }
    m_Xr->setShellActive(true);
    m_NeedSync = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] XR up in %llu ms",
                static_cast<unsigned long long>((steadyNowNs() - t0) / 1000000ull));
    // 新的 session 要重新上傳目前的畫面
    // §PERF-1113：session 關著的期間不重畫（見 scheduleRender），m_Last 可能是串流開始前的舊畫面；有略過就當場
    // 補畫一張（renderFrame 會自己交給 XR），畫不成才退回上傳 m_Last
    // 複核（11-13）：不在這裡同步重畫——bringUpXr 可能是從 QML 的訊號處理一路呼叫進來的（串流結束、交還 session），
    // 在 polish／綁定求值途中重入 render control 有風險。先上傳手上的那一張，再排一張正常的重畫（約 33 ms 內），
    // 排的那一張失敗也會照平常的路徑再排
    if (!m_Last.isNull()) {
        // §PERF-R3（2026-11-26）：m_Last 是讀回的原樣（列由下往上，見 renderFrame），交給 XR 時標明
        m_Xr->setShellImage(m_Last.convertToFormat(m_Xr->shellImageFormat()), true, m_ScrollPos);
    }
    if (m_SkippedWhileHidden) {
        m_SkippedWhileHidden = false;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] XR back: UI changed while hidden, redraw scheduled");
    }
    scheduleRender(true);
    return true;
#else
    *error = QStringLiteral("this build has no OpenXR");
    return false;
#endif
}

void XrShell::shutdownXr()
{
#ifdef HAVE_OPENXR
    if (m_Xr != nullptr) {
        m_Xr->shutdown();
        // §REVIEW-1215 R049：不成立——detach 前已先設 m_XrApiStuck；frame thread 從 xrWaitFrame／xrBeginFrame／xrEndFrame
        // 返回後第一件事就是檢查它並 break，不會再進 inputSink，迴圈後的 onEnded 也被同一個旗標擋住，所以解構後不會碰 this。
        // §REVIEW-1207／§XR-OWNER：放生的 frame thread 或影像 render thread 回來還會碰它，不刪；之後 bringUp() 拒絕新場次。
        xrexit::OwnerInput ownerIn;
        ownerIn.ownsContext = true;
        ownerIn.bringUpSucceeded = true;
        ownerIn.shutdownDone = true;
        ownerIn.threadDetached = m_Xr->frameThreadDetached();
        const xrexit::OwnerPlan ownerPlan = xrexit::planOwner(ownerIn);
        if (ownerPlan.deleteContext) {
            delete m_Xr;
        }
        else if (ownerPlan.keepLeaked) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-WATCHDOG] keeping the XR context alive: a thread was detached");
        }
        m_Xr = nullptr;
    }
#endif
}

void XrShell::lendXr(bool wantsXr)
{
    if (m_Config.noXr) {
        return;
    }
    if (wantsXr && !m_XrSuspended) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] desktop stream starting: closing the shell XR session");
        m_XrSuspended = true;
        shutdownXr();
    }
    else if (!wantsXr && m_XrSuspended) {
        reopenXr("desktop stream ended");
    }
}

bool XrShell::reopenXr(const char* why)
{
    if (!m_XrSuspended) {
        return true;
    }
    m_XrSuspended = false;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] %s: reopening the shell XR session", why);
    QString err;
    if (!bringUpXr(&err)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] XR bring-up failed: %s; quitting", qPrintable(err));
        QCoreApplication::quit();
        return false;
    }
    return true;
}

void XrShell::onChild(int event)
{
    if (m_Config.noXr) {
        return;
    }
    switch (static_cast<VrLauncher::ChildEvent>(event)) {
    case VrLauncher::ChildEvent::Starting:
        // 不關 session：子行程的 session 起來時 SteamVR 會把這邊的結束掉（onXrEnded 當成交出去）
        m_ChildRunning = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] VR stream process starting: keeping the shell XR session until it takes over");
        break;
    case VrLauncher::ChildEvent::HandBack:
        // 子行程要結束了、還拿著頭盔：先開回這邊的 session，SteamVR 再把它的結束掉
        reopenXr("the VR stream process is handing the headset back");
        break;
    case VrLauncher::ChildEvent::Ended:
        m_ChildRunning = false;
        reopenXr("the VR stream process ended");  // 沒交還就結束（出錯、被關掉）時才會真的開
        break;
    }
}

void XrShell::onXrEnded(int reason)
{
#ifdef HAVE_OPENXR
    if (m_ChildRunning && reason == XrContext::kEndedExit) {
        // VR 串流子行程的 session 接手了
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] the VR stream process took over the headset");
        m_XrSuspended = true;
        shutdownXr();
        return;
    }
    // 使用者從 SteamVR 離開（或 runtime 出事）：整個程式結束
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] XR session ended (%s); quitting",
                reason == XrContext::kEndedLoss ? "lost" : "exit");
#else
    Q_UNUSED(reason)
#endif
    QCoreApplication::quit();
}

bool XrShell::startPlayer(const QString& source, const QString& format, const QString& title, const QString& audioSource)
{
#ifdef HAVE_VR_PLAYER
    if (m_Xr == nullptr || m_Player != nullptr) {
        return false;
    }
    // §REVIEW-1104：新的一場不要沿用上一場載入中按 B 留下的取消
    m_PlayerCancel = false;
    WebResolver::setResolveCancel(false);
    player::PlayerSession::Config pc;
    pc.source = source;
    pc.audioSource = audioSource;
    pc.title = title;
    pc.format = format.isEmpty() ? QStringLiteral("auto") : format;
    pc.sharedXr = m_Xr;
    m_Player = new player::PlayerSession(pc, this);
    connect(m_Player, &player::PlayerSession::finished, this, [this](int rc, const QString& error) {
        {
            std::lock_guard<std::mutex> lk(m_RouteMutex);
            m_Route = nullptr;
        }
        delete m_Player;  // 執行緒已經跑完 run()，這裡只是 join
        m_Player = nullptr;
        // 播放器已經把螢幕換回介面；距離與大小換回介面的
        if (m_Xr != nullptr) {
            m_Xr->setPlayerScreen(kShellDistanceM, kShellFovDeg);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] video player finished (rc=%d)", rc);
        // §REVIEW-1104：載入中按 B 時播放緒只能回解析失敗（3）；這是使用者取消，改記成正常離開，避免跳出「播不了」
        const int shownRc = m_PlayerCancel ? 0 : rc;
        const QString shownError = m_PlayerCancel ? QString() : error;
        m_PlayerCancel = false;
        VrLauncher::playerFinished(shownRc, shownError);
        // §PERF-1113：播放中重畫被放慢到每秒一張（見 scheduleRender），計時器可能還排在將近一秒後；
        // 介面已經回到螢幕上，取消它、馬上補畫一張
        m_RenderTimer.stop();
        scheduleRender(true);
    });
    {
        std::lock_guard<std::mutex> lk(m_RouteMutex);
        m_Route = m_Player;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] starting the video player in this XR session");
    m_Player->start();
    return true;
#else
    Q_UNUSED(source)
    Q_UNUSED(format)
    Q_UNUSED(title)
    Q_UNUSED(audioSource)
    return false;
#endif
}

bool XrShell::renderBlocked() const
{
    // §PERF-1113：介面的圖沒有地方可以顯示——自己的 XR session 關著（VR 串流子行程或桌面模式的串流拿走了），
    // 或沒有人看得到介面（setXrSessionState：§VR-SHELL-VIS 由 XR frame thread 判斷——runtime 不要我們畫、session 不在顯示、
    // 或面板整個在視野外，持續 1 秒以上）。noxr（開發機離屏）一律照畫
    if (m_Config.noXr) {
        return false;
    }
    return m_Xr == nullptr || !m_XrSessionRendered;
}

bool XrShell::videoCoversShell() const
{
#ifdef HAVE_VR_PLAYER
    // 載入中（videoShown()==false）介面還在螢幕上，不算。m_Player 只在 GUI 執行緒動，這裡不必拿 m_RouteMutex
    return m_Player != nullptr && m_Player->videoShown();
#else
    return false;
#endif
}

void XrShell::setXrSessionState(bool rendered, bool focused)
{
    VrLauncher::setShellFocused(focused);
    if (rendered == m_XrSessionRendered) {
        return;
    }
    m_XrSessionRendered = rendered;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] XR session %s: UI redraw %s", rendered ? "visible" : "not visible",
                rendered ? "resumed" : "paused");
    if (rendered && m_SkippedWhileHidden) {
        // 回到看得到的狀態：補畫一張最新的
        m_SkippedWhileHidden = false;
        m_RenderTimer.stop();
        scheduleRender(true);
    }
}

void XrShell::scheduleRender(bool sync)
{
    m_NeedSync = m_NeedSync || sync;
    // §PERF-1113：沒有人看得到介面時不畫。原本這裡沒有任何條件：VR 串流期間（自己的 session 關著）每張仍然
    // 完整重畫＋同步讀回 4 MB 再丟掉，跟串流搶頭盔的 GPU。略過的變更記下來，session 回來時（bringUpXr）補畫一張
    if (renderBlocked()) {
        m_SkippedWhileHidden = true;
        return;
    }
    if (!m_RenderTimer.isActive()) {
        // 合併同一輪事件裡的多次變更；兩張之間至少隔 kMinFrameNs（介面上有動畫時一直在重畫，每張都要讀回、在 XR frame
        // thread 上傳：開發機量到動畫中每秒 72 張）。指標是 XR 自己畫的圖層，不受這個限制
        // §PERF-1113：影片已經蓋住介面（播放中）時放慢到每秒一張。不完全停：播放器把螢幕換回介面到 finished 送到
        // GUI 執行緒之間有一小段，那時顯示的是最後交出去的那張，留著每秒一張讓它最多舊一秒；finished 時再馬上補畫
        // §VR-SHELL-SMOOTH：捲動期間由 smoothTick() 照顯示的節拍畫，計時器只是保險
        const uint64_t now = steadyNowNs();
        const bool smooth = now < m_SmoothUntilNs.load(std::memory_order_relaxed) && m_Xr != nullptr;
        const uint64_t minNs = videoCoversShell() ? kCoveredFrameNs : smooth ? kSmoothFallbackNs : kMinFrameNs;
        const uint64_t since = now - m_LastRenderNs;
        const uint64_t waitNs = since >= minNs ? 0 : minNs - since;
        m_RenderTimer.start(static_cast<int>(std::max<uint64_t>(waitNs / 1000000ull, 4)));
    }
}

void XrShell::renderNow()
{
    // §PERF-1113：計時器排好之後 session 才被關掉的情況
    if (renderBlocked()) {
        m_SkippedWhileHidden = true;
        return;
    }
    renderFrame();
}

// §VR-SHELL-SMOOTH（2026-12-22 使用者：頭盔的遊戲頁面上下捲動會跳格）：原本每張之間用毫秒計時器隔 33 ms，跟頭盔的顯示格
// 沒有對齊——144 Hz 時同一張有時顯示 5 格、有時 6 格，捲動看起來一頓一頓。捲動期間改由 XR frame thread 每個顯示格送一個節拍，
// 這裡收到就畫（這時那一格的捲動剛套用完），每一格都前進一樣的距離。
// 2026-12-23 使用者：「有改善但不多，還是會有抖動感」。當時每兩格才畫一張：頭盔上量到一半的顯示格跟上一格停在同一個位置、
// 另一半一次跳兩倍（推到底每次 28 像素）。畫一張＋讀回約 3 ms，一格 6.9 ms 夠用，改成每格一張；
// 畫不完的裝置由 Pace 退回每兩格一張（均勻的一半好過時有時無）
void XrShell::noteSmooth(int ms)
{
    const uint64_t now = steadyNowNs();
    const uint64_t until = now + static_cast<uint64_t>(ms) * 1000000ull;
    if (until > m_SmoothUntilNs.load(std::memory_order_relaxed)) {
        m_SmoothUntilNs.store(until, std::memory_order_relaxed);
    }
    if (m_SmoothStartNs == 0) {
        m_SmoothStartNs = now;
        m_SmoothLastNs = 0;
        m_SmoothFrames = m_SmoothLate = 0;
        m_SmoothGapMaxNs = m_SmoothRenderMaxNs = m_SmoothApplyMaxNs = 0;
        m_TickSkipped.store(0, std::memory_order_relaxed);
        QTimer::singleShot(ms + 50, this, &XrShell::smoothLog);
    }
}

void XrShell::smoothLog()
{
    if (m_SmoothStartNs == 0) {
        return;
    }
    const uint64_t now = steadyNowNs();
    const uint64_t until = m_SmoothUntilNs.load(std::memory_order_relaxed);
    if (now < until) {
        QTimer::singleShot(static_cast<int>((until - now) / 1000000ull) + 50, this, &XrShell::smoothLog);
        return;
    }
    if (m_SmoothFrames > 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-SHELL-SCROLL] %.1f s: frames=%u late=%u maxGap=%.1f ms, render max %.1f ms, move max %.1f ms, busy ticks=%u, "
                    "redraw every %u display frame(s)",
                    static_cast<double>(until - m_SmoothStartNs) / 1e9, m_SmoothFrames, m_SmoothLate,
                    static_cast<double>(m_SmoothGapMaxNs) / 1e6, static_cast<double>(m_SmoothRenderMaxNs) / 1e6,
                    static_cast<double>(m_SmoothApplyMaxNs) / 1e6, m_TickSkipped.load(std::memory_order_relaxed), m_Pace.every());
    }
    m_SmoothStartNs = 0;
}

// 量測用：接下來每張圖帶著這個清單的捲動位置（見 renderFrame）
void XrShell::trackScroll(QQuickItem* flickable)
{
    if (flickable != m_TrackItem) {
        m_TrackItem = flickable;
        m_TrackY = flickable->property("contentY").toReal();
    }
}

void XrShell::smoothTick(uint64_t periodNs, int64_t displayTimeNs)
{
    m_TicksPending.fetch_sub(1);
    const uint64_t t0 = steadyNowNs();
    if (m_TestDrag.durNs > 0) {  // dev 腳本 drag
        if (m_TestDrag.startNs == 0) {
            m_TestDrag.startNs = displayTimeNs;
        }
        const double k = std::clamp(static_cast<double>(displayTimeNs - m_TestDrag.startNs) / static_cast<double>(m_TestDrag.durNs), 0.0, 1.0);
        const QPointF p = m_TestDrag.from + (m_TestDrag.to - m_TestDrag.from) * k;
        pointerMoved(static_cast<float>(p.x() / kWidth), static_cast<float>(p.y() / kHeight));
        if (k >= 1.0) {
            m_TestDrag.durNs = 0;
            mouseButton(Qt::LeftButton, false);
        }
    }
    if (m_AnimDriver != nullptr) {
        m_AnimDriver->frame(displayTimeNs);
    }
    if (!m_RenderTimer.isActive() || videoCoversShell()) {
        return;  // 畫面沒有變
    }
    m_RenderTimer.stop();
    renderNow();
    const uint64_t spentNs = steadyNowNs() - t0;
    if (m_Incubator != nullptr) {
        // 這一格剩下的時間留 2 ms 給下一格的捲動與排程抖動；晚了也至少建 1 ms，清單才跟得上
        const int64_t leftMs = (static_cast<int64_t>(periodNs) - static_cast<int64_t>(spentNs)) / 1000000 - 2;
        m_Incubator->fill(static_cast<int>(std::clamp<int64_t>(leftMs, 1, 3)));
    }
    if (m_SmoothStartNs == 0) {
        return;
    }
    if (m_SmoothLastNs != 0) {
        const uint64_t gap = t0 - m_SmoothLastNs;
        m_SmoothGapMaxNs = (std::max)(m_SmoothGapMaxNs, gap);
        if (gap > periodNs * 3 / 2) {
            m_SmoothLate++;
        }
    }
    m_SmoothLastNs = t0;
    m_SmoothFrames++;
    m_SmoothRenderMaxNs = (std::max)(m_SmoothRenderMaxNs, spentNs);
    m_TickEvery.store(m_Pace.update(spentNs, periodNs / m_Pace.every()), std::memory_order_relaxed);
}

bool XrShell::renderFrame()
{
    if (m_Rc == nullptr || !m_Gl->makeCurrent(m_Surface)) {
        return false;
    }
    const uint64_t t0 = steadyNowNs();
    m_LastRenderNs = t0;
    if (m_TrackItem != nullptr) {
        const double y = m_TrackItem->property("contentY").toReal();
        m_ScrollPos += y - m_TrackY;
        m_TrackY = y;
    }
    m_Rc->polishItems();
    m_Rc->beginFrame();
    m_Rc->sync();
    m_Rc->render();
    m_Rc->endFrame();
    m_NeedSync = false;
    m_SkippedWhileHidden = false;  // §PERF-1113：這一張已經包含之前略過的變更

    // 讀回：GL 的列由下往上。介面整片不透明（VrShell.qml 的底色），直接當成不預乘的 RGBA
    // §PERF-R3（2026-11-26）：不再在這裡整張垂直翻轉（每張 4 MB 讀寫一趟，動畫中最多每秒 30 張）。m_Last 保持讀回的原樣
    // （列由下往上），交給 XR 時標 bottomUp，上傳逐列抄進 staging 時倒著抄（XrContext::uploadImage）——顯示的像素逐位元相同。
    // 只有 dev 截圖（runTest 的 dump）要由上往下的圖，存檔前才翻（shellDumpImage）
    QOpenGLExtraFunctions* f = m_Gl->extraFunctions();
    QImage img(kWidth, kHeight, QImage::Format_RGBA8888);
    f->glBindFramebuffer(GL_FRAMEBUFFER, m_Fbo);
    f->glPixelStorei(GL_PACK_ALIGNMENT, 4);
    f->glReadPixels(0, 0, kWidth, kHeight, GL_RGBA, GL_UNSIGNED_BYTE, img.bits());
    f->glBindFramebuffer(GL_FRAMEBUFFER, m_Gl->defaultFramebufferObject());
    m_Last = img;
#ifdef HAVE_OPENXR
    if (m_Xr != nullptr) {
        m_Xr->setShellImage(img.convertToFormat(m_Xr->shellImageFormat()), true, m_ScrollPos,
                            t0 < m_SmoothUntilNs.load(std::memory_order_relaxed));
#ifdef Q_OS_ANDROID
        if (!m_PanelSent) {
            m_PanelSent = true;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] first panel frame rendered and handed to XR (%dx%d)",
                        kWidth, kHeight);
        }
#endif
    }
#endif
    // 網頁裡換欄位不會發 activeFocusItemChanged（見 focusChanged()），每畫一張重查一次要不要鍵盤
    focusChanged();
    const uint64_t t1 = steadyNowNs();
    m_Frames++;
    m_RenderNs += t1 - t0;
    if (t1 - m_WinStartNs >= 10000000000ull) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] 10s: %llu frames, render+readback avg %.1f ms",
                    static_cast<unsigned long long>(m_Frames),
                    m_Frames > 0 ? static_cast<double>(m_RenderNs) / 1e6 / static_cast<double>(m_Frames) : 0.0);
        m_Frames = 0;
        m_RenderNs = 0;
        m_WinStartNs = t1;
    }
    return true;
}

void XrShell::pointerMoved(float u, float v)
{
    const QPointF p(u * kWidth, v * kHeight);
    if (m_Buttons != Qt::NoButton && !m_PressSlopExceeded) {
        const QPointF d = p - m_PressPos;
        if (d.x() * d.x() + d.y() * d.y() < kClickSlopPx * kClickSlopPx) {
            return;  // 按住時的晃動：游標留在按下的位置（m_Pointer 不變，放開也在那裡）
        }
        m_PressSlopExceeded = true;
    }
    if (m_Buttons != Qt::NoButton) {
        noteSmooth(kSmoothHoldMs);  // 按住拖動（捲清單、拉捲軸）
    }
    m_Pointer = p;
    QMouseEvent ev(QEvent::MouseMove, m_Pointer, m_Pointer, Qt::NoButton, m_Buttons, Qt::NoModifier);
    stampEvent(ev);
    QCoreApplication::sendEvent(m_Win, &ev);
}

void XrShell::mouseButton(Qt::MouseButton button, bool pressed)
{
    if (m_Pointer.x() < 0) {
        return;
    }
    if (pressed == ((m_Buttons & button) != 0)) {
        return;
    }
    if (pressed && m_Buttons == Qt::NoButton) {
        m_PressPos = m_Pointer;
        m_PressSlopExceeded = false;
        for (QQuickItem* it = deepestItemAt(m_Win->contentItem(), m_Pointer); it != nullptr; it = it->parentItem()) {
            if (it->inherits("QQuickFlickable")) {
                trackScroll(it);
                break;
            }
        }
    }
    m_Buttons = pressed ? (m_Buttons | button) : (m_Buttons & ~button);
    if (!pressed && m_PressSlopExceeded) {
        noteSmooth(kSmoothFlickMs);
    }
    QMouseEvent ev(pressed ? QEvent::MouseButtonPress : QEvent::MouseButtonRelease, m_Pointer, m_Pointer, button, m_Buttons,
                   Qt::NoModifier);
    stampEvent(ev);
    QCoreApplication::sendEvent(m_Win, &ev);
#ifdef HAVE_OPENXR
    // 審查 11-21：鍵盤右下的 ✕ 是 XrInput 自己關的，Qt 焦點沒變，focusChanged 看到狀態相同就返回，
    // 再點同一個欄位不會重開。不能每張圖硬重送，否則 ✕ 下一張又被打開。只在左鍵點在仍要輸入的欄位上補一次。
    if (pressed && button == Qt::LeftButton && m_Xr != nullptr) {
        const bool wasText = m_TextFocus;
        focusChanged();
        QQuickItem* focusItem = m_Win->activeFocusItem();
        if (wasText && m_TextFocus && focusItem != nullptr && m_Win->contentItem() != nullptr) {
            bool onFocus = false;
            for (QQuickItem* it = deepestItemAt(m_Win->contentItem(), m_Pointer); it != nullptr; it = it->parentItem()) {
                if (it == focusItem) {
                    onFocus = true;
                    break;
                }
            }
            if (onFocus) {
                m_Xr->requestKeyboard(true);
            }
        }
    }
#endif
}

void XrShell::wheel(double amount)
{
    if (m_Pointer.x() < 0) {
        return;
    }
    // §VR-SHELL-SCROLL（2026-10-22 使用者：VR 模式下搖桿上下不會捲頁面）：Qt 的 Flickable 對合成的滾輪事件
    // （沒有 pixelDelta、每次只有 1/12 格）幾乎不動——開發機實測 AppView 送 10 格只捲 57 像素。改成找游標底下
    // 可以上下捲的 Flickable（GridView／ListView／ScrollView）直接改 contentY；找不到（內建瀏覽器等）才照舊送滾輪事件
    for (QQuickItem* it = deepestItemAt(m_Win->contentItem(), m_Pointer); it != nullptr; it = it->parentItem()) {
        const uint64_t t0 = steadyNowNs();
        if (it->inherits("QQuickFlickable") && scrollFlickable(it, -amount * kScrollPxPerNotch / 120.0)) {
            noteSmooth(kSmoothHoldMs);
            trackScroll(it);
            m_SmoothApplyMaxNs = (std::max)(m_SmoothApplyMaxNs, steadyNowNs() - t0);
            if (it != m_LastScrollTarget) {
                m_LastScrollTarget = it;
                SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] stick scroll -> %s \"%s\"", it->metaObject()->className(),
                            qPrintable(it->objectName()));
            }
            // 同一支搖桿可能也被 SDL 當成手把讀到（影片模式選片頁的捲動模式），那邊先讓開，不要兩邊一起捲
            SdlGamepadKeyNavigation::noteExternalScroll();
            return;
        }
    }
    // 滾輪事件只收整數：不足 1 的先累積
    m_WheelAccum += amount;
    const int whole = static_cast<int>(m_WheelAccum);
    if (whole == 0) {
        return;
    }
    m_WheelAccum -= whole;
    QWheelEvent ev(m_Pointer, m_Pointer, QPoint(), QPoint(0, whole), m_Buttons, Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(m_Win, &ev);
}

void XrShell::sendKeyPress(int qtKey, const QString& text, Qt::KeyboardModifiers mods, bool down)
{
    QKeyEvent ev(down ? QEvent::KeyPress : QEvent::KeyRelease, qtKey, mods, text);
    QCoreApplication::sendEvent(m_Win, &ev);
}

void XrShell::key(int vk, bool down, uint8_t mods)
{
    // 修飾鍵本身（黏滯鍵送出的左側 Shift／Ctrl／Alt／Win）不必送：mods 已經帶著狀態
    if (vk == 0x5B || (vk >= 0xA0 && vk <= 0xA5) || (vk >= 0x10 && vk <= 0x12)) {
        return;
    }
    const bool shift = (mods & 0x01) != 0;
    Qt::KeyboardModifiers qm = Qt::NoModifier;
    if (shift) {
        qm |= Qt::ShiftModifier;
    }
    if (mods & 0x02) {
        qm |= Qt::ControlModifier;
    }
    if (mods & 0x04) {
        qm |= Qt::AltModifier;
    }
    if (mods & 0x08) {
        qm |= Qt::MetaModifier;
    }
    QString text;
    const Qt::Key k = vkToQt(vk, shift, &text);
    if (k == Qt::Key_unknown) {
        return;
    }
    if (qm & (Qt::ControlModifier | Qt::AltModifier | Qt::MetaModifier)) {
        text.clear();  // Ctrl+A 等是快速鍵，不是輸入文字
    }
    sendKeyPress(k, text, qm, down);
}

void XrShell::back()
{
#ifdef HAVE_VR_PLAYER
    if (m_Player != nullptr) {
        // 影片載入中（介面被「開啟影片」蓋住）：B＝取消這次播放，不是介面的返回
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] B while the video is loading: cancelling the player");
        // §REVIEW-1104：只 post(Cmd::Exit) 不會叫醒堵在 yt-dlp 的播放緒；這裡要求停掉解析並 requestStop，等待迴圈才會 kill
        m_PlayerCancel = true;
        WebResolver::setResolveCancel(true);
        m_Player->requestStop();
        m_Player->inputButton(static_cast<int>(XrInputSink::PlayerButton::B));
        return;
    }
#endif
    // §AUTO-RECONNECT：遮罩蓋著、在等主機回來：返回＝不等了
    if (VrLauncher::cancelReconnectOnBack()) {
        return;
    }
    // 同平面介面的 Esc：關對話框、回上一頁（StackView 的 Keys.onEscapePressed）
    sendKeyPress(Qt::Key_Escape, QString(), Qt::NoModifier, true);
    sendKeyPress(Qt::Key_Escape, QString(), Qt::NoModifier, false);
}

void XrShell::scheduleEndStream(int seconds)
{
#ifdef Q_OS_ANDROID
    Session* session = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_StreamSlot->mu);
        session = m_StreamSlot->session;
    }
    if (session == nullptr) {
        // 腳本在串流開始之前就跑到 endstream：記下來，session 建好（startStream）再排
        m_PendingEndStreamSec = seconds <= 0 ? 60 : seconds;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-QUEST-SHELL] dev: no stream yet; will end it %d s after it starts", m_PendingEndStreamSec);
        return;
    }
    const int sec = std::clamp(seconds <= 0 ? 60 : seconds, 1, 600);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] dev: ending the stream in %d s", sec);
    // 串流期間 Qt 主執行緒被 Session::exec 佔住（腳本計時器不會跑），改用背景執行緒；slot 是 shared_ptr，
    // 介面先結束時執行緒不會碰到已釋放的物件
    std::shared_ptr<StreamSlot> slot = m_StreamSlot;
    std::thread([slot, session, sec]() {
        std::this_thread::sleep_for(std::chrono::seconds(sec));
        std::lock_guard<std::mutex> lk(slot->mu);
        if (slot->session != session) {
            return;  // 這一場已經結束了
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] dev: ending the stream now");
        session->interrupt();  // 使用者主動結束：主迴圈收到 SDL_QUIT 後正常收尾
    }).detach();
#else
    Q_UNUSED(seconds)
#endif
}

bool XrShell::startStream(const QString& hostAddress, const QString& appName, bool takeover, bool desktop)
{
#ifdef Q_OS_ANDROID
    // §REVIEW-1215 SV-R049：app 名稱來自主機的 app 清單（只截長、不濾控制字元），帶換行時 log 會被拆成像另一條系統訊息。
    // 做法同 vrlauncher.cpp 的 logSafe()（那個在匿名命名空間裡，這裡拿不到）：控制字元換成空白、截到 200 字。只影響 log
    auto shellLogSafe = [](const QString& text) {
        QString cleaned;
        const int n = qMin(int(text.size()), 200);
        cleaned.reserve(n);
        for (int i = 0; i < n; ++i) {
            const ushort u = text.at(i).unicode();
            cleaned.append((u < 0x20 || u == 0x7F) ? QChar(QLatin1Char(' ')) : text.at(i));
        }
        return cleaned;
    };
    if (m_StreamLauncher != nullptr || m_StreamSlot->session != nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] a stream is already starting or running; ignoring \"%s\"",
                    qPrintable(shellLogSafe(appName)));
        return false;
    }
    // 同 `stream --display-target pcvr`：Session 從偏好設定讀顯示目標（CLI 也是改這一份記憶體）
    StreamingPreferences* prefs = StreamingPreferences::get();
    prefs->displayTarget = desktop ? StreamingPreferences::DT_XR_DESKTOP : StreamingPreferences::DT_PCVR;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-QUEST-SHELL] game selected: app=\"%s\" host=%s -> %s, starting in this process", qPrintable(shellLogSafe(appName)),
                qPrintable(shellLogSafe(hostAddress)), desktop ? "XR desktop" : "PCVR");

    auto* launcher = new CliStartStream::Launcher(hostAddress, appName, prefs, this);
    launcher->setTakeover(takeover);
    m_StreamLauncher = launcher;
    m_StreamResult = 0;
    // §REVIEW-1215 R049：所有失敗分支與下一次啟動都要清掉舊的 ComputerManager，否則它與背景執行緒會永久留下。
    auto releaseStreamManager = [this]() {
        if (m_StreamCm != nullptr) {
            m_StreamCm->deleteLater();
            m_StreamCm = nullptr;
        }
    };
    connect(launcher, &CliStartStream::Launcher::searchingComputer, this, []() {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] stream: looking for the host");
    });
    connect(launcher, &CliStartStream::Launcher::searchingApp, this, []() {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] stream: loading the app list");
    });
    connect(launcher, &CliStartStream::Launcher::sessionCreated, this, [this, launcher, releaseStreamManager, shellLogSafe](QString sessionAppName, Session* session) {
        if (m_StreamLauncher == launcher) {
            m_StreamLauncher = nullptr;
        }
        launcher->deleteLater();
        {
            std::lock_guard<std::mutex> lk(m_StreamSlot->mu);
            m_StreamSlot->session = session;
        }
        connect(session, &Session::sessionFinished, this, [this](int rc) { m_StreamResult = rc; });
        connect(session, &Session::readyForDeletion, this, &XrShell::onStreamEnded, Qt::QueuedConnection);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] handing the headset to the stream for \"%s\"",
                    qPrintable(shellLogSafe(sessionAppName)));
        // QML 的 StreamSegue 在 start() 之前先呼叫 initialize()（探測解碼器、PCVR 的 XR bring-up、/launch 的參數）；
        // 少了這一步 displayTarget 不會生效，host 會用平面模式開 VR-only 的遊戲（VR_NEEDS_VR_CLIENT）。
        // 傳離屏的 QQuickWindow：initialize() 會用它找「Qt 介面在哪個螢幕」（沒有視窗平台時只是查一下）
        if (!session->initialize(m_Win)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-QUEST-SHELL] the stream could not initialize; back to the VR interface");
            {
                std::lock_guard<std::mutex> lk(m_StreamSlot->mu);
                m_StreamSlot->session = nullptr;
            }
            session->deleteLater();
            // §REVIEW-1215 R049：初始化失敗不會走到 onStreamEnded，這裡立即釋放 manager，避免下次啟動覆寫而洩漏。
            releaseStreamManager();
            VrLauncher::inProcessStreamEnded(-1, tr("Could not start the stream."));
            m_RenderTimer.stop();
            scheduleRender(true);
            return;
        }
        if (m_PendingEndStreamSec > 0) {
            const int sec = m_PendingEndStreamSec;
            m_PendingEndStreamSec = 0;
            scheduleEndStream(sec);
        }
        session->start();
    });
    auto fail = [this, launcher, releaseStreamManager, shellLogSafe](const QString& text) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] could not start the stream: %s", qPrintable(shellLogSafe(text)));
        if (m_StreamLauncher == launcher) {
            m_StreamLauncher = nullptr;
        }
        launcher->deleteLater();
        // §REVIEW-1215 R049：搜尋／連線失敗不會建立 Session，立即釋放 manager。
        releaseStreamManager();
        VrLauncher::inProcessStreamEnded(-1, text);
        m_RenderTimer.stop();
        scheduleRender(true);
    };
    connect(launcher, &CliStartStream::Launcher::failed, this, fail);
    connect(launcher, &CliStartStream::Launcher::appQuitRequired, this, [this, launcher, releaseStreamManager, shellLogSafe](QString runningApp) {
        const QString text = tr("Another app ('%1') is running on the host.").arg(runningApp);
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] %s", qPrintable(shellLogSafe(text)));
        if (m_StreamLauncher == launcher) {
            m_StreamLauncher = nullptr;
        }
        launcher->deleteLater();
        // §REVIEW-1215 R049：這條路直接放棄啟動、不會有 Session，立即釋放 manager。
        releaseStreamManager();
        VrLauncher::inProcessStreamEnded(-1, text);
        m_RenderTimer.stop();
        scheduleRender(true);
    });
    // §REVIEW-1215 R049：先清掉上一次殘留，並把 manager 掛在 this 下（XrShell 結束時也能釋放）。
    releaseStreamManager();
    m_StreamCm = new ComputerManager(prefs);
    m_StreamCm->setParent(this);
    launcher->execute(m_StreamCm);
    return true;
#else
    Q_UNUSED(hostAddress)
    Q_UNUSED(appName)
    Q_UNUSED(takeover)
    Q_UNUSED(desktop)
    return false;
#endif
}

void XrShell::onStreamEnded()
{
#ifdef Q_OS_ANDROID
    Session* session = nullptr;
    {
        std::lock_guard<std::mutex> lk(m_StreamSlot->mu);
        session = m_StreamSlot->session;
        m_StreamSlot->session = nullptr;
    }
    // 介面的結束鍵、主機結束遊戲、斷線都走這裡：回到 VR 介面，不是整個程式結束
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-SHELL] the stream ended (rc=%d); back to the VR interface",
                m_StreamResult);
    if (session != nullptr) {
        // 解構會關掉串流的 XrContext；Session::releaseXrOwner 再經 setXrOwnerHook 把 XR 還給介面（reopenXr）
        session->deleteLater();
    }
    if (m_StreamCm != nullptr) {
        m_StreamCm->deleteLater();
        m_StreamCm = nullptr;
    }
    VrLauncher::inProcessStreamEnded(m_StreamResult, QString());
    m_RenderTimer.stop();
    scheduleRender(true);
#endif
}

void XrShell::focusChanged()
{
    // 要不要文字輸入：用 Qt 的輸入法查詢，不看類別名稱。2026-11-02 使用者回報影片模式的瀏覽器點網頁裡的欄位（YouTube 搜尋、
    // Google 帳號）叫不出鍵盤——焦點一直在 WebEngine 的元件上，網頁裡換欄位只會切它的 ItemAcceptsInputMethod／ImEnabled，
    // activeFocusItemChanged 不會再來，所以 renderNow() 每畫一張也呼叫這裡（狀態沒變就直接返回）
    QQuickItem* item = m_Win->activeFocusItem();
    const bool text = item != nullptr && (item->flags() & QQuickItem::ItemAcceptsInputMethod)
                      && item->inputMethodQuery(Qt::ImEnabled).toBool()
                      && !item->inputMethodQuery(Qt::ImReadOnly).toBool();
    if (text == m_TextFocus) {
        return;
    }
    m_TextFocus = text;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] text field %s", text ? "focused: opening the keyboard" : "unfocused");
#ifdef HAVE_OPENXR
    if (m_Xr != nullptr) {
        m_Xr->requestKeyboard(text);
    }
#endif
}

// §PERF-R3（2026-11-26）：m_Last 的列由下往上（見 renderFrame）；dev 截圖存檔前翻成一般的由上往下
static QImage shellDumpImage(const QImage& bottomUp)
{
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
    return bottomUp.flipped(Qt::Vertical);
#else
    return bottomUp.mirrored(false, true);
#endif
}

void XrShell::runTest()
{
    // dev 腳本："秒:指令[:參數…];…"，秒數從 start() 起算，依序執行。指令：
    //   move:x:y  click:x:y  rclick:x:y（面板像素座標）、wheel:量（120＝一格，正＝往上）、scroll:每秒的量:秒數（連續捲動，
    //   照 XR 的節拍，等同搖桿；noxr 沒有節拍）、drag:x1:y1:x2:y2:毫秒（按住拖過去再放開，同樣要有 XR）、type:文字、
    //   key:vk（十六進位）、
    //   back、pbutton:n（影片模式的手把按鍵）、dump:png、hostaction:遊戲名稱（§VR-HOST-ACTION 提示面板）、quit
    const double elapsed = static_cast<double>(QDateTime::currentMSecsSinceEpoch() - m_StartMs) / 1000.0;
    if (m_Config.dumpSec > 0 && elapsed >= m_Config.dumpSec) {
        const bool ok = !m_Last.isNull() && shellDumpImage(m_Last).save(m_Config.dumpPath, "PNG");
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] dev dump -> %s (%s)", qPrintable(m_Config.dumpPath),
                    ok ? "ok" : "FAILED");
        m_Config.dumpSec = 0;
    }
    const QStringList steps = m_Config.testScript.split(QLatin1Char(';'), Qt::SkipEmptyParts);
    while (m_TestStep < steps.size()) {
        const QStringList a = steps[m_TestStep].split(QLatin1Char(':'));
        if (elapsed < a.value(0).toDouble()) {
            break;
        }
        m_TestStep++;
        const QString cmd = a.value(1);
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] dev step %d: %s", m_TestStep, qPrintable(steps[m_TestStep - 1]));
        if (cmd == QLatin1String("move") || cmd == QLatin1String("click") || cmd == QLatin1String("rclick")) {
            pointerMoved(a.value(2).toFloat() / kWidth, a.value(3).toFloat() / kHeight);
            if (cmd != QLatin1String("move")) {
                const Qt::MouseButton b = cmd == QLatin1String("click") ? Qt::LeftButton : Qt::RightButton;
                mouseButton(b, true);
                mouseButton(b, false);
            }
        }
        else if (cmd == QLatin1String("wheel")) {
            wheel(a.value(2).toInt());
        }
        else if (cmd == QLatin1String("scroll")) {
            const int ms = static_cast<int>(a.value(3).toDouble() * 1000.0);
            m_TestScrollPerSec = a.value(2).toDouble();
            m_TestScrollUntilNs = steadyNowNs() + static_cast<uint64_t>((std::max)(ms, 0)) * 1000000ull;
            noteSmooth(ms + kSmoothHoldMs);
        }
        else if (cmd == QLatin1String("drag") && m_Xr != nullptr) {
            m_TestDrag.from = QPointF(a.value(2).toDouble(), a.value(3).toDouble());
            m_TestDrag.to = QPointF(a.value(4).toDouble(), a.value(5).toDouble());
            m_TestDrag.startNs = 0;
            m_TestDrag.durNs = static_cast<int64_t>((std::max)(a.value(6).toInt(), 50)) * 1000000;
            pointerMoved(static_cast<float>(m_TestDrag.from.x() / kWidth), static_cast<float>(m_TestDrag.from.y() / kHeight));
            mouseButton(Qt::LeftButton, true);
            noteSmooth(static_cast<int>(m_TestDrag.durNs / 1000000) + kSmoothFlickMs);
        }
        else if (cmd == QLatin1String("type")) {
            for (const QChar c : a.mid(2).join(QLatin1Char(':'))) {
                sendKeyPress(c.isLetter() ? (Qt::Key_A + (c.toUpper().unicode() - 'A')) : c.unicode(), QString(c), Qt::NoModifier, true);
                sendKeyPress(c.isLetter() ? (Qt::Key_A + (c.toUpper().unicode() - 'A')) : c.unicode(), QString(c), Qt::NoModifier, false);
            }
        }
        else if (cmd == QLatin1String("key")) {
            const int vk = a.value(2).toInt(nullptr, 16);
            key(vk, true, 0);
            key(vk, false, 0);
        }
        else if (cmd == QLatin1String("back")) {
            back();
        }
#ifdef HAVE_VR_PLAYER
        else if (cmd == QLatin1String("pbutton")) {
            // 影片模式的手把按鍵（XrInputSink::PlayerButton：0 扳機、1 A、2 B、3 握把），同 XR frame thread 轉進去的路徑
            std::lock_guard<std::mutex> lk(m_RouteMutex);
            if (m_Route != nullptr) {
                m_Route->inputButton(a.value(2).toInt());
            }
        }
#endif
        else if (cmd == QLatin1String("dump")) {
            renderFrame();  // §PERF-1113：dev 截圖不看閘控
            const bool ok = !m_Last.isNull() && shellDumpImage(m_Last).save(a.mid(2).join(QLatin1Char(':')), "PNG");
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-SHELL] dev dump %s", ok ? "ok" : "FAILED");
        }
#ifdef Q_OS_ANDROID
        else if (cmd == QLatin1String("endstream")) {
            // §VIPLE-QUEST-SHELL（dev）：串流期間 Qt 主執行緒被佔住，這裡只排一個背景執行緒去結束那一場
            scheduleEndStream(a.value(2).toInt());
        }
#endif
        else if (cmd == QLatin1String("hostaction")) {
            // §VR-HOST-ACTION（dev）：假裝 VR 串流剛被主機上的 Steam 對話框擋下，驗提示面板與倒數。沒有主機位址，
            // 倒數完開桌面會失敗、面板換成「還在等」那一版
            HostActionFlow::get()->begin(a.mid(2).join(QLatin1Char(':')), VrHostHold::Target());
        }
        else if (cmd == QLatin1String("quit")) {
            QCoreApplication::quit();
        }
    }
}
