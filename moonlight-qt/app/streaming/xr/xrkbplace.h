// VipleStream §VR-KBD-REMEMBER（2026-12-19）：VR 串流（PCVR）的虛擬鍵盤記住使用者拖到的位置。
//
// 背景：§VR-KBD 的鍵盤打開那一刻擺在頭部前方 0.55 m、比眼睛低 0.32 m（xrcontext.cpp），§VR-KBD-DRAG 可以用白條拖走，
// 但關掉再打開又回到預設位置，每次都要重拖。
//
// 記的是「相對於頭部 yaw 座標系」的偏移（右、上、前，公尺），不是追蹤空間的絕對座標：
//   - PCVR 的追蹤空間可能是 STAGE、LOCAL_FLOOR 或 LOCAL（xrcontext.cpp 的參考空間挑選），絕對座標跨場次、跨頭盔、
//     recenter 之後都對不上；坐著轉椅子之後再叫鍵盤，絕對座標會跑到背後。
//   - 頭部相對偏移跟著使用者「當下看的方向」走：recenter、換頭盔都不必特別處理，打開時一樣擺在頭前，只是換成使用者
//     上次調好的距離、高低與左右。只取頭部的 yaw（不看低頭／歪頭），所以低著頭叫出來不會把鍵盤擺到地上。
//   - 朝向不記：擺好位置之後一律轉成正對頭部（同 §VR-KBD-DRAG 的規則，faceHead）。
//
// 什麼情況回預設（sanitize）：數值不是有限數、跑到頭的後面或左右偏太多（看不到）、離臉太近或太遠；這些都當成「不要記」，
// 使用者把鍵盤拖到背後或丟到很遠就等於重設。偏一點但還合理的值夾回範圍內再用。
//
// 存檔格式（QSettings 根層的 kPrefKey）："1,<右 mm>,<上 mm>,<前 mm>"，整數毫米，不受 locale 的小數點影響。
// 純邏輯（不依賴 OpenXR 與 Qt），單元測試：moonlight-qt/tests/xr_kbplace。
#pragma once

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace xrkbplace {

// 設定檔的鍵（QSettings 根層，做法同 xrhotkeys::kPrefScreenScale：不放 StreamingPreferences，那個標頭被大量引用）
constexpr const char* kPrefKey = "vrkbplace";

struct Vec3 {
    float x = 0.0f, y = 0.0f, z = 0.0f;
};

// 頭部 yaw 座標系的偏移（公尺）：right＝右、up＝上（負＝比眼睛低）、fwd＝前
struct Offset {
    float right = 0.0f;
    float up = -0.32f;
    float fwd = 0.55f;
};

// §VR-KBD 原本的擺法：頭前 0.55 m、比眼睛低 0.32 m、正前方
constexpr float kDefaultUp = -0.32f;
constexpr float kDefaultFwd = 0.55f;
inline Offset defaultOffset() { return Offset{0.0f, kDefaultUp, kDefaultFwd}; }

// 合理範圍（夾回用）
constexpr float kMinHoriz = 0.30f;     // 水平距離下限：再近手把的射線不好點、白條會在手裡
constexpr float kMaxHoriz = 1.00f;     // 水平距離上限：0.56 m 寬的鍵盤再遠字就太小
constexpr float kMinUp = -0.70f;       // 最低：比眼睛低 70 cm（大約膝上）
constexpr float kMaxUp = 0.15f;        // 最高：比眼睛高 15 cm
constexpr float kMaxBearingDeg = 45.0f;  // 左右最多偏 45°
// 超出就不記、回預設
constexpr float kResetMinDist = 0.12f;     // 離眼睛 12 cm 以內（貼在臉上）
constexpr float kResetMaxDist = 2.00f;     // 2 m 以外（被丟到遠處）
constexpr float kResetBearingDeg = 75.0f;  // 偏離正前方 75° 以上（含頭的後面）

constexpr float kPi = 3.14159265358979f;

// 頭部前方向量（追蹤空間，OpenXR：-Z 往前）→ yaw；和 xrcontext.cpp §VR-KBD 原本的算法相同（看正上／正下時回 0）
inline float yawFromForward(float fx, float fz)
{
    return (std::fabs(fx) + std::fabs(fz)) > 1e-3f ? std::atan2(-fx, -fz) : 0.0f;
}

// yaw 座標系的右方與前方（水平單位向量）：yaw＝0 時右＝+X、前＝-Z
inline Vec3 rightOf(float yaw) { return Vec3{std::cos(yaw), 0.0f, -std::sin(yaw)}; }
inline Vec3 forwardOf(float yaw) { return Vec3{-std::sin(yaw), 0.0f, -std::cos(yaw)}; }

// 偏移 → 追蹤空間的鍵盤中心
inline Vec3 toWorld(const Vec3& head, float yaw, const Offset& o)
{
    const Vec3 r = rightOf(yaw);
    const Vec3 f = forwardOf(yaw);
    return Vec3{head.x + r.x * o.right + f.x * o.fwd, head.y + o.up, head.z + r.z * o.right + f.z * o.fwd};
}

// 追蹤空間的鍵盤中心 → 偏移
inline Offset fromWorld(const Vec3& head, float yaw, const Vec3& center)
{
    const float dx = center.x - head.x, dy = center.y - head.y, dz = center.z - head.z;
    const Vec3 r = rightOf(yaw);
    const Vec3 f = forwardOf(yaw);
    return Offset{dx * r.x + dz * r.z, dy, dx * f.x + dz * f.z};
}

// 鍵盤的正面（+Z）朝向頭部：水平方向決定 yaw，高低差決定後仰（頭在上方＝往後仰），後仰限制在 -80°～+30°。
// 和 §VR-KBD-DRAG 放開時的算法相同；水平距離不到 5 cm 時方向不可靠，回 false（呼叫端保留原本的朝向）
inline bool faceHead(const Vec3& head, const Vec3& center, float* yaw, float* tilt)
{
    const float dx = head.x - center.x, dy = head.y - center.y, dz = head.z - center.z;
    const float horiz = std::sqrt(dx * dx + dz * dz);
    if (!(horiz > 0.05f)) {
        return false;
    }
    *yaw = std::atan2(dx, dz);
    float t = -std::atan2(dy, horiz);
    *tilt = (std::max)(-1.396f, (std::min)(0.524f, t));
    return true;
}

enum class Verdict {
    Use,      // 照用
    Clamped,  // 夾回合理範圍後用
    Reset,    // 不合理，回預設（也不要再記這個值）
};

struct Result {
    Offset off;
    Verdict verdict = Verdict::Use;
    const char* reason = "ok";  // log 用（英文）
};

// 要不要沿用記住的位置、怎麼夾回合理範圍
inline Result sanitize(const Offset& in)
{
    Result res;
    res.off = in;
    if (!std::isfinite(in.right) || !std::isfinite(in.up) || !std::isfinite(in.fwd)) {
        return Result{defaultOffset(), Verdict::Reset, "not finite"};
    }
    const float horiz = std::sqrt(in.right * in.right + in.fwd * in.fwd);
    const float dist = std::sqrt(horiz * horiz + in.up * in.up);
    if (dist < kResetMinDist) {
        return Result{defaultOffset(), Verdict::Reset, "too close"};
    }
    if (dist > kResetMaxDist) {
        return Result{defaultOffset(), Verdict::Reset, "too far"};
    }
    // 方位角：正前方 0、往右為正；在頭的正上／正下（水平距離近 0）時方向不明
    if (horiz < 0.02f) {
        return Result{defaultOffset(), Verdict::Reset, "straight above or below"};
    }
    const float bearing = std::atan2(in.right, in.fwd);
    if (std::fabs(bearing) > kResetBearingDeg * kPi / 180.0f) {
        return Result{defaultOffset(), Verdict::Reset, "out of view"};
    }
    // 比較時留一點容差：夾過的值存檔（毫米）再讀回來會差一點點，不要每次打開都算成「又夾了一次」
    constexpr float kEpsRad = 1e-3f;
    constexpr float kEpsM = 1e-3f;
    bool clamped = false;
    float b = bearing;
    const float bMax = kMaxBearingDeg * kPi / 180.0f;
    if (b > bMax + kEpsRad) {
        b = bMax;
        clamped = true;
    }
    else if (b < -bMax - kEpsRad) {
        b = -bMax;
        clamped = true;
    }
    float h = horiz;
    if (h < kMinHoriz - kEpsM) {
        h = kMinHoriz;
        clamped = true;
    }
    else if (h > kMaxHoriz + kEpsM) {
        h = kMaxHoriz;
        clamped = true;
    }
    float up = in.up;
    if (up < kMinUp - kEpsM) {
        up = kMinUp;
        clamped = true;
    }
    else if (up > kMaxUp + kEpsM) {
        up = kMaxUp;
        clamped = true;
    }
    if (clamped) {
        res.off = Offset{h * std::sin(b), up, h * std::cos(b)};
        res.verdict = Verdict::Clamped;
        res.reason = "clamped";
    }
    return res;
}

// 拖動後要記的偏移。先用打開那一刻的頭部 yaw（擺放時用的同一個座標系）：同一個朝向關掉再打開，鍵盤回到原位，
// 拖到左右兩側也記得住（用拖動當下的 yaw 的話，看著鍵盤拖完左右偏移幾乎都是 0）。
// 打開之後轉了身才拖（例如轉椅子），相對打開時的朝向會落到背後而被判成回預設，這時改用當下的頭部 yaw 再算一次
// （nowYawValid＝false：當下朝向不可靠，不退回）。
inline Result learn(const Vec3& head, float openYaw, float nowYaw, bool nowYawValid, const Vec3& center)
{
    Result r = sanitize(fromWorld(head, openYaw, center));
    if (r.verdict == Verdict::Reset && nowYawValid) {
        const Result again = sanitize(fromWorld(head, nowYaw, center));
        if (again.verdict != Verdict::Reset) {
            return again;
        }
    }
    return r;
}

// 存檔字串（整數毫米）
inline std::string format(const Offset& o)
{
    char buf[64];
    std::snprintf(buf, sizeof(buf), "1,%ld,%ld,%ld", std::lround(o.right * 1000.0f), std::lround(o.up * 1000.0f),
                  std::lround(o.fwd * 1000.0f));
    return std::string(buf);
}

// 解析存檔字串；格式不對、版本不是 1、數值超過 ±10 m 都回 false（呼叫端當成沒有存過）
inline bool parse(const std::string& s, Offset* out)
{
    const char* p = s.c_str();
    long v[4] = {};
    for (int i = 0; i < 4; i++) {
        if (i > 0) {
            if (*p != ',') {
                return false;
            }
            p++;
        }
        if (*p == '\0' || *p == ' ' || *p == '+') {
            return false;
        }
        char* end = nullptr;
        errno = 0;
        v[i] = std::strtol(p, &end, 10);
        if (end == p || errno != 0) {
            return false;
        }
        p = end;
    }
    if (*p != '\0' || v[0] != 1) {
        return false;
    }
    for (int i = 1; i < 4; i++) {
        if (v[i] < -10000 || v[i] > 10000) {
            return false;
        }
    }
    *out = Offset{static_cast<float>(v[1]) / 1000.0f, static_cast<float>(v[2]) / 1000.0f, static_cast<float>(v[3]) / 1000.0f};
    return true;
}

} // namespace xrkbplace
