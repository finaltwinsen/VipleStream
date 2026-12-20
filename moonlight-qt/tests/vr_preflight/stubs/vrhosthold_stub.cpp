// app\backend\vrhosthold.cpp 的替身（真的那一份要 NvHTTP，會把整個連線層帶進來）。
// 這組測試只量「開 VR 串流前的往返時間檢查」，不走主機對話框的流程：沒有主機可查，一律回「查不到」。
#include "vrhosthold.h"

namespace VrHostHold {

Status query(const Target&, bool, int)
{
    return Status();
}

const char* stateName(State)
{
    return "unknown";
}

Target target()
{
    return Target();
}

}  // namespace VrHostHold
