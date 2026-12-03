#pragma once

// §CC1：Linux 上在 Qt／SDL 起任何執行緒之前，由主執行緒先把 NVIDIA ICD 的
// negotiate 做完並釘住映射。其他平台是空操作。
void viplePinNvidiaIcd();

// 沒呼叫、或沒有 NVIDIA ICD 時回 nullptr。
const char* vipleNvidiaIcdPinStatus();
