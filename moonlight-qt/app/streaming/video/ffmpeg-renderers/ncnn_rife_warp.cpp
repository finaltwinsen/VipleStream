// VipleStream §I.F.A — RIFE custom warp layer for stock ncnn.
//
// Source extracted from rife-ncnn-vulkan (BSD-3-Clause, nihui/ncnn).
// .comp shaders embedded inline as raw string literals — ncnn's
// glslang compiles them once on first dispatch.

// VipleStream §K.1: gate on VIPLESTREAM_HAVE_NCNN (Windows prebuilt always,
// Linux when ncnn source-built into /usr/local).
#ifdef VIPLESTREAM_HAVE_NCNN

// NOMINMAX must come before any header that pulls in <Windows.h> so
// std::min / std::max in <algorithm> aren't trampled by the Win32
// macros (we don't include <Windows.h> directly here, but ncnn's
// transitive includes might).
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "ncnn_rife_warp.h"

#include <ncnn/gpu.h>
#include <ncnn/mat.h>

#include <algorithm>
#include <cmath>
#include <mutex>

using namespace ncnn;

namespace {

// ---- Embedded GLSL sources ----
// Verbatim copy from rife-ncnn-vulkan/src/{warp,warp_pack4,warp_pack8}.comp.
// ncnn::compile_spirv_module reads (data, size) so we don't need a
// trailing null; raw string literals give us exactly the right bytes.

static const char kWarpComp[] = R"GLSL(
#version 450

#if NCNN_fp16_storage
#extension GL_EXT_shader_16bit_storage: require
#endif
#if NCNN_fp16_arithmetic
#extension GL_EXT_shader_explicit_arithmetic_types_float16: require
#endif

layout (binding = 0) readonly buffer image_blob { sfp image_blob_data[]; };
layout (binding = 1) readonly buffer flow_blob { sfp flow_blob_data[]; };
layout (binding = 2) writeonly buffer top_blob { sfp top_blob_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int c;
    int cstep;
    int flow_cstep;
} p;

void main()
{
    int gx = int(gl_GlobalInvocationID.x);
    int gy = int(gl_GlobalInvocationID.y);
    int gz = int(gl_GlobalInvocationID.z);

    if (gx >= p.w || gy >= p.h || gz >= p.c)
        return;

    afp flow_x = buffer_ld1(flow_blob_data, gy * p.w + gx);
    afp flow_y = buffer_ld1(flow_blob_data, p.flow_cstep + gy * p.w + gx);

    // §REVIEW-1104: 取樣座標改用 float 計算，避免 fp16 在大座標下損失小數精度
    float sample_x = float(gx) + float(flow_x);
    float sample_y = float(gy) + float(flow_y);

    afp v;
    {
        int x0 = int(floor(sample_x));
        int y0 = int(floor(sample_y));
        int x1 = x0 + 1;
        int y1 = y0 + 1;

        x0 = clamp(x0, 0, p.w - 1);
        y0 = clamp(y0, 0, p.h - 1);
        x1 = clamp(x1, 0, p.w - 1);
        y1 = clamp(y1, 0, p.h - 1);

        // §REVIEW-1104: 先以 float 計算小數權重再轉回 afp，保留雙線性插值精度
        afp alpha = afp(sample_x - float(x0));
        afp beta = afp(sample_y - float(y0));

        afp v0 = buffer_ld1(image_blob_data, gz * p.cstep + y0 * p.w + x0);
        afp v1 = buffer_ld1(image_blob_data, gz * p.cstep + y0 * p.w + x1);
        afp v2 = buffer_ld1(image_blob_data, gz * p.cstep + y1 * p.w + x0);
        afp v3 = buffer_ld1(image_blob_data, gz * p.cstep + y1 * p.w + x1);

        afp v4 = v0 * (afp(1.f) - alpha) + v1 * alpha;
        afp v5 = v2 * (afp(1.f) - alpha) + v3 * alpha;

        v = v4 * (afp(1.f) - beta) + v5 * beta;
    }

    const int gi = gz * p.cstep + gy * p.w + gx;

    buffer_st1(top_blob_data, gi, v);
}
)GLSL";

static const char kWarpPack4Comp[] = R"GLSL(
#version 450

#if NCNN_fp16_storage
#extension GL_EXT_shader_16bit_storage: require
#endif
#if NCNN_fp16_arithmetic
#extension GL_EXT_shader_explicit_arithmetic_types_float16: require
#endif

layout (binding = 0) readonly buffer image_blob { sfpvec4 image_blob_data[]; };
layout (binding = 1) readonly buffer flow_blob { sfp flow_blob_data[]; };
layout (binding = 2) writeonly buffer top_blob { sfpvec4 top_blob_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int c;
    int cstep;
    int flow_cstep;
} p;

void main()
{
    int gx = int(gl_GlobalInvocationID.x);
    int gy = int(gl_GlobalInvocationID.y);
    int gz = int(gl_GlobalInvocationID.z);

    if (gx >= p.w || gy >= p.h || gz >= p.c)
        return;

    afp flow_x = buffer_ld1(flow_blob_data, gy * p.w + gx);
    afp flow_y = buffer_ld1(flow_blob_data, p.flow_cstep + gy * p.w + gx);

    // §REVIEW-1104: 取樣座標改用 float 計算，避免 fp16 在大座標下損失小數精度
    float sample_x = float(gx) + float(flow_x);
    float sample_y = float(gy) + float(flow_y);

    afpvec4 v;
    {
        int x0 = int(floor(sample_x));
        int y0 = int(floor(sample_y));
        int x1 = x0 + 1;
        int y1 = y0 + 1;

        x0 = clamp(x0, 0, p.w - 1);
        y0 = clamp(y0, 0, p.h - 1);
        x1 = clamp(x1, 0, p.w - 1);
        y1 = clamp(y1, 0, p.h - 1);

        // §REVIEW-1104: 先以 float 計算小數權重再轉回 afp，保留雙線性插值精度
        afp alpha = afp(sample_x - float(x0));
        afp beta = afp(sample_y - float(y0));

        afpvec4 v0 = buffer_ld4(image_blob_data, gz * p.cstep + y0 * p.w + x0);
        afpvec4 v1 = buffer_ld4(image_blob_data, gz * p.cstep + y0 * p.w + x1);
        afpvec4 v2 = buffer_ld4(image_blob_data, gz * p.cstep + y1 * p.w + x0);
        afpvec4 v3 = buffer_ld4(image_blob_data, gz * p.cstep + y1 * p.w + x1);

        afpvec4 v4 = v0 * (afp(1.f) - alpha) + v1 * alpha;
        afpvec4 v5 = v2 * (afp(1.f) - alpha) + v3 * alpha;

        v = v4 * (afp(1.f) - beta) + v5 * beta;
    }

    const int gi = gz * p.cstep + gy * p.w + gx;

    buffer_st4(top_blob_data, gi, v);
}
)GLSL";

static const char kWarpPack8Comp[] = R"GLSL(
#version 450

#if NCNN_fp16_storage
#extension GL_EXT_shader_16bit_storage: require
struct sfpvec8 { f16vec4 abcd; f16vec4 efgh; };
#endif
#if NCNN_fp16_arithmetic
#extension GL_EXT_shader_explicit_arithmetic_types_float16: require
#endif

layout (binding = 0) readonly buffer image_blob { sfpvec8 image_blob_data[]; };
layout (binding = 1) readonly buffer flow_blob { sfp flow_blob_data[]; };
layout (binding = 2) writeonly buffer top_blob { sfpvec8 top_blob_data[]; };

layout (push_constant) uniform parameter
{
    int w;
    int h;
    int c;
    int cstep;
    int flow_cstep;
} p;

void main()
{
    int gx = int(gl_GlobalInvocationID.x);
    int gy = int(gl_GlobalInvocationID.y);
    int gz = int(gl_GlobalInvocationID.z);

    if (gx >= p.w || gy >= p.h || gz >= p.c)
        return;

    afp flow_x = buffer_ld1(flow_blob_data, gy * p.w + gx);
    afp flow_y = buffer_ld1(flow_blob_data, p.flow_cstep + gy * p.w + gx);

    // §REVIEW-1104: 取樣座標改用 float 計算，避免 fp16 在大座標下損失小數精度
    float sample_x = float(gx) + float(flow_x);
    float sample_y = float(gy) + float(flow_y);

    afpvec8 v;
    {
        int x0 = int(floor(sample_x));
        int y0 = int(floor(sample_y));
        int x1 = x0 + 1;
        int y1 = y0 + 1;

        x0 = clamp(x0, 0, p.w - 1);
        y0 = clamp(y0, 0, p.h - 1);
        x1 = clamp(x1, 0, p.w - 1);
        y1 = clamp(y1, 0, p.h - 1);

        // §REVIEW-1104: 先以 float 計算小數權重再轉回 afp，保留雙線性插值精度
        afp alpha = afp(sample_x - float(x0));
        afp beta = afp(sample_y - float(y0));

        afpvec8 v0 = buffer_ld8(image_blob_data, gz * p.cstep + y0 * p.w + x0);
        afpvec8 v1 = buffer_ld8(image_blob_data, gz * p.cstep + y0 * p.w + x1);
        afpvec8 v2 = buffer_ld8(image_blob_data, gz * p.cstep + y1 * p.w + x0);
        afpvec8 v3 = buffer_ld8(image_blob_data, gz * p.cstep + y1 * p.w + x1);

        afpvec8 v4;
        afpvec8 v5;

        v4[0] = v0[0] * (afp(1.f) - alpha) + v1[0] * alpha;
        v4[1] = v0[1] * (afp(1.f) - alpha) + v1[1] * alpha;
        v5[0] = v2[0] * (afp(1.f) - alpha) + v3[0] * alpha;
        v5[1] = v2[1] * (afp(1.f) - alpha) + v3[1] * alpha;

        v[0] = v4[0] * (afp(1.f) - beta) + v5[0] * beta;
        v[1] = v4[1] * (afp(1.f) - beta) + v5[1] * beta;
    }

    const int gi = gz * p.cstep + gy * p.w + gx;

    buffer_st8(top_blob_data, gi, v);
}
)GLSL";

// §REVIEW-1215 R061：SPIR-V 快取鍵要含影響 compile_spirv_module 前處理的 Option，
// 同一行程內不同 Net 用不同 fp16/packing 設定時才不會拿到別組 Option 編出的 SPIR-V。
int rifeWarpOptionKey(const ncnn::Option& opt)
{
    int key = 0;
    if (opt.use_fp16_packed) key |= 1;
    if (opt.use_fp16_storage) key |= 2;
    if (opt.use_fp16_arithmetic) key |= 4;
    if (opt.use_int8_storage) key |= 8;
    if (opt.use_int8_arithmetic) key |= 16;
    if (opt.use_packing_layout) key |= 32;
    if (opt.use_shader_pack8) key |= 64;
    return key;
}

} // namespace

namespace viple {

RifeWarp::RifeWarp()
{
    support_vulkan = true;
}

int RifeWarp::create_pipeline(const ncnn::Option& opt)
{
    if (!vkdev) return 0;

    std::vector<vk_specialization_type> specializations(0);
    const int optKey = rifeWarpOptionKey(opt);

    // pack1
    {
        static std::vector<uint32_t> spirv;
        static int cachedKey = -1;
        static std::mutex lock;
        std::lock_guard<std::mutex> guard(lock);
        if (cachedKey != optKey || spirv.empty()) {
            std::vector<uint32_t> compiled;
            int rc = compile_spirv_module(kWarpComp, sizeof(kWarpComp) - 1, opt, compiled);
            // §REVIEW-1215 R061：SPIR-V 編譯失敗要回報錯誤，不能拿空資料建立無效 pipeline。
            if (rc != 0 || compiled.empty()) return -1;
            spirv.swap(compiled);
            cachedKey = optKey;
        }
        Pipeline* pipeline = new Pipeline(vkdev);
        pipeline->set_optimal_local_size_xyz();
        int rc = pipeline->create(spirv.data(), spirv.size() * 4, specializations);
        if (rc != 0) {
            delete pipeline;
            return -1;
        }
        pipeline_warp = pipeline;
    }

    // pack4
    {
        static std::vector<uint32_t> spirv;
        static int cachedKey = -1;
        static std::mutex lock;
        std::lock_guard<std::mutex> guard(lock);
        if (cachedKey != optKey || spirv.empty()) {
            std::vector<uint32_t> compiled;
            int rc = compile_spirv_module(kWarpPack4Comp, sizeof(kWarpPack4Comp) - 1, opt, compiled);
            // §REVIEW-1215 R061：SPIR-V 編譯失敗要回報錯誤，不能拿空資料建立無效 pipeline。
            if (rc != 0 || compiled.empty()) {
                destroy_pipeline(opt);
                return -1;
            }
            spirv.swap(compiled);
            cachedKey = optKey;
        }
        Pipeline* pipeline = new Pipeline(vkdev);
        pipeline->set_optimal_local_size_xyz();
        int rc = pipeline->create(spirv.data(), spirv.size() * 4, specializations);
        if (rc != 0) {
            delete pipeline;
            destroy_pipeline(opt);
            return -1;
        }
        pipeline_warp_pack4 = pipeline;
    }

    // pack8 — restored in v1.3.20 after switching to ncnn 20220729
    // built from source (pre-cooperative_matrix era, has the legacy
    // pack8 macro injection + use_shader_pack8 toggle).  This is the
    // Tensor-Core fast path on RTX 30/40 — RIFE 4.25-lite drops from
    // ~99 ms (pack4-only) to ~45 ms (pack8) on RTX 3060 Laptop.
    if (opt.use_shader_pack8) {
        static std::vector<uint32_t> spirv;
        static int cachedKey = -1;
        static std::mutex lock;
        std::lock_guard<std::mutex> guard(lock);
        if (cachedKey != optKey || spirv.empty()) {
            std::vector<uint32_t> compiled;
            int rc = compile_spirv_module(kWarpPack8Comp, sizeof(kWarpPack8Comp) - 1, opt, compiled);
            // §REVIEW-1215 R061：SPIR-V 編譯失敗要回報錯誤，不能拿空資料建立無效 pipeline。
            if (rc != 0 || compiled.empty()) {
                destroy_pipeline(opt);
                return -1;
            }
            spirv.swap(compiled);
            cachedKey = optKey;
        }
        Pipeline* pipeline = new Pipeline(vkdev);
        pipeline->set_optimal_local_size_xyz();
        int rc = pipeline->create(spirv.data(), spirv.size() * 4, specializations);
        if (rc != 0) {
            delete pipeline;
            destroy_pipeline(opt);
            return -1;
        }
        pipeline_warp_pack8 = pipeline;
    }

    return 0;
}

int RifeWarp::destroy_pipeline(const ncnn::Option& /*opt*/)
{
    delete pipeline_warp;       pipeline_warp       = nullptr;
    delete pipeline_warp_pack4; pipeline_warp_pack4 = nullptr;
    delete pipeline_warp_pack8; pipeline_warp_pack8 = nullptr;
    return 0;
}

int RifeWarp::forward(const std::vector<Mat>& bottom_blobs,
                      std::vector<Mat>& top_blobs,
                      const ncnn::Option& opt) const
{
    // CPU fallback — only fires when the user disables Vulkan in
    // ncnn::Option (we never do, but ncnn calls forward() on cleanup
    // paths sometimes).  Plain bilinear sample, no SIMD.
    const Mat& image_blob = bottom_blobs[0];
    const Mat& flow_blob  = bottom_blobs[1];

    const int w = image_blob.w;
    const int h = image_blob.h;
    const int channels = image_blob.c;

    Mat& top_blob = top_blobs[0];
    top_blob.create(w, h, channels);
    if (top_blob.empty()) return -100;

    #pragma omp parallel for num_threads(opt.num_threads)
    for (int q = 0; q < channels; q++) {
        float* outptr = top_blob.channel(q);
        const Mat image = image_blob.channel(q);
        const float* fxptr = flow_blob.channel(0);
        const float* fyptr = flow_blob.channel(1);
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                const float sample_x = x + fxptr[0];
                const float sample_y = y + fyptr[0];
                int x0 = static_cast<int>(std::floor(sample_x));
                int y0 = static_cast<int>(std::floor(sample_y));
                int x1 = x0 + 1, y1 = y0 + 1;
                x0 = std::min(std::max(x0, 0), w - 1);
                y0 = std::min(std::max(y0, 0), h - 1);
                x1 = std::min(std::max(x1, 0), w - 1);
                y1 = std::min(std::max(y1, 0), h - 1);
                const float alpha = sample_x - x0;
                const float beta  = sample_y - y0;
                const float v0 = image.row(y0)[x0];
                const float v1 = image.row(y0)[x1];
                const float v2 = image.row(y1)[x0];
                const float v3 = image.row(y1)[x1];
                const float v4 = v0 * (1.f - alpha) + v1 * alpha;
                const float v5 = v2 * (1.f - alpha) + v3 * alpha;
                outptr[0] = v4 * (1.f - beta) + v5 * beta;
                outptr += 1;
                fxptr += 1;
                fyptr += 1;
            }
        }
    }
    return 0;
}

int RifeWarp::forward(const std::vector<VkMat>& bottom_blobs,
                      std::vector<VkMat>& top_blobs,
                      VkCompute& cmd,
                      const ncnn::Option& opt) const
{
    const VkMat& image_blob = bottom_blobs[0];
    const VkMat& flow_blob  = bottom_blobs[1];

    const int w = image_blob.w;
    const int h = image_blob.h;
    const int channels = image_blob.c;
    const size_t elemsize = image_blob.elemsize;
    const int elempack = image_blob.elempack;

    VkMat& top_blob = top_blobs[0];
    top_blob.create(w, h, channels, elemsize, elempack, opt.blob_vkallocator);
    if (top_blob.empty()) return -100;

    std::vector<VkMat> bindings(3);
    bindings[0] = image_blob;
    bindings[1] = flow_blob;
    bindings[2] = top_blob;

    // §REVIEW-1104（使用者決策 B）：flownet 會把高度補到 128 的倍數（1080→1152），flow 的 channel stride 比影像大；
    // 原本 flow_y 用影像的 cstep 去讀，1080p 前 72 列讀到 flow_x、其後每列錯位 72 列，垂直動向全錯。另外傳 flow 自己的 cstep
    std::vector<vk_constant_type> constants(5);
    constants[0].i = top_blob.w;
    constants[1].i = top_blob.h;
    constants[2].i = top_blob.c;
    constants[3].i = top_blob.cstep;
    constants[4].i = static_cast<int>(flow_blob.cstep);

    // §REVIEW-1215 R061：各 elempack 的分支都要用對應 pipeline，並在 null 時回傳錯誤；
    // 原本 pack8 缺 pipeline 會默默退到 pack1 shader，把向量資料當單通道讀。
    if (elempack == 8) {
        if (!pipeline_warp_pack8) return -1;
        cmd.record_pipeline(pipeline_warp_pack8, bindings, constants, top_blob);
    } else if (elempack == 4) {
        if (!pipeline_warp_pack4) return -1;
        cmd.record_pipeline(pipeline_warp_pack4, bindings, constants, top_blob);
    } else {
        if (!pipeline_warp) return -1;
        cmd.record_pipeline(pipeline_warp, bindings, constants, top_blob);
    }

    return 0;
}

ncnn::Layer* createRifeWarp(void* /*userdata*/)
{
    return new RifeWarp();
}

void destroyRifeWarp(ncnn::Layer* layer, void* /*userdata*/)
{
    delete layer;
}

} // namespace viple

#endif // VIPLESTREAM_HAVE_NCNN
