// VipleStream 2.0 §VR M3a X4 — XrInput 實作。設計見 xrinput.h。

#include "xrinput.h"

#include <Limelight.h>
#include <SDL.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace {

constexpr float kPi = 3.14159265358979f;

// One-Euro 參數（UV 為 0..1 的正規化座標，速度單位 UV/s）
constexpr float kFilterMinCutoffHz = 1.5f;
constexpr float kFilterBeta = 10.0f;
constexpr float kFilterDCutoffHz = 1.0f;
// 按鍵遲滯與搖桿
constexpr float kPressOn = 0.75f;
constexpr float kPressOff = 0.60f;
constexpr float kStickDeadzone = 0.20f;
constexpr float kScrollUnitsPerSec = 1200.0f;  // 滿推 10 格／秒（120＝一格）

template <typename T>
T xrStruct(XrStructureType type)
{
    T s;
    std::memset(&s, 0, sizeof(s));
    s.type = type;
    return s;
}

QString xrStr(XrInstance instance, XrResult r)
{
    char buf[XR_MAX_RESULT_STRING_SIZE] = {};
    if (instance != XR_NULL_HANDLE && XR_SUCCEEDED(xrResultToString(instance, r, buf))) {
        return QString::fromLatin1(buf);
    }
    return QStringLiteral("XrResult(%1)").arg(static_cast<int>(r));
}

XrQuaternionf qmul(const XrQuaternionf& a, const XrQuaternionf& b)
{
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
            a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
            a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}

XrQuaternionf yawQuat(float yaw)
{
    return {0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f)};
}

XrRay::Vec3 sub(const XrRay::Vec3& a, const XrRay::Vec3& b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
XrRay::Vec3 add(const XrRay::Vec3& a, const XrRay::Vec3& b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
XrRay::Vec3 fromXr(const XrVector3f& v) { return {v.x, v.y, v.z}; }
xrkbdrag::Pose toKbPose(const XrPosef& p)
{
    return {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}};
}
XrRay::Vec3 normalize(const XrRay::Vec3& v)
{
    const float l = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return l > 1e-9f ? XrRay::Vec3{v.x / l, v.y / l, v.z / l} : v;
}

}  // namespace

// ─────────────────────────── XrRay（純數學） ───────────────────────────

namespace XrRay {

Vec3 rotate(const XrQuaternionf& q, const Vec3& v)
{
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return {v.x + q.w * tx + (q.y * tz - q.z * ty),
            v.y + q.w * ty + (q.z * tx - q.x * tz),
            v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

Vec3 rotateInv(const XrQuaternionf& q, const Vec3& v)
{
    const XrQuaternionf c = {-q.x, -q.y, -q.z, q.w};
    return rotate(c, v);
}

bool intersectQuad(const XrPosef& pose, float w, float h, const Vec3& origin, const Vec3& dir,
                   float* u, float* v, float* t)
{
    const Vec3 o = rotateInv(pose.orientation, sub(origin, fromXr(pose.position)));
    const Vec3 d = rotateInv(pose.orientation, dir);
    // §REVIEW-1119：NaN 跟任何數比都是 false。異常 pose 會被當成命中，把 NaN 送進濾波器。
    if (!(std::fabs(d.z) >= 1e-6f) || !(w > 0.0f) || !(h > 0.0f)) {
        return false;
    }
    const float tt = -o.z / d.z;
    if (!(tt > 0.0f)) {
        return false;
    }
    const float x = o.x + tt * d.x;
    const float y = o.y + tt * d.y;
    const float uu = x / w + 0.5f;
    const float vv = 0.5f - y / h;
    if (!(uu >= 0.0f && uu <= 1.0f && vv >= 0.0f && vv <= 1.0f)) {
        return false;
    }
    *u = uu;
    *v = vv;
    *t = tt;
    return true;
}

bool intersectCylinder(const XrPosef& pose, float radius, float centralAngle, float aspect,
                       const Vec3& origin, const Vec3& dir, float* u, float* v, float* t)
{
    // §REVIEW-1119：同 intersectQuad，NaN 的比較要反過來，異常 pose 不能當成命中。
    if (!(radius > 0.0f) || !(centralAngle > 0.0f) || !(aspect > 0.0f)) {
        return false;
    }
    const Vec3 o = rotateInv(pose.orientation, sub(origin, fromXr(pose.position)));
    const Vec3 d = rotateInv(pose.orientation, dir);
    const float a = d.x * d.x + d.z * d.z;
    if (!(a >= 1e-9f)) {
        return false;  // 射線與軸平行，或 a 不是有限值
    }
    const float b = 2.0f * (o.x * d.x + o.z * d.z);
    const float c = o.x * o.x + o.z * o.z - radius * radius;
    const float disc = b * b - 4.0f * a * c;
    if (!(disc >= 0.0f)) {
        return false;
    }
    // §REVIEW-1215 R073：不修——使用者走到圓柱半徑外時，下一行取到的是背面那個交點（指不到或 UV 錯）。改成取最小的
    // 正根會改射線命中的結果，圓柱螢幕要戴著頭盔走到半徑外才驗得了；一般坐著用時原點都在圓柱內，現在的寫法是對的
    const float tt = (-b + std::sqrt(disc)) / (2.0f * a);  // 從圓柱內出發：取較遠（正）的根
    if (!(tt > 0.0f)) {
        return false;
    }
    const float x = o.x + tt * d.x;
    const float y = o.y + tt * d.y;
    const float z = o.z + tt * d.z;
    const float theta = std::atan2(x, -z);  // 0 在 -Z，往 +X 為正
    const float height = radius * centralAngle / aspect;
    const float uu = theta / centralAngle + 0.5f;
    const float vv = 0.5f - y / height;
    if (!(uu >= 0.0f && uu <= 1.0f && vv >= 0.0f && vv <= 1.0f)) {
        return false;
    }
    *u = uu;
    *v = vv;
    *t = tt;
    return true;
}

Vec3 quadPoint(const XrPosef& pose, float w, float h, float u, float v)
{
    const Vec3 local = {(u - 0.5f) * w, (0.5f - v) * h, 0.0f};
    return add(fromXr(pose.position), rotate(pose.orientation, local));
}

Vec3 cylinderPoint(const XrPosef& pose, float radius, float centralAngle, float aspect, float u, float v)
{
    const float theta = (u - 0.5f) * centralAngle;
    const float height = radius * centralAngle / aspect;
    const Vec3 local = {radius * std::sin(theta), (0.5f - v) * height, -radius * std::cos(theta)};
    return add(fromXr(pose.position), rotate(pose.orientation, local));
}

float OneEuro::filter(float x, float dtSec)
{
    auto alpha = [](float cutoff, float dt) {
        const float tau = 1.0f / (2.0f * kPi * cutoff);
        return 1.0f / (1.0f + tau / dt);
    };
    if (!m_Init || dtSec <= 0.0f) {
        m_Init = true;
        m_X = x;
        m_Dx = 0.0f;
        m_LastCutoff = m_MinCutoff;
        return x;
    }
    const float dx = (x - m_X) / dtSec;
    m_Dx = m_Dx + alpha(m_DCutoff, dtSec) * (dx - m_Dx);
    m_LastCutoff = m_MinCutoff + m_Beta * std::fabs(m_Dx);
    m_X = m_X + alpha(m_LastCutoff, dtSec) * (x - m_X);
    return m_X;
}

int selfTest(const std::function<void(const char*, bool, const QString&)>& report)
{
    int failures = 0;
    auto approx = [](float a, float b, float eps) { return std::fabs(a - b) <= eps; };
    auto check = [&](const char* name, bool ok, const QString& detail) {
        if (!ok) {
            failures++;
        }
        report(name, ok, detail);
    };
    const Vec3 zero = {0.0f, 0.0f, 0.0f};
    XrPosef qp;
    qp.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    qp.position = {0.0f, 0.0f, -2.0f};
    float u = -1, v = -1, t = -1;

    bool hit = intersectQuad(qp, 2.0f, 1.0f, zero, {0.0f, 0.0f, -1.0f}, &u, &v, &t);
    check("quad-center", hit && approx(u, 0.5f, 1e-4f) && approx(v, 0.5f, 1e-4f) && approx(t, 2.0f, 1e-4f),
          QStringLiteral("hit=%1 u=%2 v=%3 t=%4").arg(hit).arg(u).arg(v).arg(t));

    hit = intersectQuad(qp, 2.0f, 1.0f, zero, normalize({0.5f, 0.25f, -2.0f}), &u, &v, &t);
    check("quad-upper-right", hit && approx(u, 0.75f, 1e-4f) && approx(v, 0.25f, 1e-4f),
          QStringLiteral("hit=%1 u=%2 v=%3").arg(hit).arg(u).arg(v));

    hit = intersectQuad(qp, 2.0f, 1.0f, zero, normalize({2.0f, 0.0f, -2.0f}), &u, &v, &t);
    check("quad-miss-side", !hit, QStringLiteral("hit=%1").arg(hit));

    hit = intersectQuad(qp, 2.0f, 1.0f, zero, {0.0f, 0.0f, 1.0f}, &u, &v, &t);
    check("quad-miss-behind", !hit, QStringLiteral("hit=%1").arg(hit));

    XrPosef qr;  // 轉 +90°（yaw）：-Z 轉到 -X，螢幕在 (-2,0,0) 面向原點
    qr.orientation = yawQuat(kPi * 0.5f);
    qr.position = {-2.0f, 0.0f, 0.0f};
    hit = intersectQuad(qr, 2.0f, 1.0f, zero, {-1.0f, 0.0f, 0.0f}, &u, &v, &t);
    check("quad-rotated-center", hit && approx(u, 0.5f, 1e-4f) && approx(v, 0.5f, 1e-4f),
          QStringLiteral("hit=%1 u=%2 v=%3").arg(hit).arg(u).arg(v));

    const Vec3 rp = quadPoint(qr, 2.0f, 1.0f, 0.2f, 0.8f);
    hit = intersectQuad(qr, 2.0f, 1.0f, zero, normalize(rp), &u, &v, &t);
    check("quad-roundtrip", hit && approx(u, 0.2f, 1e-3f) && approx(v, 0.8f, 1e-3f),
          QStringLiteral("hit=%1 u=%2 v=%3").arg(hit).arg(u).arg(v));

    XrPosef cp;
    cp.orientation = {0.0f, 0.0f, 0.0f, 1.0f};
    cp.position = {0.0f, 0.0f, 0.0f};
    const float ang = 60.0f * kPi / 180.0f;
    const float aspect = 16.0f / 9.0f;
    hit = intersectCylinder(cp, 1.5f, ang, aspect, zero, {0.0f, 0.0f, -1.0f}, &u, &v, &t);
    check("cyl-center", hit && approx(u, 0.5f, 1e-4f) && approx(v, 0.5f, 1e-4f) && approx(t, 1.5f, 1e-4f),
          QStringLiteral("hit=%1 u=%2 v=%3 t=%4").arg(hit).arg(u).arg(v).arg(t));

    const float a20 = 20.0f * kPi / 180.0f;
    hit = intersectCylinder(cp, 1.5f, ang, aspect, zero, {std::sin(a20), 0.0f, -std::cos(a20)}, &u, &v, &t);
    check("cyl-right-20deg", hit && approx(u, 20.0f / 60.0f + 0.5f, 1e-4f) && approx(v, 0.5f, 1e-4f),
          QStringLiteral("hit=%1 u=%2 v=%3").arg(hit).arg(u).arg(v));

    const float a40 = 40.0f * kPi / 180.0f;
    hit = intersectCylinder(cp, 1.5f, ang, aspect, zero, {std::sin(a40), 0.0f, -std::cos(a40)}, &u, &v, &t);
    check("cyl-miss-40deg", !hit, QStringLiteral("hit=%1").arg(hit));

    XrPosef cr = cp;
    cr.orientation = yawQuat(0.7f);
    cr.position = {0.3f, 1.6f, -0.2f};
    const Vec3 head = {0.35f, 1.55f, -0.1f};  // 軸附近（圓柱內）
    const Vec3 cpnt = cylinderPoint(cr, 1.5f, ang, aspect, 0.3f, 0.7f);
    hit = intersectCylinder(cr, 1.5f, ang, aspect, head, normalize(sub(cpnt, head)), &u, &v, &t);
    check("cyl-roundtrip-offaxis", hit && approx(u, 0.3f, 1e-3f) && approx(v, 0.7f, 1e-3f),
          QStringLiteral("hit=%1 u=%2 v=%3").arg(hit).arg(u).arg(v));

    OneEuro f(kFilterMinCutoffHz, kFilterBeta, kFilterDCutoffHz);
    float y = 0.0f;
    for (int i = 0; i < 200; i++) {
        y = f.filter(0.4f, 1.0f / 90.0f);
    }
    check("oneeuro-constant", approx(y, 0.4f, 1e-5f), QStringLiteral("y=%1").arg(y));
    f.reset();
    f.filter(0.0f, 1.0f / 90.0f);
    const float step = f.filter(1.0f, 1.0f / 90.0f);
    check("oneeuro-step-lags", step > 0.0f && step < 1.0f, QStringLiteral("first step output=%1").arg(step));
    return failures;
}

}  // namespace XrRay

// ─────────────────────────── XrInput ───────────────────────────

XrInput::XrInput(const XrInputSink& sink, bool testPointer, const QString& testKeyboardText)
    : m_Sink(sink),
      m_TestPointer(testPointer),
      m_FiltU(kFilterMinCutoffHz, kFilterBeta, kFilterDCutoffHz),
      m_FiltV(kFilterMinCutoffHz, kFilterBeta, kFilterDCutoffHz),
      m_TestKbText(testKeyboardText)
{
    // dev --xr-test-keyboard：把文字展開成按鍵序列（大寫／Shift 字元先點一次黏滯 Shift）
    // 結尾的 "{close}"：打完字之後點鍵盤的關閉鍵，扳機按住 0.6 秒才放（驗關掉鍵盤之後不會點到後面的螢幕）
    QString typed = m_TestKbText;
    const bool closeAtEnd = typed.endsWith(QLatin1String("{close}"));
    if (closeAtEnd) {
        typed.chop(7);
    }
    // §KBD-CAPS／§KBD-NUMPAD：文字中間的 "{caps}"＝點 Caps 鍵、"{num}"＝點頁面切換鍵（之後的字元在另一頁找）
    int page = 0;
    for (int i = 0; i < typed.size(); i++) {
        if (typed.mid(i, 6) == QLatin1String("{caps}")) {
            const int capsKey = m_Kb.findKind(XrKeyboard::Kind::Caps, page);
            if (capsKey >= 0) {
                m_TestKbSteps.push_back({capsKey});
            }
            i += 5;
            continue;
        }
        // §XR-KBD-DRAG："{drag}"＝先把鍵盤拖到別處，之後的鍵打在新的位置（驗命中區有跟著移）
        if (typed.mid(i, 6) == QLatin1String("{drag}")) {
            m_TestKbSteps.push_back({kTestKbDrag});
            i += 5;
            continue;
        }
        // §KBD-IME-STATE："{ime}"＝點「中/英」鍵（驗 host 依輸入法狀態切換）
        if (typed.mid(i, 5) == QLatin1String("{ime}")) {
            const int imeKey = m_Kb.findKind(XrKeyboard::Kind::Ime, page);
            if (imeKey >= 0) {
                m_TestKbSteps.push_back({imeKey});
            }
            i += 4;
            continue;
        }
        // §XR-HOTKEYS（dev）："{ctrl}"／"{alt}"／"{shift}"＝點黏滯的修飾鍵（驗 Ctrl+Alt+Shift 的組合鍵）
        {
            const struct { const char* tok; XrKeyboard::Kind kind; } kMods[] = {
                {"{ctrl}", XrKeyboard::Kind::Ctrl}, {"{alt}", XrKeyboard::Kind::Alt}, {"{shift}", XrKeyboard::Kind::Shift}};
            bool took = false;
            for (const auto& m : kMods) {
                const QString tok = QLatin1String(m.tok);
                if (typed.mid(i, tok.size()) == tok) {
                    const int k = m_Kb.findKind(m.kind, page);
                    if (k >= 0) {
                        m_TestKbSteps.push_back({k});
                    }
                    i += tok.size() - 1;
                    took = true;
                    break;
                }
            }
            if (took) {
                continue;
            }
        }
        if (typed.mid(i, 5) == QLatin1String("{num}")) {
            const int pageKey = m_Kb.findKind(XrKeyboard::Kind::Page, page);
            if (pageKey >= 0) {
                m_TestKbSteps.push_back({pageKey});
                page ^= 1;
            }
            i += 4;
            continue;
        }
        const QChar c = typed.at(i);
        int idx = -1;
        bool needShift = false;
        if (!m_Kb.keyForChar(c, &idx, &needShift, page)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dev test keyboard: no key for U+%04X on page %d, skipped",
                        static_cast<unsigned>(c.unicode()), page);
            continue;
        }
        const int shiftKey = m_Kb.findKind(XrKeyboard::Kind::Shift, page);
        if (needShift && shiftKey >= 0) {
            m_TestKbSteps.push_back({shiftKey});
        }
        m_TestKbSteps.push_back({idx});
    }
    if (closeAtEnd) {
        const int closeKey = m_Kb.findKind(XrKeyboard::Kind::Close, page);
        if (closeKey >= 0) {
            TestKbStep st = {closeKey};
            st.holdPast = true;
            m_TestKbSteps.push_back(st);
            m_TestKbSteps.push_back({-1});  // 空的一步：只用來把扳機多按半步
        }
    }
}

XrInput::~XrInput()
{
    destroy();
}

bool XrInput::create(XrInstance instance, XrSession session, const QStringList& enabledExts, QString* error)
{
    m_Instance = instance;
    m_Session = session;
    xrStringToPath(instance, "/user/hand/left", &m_Hands[0]);
    xrStringToPath(instance, "/user/hand/right", &m_Hands[1]);

    XrActionSetCreateInfo asci = xrStruct<XrActionSetCreateInfo>(XR_TYPE_ACTION_SET_CREATE_INFO);
    qstrncpy(asci.actionSetName, "viple_xr", sizeof(asci.actionSetName));
    qstrncpy(asci.localizedActionSetName, "VipleStream XR", sizeof(asci.localizedActionSetName));
    XrResult r = xrCreateActionSet(instance, &asci, &m_Set);
    if (XR_FAILED(r)) {
        *error = QStringLiteral("xrCreateActionSet: %1").arg(xrStr(instance, r));
        return false;
    }
    auto mk = [&](const char* name, const char* loc, XrActionType type, XrAction* out) {
        XrActionCreateInfo aci = xrStruct<XrActionCreateInfo>(XR_TYPE_ACTION_CREATE_INFO);
        qstrncpy(aci.actionName, name, sizeof(aci.actionName));
        qstrncpy(aci.localizedActionName, loc, sizeof(aci.localizedActionName));
        aci.actionType = type;
        aci.countSubactionPaths = 2;
        aci.subactionPaths = m_Hands;
        const XrResult rr = xrCreateAction(m_Set, &aci, out);
        if (XR_FAILED(rr)) {
            *error = QStringLiteral("xrCreateAction(%1): %2").arg(QLatin1String(name)).arg(xrStr(instance, rr));
            return false;
        }
        return true;
    };
    if (!mk("aim", "Aim", XR_ACTION_TYPE_POSE_INPUT, &m_Aim) ||
        !mk("trigger", "Trigger (left click)", XR_ACTION_TYPE_FLOAT_INPUT, &m_Trigger) ||
        !mk("squeeze", "Grip (right click)", XR_ACTION_TYPE_FLOAT_INPUT, &m_Squeeze) ||
        !mk("secondary", "B (right click)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_Secondary) ||
        !mk("primary", "A (video player: play/pause)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_Primary) ||
        !mk("combo_a", "A (with X, trigger and grip: end the stream)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_ComboA) ||
        !mk("combo_x", "X (with A, trigger and grip: end the stream)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_ComboX) ||
        !mk("scroll", "Thumbstick (scroll)", XR_ACTION_TYPE_VECTOR2F_INPUT, &m_Stick) ||
        !mk("keyboard", "Virtual keyboard (toggle)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_KbToggleAction)) {
        return false;
    }
    // §XR-PADMODE：手把模式的鍵。建不起來只是沒有手把模式
    const bool padActions = static_cast<bool>(m_Sink.gamepad) &&
        mk("pad_a", "Gamepad mode: A", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadA) &&
        mk("pad_b", "Gamepad mode: B", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadB) &&
        mk("pad_x", "Gamepad mode: X", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadX) &&
        mk("pad_y", "Gamepad mode: Y", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadY) &&
        mk("pad_up", "Gamepad mode: D-pad up", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadUp) &&
        mk("pad_down", "Gamepad mode: D-pad down", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadDown) &&
        mk("pad_left", "Gamepad mode: D-pad left", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadLeft) &&
        mk("pad_right", "Gamepad mode: D-pad right", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadRight) &&
        mk("pad_bumper", "Gamepad mode: LB / RB", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadBumper) &&
        mk("pad_stick_click", "Gamepad mode: stick click", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadStickClick) &&
        mk("pad_start", "Gamepad mode: Start (hold with Back: switch gamepad mode)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadStart) &&
        mk("pad_back", "Gamepad mode: Back (hold with Start: switch gamepad mode)", XR_ACTION_TYPE_BOOLEAN_INPUT, &m_PadBack);
    error->clear();  // mk 失敗會寫 error；手把模式是選用的

    if (enabledExts.contains(QStringLiteral("XR_EXT_eye_gaze_interaction"))) {
        XrActionCreateInfo aci = xrStruct<XrActionCreateInfo>(XR_TYPE_ACTION_CREATE_INFO);
        qstrncpy(aci.actionName, "eye_gaze_pose", sizeof(aci.actionName));
        qstrncpy(aci.localizedActionName, "Eye Gaze Pose", sizeof(aci.localizedActionName));
        aci.actionType = XR_ACTION_TYPE_POSE_INPUT;
        aci.countSubactionPaths = 0;
        aci.subactionPaths = nullptr;
        const XrResult rr = xrCreateAction(m_Set, &aci, &m_EyeGazeAction);
        if (XR_FAILED(rr)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] xrCreateAction(eye_gaze): %s",
                        qUtf8Printable(xrStr(instance, rr)));
            m_EyeGazeAction = XR_NULL_HANDLE;
        }
    }

    struct B {
        XrAction action;
        const char* path;
    };
    auto suggest = [&](const char* profile, const std::vector<B>& list) -> bool {
        XrPath prof = XR_NULL_PATH;
        if (XR_FAILED(xrStringToPath(instance, profile, &prof))) {
            return false;
        }
        std::vector<XrActionSuggestedBinding> sb;
        for (const B& b : list) {
            XrPath p = XR_NULL_PATH;
            if (XR_SUCCEEDED(xrStringToPath(instance, b.path, &p))) {
                sb.push_back({b.action, p});
            }
        }
        XrInteractionProfileSuggestedBinding isb =
            xrStruct<XrInteractionProfileSuggestedBinding>(XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING);
        isb.interactionProfile = prof;
        isb.countSuggestedBindings = static_cast<uint32_t>(sb.size());
        isb.suggestedBindings = sb.data();
        const XrResult rr = xrSuggestInteractionProfileBindings(instance, &isb);
        if (XR_SUCCEEDED(rr)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] bindings accepted: %s (%zu)", profile, sb.size());
        }
        else {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] bindings rejected: %s: %s", profile,
                        qUtf8Printable(xrStr(instance, rr)));
        }
        return XR_SUCCEEDED(rr);
    };
    // 鍵盤開關鍵是選用綁定：同一 profile 的建議會整組被接受或拒絕，路徑不被 runtime 認得時
    // 去掉它重送，射線滑鼠的綁定不受影響（每次建議會取代同 profile 的前一次）
    auto suggestWithKb = [&](const char* profile, std::vector<B> list, const char* kbPath, const std::vector<B>& pad = {}) {
        std::vector<B> withKb = list;
        withKb.push_back({m_KbToggleAction, kbPath});
        // §XR-PADMODE：手把模式的綁定也是選用的，先試整組，不被接受就照原本的清單
        if (padActions && !pad.empty()) {
            std::vector<B> withPad = withKb;
            withPad.insert(withPad.end(), pad.begin(), pad.end());
            if (suggest(profile, withPad)) {
                m_PadBound = true;
                return;
            }
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] %s: retrying without the gamepad mode bindings", profile);
        }
        if (!suggest(profile, withKb)) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-XR-INPUT] %s: retrying without the keyboard toggle (%s)", profile, kbPath);
            suggest(profile, list);
        }
    };

    suggest("/interaction_profiles/khr/simple_controller",
            {{m_Aim, "/user/hand/left/input/aim/pose"},
             {m_Aim, "/user/hand/right/input/aim/pose"},
             {m_Trigger, "/user/hand/left/input/select/click"},
             {m_Trigger, "/user/hand/right/input/select/click"},
             {m_Secondary, "/user/hand/left/input/menu/click"},
             {m_Secondary, "/user/hand/right/input/menu/click"}});
    const std::vector<B> touchLike = {
        {m_Aim, "/user/hand/left/input/aim/pose"},
        {m_Aim, "/user/hand/right/input/aim/pose"},
        {m_Trigger, "/user/hand/left/input/trigger/value"},
        {m_Trigger, "/user/hand/right/input/trigger/value"},
        {m_Squeeze, "/user/hand/left/input/squeeze/value"},
        {m_Squeeze, "/user/hand/right/input/squeeze/value"},
        {m_Secondary, "/user/hand/left/input/y/click"},
        {m_Secondary, "/user/hand/right/input/b/click"},
        {m_Primary, "/user/hand/left/input/x/click"},
        {m_Primary, "/user/hand/right/input/a/click"},
        {m_ComboA, "/user/hand/right/input/a/click"},
        {m_ComboX, "/user/hand/left/input/x/click"},
        {m_Stick, "/user/hand/left/input/thumbstick"},
        {m_Stick, "/user/hand/right/input/thumbstick"},
    };
    suggestWithKb("/interaction_profiles/oculus/touch_controller", touchLike, "/user/hand/left/input/menu/click",
                  {{m_PadA, "/user/hand/right/input/a/click"},
                   {m_PadB, "/user/hand/right/input/b/click"},
                   {m_PadX, "/user/hand/left/input/x/click"},
                   {m_PadY, "/user/hand/left/input/y/click"},
                   {m_PadStickClick, "/user/hand/left/input/thumbstick/click"},
                   {m_PadStickClick, "/user/hand/right/input/thumbstick/click"},
                   {m_PadBack, "/user/hand/left/input/menu/click"}});
#ifdef Q_OS_ANDROID
    if (enabledExts.contains(QStringLiteral("XR_META_touch_controller_plus"))) {
        suggestWithKb("/interaction_profiles/meta/touch_controller_plus", touchLike, "/user/hand/left/input/menu/click",
                      {{m_PadA, "/user/hand/right/input/a/click"},
                       {m_PadB, "/user/hand/right/input/b/click"},
                       {m_PadX, "/user/hand/left/input/x/click"},
                       {m_PadY, "/user/hand/left/input/y/click"},
                       {m_PadStickClick, "/user/hand/left/input/thumbstick/click"},
                       {m_PadStickClick, "/user/hand/right/input/thumbstick/click"},
                       {m_PadBack, "/user/hand/left/input/menu/click"}});
    }
#endif
    suggestWithKb("/interaction_profiles/valve/index_controller",
            {{m_Aim, "/user/hand/left/input/aim/pose"},
             {m_Aim, "/user/hand/right/input/aim/pose"},
             {m_Trigger, "/user/hand/left/input/trigger/value"},
             {m_Trigger, "/user/hand/right/input/trigger/value"},
             {m_Squeeze, "/user/hand/left/input/squeeze/value"},
             {m_Squeeze, "/user/hand/right/input/squeeze/value"},
             {m_Secondary, "/user/hand/left/input/b/click"},
             {m_Secondary, "/user/hand/right/input/b/click"},
             {m_Primary, "/user/hand/left/input/a/click"},
             {m_Primary, "/user/hand/right/input/a/click"},
             {m_Stick, "/user/hand/left/input/thumbstick"},
             {m_Stick, "/user/hand/right/input/thumbstick"}},
            "/user/hand/left/input/thumbstick/click");
    if (enabledExts.contains(QStringLiteral("XR_VALVE_frame_controller_interaction"))) {
        // XR_VALVE_frame_controller_interaction（2026-09-30 依 Valve OpenXR Unity 套件文件
        // ValveSoftware/Unity com.valvesoftware.openxr.utils 的 Steam Frame Controller Profile）：
        // profile 是 /interaction_profiles/valve/frame_controller_valve（不是 frame_controller——
        // 舊路徑被 SteamVR 2.17.10 以 PATH_UNSUPPORTED 拒絕）。trigger、squeeze 有 value／click、
        // thumbstick 同 Touch；面鍵左右不同：右手 a/b/x/y，左手 dpad_up/left/down/right；另有
        // shoulder、menu（右）／view（左）、system。右鍵取「外側」面鍵：右 b、左 dpad_left。
        suggestWithKb("/interaction_profiles/valve/frame_controller_valve",
                {{m_Aim, "/user/hand/left/input/aim/pose"},
                 {m_Aim, "/user/hand/right/input/aim/pose"},
                 {m_Trigger, "/user/hand/left/input/trigger/value"},
                 {m_Trigger, "/user/hand/right/input/trigger/value"},
                 {m_Squeeze, "/user/hand/left/input/squeeze/value"},
                 {m_Squeeze, "/user/hand/right/input/squeeze/value"},
                 {m_Secondary, "/user/hand/left/input/dpad_left/click"},
                 {m_Secondary, "/user/hand/right/input/b/click"},
                 {m_Primary, "/user/hand/left/input/dpad_down/click"},
                 {m_Primary, "/user/hand/right/input/a/click"},
                 {m_ComboA, "/user/hand/right/input/a/click"},
                 {m_ComboX, "/user/hand/right/input/x/click"},
                 {m_Stick, "/user/hand/left/input/thumbstick"},
                 {m_Stick, "/user/hand/right/input/thumbstick"}},
                "/user/hand/left/input/view/click",
                {{m_PadA, "/user/hand/right/input/a/click"},
                 {m_PadB, "/user/hand/right/input/b/click"},
                 {m_PadX, "/user/hand/right/input/x/click"},
                 {m_PadY, "/user/hand/right/input/y/click"},
                 {m_PadUp, "/user/hand/left/input/dpad_up/click"},
                 {m_PadDown, "/user/hand/left/input/dpad_down/click"},
                 {m_PadLeft, "/user/hand/left/input/dpad_left/click"},
                 {m_PadRight, "/user/hand/left/input/dpad_right/click"},
                 {m_PadBumper, "/user/hand/left/input/shoulder/click"},
                 {m_PadBumper, "/user/hand/right/input/shoulder/click"},
                 {m_PadStickClick, "/user/hand/left/input/thumbstick/click"},
                 {m_PadStickClick, "/user/hand/right/input/thumbstick/click"},
                 {m_PadStart, "/user/hand/right/input/menu/click"},
                 {m_PadBack, "/user/hand/left/input/view/click"}});
    }

    if (m_EyeGazeAction != XR_NULL_HANDLE) {
        suggest("/interaction_profiles/ext/eye_gaze_interaction",
                {{m_EyeGazeAction, "/user/eyes_ext/input/gaze_ext/pose"}});
    }

    XrSessionActionSetsAttachInfo ai = xrStruct<XrSessionActionSetsAttachInfo>(XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO);
    ai.countActionSets = 1;
    ai.actionSets = &m_Set;
    r = xrAttachSessionActionSets(session, &ai);
    if (XR_FAILED(r)) {
        *error = QStringLiteral("xrAttachSessionActionSets: %1").arg(xrStr(instance, r));
        return false;
    }
    for (int h = 0; h < 2; h++) {
        XrActionSpaceCreateInfo sci = xrStruct<XrActionSpaceCreateInfo>(XR_TYPE_ACTION_SPACE_CREATE_INFO);
        sci.action = m_Aim;
        sci.subactionPath = m_Hands[h];
        sci.poseInActionSpace.orientation.w = 1.0f;
        r = xrCreateActionSpace(session, &sci, &m_AimSpace[h]);
        if (XR_FAILED(r)) {
            m_AimSpace[h] = XR_NULL_HANDLE;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] aim space (%s): %s", h ? "right" : "left",
                        qUtf8Printable(xrStr(instance, r)));
        }
    }
    if (m_EyeGazeAction != XR_NULL_HANDLE) {
        XrActionSpaceCreateInfo sci = xrStruct<XrActionSpaceCreateInfo>(XR_TYPE_ACTION_SPACE_CREATE_INFO);
        sci.action = m_EyeGazeAction;
        sci.subactionPath = XR_NULL_PATH;
        sci.poseInActionSpace.orientation.w = 1.0f;
        r = xrCreateActionSpace(session, &sci, &m_EyeGazeSpace);
        if (XR_FAILED(r)) {
            m_EyeGazeSpace = XR_NULL_HANDLE;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] eye gaze action space failed: %s",
                        qUtf8Printable(xrStr(instance, r)));
        } else {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] eye gaze action space created");
        }
    }

    if (m_TestPointer) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-INPUT] dev --xr-test-pointer: synthetic ray (4 s circle, trigger at the top), controllers ignored");
    }
    if (!m_TestKbText.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-XR-INPUT] dev --xr-test-keyboard: %zu key presses queued (keyboard opens 5 s after the screen is placed)",
                    m_TestKbSteps.size());
    }
    return true;
}

void XrInput::destroy()
{
    if (m_EyeGazeSpace != XR_NULL_HANDLE) {
        xrDestroySpace(m_EyeGazeSpace);
        m_EyeGazeSpace = XR_NULL_HANDLE;
    }
    if (m_EyeGazeAction != XR_NULL_HANDLE) {
        xrDestroyAction(m_EyeGazeAction);
        m_EyeGazeAction = XR_NULL_HANDLE;
    }
    for (XrSpace& s : m_AimSpace) {
        if (s != XR_NULL_HANDLE) {
            xrDestroySpace(s);
            s = XR_NULL_HANDLE;
        }
    }
    for (XrAction* a : {&m_Aim, &m_Trigger, &m_Squeeze, &m_Secondary, &m_Primary, &m_ComboA, &m_ComboX, &m_Stick, &m_KbToggleAction,
                        &m_PadA, &m_PadB, &m_PadX, &m_PadY, &m_PadUp, &m_PadDown, &m_PadLeft, &m_PadRight, &m_PadBumper,
                        &m_PadStickClick, &m_PadStart, &m_PadBack}) {
        if (*a != XR_NULL_HANDLE) {
            xrDestroyAction(*a);
            *a = XR_NULL_HANDLE;
        }
    }
    if (m_Set != XR_NULL_HANDLE) {
        xrDestroyActionSet(m_Set);
        m_Set = XR_NULL_HANDLE;
    }
}

void XrInput::onProfileChanged()
{
    for (int h = 0; h < 2; h++) {
        XrInteractionProfileState st = xrStruct<XrInteractionProfileState>(XR_TYPE_INTERACTION_PROFILE_STATE);
        if (XR_FAILED(xrGetCurrentInteractionProfile(m_Session, m_Hands[h], &st))) {
            continue;
        }
        char buf[XR_MAX_PATH_LENGTH] = "(none)";
        uint32_t n = 0;
        if (st.interactionProfile != XR_NULL_PATH) {
            xrPathToString(m_Instance, st.interactionProfile, sizeof(buf), &n, buf);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] interaction profile %s: %s", h ? "right" : "left", buf);
#ifdef Q_OS_ANDROID
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-QUEST-INPUT] interaction profile %s: %s", h ? "right" : "left", buf);
#endif
    }
}

void XrInput::setButton(int idx, bool pressed)
{
    if (m_Pressed[idx] == pressed) {
        return;
    }
    m_Pressed[idx] = pressed;
    m_StatButtons++;
    if (!m_TestKbText.isEmpty()) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dev mouse button %d %s", idx, pressed ? "down" : "up");
    }
    if (m_Sink.button) {
        m_Sink.button(idx == 0 ? BUTTON_LEFT : BUTTON_RIGHT, pressed);
    }
}

void XrInput::releaseAll(const char* why)
{
    bool any = false;
    for (int i = 0; i < 2; i++) {
        if (m_Pressed[i]) {
            any = true;
            setButton(i, false);
        }
    }
    m_TriggerDown[0] = m_TriggerDown[1] = false;
    m_TestTriggerDown = false;
    m_ScrollAccum = 0.0f;
    if (any) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] released all buttons (%s)", why);
    }
}

bool XrInput::locateAim(int hand, XrTime t, XrSpace local, XrRay::Vec3* origin, XrRay::Vec3* dir)
{
    if (m_AimSpace[hand] == XR_NULL_HANDLE) {
        return false;
    }
    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
    if (XR_FAILED(xrLocateSpace(m_AimSpace[hand], local, t, &loc)) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT) ||
        !(loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
        return false;
    }
    *origin = fromXr(loc.pose.position);
    *dir = XrRay::rotate(loc.pose.orientation, {0.0f, 0.0f, -1.0f});
    return true;
}

bool XrInput::syntheticRay(XrTime t, XrSpace local, XrSpace view, const Screen& s, uint64_t nowNs,
                           XrRay::Vec3* origin, XrRay::Vec3* dir, bool* trigger)
{
    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
    if (XR_FAILED(xrLocateSpace(view, local, t, &loc)) || !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
        return false;
    }
    if (m_TestStartNs == 0) {
        m_TestStartNs = nowNs;
    }
    const double elapsed = static_cast<double>(nowNs - m_TestStartNs) / 1e9;
    const int cycle = static_cast<int>(elapsed / 4.0);
    const float f = static_cast<float>(elapsed / 4.0 - cycle);
    const float a = 2.0f * kPi * f;
    const float u = 0.5f + 0.15f * std::cos(a);
    const float v = 0.5f - 0.25f * std::sin(a);  // f=0.25 時在圓的頂點
    const XrRay::Vec3 target = s.cylinder ? XrRay::cylinderPoint(s.pose, s.radiusM, s.angleRad, s.aspect, u, v)
                                          : XrRay::quadPoint(s.pose, s.widthM, s.heightM, u, v);
    *origin = fromXr(loc.pose.position);
    *dir = normalize(sub(target, *origin));
    *trigger = f > 0.23f && f < 0.27f;  // 頂點附近按下約 160 ms
    if (cycle != m_TestLastCycle) {
        m_TestLastCycle = cycle;
    }
    return true;
}

void XrInput::update(XrTime displayTime, XrSpace local, XrSpace view, const Screen& screen, bool focused, uint64_t nowNs)
{
    m_StatFrames++;
    // dev：合成射線的測試不需要真的拿到焦點（無人場次頭盔的選單常開著、session 停在 VISIBLE）
    if (!m_TestKbText.isEmpty() && !m_TestKbDone) {
        focused = true;
    }
    // §REVIEW-1215 R073：不修——焦點切換時按鍵邊緣的四個缺口都在這個分支，全是輸入狀態機的行為，要在頭盔上從系統介面
    // 按著鍵切回來才驗得了，改錯會變成吞掉正常的點擊：
    // (1) 這一場第一次拿到焦點（m_WasFocused 還是 false）時不會設 m_SwallowTriggerRise，已經按著的扳機會算一次點擊；
    // (2) 影片模式失焦時沒有把 m_PlayerWas 對齊，回來還按著的 A／B／握把／扳機會補送一次 playerButton；
    // (3) m_SwallowTriggerRise 只有一般模式的扳機讀取會清，影片模式失焦過、離開影片後的第一下扳機會被吞；
    // (4) 右鍵（握把／B）沒有對應的吞除，失焦時按著、回來還按著會再送一次右鍵按下
    if (!focused) {
        if (m_WasFocused) {
            releaseAll("focus lost");
            releaseKeyboard("focus lost");
            if (m_PadMode && m_Sink.gamepad && !(m_PadSent == XrPadState())) {
                m_PadSent = XrPadState();  // §XR-PADMODE：失去焦點時把手把放開（模式本身不變）
                m_Sink.gamepad(m_PadSent);
            }
            m_PadMenuHold = xrwheel::Hold();
            m_PadWheelHold = xrwheel::Hold();
            m_WasFocused = false;
            // 審查 11-21：releaseKeyboard 把上一格扳機清成沒按，手指可能還壓著。
            // 等焦點回來、這格真的讀到扳機時再對齊，否則同一顆鍵會再送一次 down。
            m_SwallowTriggerRise = true;
            // §REVIEW-1111（第二輪）：選單鍵的長按狀態一起清。原本失去焦點時按著的那一下，回來放開會被當成短按（開關鍵盤）
            for (int h = 0; h < 2; h++) {
                m_KbToggleWas[h] = false;
                m_MenuDownNs[h] = 0;
                m_MenuLongFired[h] = false;
            }
            // §REVIEW-1119：失焦沒有把控制列 hover 清掉，高亮會留到焦點回來。
            if (m_PanelHit) {
                m_PanelHit = false;
                if (m_Sink.panel) {
                    m_Sink.panel(-1.0f, -1.0f);
                }
            }
        }
        m_Hit = false;
        m_FiltU.reset();
        m_FiltV.reset();
        return;
    }
    m_WasFocused = true;

    // §XR-HOTKEYS：有沒有實際在用頭盔控制器（說明面板依目前的輸入工具切換）。只看按鍵與搖桿推過半，射線晃動不算
    if (m_Sink.helpToggle) {
        uint32_t sig = 0;
        int bit = 0;
        for (int h = 0; h < 2; h++) {
            XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
            gi.subactionPath = m_Hands[h];
            for (XrAction a : {m_Trigger, m_Squeeze}) {
                gi.action = a;
                XrActionStateFloat fs = xrStruct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
                if (a != XR_NULL_HANDLE && XR_SUCCEEDED(xrGetActionStateFloat(m_Session, &gi, &fs)) && fs.isActive && fs.currentState > 0.5f) {
                    sig |= 1u << bit;
                }
                bit++;
            }
            for (XrAction a : {m_Primary, m_Secondary, m_KbToggleAction, m_ComboX}) {
                gi.action = a;
                XrActionStateBoolean bs = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
                if (a != XR_NULL_HANDLE && XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &gi, &bs)) && bs.isActive && bs.currentState) {
                    sig |= 1u << bit;
                }
                bit++;
            }
            gi.action = m_Stick;
            XrActionStateVector2f st = xrStruct<XrActionStateVector2f>(XR_TYPE_ACTION_STATE_VECTOR2F);
            if (m_Stick != XR_NULL_HANDLE && XR_SUCCEEDED(xrGetActionStateVector2f(m_Session, &gi, &st)) && st.isActive) {
                if (std::fabs(st.currentState.x) > 0.5f) sig |= 1u << bit;
                if (std::fabs(st.currentState.y) > 0.5f) sig |= 1u << (bit + 1);
            }
            bit += 2;
        }
        if (sig != m_ActSig) {
            m_ActSig = sig;
            const uint32_t t = SDL_GetTicks();
            m_ActivityMs.store(t == 0 ? 1 : t, std::memory_order_relaxed);
        }
    }

    // §VR-EXIT-COMBO：A＋X＋扳機＋握把（各取任一手）整組按住的上升緣
    if (m_Sink.exitCombo && !m_TestPointer && m_TestKbText.isEmpty()) {
        auto anyBool = [&](XrAction a) {
            for (int h = 0; h < 2; h++) {
                XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
                gi.action = a;
                gi.subactionPath = m_Hands[h];
                XrActionStateBoolean bs = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
                if (XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &gi, &bs)) && bs.isActive && bs.currentState) {
                    return true;
                }
            }
            return false;
        };
        auto anyFloat = [&](XrAction a) {
            for (int h = 0; h < 2; h++) {
                XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
                gi.action = a;
                gi.subactionPath = m_Hands[h];
                XrActionStateFloat fs = xrStruct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
                if (XR_SUCCEEDED(xrGetActionStateFloat(m_Session, &gi, &fs)) && fs.isActive && fs.currentState > kPressOn) {
                    return true;
                }
            }
            return false;
        };
        const bool combo = anyBool(m_ComboA) && anyBool(m_ComboX) && anyFloat(m_Trigger) && anyFloat(m_Squeeze);
        if (combo && !m_ComboWas) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] exit combo (A+X+trigger+grip)");
            releaseAll("exit combo");
            // §REVIEW-1119：releaseAll 只放滑鼠鍵。不在這裡停下的話，同一格後面會把還按著的扳機又送成按下。
            releaseKeyboard("exit combo");
            if (m_PadMode && m_Sink.gamepad && !(m_PadSent == XrPadState())) {
                m_PadSent = XrPadState();
                m_Sink.gamepad(m_PadSent);
            }
            m_Sink.exitCombo();
        }
        m_ComboWas = combo;
        if (combo) {
            return;
        }
    }

    // ── 鍵盤開關：熱鍵要求與控制器（任一手）上升緣 ──
    for (int n = m_KbToggleReq.exchange(0, std::memory_order_acq_rel); n > 0; n--) {
        setKeyboardOpen(!m_KbOpen, "hotkey");
    }
    const int kbSet = m_KbSetReq.exchange(-1, std::memory_order_acq_rel);
    if (kbSet >= 0) {
        setKeyboardOpen(kbSet == 1, "app");
    }
    // §VR-PLAYER／§VR-SHELL：影片模式（按鍵與搖桿交給呼叫端）。playerActive 有設時在執行期切換（介面與影片模式共用 session）
    const bool playerMode = m_Sink.playerButton && (m_Sink.playerActive ? m_Sink.playerActive() : true);
    // §REVIEW-1118：進片這一格，殼層上按著的鍵（點播放的扳機）還在。上升緣先吞掉，只記住狀態，
    // 否則會被當成影片模式的新按下（扳機＝把一開始就開著的控制列關掉）。
    const bool enteredPlayer = playerMode && !m_PlayerModeWas;
    if (enteredPlayer) {
        // §REVIEW-1104：進片當下左鍵可能還按著，先放開，避免在殼層頁面上繼續拖曳
        if (m_Pressed[0] || m_Pressed[1]) {
            releaseAll("player mode");
        }
        // §REVIEW-1104：進片時鍵盤若還開著，180°／360° 射線打不中也關不掉；關鍵盤會清掉扳機邊緣，留著給控制列
        const bool trigPrev = m_KbTrigPrev;
        setKeyboardOpen(false, "player");
        m_KbTrigPrev = trigPrev;
    }
    m_PlayerModeWas = playerMode;
    if (playerMode) {
        // 影片模式按 B＝離開影片（交給播放器）。播放器收尾很快，手指還沒放開 B 就回到介面了；這裡當成「B 還按著」，
        // 要先放開才算介面的「返回」——不然同一下 B 又送一次 Esc，影片頁被退掉、直接跳回主機清單
        // （2026-11-02 使用者回報；180°／360° 時下面會提早 return，m_BackWas 也一直沒更新到）
        m_BackWas = true;
    }
    // §XR-PADMODE：2D 串流的 Xbox 手把模式。開著時不做射線滑鼠（下面整段跳過）
    // §REVIEW-1215 R073（12-18 修）：按住兩顆選單鍵 0.35 秒已經送了 menuHeld(true)（client 自己畫的快捷鍵說明），2 秒後進手把模式
    // 從這裡提早 return，下面送 menuHeld(false) 的那一段跑不到，說明面板會留到切回滑鼠模式。menuHeld 只開關面板、不送任何輸入給主機
    // （手把模式的 Back 由 updatePad 自己送），所以在這裡收掉面板不會跟 Back 互相干擾
    if (!playerMode && m_PadBound && !m_TestPointer && m_TestKbText.isEmpty() && updatePad(displayTime, local, nowNs)) {
        if (m_MenuHeldSent) {
            m_MenuHeldSent = false;
            if (m_Sink.menuHeld) {
                m_Sink.menuHeld(false);
            }
        }
        for (int h = 0; h < 2; h++) {
            m_KbToggleWas[h] = false;  // 選單鍵在手把模式是 Back：回到滑鼠模式時不要把還按著的那一下當成短按
            m_MenuDownNs[h] = 0;
            m_MenuLongFired[h] = true;
        }
        m_Hit = false;
        return;
    }
    if (!m_TestPointer && m_TestKbText.isEmpty() && m_KbToggleAction != XR_NULL_HANDLE) {
        // §XR-PADMODE：另一支選單鍵也按著＝正在長按切換手把模式，這一下不算鍵盤開關也不算重新置中
        const bool padCombo = m_PadBound && m_PadMenuHold.held();
        for (int h = 0; h < 2; h++) {
            if (padCombo) {
                m_MenuLongFired[h] = true;
            }
            XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
            gi.action = m_KbToggleAction;
            gi.subactionPath = m_Hands[h];
            XrActionStateBoolean bs = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
            const bool now = XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &gi, &bs)) && bs.isActive && bs.currentState;
            const bool toCaller = m_Sink.menu && (playerMode || !m_Sink.playerActive);
            if (toCaller) {
                if (now && !m_KbToggleWas[h]) {
                    m_Sink.menu();  // §VR-PLAYER：這顆鍵交給呼叫端（切換控制列）
                }
            }
            else {
                // §XR-SCREEN-SIZE／§XR-HOTKEYS：按住選單鍵時的組合（2D 串流才有）。用過就不算短按也不算長按
                if (now && m_KbToggleWas[h] && m_Sink.screenSize) {
                    XrActionStateGetInfo sgi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
                    sgi.subactionPath = m_Hands[h];
                    sgi.action = m_Stick;
                    XrActionStateVector2f st = xrStruct<XrActionStateVector2f>(XR_TYPE_ACTION_STATE_VECTOR2F);
                    float y = 0.0f;
                    if (XR_SUCCEEDED(xrGetActionStateVector2f(m_Session, &sgi, &st)) && st.isActive) {
                        y = st.currentState.y;
                    }
                    if (std::fabs(y) > 0.7f) {
                        if (m_MenuStickNextNs[h] == 0 || nowNs >= m_MenuStickNextNs[h]) {
                            const bool first = m_MenuStickNextNs[h] == 0;
                            m_MenuStickNextNs[h] = nowNs + (first ? 450000000ull : 250000000ull);
                            m_MenuLongFired[h] = true;
                            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] menu + stick %s: screen size",
                                        y > 0.0f ? "up" : "down");
                            m_Sink.screenSize(y > 0.0f ? 1 : -1);
                        }
                    }
                    else if (std::fabs(y) < 0.4f) {
                        m_MenuStickNextNs[h] = 0;
                    }
                    bool click = false;
                    if (m_PadStickClick != XR_NULL_HANDLE) {
                        sgi.action = m_PadStickClick;
                        XrActionStateBoolean cb = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
                        click = XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &sgi, &cb)) && cb.isActive && cb.currentState;
                    }
                    if (click && !m_MenuClickWas[h] && m_Sink.helpToggle) {
                        m_MenuLongFired[h] = true;
                        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] menu + stick click: hotkey help");
                        m_Sink.helpToggle();
                    }
                    m_MenuClickWas[h] = click;
                    if (!m_MenuHeldSent && m_Sink.menuHeld && m_MenuDownNs[h] != 0 && nowNs - m_MenuDownNs[h] >= 350000000ull) {
                        m_MenuHeldSent = true;
                        m_Sink.menuHeld(true);
                    }
                }
                else if (!now) {
                    m_MenuStickNextNs[h] = 0;
                    m_MenuClickWas[h] = false;
                }
                // §VR-RECENTER：按住 1 秒＝重新置中；沒到 1 秒就放開＝開關鍵盤
                constexpr uint64_t kRecenterHoldNs = 1000000000ull;
                if (now && !m_KbToggleWas[h]) {
                    m_MenuDownNs[h] = nowNs;
                    // §REVIEW-1119：雙手選單鍵同一格按下時，上面已把長按旗標設成 true。這裡無條件清掉的話，短放左手會去開鍵盤。
                    m_MenuLongFired[h] = padCombo;
                }
                else if (now && !m_MenuLongFired[h] && m_MenuDownNs[h] != 0 && nowNs - m_MenuDownNs[h] >= kRecenterHoldNs) {
                    m_MenuLongFired[h] = true;
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] menu held 1 s: recenter");
                    if (m_Sink.recenter) {
                        m_Sink.recenter();
                    }
                }
                else if (!now && m_KbToggleWas[h]) {
                    if (!m_MenuLongFired[h]) {
                        setKeyboardOpen(!m_KbOpen, "controller");
                    }
                    m_MenuDownNs[h] = 0;
                }
            }
            m_KbToggleWas[h] = now;
        }
        if (m_MenuHeldSent && !m_KbToggleWas[0] && !m_KbToggleWas[1]) {
            m_MenuHeldSent = false;
            if (m_Sink.menuHeld) {
                m_Sink.menuHeld(false);
            }
        }
    }

    // ── §VR-PLAYER：影片模式的按鍵與搖桿。180°／360° 沒有平面螢幕、控制列收起來時下面會提早 return，所以在這裡讀 ──
    // §REVIEW-1118：扳機的上升緣先記著，等本格控制列求交之後再送（m_PanelHit 此時還是上一格的）。
    bool trigRise[2] = {false, false};
    if (playerMode && !m_TestPointer && m_TestKbText.isEmpty()) {
        const XrAction acts[4] = {m_Trigger, m_Primary, m_Secondary, m_Squeeze};
        float sx = 0.0f, sy = 0.0f;
        for (int h = 0; h < 2; h++) {
            XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
            gi.subactionPath = m_Hands[h];
            for (int b = 0; b < 4; b++) {
                bool now = false;
                gi.action = acts[b];
                if (b == 0 || b == 3) {
                    XrActionStateFloat fs = xrStruct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
                    now = XR_SUCCEEDED(xrGetActionStateFloat(m_Session, &gi, &fs)) && fs.isActive &&
                          fs.currentState > (m_PlayerWas[b][h] ? kPressOff : kPressOn);
                }
                else {
                    XrActionStateBoolean bs = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
                    now = XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &gi, &bs)) && bs.isActive && bs.currentState;
                }
                // §REVIEW-1118：用上一格的 m_PanelHit 會在射線移入的那一格多送一次開關控制列、移出的那一格把扳機吞掉。
                if (b == 0) {
                    if (now && !m_PlayerWas[0][h] && !enteredPlayer) {
                        trigRise[h] = true;
                    }
                }
                else if (now && !m_PlayerWas[b][h] && !enteredPlayer) {
                    m_StatButtons++;
                    m_Sink.playerButton(static_cast<XrInputSink::PlayerButton>(b));
                }
                m_PlayerWas[b][h] = now;
            }
            // 搖桿：兩隻手取絕對值大的那個（不必先用扳機選慣用手）
            gi.action = m_Stick;
            XrActionStateVector2f st = xrStruct<XrActionStateVector2f>(XR_TYPE_ACTION_STATE_VECTOR2F);
            if (XR_SUCCEEDED(xrGetActionStateVector2f(m_Session, &gi, &st)) && st.isActive) {
                sx = std::fabs(st.currentState.x) > std::fabs(sx) ? st.currentState.x : sx;
                sy = std::fabs(st.currentState.y) > std::fabs(sy) ? st.currentState.y : sy;
            }
        }
        if (m_Sink.stick) {
            m_Sink.stick(std::fabs(sx) > kStickDeadzone ? sx : 0.0f, std::fabs(sy) > kStickDeadzone ? sy : 0.0f);
        }
    }
    // §REVIEW-1118：求交結果確定後才送扳機。打在控制列上的留給 panelClick，上升緣用過就清掉。
    auto sendPlayerTrigger = [&]() {
        const bool onPanel = m_PanelHit;
        for (int h = 0; h < 2; h++) {
            if (!trigRise[h]) {
                continue;
            }
            trigRise[h] = false;
            if (!onPanel) {
                m_StatButtons++;
                m_Sink.playerButton(XrInputSink::PlayerButton::Trigger);
            }
        }
    };

    if (!screen.valid && !screen.panelValid) {
        m_Hit = false;
        if (m_PanelHit && m_Sink.panel) {
            m_Sink.panel(-1.0f, -1.0f);
        }
        m_PanelHit = false;
        // §REVIEW-1119：這條路不會走到鍵盤求交，高亮不要留在上一顆鍵。
        m_KbHover = -1;
        m_KbHit = false;
        m_KbBarHover = false;
        m_KbDrag.cancel();  // §XR-KBD-DRAG：鍵盤不在畫面上了
        // §REVIEW-1104：沒有平面螢幕就返回；影片模式按住的扳機，放開前不要補送成左鍵
        if (playerMode && !m_TestPointer && m_TestKbText.isEmpty()) {
            const bool anyTrig = m_PlayerWas[0][0] || m_PlayerWas[0][1];
            m_TrigOnKb = anyTrig;
            // §REVIEW-1119：叫出控制列的這一記扳機還按著。沒記進邊緣的話，下一格控制列出現會被當成點擊。
            m_KbTrigPrev = anyTrig;
            m_TriggerDown[0] = m_PlayerWas[0][0];
            m_TriggerDown[1] = m_PlayerWas[0][1];
            if (!anyTrig) {
                kbRelease();
            }
        }
        else if (!playerMode && (m_Pressed[0] || m_Pressed[1] || m_KbActiveKey >= 0 || m_Sticky != 0)) {
            // §REVIEW-1119：提早 return 看不到放開。畫面不在時滑鼠鍵與鍵盤鍵會停在按下送給 host。
            releaseAll("no screen");
            releaseKeyboard("no screen");
        }
        sendPlayerTrigger();
        return;
    }

    // ── 射線來源 ──
    XrRay::Vec3 origin = {0, 0, 0}, dir = {0, 0, -1};
    bool haveRay = false;
    bool leftDesired = false, rightDesired = false;
    float stickY = 0.0f;
    if (!m_TestKbText.isEmpty() && !m_TestKbDone) {
        bool trig = false;
        haveRay = syntheticKeyboardRay(displayTime, local, view, screen, nowNs, &origin, &dir, &trig);
        leftDesired = trig;
    }
    else if (m_TestPointer) {
        bool trig = false;
        haveRay = syntheticRay(displayTime, local, view, screen, nowNs, &origin, &dir, &trig);
        leftDesired = trig;
    }
    else {
        float trig[2] = {0.0f, 0.0f};
        bool down[2] = {false, false};
        for (int h = 0; h < 2; h++) {
            XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
            gi.action = m_Trigger;
            gi.subactionPath = m_Hands[h];
            XrActionStateFloat fs = xrStruct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
            if (XR_SUCCEEDED(xrGetActionStateFloat(m_Session, &gi, &fs)) && fs.isActive) {
                trig[h] = fs.currentState;
            }
            const bool was = m_TriggerDown[h];
            down[h] = was ? trig[h] > kPressOff : trig[h] > kPressOn;
        }
        // §REVIEW-1119：兩手都算完再切一次。releaseAll 會把兩手的 m_TriggerDown 清掉，
        // 放在迴圈裡的話另一手這一格又像新按下，雙手按住時每一格左右互換。
        int switchTo = -1;
        for (int h = 0; h < 2; h++) {
            if (!m_TriggerDown[h] && down[h] && h != m_Dominant) {
                switchTo = h;
            }
        }
        if (switchTo >= 0) {
            // 慣用手＝最近按過 trigger 的那隻；切換時放開另一隻手留下的按鍵
            releaseAll("dominant hand change");
            // §REVIEW-1119：releaseAll 只放滑鼠鍵。鍵盤上按住的鍵與扳機邊緣不重設的話，host 會一直連發，新手也點不下去。
            kbRelease();
            m_KbDrag.cancel();  // §XR-KBD-DRAG：拖著的那一手換掉了，鍵盤停在原地
            m_KbTrigPrev = false;
            m_TrigOnKb = false;
            m_TrigOnPanel = false;
            m_Dominant = switchTo;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dominant hand: %s", switchTo ? "right" : "left");
        }
        m_TriggerDown[0] = down[0];
        m_TriggerDown[1] = down[1];
        const int d = m_Dominant;
        leftDesired = m_TriggerDown[d];
        // 審查 11-21：焦點剛回來、離開手把模式的第一格，扳機可能從頭到尾都壓著，不是新的按下：上一格狀態對齊實際狀態，
        // 吞掉這一次的上升緣（不然同一顆鍵再打一次，或射線底下多一記左鍵）。切手不在此列——切手本身就是另一隻手
        // 新按下扳機，那一下要照常算點擊（兩手輪流打字時每一下都是切手）。
        if (m_SwallowTriggerRise && switchTo < 0) {
            m_KbTrigPrev = leftDesired;
            if (leftDesired) {
                m_TrigOnKb = true;
                m_TrigOnPanel = true;
            }
        }
        m_SwallowTriggerRise = false;

        XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
        gi.subactionPath = m_Hands[d];
        gi.action = m_Squeeze;
        XrActionStateFloat sq = xrStruct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
        const bool squeeze = XR_SUCCEEDED(xrGetActionStateFloat(m_Session, &gi, &sq)) && sq.isActive &&
                             sq.currentState > (m_Pressed[1] ? kPressOff : kPressOn);
        gi.action = m_Secondary;
        XrActionStateBoolean sb = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
        const bool secondary = XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &gi, &sb)) && sb.isActive && sb.currentState;
        rightDesired = squeeze || secondary;
        if (m_Sink.back && !playerMode) {
            // §VR-SHELL：B＝返回（上升緣交給呼叫端），不當成右鍵
            if (secondary && !m_BackWas) {
                m_StatButtons++;
                m_Sink.back();
            }
            rightDesired = squeeze;
        }
        if (!playerMode) {
            // §REVIEW-1118：影片模式每格開頭已把 m_BackWas 設成 true。這裡再寫慣用手的 B，
            // 非慣用手按 B 離開會被清成 false，回到介面時那一下又變成返回。
            m_BackWas = secondary;
        }
        gi.action = m_Stick;
        XrActionStateVector2f st = xrStruct<XrActionStateVector2f>(XR_TYPE_ACTION_STATE_VECTOR2F);
        float stickX = 0.0f;
        if (XR_SUCCEEDED(xrGetActionStateVector2f(m_Session, &gi, &st)) && st.isActive) {
            stickY = st.currentState.y;
            stickX = st.currentState.x;
        }
        // §XR-SCREEN-SIZE：按住選單鍵時搖桿是調大小，不捲動
        if (m_Sink.screenSize && (m_KbToggleWas[0] || m_KbToggleWas[1])) {
            stickY = 0.0f;
            stickX = 0.0f;
        }
        if (m_Sink.stick && !playerMode) {
            m_Sink.stick(std::fabs(stickX) > kStickDeadzone ? stickX : 0.0f, std::fabs(stickY) > kStickDeadzone ? stickY : 0.0f);
        }
        if (playerMode) {
            // 影片模式：扳機／B／握把已經在上面交給呼叫端，不當成滑鼠鍵；搖桿也不捲動
            rightDesired = false;
            stickY = 0.0f;
        }
        haveRay = locateAim(d, displayTime, local, &origin, &dir);
    }
    // §REVIEW-1104：影片模式按住的扳機，放開前都不要補送成左鍵（控制列提早 return 也算）
    if (playerMode) {
        m_TrigOnKb = leftDesired;
    }

    // ── §VR-PLAYER：控制列（優先於鍵盤與影像螢幕）──
    if (screen.panelValid && haveRay) {
        float pu = 0.0f, pv = 0.0f, pt = 0.0f;
        if (XrRay::intersectQuad(screen.panelPose, screen.panelWidthM, screen.panelHeightM, origin, dir, &pu, &pv, &pt)) {
            m_PanelHit = true;
            if (m_Sink.panel) {
                m_Sink.panel(pu, pv);
            }
            if (leftDesired && !m_KbTrigPrev && !m_Pressed[0]) {
                m_TrigOnPanel = true;
                if (m_Sink.panelClick) {
                    m_Sink.panelClick(pu, pv);
                }
            }
            const XrRay::Vec3 p = XrRay::quadPoint(screen.panelPose, screen.panelWidthM, screen.panelHeightM, pu, pv);
            m_HitPose.position = {p.x, p.y, p.z};
            m_HitPose.orientation = screen.panelPose.orientation;
            m_Hit = true;
            if (!leftDesired) {
                m_TrigOnPanel = false;
                m_TrigOnKb = false;
                kbRelease();  // §REVIEW-1111（第二輪）：按著鍵盤的鍵滑到控制列上才放開扳機：鍵也要放，否則 host 那邊一直按著
            }
            m_KbTrigPrev = leftDesired;
            if (!leftDesired && m_Pressed[0]) {
                setButton(0, false);
            }
            if (!rightDesired && m_Pressed[1]) {
                setButton(1, false);
            }
            m_FiltU.reset();
            m_FiltV.reset();
            m_LastFilterNs = nowNs;
            m_LastScrollTime = displayTime;  // 不更新的話離開控制列的第一格會把停在這裡的時間都算進捲動量
            // §REVIEW-1119：命中控制列就離開，不會走到清鍵盤 hover 的地方，高亮停在上一顆鍵。
            m_KbHover = -1;
            m_KbHit = false;
            m_KbBarHover = false;
            m_KbDrag.cancel();
            return;
        }
    }
    if (m_PanelHit) {
        m_PanelHit = false;
        if (m_Sink.panel) {
            m_Sink.panel(-1.0f, -1.0f);
        }
    }
    if (!leftDesired) {
        m_TrigOnPanel = false;
    }
    if (!screen.valid) {
        m_Hit = false;
        if (!leftDesired) {
            m_TrigOnKb = false;
            kbRelease();  // §REVIEW-1111（第二輪）：同上（螢幕不在時）
        }
        m_KbTrigPrev = leftDesired;
        // §REVIEW-1119：螢幕不在就離開，同樣不會清鍵盤 hover。
        m_KbHover = -1;
        m_KbHit = false;
        m_KbBarHover = false;
        m_KbDrag.cancel();
        sendPlayerTrigger();
        return;
    }

    sendPlayerTrigger();

    // ── 虛擬鍵盤（優先於影像螢幕）──
    bool kbHit = false;  // 指著鍵盤或它下面的白條：不送滑鼠
    const bool kbShown = m_KbOpen && screen.kbValid;
    const xrkbdrag::Ray kbRay = {{origin.x, origin.y, origin.z}, {dir.x, dir.y, dir.z}};
    xrkbdrag::Hit kh;
    if (kbShown && haveRay) {
        kh = xrkbdrag::hitTest(toKbPose(screen.kbPose), screen.kbWidthM, screen.kbHeightM, kbRay);
        if (kh.target != xrkbdrag::Target::None) {
            kbHit = true;
            m_HitPose.position = {kh.point.x, kh.point.y, kh.point.z};
            m_HitPose.orientation = screen.kbPose.orientation;
        }
    }
    m_KbHover = kh.target == xrkbdrag::Target::Keys ? m_Kb.keyAt(kh.u, kh.v, XrKeyboard::pageOf(m_KbLocks)) : -1;
    m_KbBarHover = kh.target == xrkbdrag::Target::Bar && m_KbActiveKey < 0;
    // §XR-KBD-DRAG：抓著白條時整段提早離開，射線掃過按鍵或畫面都不會變成按鍵或點擊；放開的那一格也算在內。
    // 新位置由 XrContext 在這一格的 update() 之後取走，下一格的命中就用新的鍵盤姿態算
    {
        xrkbplace::Vec3 moved;
        const xrkbdrag::Drag::Action act = m_KbDrag.step(
            kbShown, haveRay, kbRay, kh.target,
            {screen.kbPose.position.x, screen.kbPose.position.y, screen.kbPose.position.z}, leftDesired, m_KbTrigPrev,
            !playerMode && !m_Pressed[0] && !m_Pressed[1] && m_KbActiveKey < 0, &moved);
        if (act == xrkbdrag::Drag::Action::Moved) {
            m_KbMovePos = {moved.x, moved.y, moved.z};
            m_KbMoveReq = true;
        }
        if (act == xrkbdrag::Drag::Action::Ended) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] keyboard moved (%s hand), now at (%.2f, %.2f, %.2f)",
                        m_Dominant ? "right" : "left", static_cast<double>(screen.kbPose.position.x),
                        static_cast<double>(screen.kbPose.position.y), static_cast<double>(screen.kbPose.position.z));
        }
        if (m_KbDrag.active() || act == xrkbdrag::Drag::Action::Ended) {
            m_TrigOnKb = leftDesired;
            m_KbTrigPrev = leftDesired;
            m_KbHover = -1;
            m_KbHit = false;
            m_KbBarHover = false;
            m_Hit = false;
            m_ScrollAccum = 0.0f;
            m_FiltU.reset();
            m_FiltV.reset();
            m_LastFilterNs = nowNs;
            m_LastScrollTime = displayTime;
            return;
        }
    }
    // §REVIEW-1104：控制列 panelClick 已處理；影片模式的扳機不再當左鍵或鍵盤鍵
    const bool triggerHeld = leftDesired;
    if (playerMode) {
        leftDesired = false;
    }
    // trigger 上升緣落在鍵上＝按鍵按下；下降緣放開（按住時 host 端自己連發）
    if (leftDesired && !m_KbTrigPrev && kbHit && m_KbHover >= 0 && !m_Pressed[0]) {
        kbPress(m_KbHover);
    }
    else if (!triggerHeld && m_KbTrigPrev) {  // §REVIEW-1104：用真實扳機，避免影片模式把按住誤判成放開
        kbRelease();
        m_TrigOnKb = false;
    }
    m_KbTrigPrev = triggerHeld;  // §REVIEW-1104：leftDesired 在影片模式已被清掉，邊緣仍要看真實扳機
    m_KbHit = kbHit;
    if (kbHit) {
        // 指標畫在鍵盤上；不送滑鼠移動、不按下滑鼠鍵（已按住的照常放開）
        m_Hit = true;
        m_StatHits++;
        if (!leftDesired && m_Pressed[0]) {
            setButton(0, false);
        }
        if (!rightDesired && m_Pressed[1]) {
            setButton(1, false);
        }
        m_ScrollAccum = 0.0f;
        m_FiltU.reset();  // 回到螢幕時直接跳到命中點
        m_FiltV.reset();
        m_LastFilterNs = nowNs;
        m_LastScrollTime = displayTime;  // 同上（停在鍵盤上的時間）
        return;
    }

    // ── 求交 ──
    float u = 0.0f, v = 0.0f, t = 0.0f;
    const bool hit = haveRay && (screen.cylinder
                                     ? XrRay::intersectCylinder(screen.pose, screen.radiusM, screen.angleRad, screen.aspect,
                                                                origin, dir, &u, &v, &t)
                                     : XrRay::intersectQuad(screen.pose, screen.widthM, screen.heightM, origin, dir, &u, &v, &t));
    const float dt = m_LastFilterNs == 0 ? 0.0f
                                         : std::clamp(static_cast<float>(nowNs - m_LastFilterNs) / 1e9f, 0.001f, 0.1f);
    m_LastFilterNs = nowNs;
    if (hit) {
        if (!m_Hit) {
            m_FiltU.reset();  // 重新進入螢幕：直接跳到命中點，不從舊位置滑過來
            m_FiltV.reset();
        }
        m_U = m_FiltU.filter(u, dt);
        m_V = m_FiltV.filter(v, dt);
        m_StatHits++;
        const float cutoff = 0.5f * (m_FiltU.lastCutoffHz() + m_FiltV.lastCutoffHz());
        if (cutoff > 0.0f) {
            m_StatLatencySumMs += 1000.0 / (2.0 * kPi * cutoff);
            m_StatLatencyN++;
        }
        // 指標 quad：擺在濾波後的點上，朝向與螢幕一致（cylinder 面向軸心）
        if (screen.cylinder) {
            const XrRay::Vec3 p = XrRay::cylinderPoint(screen.pose, screen.radiusM, screen.angleRad, screen.aspect, m_U, m_V);
            m_HitPose.position = {p.x, p.y, p.z};
            m_HitPose.orientation = qmul(screen.pose.orientation, yawQuat(-(m_U - 0.5f) * screen.angleRad));
        }
        else {
            const XrRay::Vec3 p = XrRay::quadPoint(screen.pose, screen.widthM, screen.heightM, m_U, m_V);
            m_HitPose.position = {p.x, p.y, p.z};
            m_HitPose.orientation = screen.pose.orientation;
        }
        // §REVIEW-1104：影片模式不要把射線 UV 送進殼層，避免遮罩底下的頁面跟著拖曳
        if (!playerMode && (std::fabs(m_U - m_SentU) > 1e-4f || std::fabs(m_V - m_SentV) > 1e-4f)) {
            m_SentU = m_U;
            m_SentV = m_V;
            m_StatMoves++;
            if (m_Sink.pointer) {
                m_Sink.pointer(m_U, m_V);
            }
        }
    }
    m_Hit = hit;

    // §REVIEW-1104：扳機已放開就清掉「不要補送左鍵」，避免影片模式提早 return 後旗標卡住
    if (!triggerHeld) {
        m_TrigOnKb = false;
    }
    // ── 按鍵：按下只在命中時；放開隨時。按下始於鍵盤的這次 trigger 不轉成滑鼠左鍵 ──
    if (leftDesired && !m_Pressed[0] && hit && !m_TrigOnKb && !m_TrigOnPanel) {
        setButton(0, true);
    }
    else if (!leftDesired && m_Pressed[0]) {
        setButton(0, false);
    }
    if (rightDesired && !m_Pressed[1] && hit) {
        setButton(1, true);
    }
    else if (!rightDesired && m_Pressed[1]) {
        setButton(1, false);
    }

    // ── 捲動：搖桿 Y（上推＝往上捲），命中時才送 ──
    // §VR-SHELL-SMOOTH：時間用兩格顯示時間的差（每格固定），不用執行緒醒來的時間（會抖，捲動的每一步就不一樣大）
    const float scrollDt = m_LastScrollTime == 0 || displayTime <= m_LastScrollTime
                               ? dt
                               : (std::min)(static_cast<float>(displayTime - m_LastScrollTime) / 1e9f, 0.1f);
    m_LastScrollTime = displayTime;
    if (hit && std::fabs(stickY) > kStickDeadzone && scrollDt > 0.0f) {
        const float mag = (std::fabs(stickY) - kStickDeadzone) / (1.0f - kStickDeadzone);
        const float step = (stickY > 0 ? 1.0f : -1.0f) * mag * kScrollUnitsPerSec * scrollDt;
        if (m_Sink.scrollExact) {
            m_StatScrolls++;
            m_Sink.scrollExact(step);
            return;
        }
        m_ScrollAccum += step;
        const int amount = static_cast<int>(m_ScrollAccum);
        if (amount != 0) {
            m_ScrollAccum -= static_cast<float>(amount);
            m_StatScrolls++;
            if (m_Sink.scroll) {
                m_Sink.scroll(amount);
            }
        }
    }
    else {
        m_ScrollAccum = 0.0f;
    }
}

bool XrInput::padBool(XrAction a, int hand)
{
    if (a == XR_NULL_HANDLE) {
        return false;
    }
    XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
    gi.action = a;
    gi.subactionPath = m_Hands[hand];
    XrActionStateBoolean bs = xrStruct<XrActionStateBoolean>(XR_TYPE_ACTION_STATE_BOOLEAN);
    return XR_SUCCEEDED(xrGetActionStateBoolean(m_Session, &gi, &bs)) && bs.isActive && bs.currentState;
}

void XrInput::setPadMode(bool on, const char* why)
{
    if (on == m_PadMode) {
        return;
    }
    m_PadMode = on;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-PADMODE] gamepad mode %s (%s)", on ? "on" : "off", why);
    if (on) {
        releaseAll("gamepad mode");
        setKeyboardOpen(false, "gamepad mode");
        m_Wheel = xrwheel::Wheel();
    }
    else if (m_Sink.gamepad) {
        m_PadSent = XrPadState();
        m_Sink.gamepad(m_PadSent);  // 全部放開
    }
    if (!on) {
        // 審查 11-21：進手把模式時扳機狀態已被清掉。離開這一格食指可能還壓著油門，
        // 回到射線後要吞掉假的上升緣，否則射線指到的圖示會被按下去。
        m_SwallowTriggerRise = true;
    }
    if (m_Sink.padMode) {
        m_Sink.padMode(on);
    }
}

// §XR-PADMODE：每格讀兩支控制器。回傳 true＝手把模式開著（呼叫端跳過射線滑鼠）。
// 兩個長按（切換手把模式、切換方向盤）不論模式開關都偵測，和 VR 串流的操作一致。
bool XrInput::updatePad(XrTime displayTime, XrSpace local, uint64_t nowNs)
{
    constexpr uint64_t kPadHoldNs = 2000000000ull;    // 兩支選單鍵：同 host 的 vr_padmode（2 秒）
    constexpr uint64_t kWheelHoldNs = 1500000000ull;  // 兩支搖桿：同 VR 串流的方向盤快捷鍵
    const bool start = padBool(m_PadStart, 1);
    const bool back = padBool(m_PadBack, 0);
    const bool clickL = padBool(m_PadStickClick, 0);
    const bool clickR = padBool(m_PadStickClick, 1);
    // 只有一顆選單鍵的控制器（Touch／Index）沒有這個長按，手把模式開不起來——目前只支援 Frame
    if (m_PadMenuHold.step(start && back, nowNs, kPadHoldNs)) {
        setPadMode(!m_PadMode, "both menu buttons held");
    }
    // §REVIEW-1215 R073：不修——Touch 這類只有一顆選單鍵的控制器進不了手把模式，但兩支搖桿按住 1.5 秒照樣會切方向盤
    // 並通知 wheelToggled（設定被改寫、實際用不到）。這個函式的設計是「兩個長按不論模式開關都偵測，和 VR 串流一致」；
    // 要不要在進不了手把模式的控制器上擋掉是產品決定，而且只有 Quest／Index 的實機驗得了
    if (m_PadWheelHold.step(clickL && clickR, nowNs, kWheelHoldNs)) {
        m_WheelOn = !m_WheelOn;
        m_Wheel = xrwheel::Wheel();
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-PADMODE] hotkey (both stick clicks): steering wheel %s",
                    m_WheelOn ? "on" : "off");
        if (m_Sink.wheelToggled) {
            m_Sink.wheelToggled(m_WheelOn);
        }
    }
    if (!m_PadMode) {
        return false;
    }

    XrPadState s;
    if (padBool(m_PadA, 1)) s.buttons |= 0x1000;
    if (padBool(m_PadB, 1)) s.buttons |= 0x2000;
    if (padBool(m_PadX, 0) || padBool(m_PadX, 1)) s.buttons |= 0x4000;
    if (padBool(m_PadY, 0) || padBool(m_PadY, 1)) s.buttons |= 0x8000;
    if (padBool(m_PadUp, 0)) s.buttons |= 0x0001;
    if (padBool(m_PadDown, 0)) s.buttons |= 0x0002;
    if (padBool(m_PadLeft, 0)) s.buttons |= 0x0004;
    if (padBool(m_PadRight, 0)) s.buttons |= 0x0008;
    if (padBool(m_PadBumper, 0)) s.buttons |= 0x0100;
    if (padBool(m_PadBumper, 1)) s.buttons |= 0x0200;
    if (!(clickL && clickR)) {  // 兩支同時按＝方向盤快捷鍵，那段期間不送 LS／RS
        if (clickL) s.buttons |= 0x0040;
        if (clickR) s.buttons |= 0x0080;
    }
    if (!(start && back)) {  // 兩支同時按＝切換手把模式，不送 Start／Back
        if (start) s.buttons |= 0x0010;
        if (back) s.buttons |= 0x0020;
    }
    for (int h = 0; h < 2; h++) {
        XrActionStateGetInfo gi = xrStruct<XrActionStateGetInfo>(XR_TYPE_ACTION_STATE_GET_INFO);
        gi.subactionPath = m_Hands[h];
        gi.action = m_Trigger;
        XrActionStateFloat tf = xrStruct<XrActionStateFloat>(XR_TYPE_ACTION_STATE_FLOAT);
        const float trig = XR_SUCCEEDED(xrGetActionStateFloat(m_Session, &gi, &tf)) && tf.isActive ? std::clamp(tf.currentState, 0.0f, 1.0f) : 0.0f;
        gi.action = m_Stick;
        XrActionStateVector2f sv = xrStruct<XrActionStateVector2f>(XR_TYPE_ACTION_STATE_VECTOR2F);
        float sx = 0.0f, sy = 0.0f;
        if (XR_SUCCEEDED(xrGetActionStateVector2f(m_Session, &gi, &sv)) && sv.isActive) {
            sx = std::clamp(sv.currentState.x, -1.0f, 1.0f);
            sy = std::clamp(sv.currentState.y, -1.0f, 1.0f);
        }
        const uint8_t t8 = static_cast<uint8_t>(std::lround(trig * 255.0f));
        const int16_t x16 = static_cast<int16_t>(std::lround(sx * 32767.0f));
        const int16_t y16 = static_cast<int16_t>(std::lround(sy * 32767.0f));
        if (h == 0) {
            s.lt = t8;
            s.lx = x16;
            s.ly = y16;
        }
        else {
            s.rt = t8;
            s.rx = x16;
            s.ry = y16;
        }
    }
    // 方向盤：兩手的位置（aim pose 的原點）算出轉角，取代左搖桿 X；算不出來就維持搖桿
    if (m_WheelOn) {
        XrRay::Vec3 ol = {}, orr = {}, dl = {}, dr = {};
        const bool both = locateAim(0, displayTime, local, &ol, &dl) && locateAim(1, displayTime, local, &orr, &dr);
        const float l[3] = {ol.x, ol.y, ol.z};
        const float r[3] = {orr.x, orr.y, orr.z};
        float ang = 0.0f;
        if (m_Wheel.step(l, r, both, &ang)) {
            s.lx = xrwheel::toStick(ang, m_WheelRangeDeg);
        }
    }
    if (!(s == m_PadSent)) {
        m_PadSent = s;
        m_StatPadSends++;
        m_Sink.gamepad(s);
    }
    return true;
}

void XrInput::setKeyboardOpen(bool open, const char* why)
{
    if (open == m_KbOpen) {
        return;
    }
    if (!open) {
        releaseKeyboard(why);
        // §KBD-CAPS／§KBD-NUMPAD：只有關掉鍵盤時才回到小寫的 QWERTY 頁（Caps 沒有送給 host，不必還原）。
        // §REVIEW-1120 第三輪 C46／C47：失焦、exit combo、畫面不在時鍵盤還開著，保留 Caps 與頁面（和 XrVrControllers 一致）
        m_KbLocks = 0;
    }
    m_KbOpen = open;
    m_KbDirty = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] keyboard %s (%s)", open ? "opened" : "closed", why);
}

void XrInput::releaseKeyboard(const char* why)
{
    const bool had = m_KbActiveKey >= 0 || m_Sticky != 0;
    kbRelease();
    if (m_Sticky != 0) {
        m_Sticky = 0;  // Caps 與數字頁（m_KbLocks）不在這裡清：只是本地狀態，關鍵盤時由 setKeyboardOpen 清
        m_KbDirty = true;
    }
    m_KbHover = -1;
    m_KbBarHover = false;
    m_KbDrag.cancel();  // §XR-KBD-DRAG：失焦、關鍵盤、切手把模式都停在原地
    m_KbTrigPrev = false;
    // §REVIEW-1111（第二輪）：m_TrigOnKb 不在這裡清。按關閉鍵（或按著鍵時鍵盤被關掉）的那一下扳機還按著，
    // 清掉的話下一格會被當成在螢幕上按左鍵；它在扳機放開時才清（update 裡）。
    if (had) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] keyboard keys and modifiers released (%s)", why);
    }
}

void XrInput::sendKey(int vk, bool down, uint8_t mods, uint8_t flags)
{
    if (!m_TestKbText.isEmpty()) {
        // dev 才逐鍵記錄（一般模式只記數量，避免 log 變成 keylogger）
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dev key vk=0x%02X %s mods=0x%X flags=0x%02X", vk,
                    down ? "down" : "up", static_cast<unsigned>(mods), static_cast<unsigned>(flags));
    }
    if (down && !m_TestKbText.isEmpty()) {
        m_TestKbSent++;
    }
    if (m_Sink.key) {
        m_Sink.key(vk, down, mods, flags);
    }
}

void XrInput::kbPress(int idx)
{
    using K = XrKeyboard::Kind;
    const XrKeyboard::Key& k = m_Kb.key(idx);
    m_TrigOnKb = true;
    switch (k.kind) {
    case K::Shift:
    case K::Ctrl:
    case K::Alt:
    case K::Win:
        // 黏滯：按一下保持，再按一下取消；下一個一般鍵放開後自動放開
        m_Sticky ^= XrKeyboard::modBit(k.kind);
        m_KbDirty = true;
        if (!m_TestKbText.isEmpty()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dev sticky modifiers=0x%X",
                        static_cast<unsigned>(m_Sticky));
        }
        break;
    case K::Caps:
    case K::Page:
        // §KBD-CAPS／§KBD-NUMPAD：本地的鎖定狀態，按一下切換、不送任何鍵給 host（理由見 xrkeyboard.h）。
        // 切頁之後 hover 的鍵號下一格才會依新的一頁重算；這一格扳機已經按下，不會誤按新頁同位置的鍵
        m_KbLocks ^= XrKeyboard::lockBit(k.kind);
        m_KbDirty = true;
        if (!m_TestKbText.isEmpty()) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dev keyboard locks=0x%X (0x10 caps, 0x20 numpad page)",
                        static_cast<unsigned>(m_KbLocks));
        }
        break;
    case K::Close:
        setKeyboardOpen(false, "close key");
        break;
    case K::Ime:
        // §KBD-IME-STATE：左 Shift 按下＋放開，flags 帶 VIPLE_KBE_FLAG_IME_TOGGLE（語意見 xrkeyboard.h）
        sendKey(k.vk, true, MODIFIER_SHIFT, VIPLE_KBE_FLAG_IME_TOGGLE);
        sendKey(k.vk, false, 0, VIPLE_KBE_FLAG_IME_TOGGLE);
        m_StatKeys++;
        break;
    case K::Normal: {
        const uint8_t mods = XrKeyboard::effectiveMods(k, m_Sticky, m_KbLocks);  // Caps 對字母＝反轉 Shift
        uint8_t cur = 0;
        for (K mk : {K::Ctrl, K::Alt, K::Shift, K::Win}) {
            if (mods & XrKeyboard::modBit(mk)) {
                cur |= XrKeyboard::modBit(mk);
                sendKey(XrKeyboard::modVk(mk), true, cur);
            }
        }
        sendKey(k.vk, true, mods);
        m_KbActiveKey = idx;
        m_KbActiveMods = mods;
        m_StatKeys++;
        break;
    }
    }
}

void XrInput::kbRelease()
{
    using K = XrKeyboard::Kind;
    if (m_KbActiveKey < 0) {
        return;
    }
    uint8_t cur = m_KbActiveMods;
    sendKey(m_Kb.key(m_KbActiveKey).vk, false, cur);
    for (K mk : {K::Win, K::Shift, K::Alt, K::Ctrl}) {
        if (cur & XrKeyboard::modBit(mk)) {
            cur &= static_cast<uint8_t>(~XrKeyboard::modBit(mk));
            sendKey(XrKeyboard::modVk(mk), false, cur);
        }
    }
    m_KbActiveKey = -1;
    m_KbActiveMods = 0;
    if (m_Sticky != 0) {
        m_Sticky = 0;  // 黏滯修飾鍵只作用一個鍵
        m_KbDirty = true;
    }
}

bool XrInput::syntheticKeyboardRay(XrTime t, XrSpace local, XrSpace view, const Screen& s, uint64_t nowNs,
                                   XrRay::Vec3* origin, XrRay::Vec3* dir, bool* trigger)
{
    *trigger = false;
    if (m_TestKbStartNs == 0) {
        m_TestKbStartNs = nowNs;
    }
    const double elapsed = static_cast<double>(nowNs - m_TestKbStartNs) / 1e9;
    if (!m_TestKbOpened) {
        if (elapsed < 5.0) {
            return false;
        }
        m_TestKbOpened = true;
        setKeyboardOpen(true, "dev test");
        return false;
    }
    if (!s.kbValid && m_TestKbShownNs == 0) {
        return false;  // 開啟後，貼圖畫好並擺好才顯示
    }
    if (m_TestKbShownNs == 0) {
        m_TestKbShownNs = nowNs;
    }
    constexpr double kStep = 0.6;  // 每鍵：0.30 s 瞄準、0.12 s 按下、0.18 s 放開
    const double seq = static_cast<double>(nowNs - m_TestKbShownNs) / 1e9 - 1.0;
    if (seq < 0.0) {
        return false;
    }
    const int step = static_cast<int>(seq / kStep);
    if (step >= static_cast<int>(m_TestKbSteps.size())) {
        m_TestKbDone = true;
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-XR-INPUT] dev test keyboard done: %zu presses, %d keys sent",
                    m_TestKbSteps.size(), m_TestKbSent);
        return false;
    }
    const double f = seq / kStep - step;
    const TestKbStep& cur = m_TestKbSteps[static_cast<size_t>(step)];
    const bool heldFromPrev = step > 0 && m_TestKbSteps[static_cast<size_t>(step) - 1].holdPast;
    if (cur.key == kTestKbDrag && s.kbValid) {
        // §XR-KBD-DRAG：0～0.3 瞄準白條、0.3 按下、0.35～0.8 移動、0.85 放開。目標點從這一步開始時的白條位置算，
        // 不跟著鍵盤移（跟著的話目標會一直往前跑）
        XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
        if (XR_FAILED(xrLocateSpace(view, local, t, &loc)) || !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
            return false;
        }
        if (m_TestKbDragStep != step) {
            m_TestKbDragStep = step;
            const xrkbdrag::Pose bar = xrkbdrag::barPose(toKbPose(s.kbPose), s.kbWidthM, s.kbHeightM);
            m_TestKbDragFrom = {bar.p.x, bar.p.y, bar.p.z};
        }
        const float k = std::clamp(static_cast<float>((f - 0.35) / 0.45), 0.0f, 1.0f);
        const XrRay::Vec3 right = XrRay::rotate(s.kbPose.orientation, {1.0f, 0.0f, 0.0f});
        const XrRay::Vec3 target = {m_TestKbDragFrom.x + right.x * 0.15f * k, m_TestKbDragFrom.y + 0.10f * k,
                                    m_TestKbDragFrom.z + right.z * 0.15f * k};
        *origin = fromXr(loc.pose.position);
        *dir = normalize(sub(target, *origin));
        m_TestKbLastOrigin = *origin;
        m_TestKbLastDir = *dir;
        m_TestKbHaveLast = true;
        *trigger = f >= 0.3 && f < 0.85;
        return true;
    }
    if (cur.key < 0 || !s.kbValid) {
        // 鍵盤已經不在（上一步點了關閉鍵）：射線留在原地，扳機照上一步的要求多按半步
        if (!m_TestKbHaveLast) {
            return false;
        }
        // 射線移到螢幕中央（使用者的射線穿過鍵盤原本的位置打到後面螢幕的情況）
        const XrRay::Vec3 centre = s.cylinder ? XrRay::cylinderPoint(s.pose, s.radiusM, s.angleRad, s.aspect, 0.5f, 0.5f)
                                              : XrRay::quadPoint(s.pose, s.widthM, s.heightM, 0.5f, 0.5f);
        *origin = m_TestKbLastOrigin;
        *dir = normalize(sub(centre, *origin));
        *trigger = (heldFromPrev && f < 0.5) || (cur.holdPast && f >= 0.5);
        return true;
    }
    XrSpaceLocation loc = xrStruct<XrSpaceLocation>(XR_TYPE_SPACE_LOCATION);
    if (XR_FAILED(xrLocateSpace(view, local, t, &loc)) || !(loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) {
        return false;
    }
    float cu = 0.0f, cv = 0.0f, du = 0.0f, dv = 0.0f;
    m_Kb.keyUv(cur.key, &cu, &cv, &du, &dv);
    const XrRay::Vec3 target = XrRay::quadPoint(s.kbPose, s.kbWidthM, s.kbHeightM, cu, cv);
    *origin = fromXr(loc.pose.position);
    *dir = normalize(sub(target, *origin));
    m_TestKbLastOrigin = *origin;
    m_TestKbLastDir = *dir;
    m_TestKbHaveLast = true;
    *trigger = f >= 0.5 && (cur.holdPast || f < 0.7);
    return true;
}

bool XrInput::pointerPose(XrPosef* pose) const
{
    if (!m_Hit) {
        return false;
    }
    *pose = m_HitPose;
    return true;
}

QString XrInput::takeStatsLine()
{
    const double hitPct = m_StatFrames ? 100.0 * static_cast<double>(m_StatHits) / static_cast<double>(m_StatFrames) : 0.0;
    const double lat = m_StatLatencyN ? m_StatLatencySumMs / static_cast<double>(m_StatLatencyN) : 0.0;
    const QString line = QStringLiteral("frames=%1 hit=%2% moves=%3 buttons=%4 scrolls=%5 hand=%6 filterLatency~%7 ms "
                                        "keyboard=%9 keys=%10 sticky=0x%11%8")
                             .arg(m_StatFrames)
                             .arg(hitPct, 0, 'f', 1)
                             .arg(m_StatMoves)
                             .arg(m_StatButtons)
                             .arg(m_StatScrolls)
                             .arg(m_Dominant ? QStringLiteral("right") : QStringLiteral("left"))
                             .arg(lat, 0, 'f', 1)
                             .arg(m_TestPointer ? QStringLiteral(" (dev test pointer)") : QString())
                             .arg(m_KbOpen ? QStringLiteral("open") : QStringLiteral("closed"))
                             .arg(m_StatKeys)
                             .arg(m_Sticky, 0, 16);
    m_StatFrames = m_StatHits = m_StatMoves = m_StatButtons = m_StatScrolls = 0;
    m_StatKeys = 0;
    m_StatLatencySumMs = 0.0;
    m_StatLatencyN = 0;
    return line;
}
