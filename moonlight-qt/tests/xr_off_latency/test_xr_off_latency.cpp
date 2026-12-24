#include "xroff.h"

#include <cassert>
#include <cstring>
#include <string>

int main()
{
    using namespace xroff;

    // presence 事件先到、shouldRender=false 後到：起點用 presence，降到 200 ms 路徑時回報。
    {
        Tracker t;
        t.noteResumed(1000000000ull);
        t.noteRendering(1100000000ull);
        t.noteLeave(1950000000ull, Source::Presence);
        // 拿下當下 runtime 仍回幾格 shouldRender=true，不可以用較晚的 false 蓋掉 presence 起點。
        t.noteRendering(2010000000ull);
        t.noteShouldRenderFalse(2020000000ull);
        Result r;
        assert(t.noteSlowdown(3020000000ull, &r));
        assert(r.ms == 1070);
        assert(r.source == Source::Presence);
        assert(r.end == End::Slowdown);
        assert(!t.noteSlowdown(4000000000ull, &r));  // 每場次最多一筆
        char buf[160];
        formatLine(r, "FOCUSED", buf, sizeof(buf));
        assert(std::strstr(buf, "[VIPLE-XR-OFF] headset off to slowdown in 1070 ms (from presence, state=FOCUSED)") != nullptr);
    }

    // session 狀態先離開、之後才出現 shouldRender=false：保留較早的 state 起點。
    {
        Tracker t;
        t.noteResumed(100);
        t.noteLeave(1000000000ull, Source::State);
        t.noteShouldRenderFalse(1500000000ull);
        Result r;
        assert(t.noteSlowdown(1600000000ull, &r));
        assert(r.ms == 600);
        assert(r.source == Source::State);
    }

    // 只有 shouldRender=false：從第一個 false 算，第二次 false 不覆寫起點。
    {
        Tracker t;
        t.noteRendering(100000000ull);
        t.noteShouldRenderFalse(1000000000ull);
        t.noteRendering(1100000000ull);  // 單獨一格 flicker 取消 pending，之後重新起算
        t.noteShouldRenderFalse(2000000000ull);
        t.noteShouldRenderFalse(2100000000ull);
        Result r;
        assert(t.noteSlowdown(3000000000ull, &r));
        assert(r.ms == 1000);
        assert(r.source == Source::ShouldRender);
    }

    // 還沒開始畫（未 active）之前的 shouldRender=false 不算。
    {
        Tracker t;
        t.noteShouldRenderFalse(1000000000ull);
        Result r;
        assert(!t.noteSlowdown(2000000000ull, &r));
    }

    // 正確恢復（戴上或狀態回來）會取消還沒降速的 pending，不會留下舊起點。
    {
        Tracker t;
        t.noteResumed(100);
        t.noteLeave(1000000000ull, Source::Presence);
        t.noteResumed(1500000000ull);
        t.noteShouldRenderFalse(2000000000ull);
        Result r;
        assert(t.noteSlowdown(3000000000ull, &r));
        assert(r.ms == 1000);
        assert(r.source == Source::ShouldRender);
    }

    // session 先停止送畫面：走 noteStopped，也只回報一次。
    {
        Tracker t;
        t.noteResumed(100);
        t.noteLeave(1000000000ull, Source::Presence);
        Result r;
        assert(t.noteStopped(1234000000ull, &r));
        assert(r.ms == 234);
        assert(r.end == End::Stopped);
        assert(!t.noteStopped(2000000000ull, &r));
        char buf[160];
        formatLine(r, "SYNCHRONIZED", buf, sizeof(buf));
        assert(std::strstr(buf, "to stopped in 234 ms (from presence, state=SYNCHRONIZED)") != nullptr);
    }

    return 0;
}
