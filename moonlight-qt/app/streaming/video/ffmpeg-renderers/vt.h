#pragma once

#include "renderer.h"

#include <atomic>
#include <mutex>

#ifdef __OBJC__
#import <Metal/Metal.h>
class VTBaseRenderer : public IFFmpegRenderer {
public:
    VTBaseRenderer(IFFmpegRenderer::RendererType type);
    virtual ~VTBaseRenderer();
    bool checkDecoderCapabilities(id<MTLDevice> device, PDECODER_PARAMETERS params);
    void setHdrMode(bool enabled) override;

protected:
    bool isAppleSilicon();

    // §REVIEW-1213 H28：setHdrMode() 由控制串流執行緒呼叫，render thread 同時讀這兩個 CFData；
    // 原本沒有共同的鎖，切 HDR 的瞬間 render thread 可能 retain 到剛被 CFRelease 的物件（UAF）。
    // 兩個 CFData 只在 m_HdrMetadataLock 內讀寫；render 端用 copyHdrMetadata() 拿 +1 的參照，用完自己 CFRelease。
    void copyHdrMetadata(CFDataRef* masteringDisplayColorVolume, CFDataRef* contentLightLevelInfo);

    std::atomic<bool> m_HdrMetadataChanged; // Manual reset
    std::mutex m_HdrMetadataLock;
    CFDataRef m_MasteringDisplayColorVolume; // 受 m_HdrMetadataLock 保護
    CFDataRef m_ContentLightLevelInfo;       // 受 m_HdrMetadataLock 保護
};
#endif

// A factory is required to avoid pulling in
// incompatible Objective-C headers.

class VTMetalRendererFactory {
public:
    static
    IFFmpegRenderer* createRenderer(bool hwAccel);
};

class VTRendererFactory {
public:
    static
    IFFmpegRenderer* createRenderer();
};
