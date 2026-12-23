// VipleStream §XR-KBD-DRAG（2026-12-23）：VR 介面與桌面串流（XR 桌面）的虛擬鍵盤也能用白條拖到別處。
//
// 背景：PCVR 的鍵盤早就能拖（§VR-KBD-DRAG，xrvrcontrollers.cpp），VR 介面與桌面串流的鍵盤卻固定貼在螢幕下方，
// 螢幕調大或躺著用時不順手。操作和 PCVR 相同：鍵盤下緣外有一條白條，射線指著它按住扳機就拖著走，放開停在那裡，
// 鍵盤轉成正對頭部。
//
// 和 PCVR 那一份的差別：
//   - 位置記成「相對於螢幕擺放那一刻的頭部與朝向」的偏移（xrkbplace::Offset）。螢幕是依那個頭部擺的，鍵盤跟著同一個
//     座標系：VR 介面與串流各自重建 XrContext 時（同一個行程）位置還在，重置視角時清掉、回到螢幕下方的預設位置。不存檔。
//   - 抓住之後跟著射線的「方向」走，不跟手腕的翻轉（滾轉）：這裡的鍵盤有 1 m 寬、離手 1.5 m 以上，跟著手腕轉會甩很遠。
//
// 這個檔只有幾何、命中與拖動的狀態（不依賴 OpenXR 與 Qt，frame thread 用）。單元測試：moonlight-qt/tests/xr_kbplace。
#pragma once

#include "xrkbplace.h"

#include <algorithm>
#include <cmath>

namespace xrkbdrag {

using xrkbplace::Offset;
using xrkbplace::Vec3;

struct Quat {
    float x = 0.0f, y = 0.0f, z = 0.0f, w = 1.0f;
};

struct Pose {
    Quat q;
    Vec3 p;
};

struct Ray {
    Vec3 o;
    Vec3 d;  // 單位向量
};

inline Vec3 rotate(const Quat& q, const Vec3& v)
{
    const float tx = 2.0f * (q.y * v.z - q.z * v.y);
    const float ty = 2.0f * (q.z * v.x - q.x * v.z);
    const float tz = 2.0f * (q.x * v.y - q.y * v.x);
    return Vec3{v.x + q.w * tx + (q.y * tz - q.z * ty), v.y + q.w * ty + (q.z * tx - q.x * tz),
                v.z + q.w * tz + (q.x * ty - q.y * tx)};
}

inline Quat conj(const Quat& q) { return Quat{-q.x, -q.y, -q.z, q.w}; }

inline bool finite(const Vec3& v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

// 白條的尺寸（公尺）。比例同 PCVR 的鍵盤（寬 0.56 m：白條 0.20 x 0.012、命中區 0.30 x 0.06、中心在下緣外 2.8 cm），
// 這裡的鍵盤寬度跟著螢幕走，照寬度等比放大。命中區的上緣剛好接到鍵盤下緣（多疊 2 mm），中間沒有指不到的縫
struct Bar {
    float visW = 0.0f, visH = 0.0f;
    float hitW = 0.0f, hitH = 0.0f;
    float drop = 0.0f;  // 白條中心在鍵盤下緣外多遠
};

inline Bar barFor(float kbW)
{
    const float s = kbW / 0.56f;
    return Bar{0.20f * s, 0.012f * s, 0.30f * s, 0.06f * s, 0.028f * s};
}

inline Pose barPose(const Pose& kb, float kbW, float kbH)
{
    const Vec3 down = rotate(kb.q, Vec3{0.0f, -(kbH * 0.5f + barFor(kbW).drop), 0.0f});
    return Pose{kb.q, Vec3{kb.p.x + down.x, kb.p.y + down.y, kb.p.z + down.z}};
}

// 射線與矩形求交：u 往右、v 往下（0..1）。比較都寫成「成立才算」，NaN 一律當成沒打中
inline bool intersect(const Pose& pose, float w, float h, const Ray& ray, float* u, float* v, Vec3* point)
{
    const Quat inv = conj(pose.q);
    const Vec3 o = rotate(inv, Vec3{ray.o.x - pose.p.x, ray.o.y - pose.p.y, ray.o.z - pose.p.z});
    const Vec3 d = rotate(inv, ray.d);
    if (!(std::fabs(d.z) >= 1e-6f) || !(w > 0.0f) || !(h > 0.0f)) {
        return false;
    }
    const float t = -o.z / d.z;
    if (!(t > 0.0f)) {
        return false;
    }
    const float uu = (o.x + t * d.x) / w + 0.5f;
    const float vv = 0.5f - (o.y + t * d.y) / h;
    if (!(uu >= 0.0f && uu <= 1.0f && vv >= 0.0f && vv <= 1.0f)) {
        return false;
    }
    *u = uu;
    *v = vv;
    *point = Vec3{ray.o.x + t * ray.d.x, ray.o.y + t * ray.d.y, ray.o.z + t * ray.d.z};
    return true;
}

enum class Target { None, Keys, Bar };

struct Hit {
    Target target = Target::None;
    float u = 0.0f, v = 0.0f;  // 在鍵盤（Keys）或白條命中區（Bar）上的位置
    Vec3 point;
};

// 鍵盤優先於白條（命中區有 2 mm 疊在一起）
inline Hit hitTest(const Pose& kb, float kbW, float kbH, const Ray& ray)
{
    Hit r;
    if (intersect(kb, kbW, kbH, ray, &r.u, &r.v, &r.point)) {
        r.target = Target::Keys;
        return r;
    }
    const Bar b = barFor(kbW);
    if (intersect(barPose(kb, kbW, kbH), b.hitW, b.hitH, ray, &r.u, &r.v, &r.point)) {
        r.target = Target::Bar;
    }
    return r;
}

// 射線的座標軸：前＝射線方向，右＝水平，上＝和兩者垂直（不含手腕的滾轉）。射線幾乎垂直時水平方向不可靠，回 false
inline bool rayBasis(const Ray& ray, Vec3* right, Vec3* up)
{
    const float h = std::sqrt(ray.d.x * ray.d.x + ray.d.z * ray.d.z);
    if (!(h > 0.05f)) {
        return false;
    }
    *right = Vec3{-ray.d.z / h, 0.0f, ray.d.x / h};
    // right x d
    *up = Vec3{right->y * ray.d.z - right->z * ray.d.y, right->z * ray.d.x - right->x * ray.d.z,
               right->x * ray.d.y - right->y * ray.d.x};
    return true;
}

// 拖動的狀態。每格呼叫一次 step()；active() 期間呼叫端不可以把這次扳機當成按鍵或滑鼠左鍵
class Drag
{
public:
    enum class Action { None, Began, Moved, Ended };

    bool active() const { return m_Active; }
    void cancel() { m_Active = false; }

    // shown：鍵盤在畫面上。haveRay＝false 時（控制器暫時追蹤不到）鍵盤停在原地、不放開。
    // held／wasHeld：扳機這一格與上一格；canGrab：沒有別的鍵按著。Moved 時 *center 是鍵盤中心的新位置
    Action step(bool shown, bool haveRay, const Ray& ray, Target target, const Vec3& kbCenter, bool held, bool wasHeld,
                bool canGrab, Vec3* center)
    {
        if (m_Active) {
            if (!shown || !held) {
                m_Active = false;
                return Action::Ended;
            }
            Vec3 r, u;
            if (!haveRay || !rayBasis(ray, &r, &u)) {
                return Action::None;
            }
            const Vec3 c = {ray.o.x + r.x * m_Rel.x + u.x * m_Rel.y + ray.d.x * m_Rel.z,
                            ray.o.y + r.y * m_Rel.x + u.y * m_Rel.y + ray.d.y * m_Rel.z,
                            ray.o.z + r.z * m_Rel.x + u.z * m_Rel.y + ray.d.z * m_Rel.z};
            if (!finite(c)) {
                return Action::None;
            }
            *center = c;
            return Action::Moved;
        }
        // 只認「在白條上新按下」：按著鍵或按著畫面滑到白條上不算
        Vec3 r, u;
        if (!shown || !haveRay || target != Target::Bar || !held || wasHeld || !canGrab || !rayBasis(ray, &r, &u)) {
            return Action::None;
        }
        const Vec3 d = {kbCenter.x - ray.o.x, kbCenter.y - ray.o.y, kbCenter.z - ray.o.z};
        m_Rel = Vec3{d.x * r.x + d.y * r.y + d.z * r.z, d.x * u.x + d.y * u.y + d.z * u.z,
                     d.x * ray.d.x + d.y * ray.d.y + d.z * ray.d.z};
        m_Active = finite(m_Rel);
        return m_Active ? Action::Began : Action::None;
    }

private:
    bool m_Active = false;
    Vec3 m_Rel;  // 抓住那一刻鍵盤中心在射線座標軸裡的位置（右、上、前）
};

// 合理範圍：水平距離 0.35 m 以上（再近射線不好點）、不超過螢幕的距離（不跑到螢幕後面）；高低各 1.2 m。
// 左右不限：放在身側也可以，找不到時重置視角就回預設
constexpr float kMinHoriz = 0.35f;
constexpr float kMaxVert = 1.2f;

// 拖過之後的位置。沒拖過（或重置視角之後）＝用呼叫端的預設擺法
class Placement
{
public:
    bool moved() const { return m_Moved; }
    const Offset& offset() const { return m_Off; }
    void reset() { m_Moved = false; }

    // head／yaw：螢幕擺放那一刻的頭部位置與朝向；screenDist：螢幕離頭多遠。夾回合理範圍後記下；方向不明（頭的正上／正下）
    // 或不是有限數就維持原樣、回 false
    bool set(const Vec3& head, float yaw, const Vec3& center, float screenDist)
    {
        Offset o = xrkbplace::fromWorld(head, yaw, center);
        const float horiz = std::sqrt(o.right * o.right + o.fwd * o.fwd);
        if (!std::isfinite(horiz) || !std::isfinite(o.up) || !(horiz > 0.02f)) {
            return false;
        }
        const float maxHoriz = std::isfinite(screenDist) ? (std::max)(screenDist, kMinHoriz + 0.1f) : kMinHoriz + 0.1f;
        const float h = (std::min)((std::max)(horiz, kMinHoriz), maxHoriz);
        o.right *= h / horiz;
        o.fwd *= h / horiz;
        o.up = (std::min)((std::max)(o.up, -kMaxVert), kMaxVert);
        m_Off = o;
        m_Moved = true;
        return true;
    }

    // 鍵盤的姿態：放在記住的位置、正面朝向頭部。沒拖過回 false
    bool pose(const Vec3& head, float yaw, Pose* out) const
    {
        if (!m_Moved) {
            return false;
        }
        const Vec3 c = xrkbplace::toWorld(head, yaw, m_Off);
        float fy = 0.0f, ft = 0.0f;
        if (!finite(c) || !xrkbplace::faceHead(head, c, &fy, &ft)) {
            return false;
        }
        // 先後仰再轉 yaw（qy 只有 y、w；qx 只有 x、w）
        const float sy = std::sin(fy * 0.5f), cy = std::cos(fy * 0.5f), sx = std::sin(ft * 0.5f), cx = std::cos(ft * 0.5f);
        out->q = Quat{cy * sx, sy * cx, -sy * sx, cy * cx};
        out->p = c;
        return true;
    }

private:
    bool m_Moved = false;
    Offset m_Off;
};

}  // namespace xrkbdrag
