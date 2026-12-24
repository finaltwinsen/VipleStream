#include "audioopen.h"

#include <cassert>
#include <cstring>

int main()
{
    char buf[256];
    const int n = audioopen::formatLine(buf, sizeof(buf), false, true, 73, 1000, 1073, 55);
    assert(n > 0);
    assert(std::strstr(buf, "[VIPLE-AUDIO-OPEN] audio output open ok=1 context=desktop tookMs=73 "
                            "(startMs=1000 endMs=1073 probeMs=55)") != nullptr);

    const int m = audioopen::formatLine(buf, sizeof(buf), true, false, 120, 2000, 2120, 0);
    assert(m > 0);
    assert(std::strstr(buf, "ok=0 context=headset tookMs=120 (startMs=2000 endMs=2120 probeMs=0)") != nullptr);

    assert(audioopen::formatLine(nullptr, 0, true, true, 1, 2, 3, 4) == 0);
    return 0;
}
