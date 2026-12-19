// VipleStream §J.3.e.X — hand-rolled RIFE Vulkan: param parser + scaffold.
//
// See header for full plan.  This translation unit only implements the
// .param parser + smoke entry point.  No GPU work yet.

#include "rife_native_vk.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QTextStream>
#include <SDL.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
// Windows.h (pulled in transitively by vulkan.h on Win32) defines min/max
// macros that break std::max / std::numeric_limits<>::max() in this TU.
#ifdef _WIN32
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#endif
#include <vulkan/vulkan.h>
#include <ncnn/gpu.h>
#include <ncnn/net.h>
#include <ncnn/mat.h>
#include "ncnn_rife_warp.h"
#ifndef _WIN32
#  include <dlfcn.h>
#endif

namespace viple::rife_native_vk {

const char* opKindName(OpKind k) {
    switch (k) {
        case OpKind::Input:         return "Input";
        case OpKind::MemoryData:    return "MemoryData";
        case OpKind::Split:         return "Split";
        case OpKind::Convolution:   return "Convolution";
        case OpKind::Deconvolution: return "Deconvolution";
        case OpKind::BinaryOp:      return "BinaryOp";
        case OpKind::ReLU:          return "ReLU";
        case OpKind::Crop:          return "Crop";
        case OpKind::Concat:        return "Concat";
        case OpKind::Interp:        return "Interp";
        case OpKind::PixelShuffle:  return "PixelShuffle";
        case OpKind::Sigmoid:       return "Sigmoid";
        case OpKind::Eltwise:       return "Eltwise";
        case OpKind::RifeWarp:      return "rife.Warp";
        default:                    return "Unknown";
    }
}

static OpKind parseOpKind(const QString& s) {
    if (s == "Input")         return OpKind::Input;
    if (s == "MemoryData")    return OpKind::MemoryData;
    if (s == "Split")         return OpKind::Split;
    if (s == "Convolution")   return OpKind::Convolution;
    if (s == "Deconvolution") return OpKind::Deconvolution;
    if (s == "BinaryOp")      return OpKind::BinaryOp;
    if (s == "ReLU")          return OpKind::ReLU;
    if (s == "Crop")          return OpKind::Crop;
    if (s == "Concat")        return OpKind::Concat;
    if (s == "Interp")        return OpKind::Interp;
    if (s == "PixelShuffle")  return OpKind::PixelShuffle;
    if (s == "Sigmoid")       return OpKind::Sigmoid;
    if (s == "Eltwise")       return OpKind::Eltwise;
    if (s == "rife.Warp")     return OpKind::RifeWarp;
    return OpKind::Unknown;
}

// Parse a single param token of the form "id=value" or "-23xxx=count,v1,v2,..."
// into the out map.  Returns true on success.
static bool parseParamToken(const QString& tok, std::unordered_map<int, ParamValue>& out) {
    int eq = tok.indexOf('=');
    if (eq <= 0) return false;
    bool ok = false;
    int id = tok.left(eq).toInt(&ok);
    if (!ok) return false;
    QString rhs = tok.mid(eq + 1);
    ParamValue pv;
    // Negative ids in the -23300..-23399 range mean "array of N values":
    // first element is the count, remaining are the values.  ncnn's
    // convention; see e.g. Crop's -23309 / -23310 / -23311.
    if (id <= -23300 && id >= -23399) {
        QStringList parts = rhs.split(',', Qt::SkipEmptyParts);
        if (parts.isEmpty()) return false;
        // Heuristic: try int first; if any element looks like float
        // (has '.' or 'e') treat the whole array as float.
        bool hasFloat = false;
        for (const QString& p : parts) {
            if (p.contains('.') || p.contains('e') || p.contains('E')) {
                hasFloat = true; break;
            }
        }
        if (hasFloat) {
            pv.kind = ParamValue::FloatArray;
            for (int j = 1; j < parts.size(); ++j) {
                pv.fa.push_back(parts[j].toDouble());
            }
        } else {
            pv.kind = ParamValue::IntArray;
            for (int j = 1; j < parts.size(); ++j) {
                pv.ia.push_back(parts[j].toLongLong());
            }
        }
    } else if (rhs.contains('.') || rhs.contains('e') || rhs.contains('E')) {
        pv.kind = ParamValue::Float;
        pv.f    = rhs.toDouble();
    } else {
        pv.kind = ParamValue::Int;
        pv.i    = rhs.toLongLong();
    }
    out[id] = pv;
    return true;
}

// ---- Common layer / param helpers (used by Phase 3+/4*/4g) ----

// Lookup a layer by exact name in the parsed model.  Returns nullptr
// if absent.
static const Layer* findLayerByName(const Model& m, const QString& name) {
    for (const auto& L : m.layers) {
        if (L.name == name) return &L;
    }
    return nullptr;
}

// Read an int param with default if absent.
static int paramInt(const Layer& L, int id, int def) {
    auto it = L.params.find(id);
    if (it == L.params.end()) return def;
    return (int)it->second.i;
}

// Read the LeakyReLU slope from activation_params (-23310 array) when
// activation_type == 2.  Returns 0.0f when no LeakyReLU.
static float leakyReluSlopeOf(const Layer& L) {
    int actType = paramInt(L, 9, 0);
    if (actType != 2) return 0.0f;
    auto it = L.params.find(-23310);
    if (it == L.params.end()) return 0.0f;
    if (it->second.fa.empty()) return 0.0f;
    return (float)it->second.fa[0];
}

bool parseParam(const QString& path, Model& out) {
    out = {};
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] parseParam: cannot open %s",
                     qUtf8Printable(path));
        return false;
    }
    QTextStream ts(&f);
    QString line;

    // Line 1: magic
    line = ts.readLine().trimmed();
    out.magic = line.toInt();
    if (out.magic != 7767517) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] parseParam: bad magic %d (expected 7767517)",
                     out.magic);
        return false;
    }

    // Line 2: layer_count blob_count
    line = ts.readLine().trimmed();
    QStringList hdr = line.split(' ', Qt::SkipEmptyParts);
    if (hdr.size() != 2) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] parseParam: bad header line: %s",
                     qUtf8Printable(line));
        return false;
    }
    out.layerCount = hdr[0].toInt();
    out.blobCount  = hdr[1].toInt();
    // §REVIEW-1215 R064：驗證檔頭數量範圍，避免負數轉成巨大 size_t 或極大值造成
    // reserve 大量配置（length_error／bad_alloc）。
    if (out.layerCount < 0 || out.layerCount > 100000 || out.blobCount < 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] parseParam: invalid header counts layers=%d blobs=%d",
                     out.layerCount, out.blobCount);
        return false;
    }
    out.layers.reserve(out.layerCount);

    // Layer rows
    int unknownOpCount = 0;
    while (!ts.atEnd()) {
        line = ts.readLine().trimmed();
        if (line.isEmpty()) continue;

        QStringList toks = line.split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
        if (toks.size() < 4) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] parseParam: short line, skip: %s",
                        qUtf8Printable(line));
            continue;
        }
        Layer L;
        L.opType        = toks[0];
        L.name          = toks[1];
        int inCount     = toks[2].toInt();
        int outCount    = toks[3].toInt();
        // §REVIEW-1215 R064：負的 inCount/outCount 會讓截斷檢查失效而留下缺少
        // input/output 的 layer；也避免 4+inCount+outCount 整數溢位。
        if (inCount < 0 || outCount < 0
            || (long long)toks.size() < 4LL + (long long)inCount + (long long)outCount) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] parseParam: truncated layer %s",
                        qUtf8Printable(L.name));
            continue;
        }
        for (int j = 0; j < inCount; ++j)  L.inputs  << toks[4 + j];
        for (int j = 0; j < outCount; ++j) L.outputs << toks[4 + inCount + j];
        // Remaining tokens are param_id=value pairs.
        for (int j = 4 + inCount + outCount; j < toks.size(); ++j) {
            parseParamToken(toks[j], L.params);
        }
        L.kind = parseOpKind(L.opType);
        if (L.kind == OpKind::Unknown) unknownOpCount++;
        out.opCounts[L.kind]++;
        out.layers.push_back(std::move(L));
    }

    if (unknownOpCount > 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] parseParam: %d layers had unrecognised op type "
                    "(graph executor will fail on these later)", unknownOpCount);
    }
    if ((int)out.layers.size() != out.layerCount) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] parseParam: parsed %zu layers but header says %d",
                    out.layers.size(), out.layerCount);
    }

    // §J.3.e.X Path β.9 Phase 2 (v1.4.42) — analyze timestep (in2)
    // dependency to find the front-end/back-end split point.  Runs once
    // per model load; results stored in Layer.dependsOnT and
    // Model.timestepDepLayerStart / Model.frontEndCacheBlobs.
    //
    // Algorithm:
    //   1. Forward sweep marking blobs that transitively depend on "in2".
    //      Seed set = {"in2"}.  For each non-input layer in declaration
    //      order, if any input is in the t-dep blob set → mark layer
    //      dependsOnT=true and add ALL its outputs to the t-dep blob set.
    //   2. Boundary = first layer with dependsOnT==true.
    //   3. Live-set (frontEndCacheBlobs) = blobs whose last front-end
    //      write is later read by a back-end layer.  Track lastWrite[blob]
    //      while iterating front-end; then scan back-end inputs.
    //
    // Note: in a fused pipeline (Conv→Mul fold marks isFusedAway), the
    // fused-away BinOp's output blob is still produced by its preceding
    // Conv (via fuseMulOverrideOutput), so liveness for that blob is
    // still correct — we treat the Conv as also writing the BinOp's
    // output.  analyzeFuseableConvBinOps() runs AFTER parseParam in
    // RifeNativeExecutor::initialize, so this analysis sees the
    // pre-fusion graph.  That's fine: the dep graph is identical pre
    // and post fusion (fusion only changes how the data is computed,
    // not which blobs depend on which).
    {
        std::unordered_set<QString> tDepBlobs = { QStringLiteral("in2") };
        std::unordered_map<QString, int> lastFrontEndWrite; // blob → layer idx
        int firstTLayer = -1;

        for (size_t i = 0; i < out.layers.size(); ++i) {
            Layer& L = out.layers[i];
            // Input/MemoryData layers don't read inputs — skip the read
            // check but still record their outputs as writes.  (Input
            // "in2" needs to be seeded into tDepBlobs from the start,
            // which we did above with the explicit insert.)
            bool readsTDep = false;
            if (L.kind != OpKind::Input && L.kind != OpKind::MemoryData) {
                for (const QString& in : L.inputs) {
                    if (tDepBlobs.count(in)) { readsTDep = true; break; }
                }
            }
            if (readsTDep) {
                L.dependsOnT = true;
                for (const QString& outName : L.outputs) {
                    tDepBlobs.insert(outName);
                }
                if (firstTLayer < 0) firstTLayer = (int)i;
            } else {
                // Front-end layer — track its writes for live-set analysis
                for (const QString& outName : L.outputs) {
                    lastFrontEndWrite[outName] = (int)i;
                }
            }
        }

        out.timestepDepLayerStart = firstTLayer;

        // Live-set: any blob that has a front-end last-write AND is read
        // by some back-end layer.
        std::unordered_set<QString> aliveAtBoundary;
        if (firstTLayer >= 0) {
            for (size_t i = (size_t)firstTLayer; i < out.layers.size(); ++i) {
                const Layer& L = out.layers[i];
                for (const QString& in : L.inputs) {
                    if (lastFrontEndWrite.count(in)) {
                        aliveAtBoundary.insert(in);
                    }
                }
            }
        }
        out.frontEndCacheBlobs.assign(aliveAtBoundary.begin(), aliveAtBoundary.end());
        std::sort(out.frontEndCacheBlobs.begin(), out.frontEndCacheBlobs.end());

        int tDepLayerCount = 0;
        for (const Layer& L : out.layers) if (L.dependsOnT) ++tDepLayerCount;

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] β.9 Phase 2 t-dep analysis: split@%d/%zu "
            "(front-end %d layers, back-end %d layers); "
            "live-set %zu blobs cross boundary",
            out.timestepDepLayerStart, out.layers.size(),
            out.timestepDepLayerStart < 0 ? (int)out.layers.size() : out.timestepDepLayerStart,
            tDepLayerCount,
            out.frontEndCacheBlobs.size());
    }

    return true;
}

// §J.3.e.X Phase 3b.1 — Conv2D 3×3 GLSL compute shader.
//
// Generic enough to handle any kernelW/kernelH (no compile-time
// specialisation yet).  Dispatch covers N output channels in z-dim,
// outH/8 in y-dim, outW/8 in x-dim.  Each thread reads (kernelH ×
// kernelW × inC) input pixels and accumulates to one output pixel.
//
// Trade-offs accepted for Phase 3b.1 (will revisit as we profile):
//   • No tiling / shared-memory cache — input read directly from
//     storage buffer with O(kernel² × inC) reads per output thread.
//     For 3×3 conv with inC=3 that's 27 reads (cheap); for inC=192
//     residual block it's 1728 reads (potentially memory-bound).
//   • No fp16 weight in shader yet — host pre-unpacks fp16→fp32 into
//     the weight buffer.  Saves shader complexity at cost of 2× weight
//     buffer memory.  fp16 in-shader is a Phase 3c optimisation.
//   • Bounds-check at every load (instead of separate edge / interior
//     dispatches).  Branchy but trivial cost on modern GPUs.
//
// Shader string is checked in here for source review; ncnn's
// compile_spirv_module turns it into SPIR-V at runtime.  Future phase
// will switch to glslangValidator at build time + embedded SPIR-V to
// cut the runtime ncnn dependency.

// §J.3.e.Y 5Y (v1.4.60) — BLOB_T / BLOB_R / BLOB_W macro injection
// helper.  All 11 RIFE shaders below use these macros for their *blob*
// SSBO bindings (intermediate activations) so we can switch blob storage
// between fp32 and fp16 at pipeline-build time without source duplication.
// Weight / bias / per-channel beta buffers stay fp32 (or fp16 for weight
// which is already fp16 in SSBO via the §J.3.e.Y 4Y.1 weight-pack path).
//
// fp32 substitution (default in v1.4.60 — bit-identical fallback):
//   BLOB_T     -> float
//   BLOB_R(x)  -> (x)            // identity load
//   BLOB_W(x)  -> (x)            // identity store
//
// fp16 substitution (v1.4.61 will wire env gate + Model::useFp16Blob):
//   BLOB_T     -> float16_t      // requires GL_EXT_shader_16bit_storage
//   BLOB_R(x)  -> float(x)       // upcast on load (arithmetic stays fp32)
//   BLOB_W(x)  -> float16_t(x)   // downcast on store
//
// Injection happens immediately after the `#version` line.  The fp16
// branch also injects `#extension GL_EXT_shader_16bit_storage` +
// `GL_EXT_shader_explicit_arithmetic_types_float16` so each shader
// doesn't need to declare them itself (some shaders already do — duplicate
// `#extension` directives are harmless per GLSL spec §3.3).
std::string applyBlobMacros(const char* src, bool useFp16Blob)
{
    std::string s(src);
    // §J.3.e.Y 5Y v1.4.64 — find `#version` directive then the newline
    // that ends that line, insert macros AFTER.  v1.4.60..v1.4.63 used
    // `s.find('\n')` which returned position 0 because R-string sources
    // start with a leading `\n` before `#version` — the macro block then
    // landed BEFORE `#version`, violating GLSL spec § 3.3 (#version must
    // be the first non-comment / non-whitespace directive) and rejecting
    // every RIFE shader at glslang compile time.  Effect: RIFE β path
    // silently disabled in v1.4.60..v1.4.63 — block-match fallback ran
    // instead.  Fix is the entire fp16 / Phase 2B perf gain story.
    size_t verStart = s.find("#version");
    if (verStart == std::string::npos) return s;
    size_t verEnd = s.find('\n', verStart);
    if (verEnd == std::string::npos) return s;
    verEnd += 1;  // insert AFTER the newline ending the #version line
    const char* fp32Block =
        "#define BLOB_T  float\n"
        "#define BLOB_R(x) (x)\n"
        "#define BLOB_W(x) (x)\n";
    const char* fp16Block =
        "#extension GL_EXT_shader_16bit_storage              : require\n"
        "#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require\n"
        "#define BLOB_T  float16_t\n"
        "#define BLOB_R(x) float(x)\n"
        "#define BLOB_W(x) float16_t(x)\n";
    s.insert(verEnd, useFp16Blob ? fp16Block : fp32Block);
    return s;
}

// §J.3.e.Y 5Y v1.4.61 — process-wide env-gate cache.  Pattern mirrors
// kCoopMatEnabled (function-scope statics in dispatchConvolution etc.):
// read VIPLE_RIFE_VK_FP16 once, cache in static.  All call sites
// (applyBlobMacros at shader compile time, blob alloc, boundary
// dispatch) read the same value, guaranteed consistent within a process.
//
// v1.4.65 — default flipped BACK to OFF after v1.4.64 hotfix surfaced
// real fp16 behaviour on RTX 3060 Laptop + RIFE-v4.25-lite:
//   • cmpCmd went 11ms (fp32 baseline v1.4.59) → 21-37ms (fp16 active).
//     fp16 SSBO storage + fp32 arithmetic forces driver pack/unpack on
//     every load/store; RIFE inference is compute-bound, not
//     bandwidth-bound, so no gain materialised — pure overhead.
//   • Visual output severely distorted — same precision regression that
//     killed §J.3.e.Y 4Y.6 coopmat (70× SSIM loss noted in memory).
//     RIFE activations carry wider dynamic range than fp16 can hold.
//
// Infrastructure (markers + applyBlobMacros + boundary shaders + blob
// alloc gate + runInferenceGpuFlow dispatch) all retained for future
// experimentation (e.g. RIFE-S or simpler model).  env=1 explicit
// opt-in re-enables the path.  env=0 or unset → fp32 path bit-identical
// to v1.4.59 (modulo the always-inert v1.4.60 macro-expansion pass).
static bool isFp16BlobEnabled() {
    static const bool kEnabled = []{
        const char* s = std::getenv("VIPLE_RIFE_VK_FP16");
        // explicit non-"0" non-empty string → ON; unset/empty/"0" → OFF.
        return (s != nullptr && s[0] != '\0' && s[0] != '0');
    }();
    return kEnabled;
}

// §J.3.e.Y 5Y v1.4.61 — IEEE 754 binary32 → binary16 conversion for the
// in2 timestep memcpy in runInferenceGpuFlow.  Simple branch-based impl
// (only invoked once per inference at fp16 mode; no hot path).  Returns
// 16-bit pattern in uint16_t for byte-exact memcpy into mapped fp16 SSBO.
static uint16_t fp32ToFp16(float f) {
    uint32_t x;
    std::memcpy(&x, &f, sizeof(x));
    uint16_t sign     = (uint16_t)((x >> 31) & 0x1);
    int32_t  expBits  = (int32_t)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mantissa = (x >> 13) & 0x3FF;
    if (expBits <= 0) {
        return (uint16_t)(sign << 15);                       // underflow → ±0
    }
    if (expBits >= 31) {
        return (uint16_t)((sign << 15) | (0x1F << 10));      // overflow → ±inf
    }
    return (uint16_t)((sign << 15) | (uint32_t(expBits) << 10) | mantissa);
}

static const char* kConv2DShaderGlsl = R"GLSL(
#version 450
#extension GL_EXT_shader_16bit_storage              : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly buffer InputBuf  { BLOB_T    in_buf[];  };
layout(set = 0, binding = 1) readonly buffer WeightBuf { float16_t w_buf[];   };
layout(set = 0, binding = 2) readonly buffer BiasBuf   { float     bias_buf[]; };
layout(set = 0, binding = 3) writeonly buffer OutputBuf { BLOB_T   out_buf[]; };
// §J.3.e.Y 4Y.7 C.1 — beta_buf[c] = per-channel scale.  When
// hasFusedBeta != 0, epilogue multiplies acc by beta_buf[n] before
// storing.  Caller passes an arbitrary placeholder buffer when
// hasFusedBeta == 0 (binding still required by descriptor set layout).
// §REVIEW-1215 SV-R064：beta 來自 blob（MemoryData），fp16 blob 模式是 2 bytes/元素，宣告要跟著 BLOB_T
layout(set = 0, binding = 4) readonly buffer BetaBuf   { BLOB_T    beta_buf[]; };
// §J.3.e.Y 4Y.7 C.5 — residual_buf for Conv → BinOp(Add) → Act triple fusion.
// Caller passes placeholder when hasFusedAdd == 0; shader only reads when nonzero.
layout(set = 0, binding = 5) readonly buffer ResidualBuf { BLOB_T   residual_buf[]; };

layout(push_constant) uniform PC {
    ivec4 inDims;     // (inW, inH, inC, hasBias)
    ivec4 outDims;    // (outW, outH, outChan, _pad)
    ivec4 conv;       // (kernelW, kernelH, stride, pad)
    float leakyReluSlope;     // built-in LeakyReLU inside Conv (per .param activation_type)
    int   hasFusedBeta;       // §J.3.e.Y 4Y.7 C.1 — 0 = no, 1 = mul by beta_buf[n]
    int   hasFusedAdd;        // §J.3.e.Y 4Y.7 C.5 — 0 = no, 1 = add residual_buf[idx]
    int   fuseConvActKind;    // §J.3.e.Y 4Y.7 C.5 — 0 = none, 1 = ReLU/LeakyReLU, 2 = Sigmoid
    float fuseConvActSlope;   // §J.3.e.Y 4Y.7 C.5 — outer activation slope
} pc;

void main() {
    int ox = int(gl_GlobalInvocationID.x);
    int oy = int(gl_GlobalInvocationID.y);
    int n  = int(gl_GlobalInvocationID.z);
    if (ox >= pc.outDims.x || oy >= pc.outDims.y || n >= pc.outDims.z) {
        return;
    }
    int inW   = pc.inDims.x;
    int inH   = pc.inDims.y;
    int inC   = pc.inDims.z;
    int hasB  = pc.inDims.w;
    int outW  = pc.outDims.x;
    int outH  = pc.outDims.y;
    int outN  = pc.outDims.z;
    int kW    = pc.conv.x;
    int kH    = pc.conv.y;
    int stride = pc.conv.z;
    int pad   = pc.conv.w;

    float acc = (hasB != 0) ? bias_buf[n] : 0.0;

    // weight indexed [n, c, ky, kx] in NCHW layout; flatten to
    // ((n * inC + c) * kH + ky) * kW + kx.
    int wRowStride = kW;
    int wPlaneStride = kH * kW;
    int wChanStride = inC * wPlaneStride;

    for (int c = 0; c < inC; ++c) {
        int wChanBase = n * wChanStride + c * wPlaneStride;
        int inChanBase = c * inH * inW;
        for (int ky = 0; ky < kH; ++ky) {
            int iy = oy * stride + ky - pad;
            if (iy < 0 || iy >= inH) continue;
            for (int kx = 0; kx < kW; ++kx) {
                int ix = ox * stride + kx - pad;
                if (ix < 0 || ix >= inW) continue;
                float wv = float(w_buf[wChanBase + ky * wRowStride + kx]);
                float iv = BLOB_R(in_buf[inChanBase + iy * inW + ix]);
                acc += wv * iv;
            }
        }
    }

    if (pc.leakyReluSlope > 0.0 && acc < 0.0) {
        acc *= pc.leakyReluSlope;
    }
    // §J.3.e.Y 4Y.7 C.1 — fused Conv→Mul(per-channel beta) epilogue.
    if (pc.hasFusedBeta != 0) {
        acc *= BLOB_R(beta_buf[n]);
    }
    // §J.3.e.Y 4Y.7 C.5 — fused residual Add + outer Activation.
    if (pc.hasFusedAdd != 0) {
        acc += BLOB_R(residual_buf[(n * outH + oy) * outW + ox]);
    }
    if (pc.fuseConvActKind == 1) {
        acc = max(acc, pc.fuseConvActSlope * acc);
    }
    else if (pc.fuseConvActKind == 2) {
        acc = 1.0 / (1.0 + exp(-acc));
    }
    out_buf[(n * outH + oy) * outW + ox] = BLOB_W(acc);
}
)GLSL";

const char* getConv2DShaderGlsl() {
    return kConv2DShaderGlsl;
}

// ============================================================================
// §J.3.e.Y 4Y.4 — tiled shared-memory Conv2D for k=3 stride=1 pad=1
// dilation=1 (the case for 44 of 56 conv layers in flownet).
//
// 16×16 output pixels per workgroup, 256 threads.  Per input channel,
// the workgroup cooperatively loads an 18×18 input tile into shared
// memory (each thread loads ~2 values), then each thread reads its
// own 3×3 window from the tile + 9 weights from global → 9 MAC.
// Channel loop iterates over inC.
//
// Memory traffic vs the generic kConv2DShader:
//   generic: each of 256 threads reads 9 inputs from global = 256*9 =
//            2304 input loads per channel per workgroup.
//   tiled:   workgroup loads 324 inputs from global per channel.
//   reduction: 7.1× fewer input loads.  Weight reads same (256*9 still
//   hit L1 cache; not worth shared-memorying for our small kernels).
//
// Bias buffer required even when hasBias=0 (binding 2); caller hands a
// placeholder buffer in that case (existing convention from
// dispatchConvolution).
// ============================================================================

static const char* kConv2D_3x3_s1_ShaderGlsl = R"GLSL(
#version 450
#extension GL_EXT_shader_16bit_storage              : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require

#define TILE_W       16
#define TILE_H       16
#define HALO         1
#define IN_TILE_W    18
#define IN_TILE_H    18
#define IN_TILE_SIZE 324

layout(local_size_x = TILE_W, local_size_y = TILE_H, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly  buffer InputBuf  { BLOB_T    in_buf[];  };
layout(set = 0, binding = 1) readonly  buffer WeightBuf { float16_t w_buf[];   };
layout(set = 0, binding = 2) readonly  buffer BiasBuf   { float     bias_buf[]; };
layout(set = 0, binding = 3) writeonly buffer OutputBuf { BLOB_T    out_buf[]; };
// §J.3.e.Y 4Y.7 C.1 — beta_buf binding for Conv→Mul fusion (see Conv2D shader).
layout(set = 0, binding = 4) readonly  buffer BetaBuf   { BLOB_T    beta_buf[]; };  // §REVIEW-1215 SV-R064：同 Conv2D
// §J.3.e.Y 4Y.7 C.5 — residual_buf binding for Conv → BinOp(Add) → Act
// triple fusion.  Caller passes any placeholder buffer when hasFusedAdd == 0;
// shader only reads when hasFusedAdd != 0.
layout(set = 0, binding = 5) readonly  buffer ResidualBuf { BLOB_T  residual_buf[]; };

layout(push_constant) uniform PC {
    ivec4 inDims;     // (inW, inH, inC, hasBias)
    ivec4 outDims;    // (outW, outH, outChan, _pad)
    ivec4 conv;       // unused for this specialised shader, kept for layout compat
    float leakyReluSlope;     // built-in LeakyReLU inside Conv (per .param activation_type)
    int   hasFusedBeta;       // §J.3.e.Y 4Y.7 C.1 — 0 = no fusion, 1 = mul by beta_buf[n]
    int   hasFusedAdd;        // §J.3.e.Y 4Y.7 C.5 — 0 = no, 1 = add residual_buf[idx]
    int   fuseConvActKind;    // §J.3.e.Y 4Y.7 C.5 — 0 = none, 1 = ReLU/LeakyReLU, 2 = Sigmoid
    float fuseConvActSlope;   // §J.3.e.Y 4Y.7 C.5 — outer activation slope
} pc;

shared float tile[IN_TILE_SIZE];

void main() {
    int olx = int(gl_LocalInvocationID.x);
    int oly = int(gl_LocalInvocationID.y);
    int wgx = int(gl_WorkGroupID.x);
    int wgy = int(gl_WorkGroupID.y);
    int n   = int(gl_WorkGroupID.z);

    int outW = pc.outDims.x;
    int outH = pc.outDims.y;
    int outN = pc.outDims.z;
    int inW  = pc.inDims.x;
    int inH  = pc.inDims.y;
    int inC  = pc.inDims.z;
    int hasB = pc.inDims.w;

    int ox = wgx * TILE_W + olx;
    int oy = wgy * TILE_H + oly;

    float acc = (hasB != 0) ? bias_buf[n] : 0.0;

    int tile_x_base = wgx * TILE_W - HALO;
    int tile_y_base = wgy * TILE_H - HALO;

    int thread_idx = oly * TILE_W + olx;  // 0..255

    for (int c = 0; c < inC; ++c) {
        int in_chan_base = c * inH * inW;

        // Cooperative load: thread_idx → first 256, thread_idx+256 →
        // covers indices [256, 324).  Indices ≥ 324 skipped.
        int idx_a = thread_idx;
        int idx_b = thread_idx + 256;
        if (idx_a < IN_TILE_SIZE) {
            int ly = idx_a / IN_TILE_W;
            int lx = idx_a - ly * IN_TILE_W;
            int iy = tile_y_base + ly;
            int ix = tile_x_base + lx;
            float v = 0.0;
            if (ix >= 0 && ix < inW && iy >= 0 && iy < inH) {
                v = BLOB_R(in_buf[in_chan_base + iy * inW + ix]);
            }
            tile[idx_a] = v;
        }
        if (idx_b < IN_TILE_SIZE) {
            int ly = idx_b / IN_TILE_W;
            int lx = idx_b - ly * IN_TILE_W;
            int iy = tile_y_base + ly;
            int ix = tile_x_base + lx;
            float v = 0.0;
            if (ix >= 0 && ix < inW && iy >= 0 && iy < inH) {
                v = BLOB_R(in_buf[in_chan_base + iy * inW + ix]);
            }
            tile[idx_b] = v;
        }
        memoryBarrierShared();
        barrier();

        if (ox < outW && oy < outH) {
            int wbase = (n * inC + c) * 9;  // 9 = kH * kW, hardcoded
            // Manually unrolled 3×3 MAC; weights are fp16 in storage,
            // cast to fp32 for accumulation.
            float w0 = float(w_buf[wbase + 0]);
            float w1 = float(w_buf[wbase + 1]);
            float w2 = float(w_buf[wbase + 2]);
            float w3 = float(w_buf[wbase + 3]);
            float w4 = float(w_buf[wbase + 4]);
            float w5 = float(w_buf[wbase + 5]);
            float w6 = float(w_buf[wbase + 6]);
            float w7 = float(w_buf[wbase + 7]);
            float w8 = float(w_buf[wbase + 8]);

            int row0 = (oly + 0) * IN_TILE_W + olx;
            int row1 = (oly + 1) * IN_TILE_W + olx;
            int row2 = (oly + 2) * IN_TILE_W + olx;

            acc += tile[row0 + 0] * w0;
            acc += tile[row0 + 1] * w1;
            acc += tile[row0 + 2] * w2;
            acc += tile[row1 + 0] * w3;
            acc += tile[row1 + 1] * w4;
            acc += tile[row1 + 2] * w5;
            acc += tile[row2 + 0] * w6;
            acc += tile[row2 + 1] * w7;
            acc += tile[row2 + 2] * w8;
        }
        barrier();  // make sure all threads done before next channel overwrites tile
    }

    if (ox < outW && oy < outH) {
        if (pc.leakyReluSlope > 0.0 && acc < 0.0) {
            acc *= pc.leakyReluSlope;
        }
        // §J.3.e.Y 4Y.7 C.1 — fused Conv→Mul(per-channel beta) epilogue.
        if (pc.hasFusedBeta != 0) {
            acc *= BLOB_R(beta_buf[n]);
        }
        // §J.3.e.Y 4Y.7 C.5 — fused residual Add + outer Activation.
        if (pc.hasFusedAdd != 0) {
            acc += BLOB_R(residual_buf[(n * outH + oy) * outW + ox]);
        }
        if (pc.fuseConvActKind == 1) {
            // ReLU / LeakyReLU (slope 0 = pure ReLU)
            acc = max(acc, pc.fuseConvActSlope * acc);
        }
        else if (pc.fuseConvActKind == 2) {
            acc = 1.0 / (1.0 + exp(-acc));
        }
        out_buf[(n * outH + oy) * outW + ox] = BLOB_W(acc);
    }
}
)GLSL";

const char* getConv2D_3x3_s1_ShaderGlsl() { return kConv2D_3x3_s1_ShaderGlsl; }

// ============================================================================
// §J.3.e.Y 4Y.4-stride2 — tiled shared-memory Conv2D for k=3 stride=2
// pad=1 dilation=1 (the case for the remaining 12 of 56 conv layers
// in flownet — encoder pyramid downsamples).
//
// 16×16 output pixels per workgroup → 32×32 input region + 1 halo
// each side = 33×33 input tile.  Per channel: 1089 floats = 4356 B
// shared memory (well under 32-48 KB limit).  Cooperative load: 256
// threads × 5 strided passes covers 1280 ≥ 1089 elements.
//
// Each thread (olx, oly) computes output (wg*16+olx, wg*16+oly) by
// reading 9 weights for (n, c) and 9 input samples from shared tile
// at positions (2*oly+ky, 2*olx+kx) for (ky, kx) ∈ [0,3) — i.e.
// stride=2 sub-sampling within the 33×33 tile.
// ============================================================================

static const char* kConv2D_3x3_s2_ShaderGlsl = R"GLSL(
#version 450
#extension GL_EXT_shader_16bit_storage              : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require

#define TILE_W       16
#define TILE_H       16
#define HALO         1
#define IN_TILE_W    33
#define IN_TILE_H    33
#define IN_TILE_SIZE 1089
#define WG_THREADS   256

layout(local_size_x = TILE_W, local_size_y = TILE_H, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly  buffer InputBuf  { BLOB_T    in_buf[];  };
layout(set = 0, binding = 1) readonly  buffer WeightBuf { float16_t w_buf[];   };
layout(set = 0, binding = 2) readonly  buffer BiasBuf   { float     bias_buf[]; };
layout(set = 0, binding = 3) writeonly buffer OutputBuf { BLOB_T    out_buf[]; };
// §J.3.e.Y 4Y.7 C.1 — beta_buf binding for Conv→Mul fusion (see Conv2D shader).
layout(set = 0, binding = 4) readonly  buffer BetaBuf   { BLOB_T    beta_buf[]; };  // §REVIEW-1215 SV-R064：同 Conv2D
// §J.3.e.Y 4Y.7 C.5 — residual_buf binding for Conv → Add → Act triple fusion.
layout(set = 0, binding = 5) readonly  buffer ResidualBuf { BLOB_T   residual_buf[]; };

layout(push_constant) uniform PC {
    ivec4 inDims;     // (inW, inH, inC, hasBias)
    ivec4 outDims;    // (outW, outH, outChan, _pad)
    ivec4 conv;       // unused — k/s/p hardcoded
    float leakyReluSlope;
    int   hasFusedBeta;       // §J.3.e.Y 4Y.7 C.1
    int   hasFusedAdd;        // §J.3.e.Y 4Y.7 C.5
    int   fuseConvActKind;    // §J.3.e.Y 4Y.7 C.5
    float fuseConvActSlope;   // §J.3.e.Y 4Y.7 C.5
} pc;

shared float tile[IN_TILE_SIZE];

void main() {
    int olx = int(gl_LocalInvocationID.x);
    int oly = int(gl_LocalInvocationID.y);
    int wgx = int(gl_WorkGroupID.x);
    int wgy = int(gl_WorkGroupID.y);
    int n   = int(gl_WorkGroupID.z);

    int outW = pc.outDims.x;
    int outH = pc.outDims.y;
    int inW  = pc.inDims.x;
    int inH  = pc.inDims.y;
    int inC  = pc.inDims.z;
    int hasB = pc.inDims.w;

    int ox = wgx * TILE_W + olx;
    int oy = wgy * TILE_H + oly;

    float acc = (hasB != 0) ? bias_buf[n] : 0.0;

    // tile_x_base / tile_y_base are the input coords for tile[0,0].
    // Stride=2 makes the workgroup cover [2*wg*16, 2*wg*16+31] outputs,
    // so input window starts at 2*wg*16 - HALO = 32*wg - 1.
    int tile_x_base = 2 * wgx * TILE_W - HALO;
    int tile_y_base = 2 * wgy * TILE_H - HALO;

    int thread_idx = oly * TILE_W + olx;  // 0..255

    for (int c = 0; c < inC; ++c) {
        int in_chan_base = c * inH * inW;

        // Cooperative load 1089 elements over 5 strided passes.
        for (int p = 0; p < 5; ++p) {
            int idx = thread_idx + p * WG_THREADS;
            if (idx < IN_TILE_SIZE) {
                int ly = idx / IN_TILE_W;
                int lx = idx - ly * IN_TILE_W;
                int iy = tile_y_base + ly;
                int ix = tile_x_base + lx;
                float v = 0.0;
                if (ix >= 0 && ix < inW && iy >= 0 && iy < inH) {
                    v = BLOB_R(in_buf[in_chan_base + iy * inW + ix]);
                }
                tile[idx] = v;
            }
        }
        memoryBarrierShared();
        barrier();

        if (ox < outW && oy < outH) {
            int wbase = (n * inC + c) * 9;
            // fp16 weight read + cast to fp32 for fp32 accumulation.
            float w0 = float(w_buf[wbase + 0]);
            float w1 = float(w_buf[wbase + 1]);
            float w2 = float(w_buf[wbase + 2]);
            float w3 = float(w_buf[wbase + 3]);
            float w4 = float(w_buf[wbase + 4]);
            float w5 = float(w_buf[wbase + 5]);
            float w6 = float(w_buf[wbase + 6]);
            float w7 = float(w_buf[wbase + 7]);
            float w8 = float(w_buf[wbase + 8]);

            int tile_y0 = 2 * oly + 0;
            int tile_y1 = 2 * oly + 1;
            int tile_y2 = 2 * oly + 2;
            int tile_x0 = 2 * olx + 0;

            int row0 = tile_y0 * IN_TILE_W + tile_x0;
            int row1 = tile_y1 * IN_TILE_W + tile_x0;
            int row2 = tile_y2 * IN_TILE_W + tile_x0;

            acc += tile[row0 + 0] * w0;
            acc += tile[row0 + 1] * w1;
            acc += tile[row0 + 2] * w2;
            acc += tile[row1 + 0] * w3;
            acc += tile[row1 + 1] * w4;
            acc += tile[row1 + 2] * w5;
            acc += tile[row2 + 0] * w6;
            acc += tile[row2 + 1] * w7;
            acc += tile[row2 + 2] * w8;
        }
        barrier();
    }

    if (ox < outW && oy < outH) {
        if (pc.leakyReluSlope > 0.0 && acc < 0.0) {
            acc *= pc.leakyReluSlope;
        }
        // §J.3.e.Y 4Y.7 C.1 — fused Conv→Mul(per-channel beta) epilogue.
        if (pc.hasFusedBeta != 0) {
            acc *= BLOB_R(beta_buf[n]);
        }
        // §J.3.e.Y 4Y.7 C.5 — fused residual Add + outer Activation.
        if (pc.hasFusedAdd != 0) {
            acc += BLOB_R(residual_buf[(n * outH + oy) * outW + ox]);
        }
        if (pc.fuseConvActKind == 1) {
            acc = max(acc, pc.fuseConvActSlope * acc);
        }
        else if (pc.fuseConvActKind == 2) {
            acc = 1.0 / (1.0 + exp(-acc));
        }
        out_buf[(n * outH + oy) * outW + ox] = BLOB_W(acc);
    }
}
)GLSL";

const char* getConv2D_3x3_s2_ShaderGlsl() { return kConv2D_3x3_s2_ShaderGlsl; }

// ============================================================================
// §J.3.e.X Phase 4b — element-wise BinaryOp.
//
// Covers 92 BinaryOp layers in rife-v4.25-lite/flownet.param.  Audit:
//   ops:         ADD (43)  MUL (45)  DIV (3)  RSUB (1)
//   forms:       same-shape NCHW⊕NCHW           (85 layers, in_count=2)
//                channel broadcast NCHW × C     (subset of above for MUL × beta)
//                scalar  NCHW ⊕ const           (7 layers, with_scalar=1)
//
// One unified shader handles all cases via a `mode` push constant:
//   mode 0 = same-shape   :  y[i] = a[i] OP b[i]
//   mode 1 = channel-bcast:  y[i] = a[i] OP b[chan(i)]   where chan(i) = (i / hw) % C
//   mode 2 = scalar       :  y[i] = a[i] OP scalar_b
//
// op_type uses ncnn's IDs directly:
//   0 ADD   1 SUB   2 MUL   3 DIV   4 MAX   5 MIN
//   6 POW   7 RSUB  8 RDIV  9 RPOW
// (Only ADD / SUB / MUL / DIV / RSUB are reachable in this model.)
//
// Dispatch: 1D over the total element count of a (gl_GlobalInvocationID.x
// = linear index).  local_size_x = 64.  For tensors larger than
// maxComputeWorkGroupCount[0]×64 the executor will need to split into
// 2D dispatch — out of scope for the correctness gate; small inputs
// only.
// ============================================================================

static const char* kBinaryOpShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly  buffer InA { BLOB_T a_buf[]; };
layout(set = 0, binding = 1) readonly  buffer InB { BLOB_T b_buf[]; };
layout(set = 0, binding = 2) writeonly buffer Out { BLOB_T y_buf[]; };

// §J.3.e.Y 4Y.7 C.2 — push constant carries optional trailing-Activation
// epilogue params.  When fuse_act_kind == -1 (default for standalone
// BinaryOp test cases), behavior is unchanged from pre-C.2.
layout(push_constant) uniform PC {
    uint count;          // total elements in a (== output count)
    uint hw;             // h*w           (used in modes 1 & 3)
    uint channels;       // C             (used in mode 1)
    int  op_type;        // ncnn op_type
    int  mode;           // 0 same / 1 chan-bcast / 2 scalar / 3 plane-bcast
    float scalar_b;      // mode 2 only
    int  fuse_act_kind;  // -1 = no fusion, 0 = ReLU/LeakyReLU, 1 = Sigmoid
    float fuse_act_slope;// LeakyReLU negative-side scale (0 = pure ReLU)
} pc;

float apply_op(float aa, float bb) {
    if (pc.op_type == 0) return aa + bb;          // ADD
    if (pc.op_type == 1) return aa - bb;          // SUB
    if (pc.op_type == 2) return aa * bb;          // MUL
    if (pc.op_type == 3) return aa / bb;          // DIV
    if (pc.op_type == 4) return max(aa, bb);      // MAX
    if (pc.op_type == 5) return min(aa, bb);      // MIN
    if (pc.op_type == 6) return pow(aa, bb);      // POW
    if (pc.op_type == 7) return bb - aa;          // RSUB
    if (pc.op_type == 8) return bb / aa;          // RDIV
    if (pc.op_type == 9) return pow(bb, aa);      // RPOW
    return aa;
}

// §J.3.e.Y 4Y.7 C.2 — mirrors kActivationShaderGlsl.  Kept inline to
// avoid GLSL include overhead.  ReLU/LeakyReLU: y = max(x, slope*x).
// Sigmoid: y = 1 / (1 + exp(-x)).
float apply_act(float x) {
    if (pc.fuse_act_kind == 0) {
        return max(x, pc.fuse_act_slope * x);
    }
    if (pc.fuse_act_kind == 1) {
        return 1.0 / (1.0 + exp(-x));
    }
    return x;
}

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    float aa = BLOB_R(a_buf[i]);
    float bb;
    if (pc.mode == 2) {
        bb = pc.scalar_b;
    } else if (pc.mode == 1) {
        // channel broadcast: a is (C, H, W), b is (C, 1, 1)
        bb = BLOB_R(b_buf[(i / pc.hw) % pc.channels]);
    } else if (pc.mode == 3) {
        // plane broadcast: a is (C, H, W), b is (1, H, W)
        bb = BLOB_R(b_buf[i % pc.hw]);
    } else {
        bb = BLOB_R(b_buf[i]);
    }
    float y = apply_op(aa, bb);
    if (pc.fuse_act_kind >= 0) {
        y = apply_act(y);
    }
    y_buf[i] = BLOB_W(y);
}
)GLSL";

const char* getBinaryOpShaderGlsl() {
    return kBinaryOpShaderGlsl;
}

// ============================================================================
// §J.3.e.X Phase 4c — element-wise Activation (ReLU / LeakyReLU / Sigmoid).
//
// Covers 41 activation layers in rife-v4.25-lite/flownet.param:
//   ReLU  × 40  — all with slope=0.2 (i.e. LeakyReLU 0.2)
//   Sigmoid × 1  — output mask scaling at the very end of the network
//
// Note: 16 Convolution layers also fuse LeakyReLU 0.2 directly (already
// handled by the Conv2D shader's `leakyReluSlope` push constant); this
// shader is for the **standalone** ReLU layers + the single Sigmoid.
//
// One unified shader covers both via `actType` push constant:
//   0 = ReLU / LeakyReLU  (slope param controls negative-side scale)
//   1 = Sigmoid            (slope unused)
//
// Dispatch: 1D over total element count, local_size_x = 64.
// ============================================================================

static const char* kActivationShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly  buffer InBuf  { BLOB_T in_buf[];  };
layout(set = 0, binding = 1) writeonly buffer OutBuf { BLOB_T out_buf[]; };

layout(push_constant) uniform PC {
    uint  count;
    int   actType;    // 0 ReLU/LeakyReLU, 1 Sigmoid
    float slope;      // negative-side multiplier for ReLU; ignored for Sigmoid
} pc;

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    float x = BLOB_R(in_buf[i]);
    float y;
    if (pc.actType == 0) {
        y = (x < 0.0) ? x * pc.slope : x;
    } else if (pc.actType == 1) {
        y = 1.0 / (1.0 + exp(-x));
    } else {
        y = x;
    }
    out_buf[i] = BLOB_W(y);
}
)GLSL";

const char* getActivationShaderGlsl() {
    return kActivationShaderGlsl;
}

// ============================================================================
// §J.3.e.X Phase 4d — shape ops: Copy / PixelShuffle / InterpBilinear /
// EltwiseSum.
//
// Coverage:
//   Concat × 9    — N applications of kCopyShader, each writing one input
//                   into output at growing channel offset.
//   Crop  × 45    — single application of kCopyShader reading from a
//                   channel-offset slice.  Audit confirmed all 45 crops
//                   slice along channel axis only (no H/W cropping).
//   Interp × 14   — bilinear resize, all resize_type=2.
//   PixelShuffle × 5 — depth-to-space, all upscale_factor=2.
//   Eltwise × 3   — weighted SUM of 2 inputs with coeffs (all in this
//                   model are SUM with coeffs [1.0, k] for k ∈ {4, 8, 16}).
// ============================================================================

// Plain memcpy via compute shader, with src/dst element offsets.
// Used by Concat (multi-pass) and Crop (single pass).
static const char* kCopyShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) readonly  buffer InBuf  { BLOB_T in_buf[];  };
layout(set = 0, binding = 1) writeonly buffer OutBuf { BLOB_T out_buf[]; };
layout(push_constant) uniform PC {
    uint count;
    uint srcOffset;
    uint dstOffset;
} pc;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    out_buf[pc.dstOffset + i] = BLOB_W(BLOB_R(in_buf[pc.srcOffset + i]));
}
)GLSL";
const char* getCopyShaderGlsl() { return kCopyShaderGlsl; }

// Depth-to-space (PixelShuffle).  Input (Cin, Hin, Win) → output
// (Cin/r², Hin*r, Win*r).  For each output pixel:
//   c_in = c_out * r² + (h_out % r) * r + (w_out % r)
//   h_in = h_out / r ; w_in = w_out / r
static const char* kPixelShuffleShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) readonly  buffer InBuf  { BLOB_T in_buf[];  };
layout(set = 0, binding = 1) writeonly buffer OutBuf { BLOB_T out_buf[]; };
layout(push_constant) uniform PC {
    int inH;
    int inW;
    int outC;   // = inC / (r*r)
    int r;
} pc;
void main() {
    int ow = int(gl_GlobalInvocationID.x);
    int oh = int(gl_GlobalInvocationID.y);
    int oc = int(gl_GlobalInvocationID.z);
    int outH = pc.inH * pc.r;
    int outW = pc.inW * pc.r;
    if (ow >= outW || oh >= outH || oc >= pc.outC) return;
    int ic = oc * (pc.r * pc.r) + (oh % pc.r) * pc.r + (ow % pc.r);
    int ih = oh / pc.r;
    int iw = ow / pc.r;
    float v = BLOB_R(in_buf[(ic * pc.inH + ih) * pc.inW + iw]);
    out_buf[(oc * outH + oh) * outW + ow] = BLOB_W(v);
}
)GLSL";
const char* getPixelShuffleShaderGlsl() { return kPixelShuffleShaderGlsl; }

// Bilinear resize (Interp), align_corners=false convention:
//   in_f = (out + 0.5) * (inDim / outDim) - 0.5
// Edge-clamp to [0, dim-1].
static const char* kInterpBilinearShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;
layout(set = 0, binding = 0) readonly  buffer InBuf  { BLOB_T in_buf[];  };
layout(set = 0, binding = 1) writeonly buffer OutBuf { BLOB_T out_buf[]; };
layout(push_constant) uniform PC {
    int   inH;
    int   inW;
    int   outH;
    int   outW;
    int   channels;
    float scaleH;   // inH / outH
    float scaleW;   // inW / outW
} pc;
void main() {
    int ow = int(gl_GlobalInvocationID.x);
    int oh = int(gl_GlobalInvocationID.y);
    int c  = int(gl_GlobalInvocationID.z);
    if (ow >= pc.outW || oh >= pc.outH || c >= pc.channels) return;

    float inh_f = (float(oh) + 0.5) * pc.scaleH - 0.5;
    float inw_f = (float(ow) + 0.5) * pc.scaleW - 0.5;
    int   ih0   = int(floor(inh_f));
    int   iw0   = int(floor(inw_f));
    float fh    = inh_f - float(ih0);
    float fw    = inw_f - float(iw0);
    int   ih1   = ih0 + 1;
    int   iw1   = iw0 + 1;
    ih0 = clamp(ih0, 0, pc.inH - 1);
    ih1 = clamp(ih1, 0, pc.inH - 1);
    iw0 = clamp(iw0, 0, pc.inW - 1);
    iw1 = clamp(iw1, 0, pc.inW - 1);

    int planeBase = c * pc.inH * pc.inW;
    float v00 = BLOB_R(in_buf[planeBase + ih0 * pc.inW + iw0]);
    float v01 = BLOB_R(in_buf[planeBase + ih0 * pc.inW + iw1]);
    float v10 = BLOB_R(in_buf[planeBase + ih1 * pc.inW + iw0]);
    float v11 = BLOB_R(in_buf[planeBase + ih1 * pc.inW + iw1]);
    float v0  = v00 * (1.0 - fw) + v01 * fw;
    float v1  = v10 * (1.0 - fw) + v11 * fw;
    float v   = v0  * (1.0 - fh) + v1  * fh;

    out_buf[(c * pc.outH + oh) * pc.outW + ow] = BLOB_W(v);
}
)GLSL";
const char* getInterpBilinearShaderGlsl() { return kInterpBilinearShaderGlsl; }

// Eltwise SUM with coefficients: out[i] = c0 * a[i] + c1 * b[i].
// Only 2-input sum form is reachable in flownet (3 layers, all SUM).
static const char* kEltwiseShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) readonly  buffer InA  { BLOB_T a_buf[]; };
layout(set = 0, binding = 1) readonly  buffer InB  { BLOB_T b_buf[]; };
layout(set = 0, binding = 2) writeonly buffer Out  { BLOB_T y_buf[]; };
layout(push_constant) uniform PC {
    uint  count;
    float c0;
    float c1;
} pc;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    y_buf[i] = BLOB_W(pc.c0 * BLOB_R(a_buf[i]) + pc.c1 * BLOB_R(b_buf[i]));
}
)GLSL";
const char* getEltwiseShaderGlsl() { return kEltwiseShaderGlsl; }

// ============================================================================
// §J.3.e.Y 5Y (v1.4.61) — Fp32 ↔ Fp16 boundary conversion shaders.
//
// When VIPLE_RIFE_VK_FP16=1, RIFE internal blobs are allocated at half
// size (fp16 storage).  External caller buffers (m_RifeDownPrev/Curr
// inputs, m_RifeFlowOutBuf/MaskOutBuf outputs) remain fp32.  These two
// shaders bridge: caller fp32 → internal fp16 (entry), internal fp16 →
// caller fp32 (exit).  Replaces the vkCmdCopyBuffer the v1.4.60 fp32
// path uses on those boundaries.
//
// Element count is identical across the boundary; only byte size halves.
// Shader is purely a 1D dispatch over total element count.
// ============================================================================

static const char* kFp32ToFp16CopyShaderGlsl = R"GLSL(
#version 450
#extension GL_EXT_shader_16bit_storage              : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) readonly  buffer InBuf  { float     in_buf[];  };
layout(set = 0, binding = 1) writeonly buffer OutBuf { float16_t out_buf[]; };
layout(push_constant) uniform PC { uint count; } pc;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    out_buf[i] = float16_t(in_buf[i]);
}
)GLSL";

const char* getFp32ToFp16CopyShaderGlsl() { return kFp32ToFp16CopyShaderGlsl; }

static const char* kFp16ToFp32CopyShaderGlsl = R"GLSL(
#version 450
#extension GL_EXT_shader_16bit_storage              : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x = 64) in;
layout(set = 0, binding = 0) readonly  buffer InBuf  { float16_t in_buf[];  };
layout(set = 0, binding = 1) writeonly buffer OutBuf { float     out_buf[]; };
layout(push_constant) uniform PC { uint count; } pc;
void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= pc.count) return;
    out_buf[i] = float(in_buf[i]);
}
)GLSL";

const char* getFp16ToFp32CopyShaderGlsl() { return kFp16ToFp32CopyShaderGlsl; }


// ============================================================================
// §J.3.e.X Phase 4e — Deconvolution (transposed conv).
//
// Audit confirmed all 7 Deconv layers in flownet.param are uniform:
//   k=4×4, stride=2, pad=1, bias=on, no activation, dilation=1.
//   Output dim = (inDim - 1) * 2 + 4 - 2 = 2 * inDim  (exact 2× upsample)
//
// Weight layout for ncnn Deconvolution is (in_ch, out_ch, kH, kW),
// i.e. axes 0/1 are SWAPPED relative to Convolution's (out_ch, in_ch,
// kH, kW).  The shader's weight index reflects this.
//
// Math (standard transposed conv, reads input "backwards" through
// stride):
//   out[n, oh, ow] = bias[n]
//     + Σ_{c, ky, kx} in[c, ih, iw] * weight[c, n, ky, kx]
//   where  ih_num = oh + pad - ky;  iw_num = ow + pad - kx
//          contribute only if (ih_num >= 0 && ih_num % stride == 0
//                          && (ih = ih_num / stride) < inH)
//          and same for iw.
// ============================================================================

static const char* kDeconv2DShaderGlsl = R"GLSL(
#version 450
#extension GL_EXT_shader_16bit_storage              : require
#extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly buffer InputBuf  { BLOB_T    in_buf[];   };
layout(set = 0, binding = 1) readonly buffer WeightBuf { float16_t w_buf[];    };
layout(set = 0, binding = 2) readonly buffer BiasBuf   { float     bias_buf[]; };
layout(set = 0, binding = 3) writeonly buffer OutputBuf { BLOB_T   out_buf[]; };

layout(push_constant) uniform PC {
    ivec4 inDims;     // (inW, inH, inC, hasBias)
    ivec4 outDims;    // (outW, outH, outChan, _pad)
    ivec4 conv;       // (kernelW, kernelH, stride, pad)
} pc;

void main() {
    int ow = int(gl_GlobalInvocationID.x);
    int oh = int(gl_GlobalInvocationID.y);
    int n  = int(gl_GlobalInvocationID.z);
    if (ow >= pc.outDims.x || oh >= pc.outDims.y || n >= pc.outDims.z) return;

    int inW   = pc.inDims.x;
    int inH   = pc.inDims.y;
    int inC   = pc.inDims.z;
    int hasB  = pc.inDims.w;
    int outW  = pc.outDims.x;
    int outH  = pc.outDims.y;
    int outN  = pc.outDims.z;
    int kW    = pc.conv.x;
    int kH    = pc.conv.y;
    int strd  = pc.conv.z;
    int pad   = pc.conv.w;

    float acc = (hasB != 0) ? bias_buf[n] : 0.0;

    // ncnn Deconvolution weight layout (verified from forward.cpp's
    // `weight_data + maxk * channels * p + maxk * q` pattern, where
    // p = out_ch, q = in_ch): out_ch OUTER, in_ch inner — same as
    // Conv's (n, c, kh, kw).  Earlier 4e drafts assumed (c, n, kh,
    // kw) which matched our native CPU ref but disagreed with ncnn.
    //   w[((n * inC + c) * kH + ky) * kW + kx]
    int wPlaneStride = kH * kW;

    for (int c = 0; c < inC; ++c) {
        int wChanBase  = (n * inC + c) * wPlaneStride;
        int inChanBase = c * inH * inW;
        for (int ky = 0; ky < kH; ++ky) {
            int ihNum = oh + pad - ky;
            if (ihNum < 0) continue;
            if ((ihNum % strd) != 0) continue;
            int ih = ihNum / strd;
            if (ih >= inH) continue;
            for (int kx = 0; kx < kW; ++kx) {
                int iwNum = ow + pad - kx;
                if (iwNum < 0) continue;
                if ((iwNum % strd) != 0) continue;
                int iw = iwNum / strd;
                if (iw >= inW) continue;
                float wv = float(w_buf[wChanBase + ky * kW + kx]);
                float iv = BLOB_R(in_buf[inChanBase + ih * inW + iw]);
                acc += wv * iv;
            }
        }
    }

    out_buf[(n * outH + oh) * outW + ow] = BLOB_W(acc);
}
)GLSL";

const char* getDeconv2DShaderGlsl() { return kDeconv2DShaderGlsl; }

// ============================================================================
// §J.3.e.X Phase 4f — rife.Warp (custom op).
//
// Optical-flow-driven bilinear resample.  Math reverse-engineered from
// ncnn_rife_warp.cpp's GLSL (kWarpComp) — itself a verbatim copy of
// rife-ncnn-vulkan/src/warp.comp (BSD-3-Clause, nihui/ncnn).
//
// Inputs (NCHW, but packed flat fp32 in our layout):
//   image (C, H, W)  — feature map to warp
//   flow  (2, H, W)  — channel 0 = flow_x, channel 1 = flow_y
//
// For each output (c, y, x):
//   sx = x + flow_x[y,x] ; sy = y + flow_y[y,x]
//   x0,y0 = floor(sx,sy);  x1=x0+1; y1=y0+1
//   clamp x0/x1 to [0, w-1] and y0/y1 to [0, h-1]
//   alpha = sx - x0;  beta = sy - y0
//   v = bilinear interp of image[c] at (x0..x1, y0..y1)
//
// 18 rife.Warp layers in flownet — all share identical math (the layer
// has no learnable params, only the (w, h, c, cstep) push constants
// derived from input shape at runtime).
// ============================================================================

static const char* kRifeWarpShaderGlsl = R"GLSL(
#version 450
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) readonly  buffer ImageBuf { BLOB_T img_buf[];  };
layout(set = 0, binding = 1) readonly  buffer FlowBuf  { BLOB_T flow_buf[]; };
layout(set = 0, binding = 2) writeonly buffer OutBuf   { BLOB_T out_buf[];  };

layout(push_constant) uniform PC {
    int w;
    int h;
    int c;
} pc;

void main() {
    int gx = int(gl_GlobalInvocationID.x);
    int gy = int(gl_GlobalInvocationID.y);
    int gz = int(gl_GlobalInvocationID.z);
    if (gx >= pc.w || gy >= pc.h || gz >= pc.c) return;

    int hw = pc.h * pc.w;
    float fx = BLOB_R(flow_buf[0 * hw + gy * pc.w + gx]);
    float fy = BLOB_R(flow_buf[1 * hw + gy * pc.w + gx]);

    float sx = float(gx) + fx;
    float sy = float(gy) + fy;
    int x0 = int(floor(sx));
    int y0 = int(floor(sy));
    int x1 = x0 + 1;
    int y1 = y0 + 1;
    x0 = clamp(x0, 0, pc.w - 1);
    y0 = clamp(y0, 0, pc.h - 1);
    x1 = clamp(x1, 0, pc.w - 1);
    y1 = clamp(y1, 0, pc.h - 1);
    float alpha = sx - float(x0);
    float beta  = sy - float(y0);

    int planeBase = gz * hw;
    float v0 = BLOB_R(img_buf[planeBase + y0 * pc.w + x0]);
    float v1 = BLOB_R(img_buf[planeBase + y0 * pc.w + x1]);
    float v2 = BLOB_R(img_buf[planeBase + y1 * pc.w + x0]);
    float v3 = BLOB_R(img_buf[planeBase + y1 * pc.w + x1]);
    float v4 = v0 * (1.0 - alpha) + v1 * alpha;
    float v5 = v2 * (1.0 - alpha) + v3 * alpha;
    out_buf[planeBase + gy * pc.w + gx] = BLOB_W(v4 * (1.0 - beta) + v5 * beta);
}
)GLSL";

const char* getRifeWarpShaderGlsl() { return kRifeWarpShaderGlsl; }

// ============================================================================
// §J.3.e.Y 4Y.6 Step 2 — minimal cooperative_matrix hello-world.
//
// One subgroup (32 threads on NV) computes a single 16×16 GEMM:
//   C[16x16, fp32] = A[16x16, fp16] × B[16x16, fp16] + 0
// This validates the GLSL → SPIR-V → driver pipeline before we tackle
// the full im2col + Conv reformulation.  Layouts row-major both sides.
//
// Dispatch: 1 workgroup of 32 threads (= 1 subgroup on NV).  All 32
// threads collectively execute the cooperative ops; each thread's ALU
// state implicitly holds 1/32 of the matrix data per use, but the
// programmer sees only the matrix-level coopMatLoad/MulAdd/Store ops.
// ============================================================================

// GLSL source kept as a comment for reference / future re-compilation
// (e.g. when ncnn's bundled glslang is upgraded to support
// GL_KHR_cooperative_matrix natively, we can switch back to the
// runtime-compile path).  Current SPIR-V binary below was generated
// via Vulkan SDK 1.4.341.1 glslangValidator with --target-env
// vulkan1.3 -V from this exact source:
//
//   #version 460
//   #extension GL_KHR_cooperative_matrix : require
//   #extension GL_KHR_memory_scope_semantics : require
//   #extension GL_EXT_shader_explicit_arithmetic_types_float16 : require
//   #extension GL_EXT_shader_16bit_storage : require
//   layout(local_size_x = 32) in;
//   layout(set=0, binding=0) readonly  buffer InA  { float16_t a_buf[]; };
//   layout(set=0, binding=1) readonly  buffer InB  { float16_t b_buf[]; };
//   layout(set=0, binding=2) writeonly buffer OutC { float     c_buf[]; };
//   void main() {
//       coopmat<float16_t, gl_ScopeSubgroup, 16, 16, gl_MatrixUseA> matA;
//       coopmat<float16_t, gl_ScopeSubgroup, 16, 16, gl_MatrixUseB> matB;
//       coopmat<float,     gl_ScopeSubgroup, 16, 16, gl_MatrixUseAccumulator> matC =
//           coopmat<float, gl_ScopeSubgroup, 16, 16, gl_MatrixUseAccumulator>(0.0);
//       coopMatLoad(matA, a_buf, 0, 16, gl_CooperativeMatrixLayoutRowMajor);
//       coopMatLoad(matB, b_buf, 0, 16, gl_CooperativeMatrixLayoutRowMajor);
//       matC = coopMatMulAdd(matA, matB, matC);
//       coopMatStore(matC, c_buf, 0, 16, gl_CooperativeMatrixLayoutRowMajor);
//   }
//
// Why pre-compiled: ncnn 20220729's bundled glslang predates the KHR
// cooperative_matrix extension (2023-finalised) and also doesn't
// recognise GL_NV_cooperative_matrix.  Vulkan SDK glslangValidator is
// up-to-date with both.
static const uint32_t kCoopMatHelloSpv[] = {
    0x07230203,0x00010600,0x0008000b,0x00000036,0x00000000,0x00020011,0x00000001,0x00020011,
    0x00000009,0x00020011,0x00001151,0x00020011,0x000014e1,0x00020011,0x00001786,0x0008000a,
    0x5f565053,0x5f52484b,0x706f6f63,0x74617265,0x5f657669,0x7274616d,0x00007869,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000003,
    0x0008000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x00000018,0x00000025,0x00000030,
    0x00060010,0x00000004,0x00000011,0x00000020,0x00000001,0x00000001,0x00030003,0x00000002,
    0x000001cc,0x00080004,0x455f4c47,0x735f5458,0x65646168,0x36315f72,0x5f746962,0x726f7473,
    0x00656761,0x000d0004,0x455f4c47,0x735f5458,0x65646168,0x78655f72,0x63696c70,0x615f7469,
    0x68746972,0x6974656d,0x79745f63,0x5f736570,0x616f6c66,0x00363174,0x00080004,0x4b5f4c47,
    0x635f5248,0x65706f6f,0x69746172,0x6d5f6576,0x69727461,0x00000078,0x00090004,0x4b5f4c47,
    0x6d5f5248,0x726f6d65,0x63735f79,0x5f65706f,0x616d6573,0x6369746e,0x00000073,0x00040005,
    0x00000004,0x6e69616d,0x00000000,0x00040005,0x0000000d,0x4374616d,0x00000000,0x00040005,
    0x00000014,0x4174616d,0x00000000,0x00030005,0x00000016,0x00416e49,0x00050006,0x00000016,
    0x00000000,0x75625f61,0x00000066,0x00030005,0x00000018,0x00000000,0x00040005,0x00000021,
    0x4274616d,0x00000000,0x00030005,0x00000023,0x00426e49,0x00050006,0x00000023,0x00000000,
    0x75625f62,0x00000066,0x00030005,0x00000025,0x00000000,0x00040005,0x0000002e,0x4374754f,
    0x00000000,0x00050006,0x0000002e,0x00000000,0x75625f63,0x00000066,0x00030005,0x00000030,
    0x00000000,0x00040047,0x00000015,0x00000006,0x00000002,0x00030047,0x00000016,0x00000002,
    0x00040048,0x00000016,0x00000000,0x00000018,0x00050048,0x00000016,0x00000000,0x00000023,
    0x00000000,0x00030047,0x00000018,0x00000018,0x00040047,0x00000018,0x00000021,0x00000000,
    0x00040047,0x00000018,0x00000022,0x00000000,0x00040047,0x00000022,0x00000006,0x00000002,
    0x00030047,0x00000023,0x00000002,0x00040048,0x00000023,0x00000000,0x00000018,0x00050048,
    0x00000023,0x00000000,0x00000023,0x00000000,0x00030047,0x00000025,0x00000018,0x00040047,
    0x00000025,0x00000021,0x00000001,0x00040047,0x00000025,0x00000022,0x00000000,0x00040047,
    0x0000002d,0x00000006,0x00000004,0x00030047,0x0000002e,0x00000002,0x00040048,0x0000002e,
    0x00000000,0x00000019,0x00050048,0x0000002e,0x00000000,0x00000023,0x00000000,0x00030047,
    0x00000030,0x00000019,0x00040047,0x00000030,0x00000021,0x00000002,0x00040047,0x00000030,
    0x00000022,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,0x00000002,0x00030016,
    0x00000006,0x00000020,0x00040015,0x00000007,0x00000020,0x00000000,0x0004002b,0x00000007,
    0x00000008,0x00000003,0x0004002b,0x00000007,0x00000009,0x00000010,0x0004002b,0x00000007,
    0x0000000a,0x00000002,0x00071168,0x0000000b,0x00000006,0x00000008,0x00000009,0x00000009,
    0x0000000a,0x00040020,0x0000000c,0x00000007,0x0000000b,0x0004002b,0x00000006,0x0000000e,
    0x00000000,0x0004002c,0x0000000b,0x0000000f,0x0000000e,0x00030016,0x00000010,0x00000010,
    0x0004002b,0x00000007,0x00000011,0x00000000,0x00071168,0x00000012,0x00000010,0x00000008,
    0x00000009,0x00000009,0x00000011,0x00040020,0x00000013,0x00000007,0x00000012,0x0003001d,
    0x00000015,0x00000010,0x0003001e,0x00000016,0x00000015,0x00040020,0x00000017,0x0000000c,
    0x00000016,0x0004003b,0x00000017,0x00000018,0x0000000c,0x00040015,0x00000019,0x00000020,
    0x00000001,0x0004002b,0x00000019,0x0000001a,0x00000000,0x00040020,0x0000001b,0x0000000c,
    0x00000010,0x0004002b,0x00000007,0x0000001e,0x00000001,0x00071168,0x0000001f,0x00000010,
    0x00000008,0x00000009,0x00000009,0x0000001e,0x00040020,0x00000020,0x00000007,0x0000001f,
    0x0003001d,0x00000022,0x00000010,0x0003001e,0x00000023,0x00000022,0x00040020,0x00000024,
    0x0000000c,0x00000023,0x0004003b,0x00000024,0x00000025,0x0000000c,0x0003001d,0x0000002d,
    0x00000006,0x0003001e,0x0000002e,0x0000002d,0x00040020,0x0000002f,0x0000000c,0x0000002e,
    0x0004003b,0x0000002f,0x00000030,0x0000000c,0x00040020,0x00000031,0x0000000c,0x00000006,
    0x00040017,0x00000033,0x00000007,0x00000003,0x0004002b,0x00000007,0x00000034,0x00000020,
    0x0006002c,0x00000033,0x00000035,0x00000034,0x0000001e,0x0000001e,0x00050036,0x00000002,
    0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x0004003b,0x0000000c,0x0000000d,
    0x00000007,0x0004003b,0x00000013,0x00000014,0x00000007,0x0004003b,0x00000020,0x00000021,
    0x00000007,0x0003003e,0x0000000d,0x0000000f,0x00060041,0x0000001b,0x0000001c,0x00000018,
    0x0000001a,0x00000011,0x00071169,0x00000012,0x0000001d,0x0000001c,0x0000001a,0x00000009,
    0x00000000,0x0003003e,0x00000014,0x0000001d,0x00060041,0x0000001b,0x00000026,0x00000025,
    0x0000001a,0x00000011,0x00071169,0x0000001f,0x00000027,0x00000026,0x0000001a,0x00000009,
    0x00000000,0x0003003e,0x00000021,0x00000027,0x0004003d,0x00000012,0x00000028,0x00000014,
    0x0004003d,0x0000001f,0x00000029,0x00000021,0x0004003d,0x0000000b,0x0000002a,0x0000000d,
    0x0006116b,0x0000000b,0x0000002b,0x00000028,0x00000029,0x0000002a,0x0003003e,0x0000000d,
    0x0000002b,0x0004003d,0x0000000b,0x0000002c,0x0000000d,0x00060041,0x00000031,0x00000032,
    0x00000030,0x0000001a,0x00000011,0x0006116a,0x00000032,0x0000002c,0x0000001a,0x00000009,
    0x00000000,0x000100fd,0x00010038
};
constexpr size_t kCoopMatHelloSpvWords = sizeof(kCoopMatHelloSpv) / sizeof(uint32_t);

// §J.3.e.Y 4Y.6 Step 3 — Conv2D-via-GEMM, on-the-fly im2col into a 16×16
// shared-memory tile, fed to a single subgroup-scoped 16×16×16 fp16 A·B
// + fp32 C cooperative_matrix MAC (Tensor Core).  Each workgroup =
// 1 subgroup (32 NV threads) producing one 16×16 output tile (= 16
// output channels × 16 spatial positions).  Dispatch:
//   (outChan/16, outHW/16, 1) workgroups.
//
// Caller alignment constraints (guarded at dispatch time):
//   outChan % 16 == 0
//   outHW   % 16 == 0   (outHW = outH * outW)
//   K       % 16 == 0   (K = inC * kH * kW)
// Layers that don't satisfy these fall back to the existing 4Y.4 tiled
// shader (which has no alignment requirements, just slower without
// Tensor Core).
//
// Source: temp/coopmat_conv.comp.  Compiled offline via
//   glslangValidator --target-env vulkan1.3 -V --vn kCoopMatConvSpv \
//                    -o temp/coopmat_conv.h coopmat_conv.comp
// (Vulkan SDK 1.4.341.1).  Same offline-compile rationale as the hello
// shader — ncnn 20220729's bundled glslang predates KHR cooperative_matrix.
static const uint32_t kCoopMatConvSpv[] = {
    0x07230203,0x00010600,0x0008000b,0x00000176,0x00000000,0x00020011,0x00000001,0x00020011,
    0x00000009,0x00020011,0x00001151,0x00020011,0x000014e1,0x00020011,0x00001786,0x0008000a,
    0x5f565053,0x5f52484b,0x706f6f63,0x74617265,0x5f657669,0x7274616d,0x00007869,0x0006000b,
    0x00000001,0x4c534c47,0x6474732e,0x3035342e,0x00000000,0x0003000e,0x00000000,0x00000003,
    0x000e000f,0x00000005,0x00000004,0x6e69616d,0x00000000,0x0000000d,0x00000040,0x00000067,
    0x0000007a,0x000000e4,0x000000f6,0x0000010f,0x0000014f,0x00000166,0x00060010,0x00000004,
    0x00000011,0x00000020,0x00000001,0x00000001,0x00030003,0x00000002,0x000001cc,0x00080004,
    0x455f4c47,0x735f5458,0x65646168,0x36315f72,0x5f746962,0x726f7473,0x00656761,0x000d0004,
    0x455f4c47,0x735f5458,0x65646168,0x78655f72,0x63696c70,0x615f7469,0x68746972,0x6974656d,
    0x79745f63,0x5f736570,0x616f6c66,0x00363174,0x00080004,0x4b5f4c47,0x635f5248,0x65706f6f,
    0x69746172,0x6d5f6576,0x69727461,0x00000078,0x00090004,0x4b5f4c47,0x6d5f5248,0x726f6d65,
    0x63735f79,0x5f65706f,0x616d6573,0x6369746e,0x00000073,0x00040005,0x00000004,0x6e69616d,
    0x00000000,0x00040005,0x00000008,0x5774756f,0x00000000,0x00030005,0x0000000b,0x00004350,
    0x00050006,0x0000000b,0x00000000,0x69446e69,0x0000736d,0x00050006,0x0000000b,0x00000001,
    0x4474756f,0x00736d69,0x00050006,0x0000000b,0x00000002,0x766e6f63,0x00000000,0x00070006,
    0x0000000b,0x00000003,0x6b61656c,0x6c655279,0x6f6c5375,0x00006570,0x00030005,0x0000000d,
    0x00006370,0x00040005,0x00000014,0x4874756f,0x00000000,0x00040005,0x00000018,0x4e74756f,
    0x00000000,0x00030005,0x0000001c,0x00576e69,0x00030005,0x00000020,0x00486e69,0x00030005,
    0x00000023,0x00436e69,0x00040005,0x00000026,0x42736168,0x00000000,0x00030005,0x0000002a,
    0x0000576b,0x00030005,0x0000002e,0x0000486b,0x00040005,0x00000031,0x69727473,0x00006564,
    0x00030005,0x00000034,0x00646170,0x00030005,0x00000037,0x0000004b,0x00040005,0x0000003d,
    0x61625f6e,0x00006573,0x00060005,0x00000040,0x575f6c67,0x476b726f,0x70756f72,0x00004449,
    0x00040005,0x00000047,0x61625f73,0x00006573,0x00040005,0x0000004f,0x4374616d,0x00000000,
    0x00030005,0x00000052,0x0057486b,0x00040005,0x00000056,0x61625f6b,0x00006573,0x00040005,
    0x00000063,0x4174616d,0x00000000,0x00050005,0x00000065,0x67696557,0x75427468,0x00000066,
    0x00050006,0x00000065,0x00000000,0x75625f77,0x00000066,0x00030005,0x00000067,0x00000000,
    0x00030005,0x00000079,0x00786469,0x00080005,0x0000007a,0x4c5f6c67,0x6c61636f,0x6f766e49,
    0x69746163,0x44496e6f,0x00000000,0x00030005,0x00000086,0x00006b6b,0x00030005,0x00000089,
    0x00007373,0x00050005,0x0000008e,0x6c675f6b,0x6c61626f,0x00000000,0x00050005,0x00000092,
    0x6c675f73,0x6c61626f,0x00000000,0x00030005,0x00000096,0x00000063,0x00030005,0x0000009a,
    0x0000726b,0x00030005,0x000000a0,0x0000796b,0x00030005,0x000000a4,0x0000786b,0x00030005,
    0x000000aa,0x0000686f,0x00030005,0x000000ae,0x0000776f,0x00030005,0x000000b4,0x00006869,
    0x00030005,0x000000bc,0x00007769,0x00030005,0x000000c5,0x00000076,0x00050005,0x000000e2,
    0x75706e49,0x66754274,0x00000000,0x00050006,0x000000e2,0x00000000,0x625f6e69,0x00006675,
    0x00030005,0x000000e4,0x00000000,0x00040005,0x000000f6,0x6c695462,0x00000065,0x00040005,
    0x00000103,0x4274616d,0x00000000,0x00040005,0x0000010f,0x6c695463,0x00000065,0x00030005,
    0x00000112,0x00786469,0x00030005,0x0000011d,0x00776f72,0x00030005,0x00000120,0x006c6f63,
    0x00030005,0x00000125,0x0000006e,0x00030005,0x00000129,0x00000073,0x00030005,0x0000012d,
    0x0000686f,0x00030005,0x00000131,0x0000776f,0x00030005,0x00000144,0x00636361,0x00040005,
    0x0000014d,0x73616942,0x00667542,0x00060006,0x0000014d,0x00000000,0x73616962,0x6675625f,
    0x00000000,0x00030005,0x0000014f,0x00000000,0x00050005,0x00000164,0x7074754f,0x75427475,
    0x00000066,0x00050006,0x00000164,0x00000000,0x5f74756f,0x00667562,0x00030005,0x00000166,
    0x00000000,0x00030047,0x0000000b,0x00000002,0x00050048,0x0000000b,0x00000000,0x00000023,
    0x00000000,0x00050048,0x0000000b,0x00000001,0x00000023,0x00000010,0x00050048,0x0000000b,
    0x00000002,0x00000023,0x00000020,0x00050048,0x0000000b,0x00000003,0x00000023,0x00000030,
    0x00040047,0x00000040,0x0000000b,0x0000001a,0x00040047,0x00000064,0x00000006,0x00000002,
    0x00030047,0x00000065,0x00000002,0x00040048,0x00000065,0x00000000,0x00000018,0x00050048,
    0x00000065,0x00000000,0x00000023,0x00000000,0x00030047,0x00000067,0x00000018,0x00040047,
    0x00000067,0x00000021,0x00000001,0x00040047,0x00000067,0x00000022,0x00000000,0x00040047,
    0x0000007a,0x0000000b,0x0000001b,0x00040047,0x000000e1,0x00000006,0x00000004,0x00030047,
    0x000000e2,0x00000002,0x00040048,0x000000e2,0x00000000,0x00000018,0x00050048,0x000000e2,
    0x00000000,0x00000023,0x00000000,0x00030047,0x000000e4,0x00000018,0x00040047,0x000000e4,
    0x00000021,0x00000000,0x00040047,0x000000e4,0x00000022,0x00000000,0x00040047,0x0000014c,
    0x00000006,0x00000004,0x00030047,0x0000014d,0x00000002,0x00040048,0x0000014d,0x00000000,
    0x00000018,0x00050048,0x0000014d,0x00000000,0x00000023,0x00000000,0x00030047,0x0000014f,
    0x00000018,0x00040047,0x0000014f,0x00000021,0x00000002,0x00040047,0x0000014f,0x00000022,
    0x00000000,0x00040047,0x00000163,0x00000006,0x00000004,0x00030047,0x00000164,0x00000002,
    0x00040048,0x00000164,0x00000000,0x00000019,0x00050048,0x00000164,0x00000000,0x00000023,
    0x00000000,0x00030047,0x00000166,0x00000019,0x00040047,0x00000166,0x00000021,0x00000003,
    0x00040047,0x00000166,0x00000022,0x00000000,0x00020013,0x00000002,0x00030021,0x00000003,
    0x00000002,0x00040015,0x00000006,0x00000020,0x00000001,0x00040020,0x00000007,0x00000007,
    0x00000006,0x00040017,0x00000009,0x00000006,0x00000004,0x00030016,0x0000000a,0x00000020,
    0x0006001e,0x0000000b,0x00000009,0x00000009,0x00000009,0x0000000a,0x00040020,0x0000000c,
    0x00000009,0x0000000b,0x0004003b,0x0000000c,0x0000000d,0x00000009,0x0004002b,0x00000006,
    0x0000000e,0x00000001,0x00040015,0x0000000f,0x00000020,0x00000000,0x0004002b,0x0000000f,
    0x00000010,0x00000000,0x00040020,0x00000011,0x00000009,0x00000006,0x0004002b,0x0000000f,
    0x00000015,0x00000001,0x0004002b,0x0000000f,0x00000019,0x00000002,0x0004002b,0x00000006,
    0x0000001d,0x00000000,0x0004002b,0x0000000f,0x00000027,0x00000003,0x0004002b,0x00000006,
    0x0000002b,0x00000002,0x00040017,0x0000003e,0x0000000f,0x00000003,0x00040020,0x0000003f,
    0x00000001,0x0000003e,0x0004003b,0x0000003f,0x00000040,0x00000001,0x00040020,0x00000041,
    0x00000001,0x0000000f,0x0004002b,0x00000006,0x00000045,0x00000010,0x0004002b,0x0000000f,
    0x0000004c,0x00000010,0x00071168,0x0000004d,0x0000000a,0x00000027,0x0000004c,0x0000004c,
    0x00000019,0x00040020,0x0000004e,0x00000007,0x0000004d,0x0004002b,0x0000000a,0x00000050,
    0x00000000,0x0004002c,0x0000004d,0x00000051,0x00000050,0x00020014,0x0000005e,0x00030016,
    0x00000060,0x00000010,0x00071168,0x00000061,0x00000060,0x00000027,0x0000004c,0x0000004c,
    0x00000010,0x00040020,0x00000062,0x00000007,0x00000061,0x0003001d,0x00000064,0x00000060,
    0x0003001e,0x00000065,0x00000064,0x00040020,0x00000066,0x0000000c,0x00000065,0x0004003b,
    0x00000066,0x00000067,0x0000000c,0x00040020,0x0000006e,0x0000000c,0x00000060,0x0004003b,
    0x0000003f,0x0000007a,0x00000001,0x0004002b,0x00000006,0x00000084,0x00000100,0x00040020,
    0x000000c4,0x00000007,0x0000000a,0x0003001d,0x000000e1,0x0000000a,0x0003001e,0x000000e2,
    0x000000e1,0x00040020,0x000000e3,0x0000000c,0x000000e2,0x0004003b,0x000000e3,0x000000e4,
    0x0000000c,0x00040020,0x000000f0,0x0000000c,0x0000000a,0x0004002b,0x0000000f,0x000000f3,
    0x00000100,0x0004001c,0x000000f4,0x00000060,0x000000f3,0x00040020,0x000000f5,0x00000004,
    0x000000f4,0x0004003b,0x000000f5,0x000000f6,0x00000004,0x00040020,0x000000fa,0x00000004,
    0x00000060,0x0004002b,0x00000006,0x000000fc,0x00000020,0x0004002b,0x0000000f,0x000000ff,
    0x00000005,0x0004002b,0x0000000f,0x00000100,0x00000108,0x00071168,0x00000101,0x00000060,
    0x00000027,0x0000004c,0x0000004c,0x00000015,0x00040020,0x00000102,0x00000007,0x00000101,
    0x0004001c,0x0000010d,0x0000000a,0x000000f3,0x00040020,0x0000010e,0x00000004,0x0000010d,
    0x0004003b,0x0000010e,0x0000010f,0x00000004,0x00040020,0x00000110,0x00000004,0x0000000a,
    0x0003001d,0x0000014c,0x0000000a,0x0003001e,0x0000014d,0x0000014c,0x00040020,0x0000014e,
    0x0000000c,0x0000014d,0x0004003b,0x0000014e,0x0000014f,0x0000000c,0x0004002b,0x00000006,
    0x00000155,0x00000003,0x00040020,0x00000156,0x00000009,0x0000000a,0x0003001d,0x00000163,
    0x0000000a,0x0003001e,0x00000164,0x00000163,0x00040020,0x00000165,0x0000000c,0x00000164,
    0x0004003b,0x00000165,0x00000166,0x0000000c,0x0004002b,0x0000000f,0x00000174,0x00000020,
    0x0006002c,0x0000003e,0x00000175,0x00000174,0x00000015,0x00000015,0x00050036,0x00000002,
    0x00000004,0x00000000,0x00000003,0x000200f8,0x00000005,0x0004003b,0x00000007,0x00000008,
    0x00000007,0x0004003b,0x00000007,0x00000014,0x00000007,0x0004003b,0x00000007,0x00000018,
    0x00000007,0x0004003b,0x00000007,0x0000001c,0x00000007,0x0004003b,0x00000007,0x00000020,
    0x00000007,0x0004003b,0x00000007,0x00000023,0x00000007,0x0004003b,0x00000007,0x00000026,
    0x00000007,0x0004003b,0x00000007,0x0000002a,0x00000007,0x0004003b,0x00000007,0x0000002e,
    0x00000007,0x0004003b,0x00000007,0x00000031,0x00000007,0x0004003b,0x00000007,0x00000034,
    0x00000007,0x0004003b,0x00000007,0x00000037,0x00000007,0x0004003b,0x00000007,0x0000003d,
    0x00000007,0x0004003b,0x00000007,0x00000047,0x00000007,0x0004003b,0x0000004e,0x0000004f,
    0x00000007,0x0004003b,0x00000007,0x00000052,0x00000007,0x0004003b,0x00000007,0x00000056,
    0x00000007,0x0004003b,0x00000062,0x00000063,0x00000007,0x0004003b,0x00000007,0x00000079,
    0x00000007,0x0004003b,0x00000007,0x00000086,0x00000007,0x0004003b,0x00000007,0x00000089,
    0x00000007,0x0004003b,0x00000007,0x0000008e,0x00000007,0x0004003b,0x00000007,0x00000092,
    0x00000007,0x0004003b,0x00000007,0x00000096,0x00000007,0x0004003b,0x00000007,0x0000009a,
    0x00000007,0x0004003b,0x00000007,0x000000a0,0x00000007,0x0004003b,0x00000007,0x000000a4,
    0x00000007,0x0004003b,0x00000007,0x000000aa,0x00000007,0x0004003b,0x00000007,0x000000ae,
    0x00000007,0x0004003b,0x00000007,0x000000b4,0x00000007,0x0004003b,0x00000007,0x000000bc,
    0x00000007,0x0004003b,0x000000c4,0x000000c5,0x00000007,0x0004003b,0x00000102,0x00000103,
    0x00000007,0x0004003b,0x00000007,0x00000112,0x00000007,0x0004003b,0x00000007,0x0000011d,
    0x00000007,0x0004003b,0x00000007,0x00000120,0x00000007,0x0004003b,0x00000007,0x00000125,
    0x00000007,0x0004003b,0x00000007,0x00000129,0x00000007,0x0004003b,0x00000007,0x0000012d,
    0x00000007,0x0004003b,0x00000007,0x00000131,0x00000007,0x0004003b,0x000000c4,0x00000144,
    0x00000007,0x00060041,0x00000011,0x00000012,0x0000000d,0x0000000e,0x00000010,0x0004003d,
    0x00000006,0x00000013,0x00000012,0x0003003e,0x00000008,0x00000013,0x00060041,0x00000011,
    0x00000016,0x0000000d,0x0000000e,0x00000015,0x0004003d,0x00000006,0x00000017,0x00000016,
    0x0003003e,0x00000014,0x00000017,0x00060041,0x00000011,0x0000001a,0x0000000d,0x0000000e,
    0x00000019,0x0004003d,0x00000006,0x0000001b,0x0000001a,0x0003003e,0x00000018,0x0000001b,
    0x00060041,0x00000011,0x0000001e,0x0000000d,0x0000001d,0x00000010,0x0004003d,0x00000006,
    0x0000001f,0x0000001e,0x0003003e,0x0000001c,0x0000001f,0x00060041,0x00000011,0x00000021,
    0x0000000d,0x0000001d,0x00000015,0x0004003d,0x00000006,0x00000022,0x00000021,0x0003003e,
    0x00000020,0x00000022,0x00060041,0x00000011,0x00000024,0x0000000d,0x0000001d,0x00000019,
    0x0004003d,0x00000006,0x00000025,0x00000024,0x0003003e,0x00000023,0x00000025,0x00060041,
    0x00000011,0x00000028,0x0000000d,0x0000001d,0x00000027,0x0004003d,0x00000006,0x00000029,
    0x00000028,0x0003003e,0x00000026,0x00000029,0x00060041,0x00000011,0x0000002c,0x0000000d,
    0x0000002b,0x00000010,0x0004003d,0x00000006,0x0000002d,0x0000002c,0x0003003e,0x0000002a,
    0x0000002d,0x00060041,0x00000011,0x0000002f,0x0000000d,0x0000002b,0x00000015,0x0004003d,
    0x00000006,0x00000030,0x0000002f,0x0003003e,0x0000002e,0x00000030,0x00060041,0x00000011,
    0x00000032,0x0000000d,0x0000002b,0x00000019,0x0004003d,0x00000006,0x00000033,0x00000032,
    0x0003003e,0x00000031,0x00000033,0x00060041,0x00000011,0x00000035,0x0000000d,0x0000002b,
    0x00000027,0x0004003d,0x00000006,0x00000036,0x00000035,0x0003003e,0x00000034,0x00000036,
    0x0004003d,0x00000006,0x00000038,0x00000023,0x0004003d,0x00000006,0x00000039,0x0000002e,
    0x00050084,0x00000006,0x0000003a,0x00000038,0x00000039,0x0004003d,0x00000006,0x0000003b,
    0x0000002a,0x00050084,0x00000006,0x0000003c,0x0000003a,0x0000003b,0x0003003e,0x00000037,
    0x0000003c,0x00050041,0x00000041,0x00000042,0x00000040,0x00000010,0x0004003d,0x0000000f,
    0x00000043,0x00000042,0x0004007c,0x00000006,0x00000044,0x00000043,0x00050084,0x00000006,
    0x00000046,0x00000044,0x00000045,0x0003003e,0x0000003d,0x00000046,0x00050041,0x00000041,
    0x00000048,0x00000040,0x00000015,0x0004003d,0x0000000f,0x00000049,0x00000048,0x0004007c,
    0x00000006,0x0000004a,0x00000049,0x00050084,0x00000006,0x0000004b,0x0000004a,0x00000045,
    0x0003003e,0x00000047,0x0000004b,0x0003003e,0x0000004f,0x00000051,0x0004003d,0x00000006,
    0x00000053,0x0000002e,0x0004003d,0x00000006,0x00000054,0x0000002a,0x00050084,0x00000006,
    0x00000055,0x00000053,0x00000054,0x0003003e,0x00000052,0x00000055,0x0003003e,0x00000056,
    0x0000001d,0x000200f9,0x00000057,0x000200f8,0x00000057,0x000400f6,0x00000059,0x0000005a,
    0x00000000,0x000200f9,0x0000005b,0x000200f8,0x0000005b,0x0004003d,0x00000006,0x0000005c,
    0x00000056,0x0004003d,0x00000006,0x0000005d,0x00000037,0x000500b1,0x0000005e,0x0000005f,
    0x0000005c,0x0000005d,0x000400fa,0x0000005f,0x00000058,0x00000059,0x000200f8,0x00000058,
    0x0004003d,0x00000006,0x00000068,0x0000003d,0x0004003d,0x00000006,0x00000069,0x00000037,
    0x00050084,0x00000006,0x0000006a,0x00000068,0x00000069,0x0004003d,0x00000006,0x0000006b,
    0x00000056,0x00050080,0x00000006,0x0000006c,0x0000006a,0x0000006b,0x0004007c,0x0000000f,
    0x0000006d,0x0000006c,0x00060041,0x0000006e,0x0000006f,0x00000067,0x0000001d,0x0000006d,
    0x0004003d,0x00000006,0x00000070,0x0000003d,0x0004003d,0x00000006,0x00000071,0x00000037,
    0x00050084,0x00000006,0x00000072,0x00000070,0x00000071,0x0004003d,0x00000006,0x00000073,
    0x00000056,0x00050080,0x00000006,0x00000074,0x00000072,0x00000073,0x0004007c,0x0000000f,
    0x00000075,0x00000074,0x0004003d,0x00000006,0x00000076,0x00000037,0x0004007c,0x0000000f,
    0x00000077,0x00000076,0x00071169,0x00000061,0x00000078,0x0000006f,0x0000001d,0x00000077,
    0x00000000,0x0003003e,0x00000063,0x00000078,0x00050041,0x00000041,0x0000007b,0x0000007a,
    0x00000010,0x0004003d,0x0000000f,0x0000007c,0x0000007b,0x0004007c,0x00000006,0x0000007d,
    0x0000007c,0x0003003e,0x00000079,0x0000007d,0x000200f9,0x0000007e,0x000200f8,0x0000007e,
    0x000400f6,0x00000080,0x00000081,0x00000000,0x000200f9,0x00000082,0x000200f8,0x00000082,
    0x0004003d,0x00000006,0x00000083,0x00000079,0x000500b1,0x0000005e,0x00000085,0x00000083,
    0x00000084,0x000400fa,0x00000085,0x0000007f,0x00000080,0x000200f8,0x0000007f,0x0004003d,
    0x00000006,0x00000087,0x00000079,0x00050087,0x00000006,0x00000088,0x00000087,0x00000045,
    0x0003003e,0x00000086,0x00000088,0x0004003d,0x00000006,0x0000008a,0x00000079,0x0004003d,
    0x00000006,0x0000008b,0x00000086,0x00050084,0x00000006,0x0000008c,0x0000008b,0x00000045,
    0x00050082,0x00000006,0x0000008d,0x0000008a,0x0000008c,0x0003003e,0x00000089,0x0000008d,
    0x0004003d,0x00000006,0x0000008f,0x00000056,0x0004003d,0x00000006,0x00000090,0x00000086,
    0x00050080,0x00000006,0x00000091,0x0000008f,0x00000090,0x0003003e,0x0000008e,0x00000091,
    0x0004003d,0x00000006,0x00000093,0x00000047,0x0004003d,0x00000006,0x00000094,0x00000089,
    0x00050080,0x00000006,0x00000095,0x00000093,0x00000094,0x0003003e,0x00000092,0x00000095,
    0x0004003d,0x00000006,0x00000097,0x0000008e,0x0004003d,0x00000006,0x00000098,0x00000052,
    0x00050087,0x00000006,0x00000099,0x00000097,0x00000098,0x0003003e,0x00000096,0x00000099,
    0x0004003d,0x00000006,0x0000009b,0x0000008e,0x0004003d,0x00000006,0x0000009c,0x00000096,
    0x0004003d,0x00000006,0x0000009d,0x00000052,0x00050084,0x00000006,0x0000009e,0x0000009c,
    0x0000009d,0x00050082,0x00000006,0x0000009f,0x0000009b,0x0000009e,0x0003003e,0x0000009a,
    0x0000009f,0x0004003d,0x00000006,0x000000a1,0x0000009a,0x0004003d,0x00000006,0x000000a2,
    0x0000002a,0x00050087,0x00000006,0x000000a3,0x000000a1,0x000000a2,0x0003003e,0x000000a0,
    0x000000a3,0x0004003d,0x00000006,0x000000a5,0x0000009a,0x0004003d,0x00000006,0x000000a6,
    0x000000a0,0x0004003d,0x00000006,0x000000a7,0x0000002a,0x00050084,0x00000006,0x000000a8,
    0x000000a6,0x000000a7,0x00050082,0x00000006,0x000000a9,0x000000a5,0x000000a8,0x0003003e,
    0x000000a4,0x000000a9,0x0004003d,0x00000006,0x000000ab,0x00000092,0x0004003d,0x00000006,
    0x000000ac,0x00000008,0x00050087,0x00000006,0x000000ad,0x000000ab,0x000000ac,0x0003003e,
    0x000000aa,0x000000ad,0x0004003d,0x00000006,0x000000af,0x00000092,0x0004003d,0x00000006,
    0x000000b0,0x000000aa,0x0004003d,0x00000006,0x000000b1,0x00000008,0x00050084,0x00000006,
    0x000000b2,0x000000b0,0x000000b1,0x00050082,0x00000006,0x000000b3,0x000000af,0x000000b2,
    0x0003003e,0x000000ae,0x000000b3,0x0004003d,0x00000006,0x000000b5,0x000000aa,0x0004003d,
    0x00000006,0x000000b6,0x00000031,0x00050084,0x00000006,0x000000b7,0x000000b5,0x000000b6,
    0x0004003d,0x00000006,0x000000b8,0x000000a0,0x00050080,0x00000006,0x000000b9,0x000000b7,
    0x000000b8,0x0004003d,0x00000006,0x000000ba,0x00000034,0x00050082,0x00000006,0x000000bb,
    0x000000b9,0x000000ba,0x0003003e,0x000000b4,0x000000bb,0x0004003d,0x00000006,0x000000bd,
    0x000000ae,0x0004003d,0x00000006,0x000000be,0x00000031,0x00050084,0x00000006,0x000000bf,
    0x000000bd,0x000000be,0x0004003d,0x00000006,0x000000c0,0x000000a4,0x00050080,0x00000006,
    0x000000c1,0x000000bf,0x000000c0,0x0004003d,0x00000006,0x000000c2,0x00000034,0x00050082,
    0x00000006,0x000000c3,0x000000c1,0x000000c2,0x0003003e,0x000000bc,0x000000c3,0x0003003e,
    0x000000c5,0x00000050,0x0004003d,0x00000006,0x000000c6,0x000000b4,0x000500af,0x0000005e,
    0x000000c7,0x000000c6,0x0000001d,0x0004003d,0x00000006,0x000000c8,0x000000b4,0x0004003d,
    0x00000006,0x000000c9,0x00000020,0x000500b1,0x0000005e,0x000000ca,0x000000c8,0x000000c9,
    0x000500a7,0x0000005e,0x000000cb,0x000000c7,0x000000ca,0x0004003d,0x00000006,0x000000cc,
    0x000000bc,0x000500af,0x0000005e,0x000000cd,0x000000cc,0x0000001d,0x000500a7,0x0000005e,
    0x000000ce,0x000000cb,0x000000cd,0x0004003d,0x00000006,0x000000cf,0x000000bc,0x0004003d,
    0x00000006,0x000000d0,0x0000001c,0x000500b1,0x0000005e,0x000000d1,0x000000cf,0x000000d0,
    0x000500a7,0x0000005e,0x000000d2,0x000000ce,0x000000d1,0x0004003d,0x00000006,0x000000d3,
    0x00000096,0x0004003d,0x00000006,0x000000d4,0x00000023,0x000500b1,0x0000005e,0x000000d5,
    0x000000d3,0x000000d4,0x000500a7,0x0000005e,0x000000d6,0x000000d2,0x000000d5,0x0004003d,
    0x00000006,0x000000d7,0x000000aa,0x0004003d,0x00000006,0x000000d8,0x00000014,0x000500b1,
    0x0000005e,0x000000d9,0x000000d7,0x000000d8,0x000500a7,0x0000005e,0x000000da,0x000000d6,
    0x000000d9,0x0004003d,0x00000006,0x000000db,0x000000ae,0x0004003d,0x00000006,0x000000dc,
    0x00000008,0x000500b1,0x0000005e,0x000000dd,0x000000db,0x000000dc,0x000500a7,0x0000005e,
    0x000000de,0x000000da,0x000000dd,0x000300f7,0x000000e0,0x00000000,0x000400fa,0x000000de,
    0x000000df,0x000000e0,0x000200f8,0x000000df,0x0004003d,0x00000006,0x000000e5,0x00000096,
    0x0004003d,0x00000006,0x000000e6,0x00000020,0x00050084,0x00000006,0x000000e7,0x000000e5,
    0x000000e6,0x0004003d,0x00000006,0x000000e8,0x0000001c,0x00050084,0x00000006,0x000000e9,
    0x000000e7,0x000000e8,0x0004003d,0x00000006,0x000000ea,0x000000b4,0x0004003d,0x00000006,
    0x000000eb,0x0000001c,0x00050084,0x00000006,0x000000ec,0x000000ea,0x000000eb,0x00050080,
    0x00000006,0x000000ed,0x000000e9,0x000000ec,0x0004003d,0x00000006,0x000000ee,0x000000bc,
    0x00050080,0x00000006,0x000000ef,0x000000ed,0x000000ee,0x00060041,0x000000f0,0x000000f1,
    0x000000e4,0x0000001d,0x000000ef,0x0004003d,0x0000000a,0x000000f2,0x000000f1,0x0003003e,
    0x000000c5,0x000000f2,0x000200f9,0x000000e0,0x000200f8,0x000000e0,0x0004003d,0x00000006,
    0x000000f7,0x00000079,0x0004003d,0x0000000a,0x000000f8,0x000000c5,0x00040073,0x00000060,
    0x000000f9,0x000000f8,0x00050041,0x000000fa,0x000000fb,0x000000f6,0x000000f7,0x0005003e,
    0x000000fb,0x000000f9,0x00000028,0x00000019,0x000200f9,0x00000081,0x000200f8,0x00000081,
    0x0004003d,0x00000006,0x000000fd,0x00000079,0x00050080,0x00000006,0x000000fe,0x000000fd,
    0x000000fc,0x0003003e,0x00000079,0x000000fe,0x000200f9,0x0000007e,0x000200f8,0x00000080,
    0x000300e1,0x000000ff,0x00000100,0x000400e0,0x00000019,0x00000019,0x00000100,0x00050041,
    0x000000fa,0x00000104,0x000000f6,0x00000010,0x00081169,0x00000101,0x00000105,0x00000104,
    0x0000001d,0x0000004c,0x00000030,0x00000019,0x0003003e,0x00000103,0x00000105,0x0004003d,
    0x00000061,0x00000106,0x00000063,0x0004003d,0x00000101,0x00000107,0x00000103,0x0004003d,
    0x0000004d,0x00000108,0x0000004f,0x0006116b,0x0000004d,0x00000109,0x00000106,0x00000107,
    0x00000108,0x0003003e,0x0000004f,0x00000109,0x000400e0,0x00000019,0x00000019,0x00000100,
    0x000200f9,0x0000005a,0x000200f8,0x0000005a,0x0004003d,0x00000006,0x0000010a,0x00000056,
    0x00050080,0x00000006,0x0000010b,0x0000010a,0x00000045,0x0003003e,0x00000056,0x0000010b,
    0x000200f9,0x00000057,0x000200f8,0x00000059,0x0004003d,0x0000004d,0x0000010c,0x0000004f,
    0x00050041,0x00000110,0x00000111,0x0000010f,0x00000010,0x0007116a,0x00000111,0x0000010c,
    0x0000001d,0x0000004c,0x00000028,0x00000019,0x000300e1,0x000000ff,0x00000100,0x000400e0,
    0x00000019,0x00000019,0x00000100,0x00050041,0x00000041,0x00000113,0x0000007a,0x00000010,
    0x0004003d,0x0000000f,0x00000114,0x00000113,0x0004007c,0x00000006,0x00000115,0x00000114,
    0x0003003e,0x00000112,0x00000115,0x000200f9,0x00000116,0x000200f8,0x00000116,0x000400f6,
    0x00000118,0x00000119,0x00000000,0x000200f9,0x0000011a,0x000200f8,0x0000011a,0x0004003d,
    0x00000006,0x0000011b,0x00000112,0x000500b1,0x0000005e,0x0000011c,0x0000011b,0x00000084,
    0x000400fa,0x0000011c,0x00000117,0x00000118,0x000200f8,0x00000117,0x0004003d,0x00000006,
    0x0000011e,0x00000112,0x00050087,0x00000006,0x0000011f,0x0000011e,0x00000045,0x0003003e,
    0x0000011d,0x0000011f,0x0004003d,0x00000006,0x00000121,0x00000112,0x0004003d,0x00000006,
    0x00000122,0x0000011d,0x00050084,0x00000006,0x00000123,0x00000122,0x00000045,0x00050082,
    0x00000006,0x00000124,0x00000121,0x00000123,0x0003003e,0x00000120,0x00000124,0x0004003d,
    0x00000006,0x00000126,0x0000003d,0x0004003d,0x00000006,0x00000127,0x0000011d,0x00050080,
    0x00000006,0x00000128,0x00000126,0x00000127,0x0003003e,0x00000125,0x00000128,0x0004003d,
    0x00000006,0x0000012a,0x00000047,0x0004003d,0x00000006,0x0000012b,0x00000120,0x00050080,
    0x00000006,0x0000012c,0x0000012a,0x0000012b,0x0003003e,0x00000129,0x0000012c,0x0004003d,
    0x00000006,0x0000012e,0x00000129,0x0004003d,0x00000006,0x0000012f,0x00000008,0x00050087,
    0x00000006,0x00000130,0x0000012e,0x0000012f,0x0003003e,0x0000012d,0x00000130,0x0004003d,
    0x00000006,0x00000132,0x00000129,0x0004003d,0x00000006,0x00000133,0x0000012d,0x0004003d,
    0x00000006,0x00000134,0x00000008,0x00050084,0x00000006,0x00000135,0x00000133,0x00000134,
    0x00050082,0x00000006,0x00000136,0x00000132,0x00000135,0x0003003e,0x00000131,0x00000136,
    0x0004003d,0x00000006,0x00000137,0x00000125,0x0004003d,0x00000006,0x00000138,0x00000018,
    0x000500b1,0x0000005e,0x00000139,0x00000137,0x00000138,0x0004003d,0x00000006,0x0000013a,
    0x0000012d,0x0004003d,0x00000006,0x0000013b,0x00000014,0x000500b1,0x0000005e,0x0000013c,
    0x0000013a,0x0000013b,0x000500a7,0x0000005e,0x0000013d,0x00000139,0x0000013c,0x0004003d,
    0x00000006,0x0000013e,0x00000131,0x0004003d,0x00000006,0x0000013f,0x00000008,0x000500b1,
    0x0000005e,0x00000140,0x0000013e,0x0000013f,0x000500a7,0x0000005e,0x00000141,0x0000013d,
    0x00000140,0x000300f7,0x00000143,0x00000000,0x000400fa,0x00000141,0x00000142,0x00000143,
    0x000200f8,0x00000142,0x0004003d,0x00000006,0x00000145,0x00000112,0x00050041,0x00000110,
    0x00000146,0x0000010f,0x00000145,0x0006003d,0x0000000a,0x00000147,0x00000146,0x00000030,
    0x00000019,0x0003003e,0x00000144,0x00000147,0x0004003d,0x00000006,0x00000148,0x00000026,
    0x000500ab,0x0000005e,0x00000149,0x00000148,0x0000001d,0x000300f7,0x0000014b,0x00000000,
    0x000400fa,0x00000149,0x0000014a,0x0000014b,0x000200f8,0x0000014a,0x0004003d,0x00000006,
    0x00000150,0x00000125,0x00060041,0x000000f0,0x00000151,0x0000014f,0x0000001d,0x00000150,
    0x0004003d,0x0000000a,0x00000152,0x00000151,0x0004003d,0x0000000a,0x00000153,0x00000144,
    0x00050081,0x0000000a,0x00000154,0x00000153,0x00000152,0x0003003e,0x00000144,0x00000154,
    0x000200f9,0x0000014b,0x000200f8,0x0000014b,0x00050041,0x00000156,0x00000157,0x0000000d,
    0x00000155,0x0004003d,0x0000000a,0x00000158,0x00000157,0x000500ba,0x0000005e,0x00000159,
    0x00000158,0x00000050,0x0004003d,0x0000000a,0x0000015a,0x00000144,0x000500b8,0x0000005e,
    0x0000015b,0x0000015a,0x00000050,0x000500a7,0x0000005e,0x0000015c,0x00000159,0x0000015b,
    0x000300f7,0x0000015e,0x00000000,0x000400fa,0x0000015c,0x0000015d,0x0000015e,0x000200f8,
    0x0000015d,0x00050041,0x00000156,0x0000015f,0x0000000d,0x00000155,0x0004003d,0x0000000a,
    0x00000160,0x0000015f,0x0004003d,0x0000000a,0x00000161,0x00000144,0x00050085,0x0000000a,
    0x00000162,0x00000161,0x00000160,0x0003003e,0x00000144,0x00000162,0x000200f9,0x0000015e,
    0x000200f8,0x0000015e,0x0004003d,0x00000006,0x00000167,0x00000125,0x0004003d,0x00000006,
    0x00000168,0x00000014,0x00050084,0x00000006,0x00000169,0x00000167,0x00000168,0x0004003d,
    0x00000006,0x0000016a,0x0000012d,0x00050080,0x00000006,0x0000016b,0x00000169,0x0000016a,
    0x0004003d,0x00000006,0x0000016c,0x00000008,0x00050084,0x00000006,0x0000016d,0x0000016b,
    0x0000016c,0x0004003d,0x00000006,0x0000016e,0x00000131,0x00050080,0x00000006,0x0000016f,
    0x0000016d,0x0000016e,0x0004003d,0x0000000a,0x00000170,0x00000144,0x00060041,0x000000f0,
    0x00000171,0x00000166,0x0000001d,0x0000016f,0x0003003e,0x00000171,0x00000170,0x000200f9,
    0x00000143,0x000200f8,0x00000143,0x000200f9,0x00000119,0x000200f8,0x00000119,0x0004003d,
    0x00000006,0x00000172,0x00000112,0x00050080,0x00000006,0x00000173,0x00000172,0x000000fc,
    0x0003003e,0x00000112,0x00000173,0x000200f9,0x00000116,0x000200f8,0x00000118,0x000100fd,
    0x00010038
};
constexpr size_t kCoopMatConvSpvWords = sizeof(kCoopMatConvSpv) / sizeof(uint32_t);

// IEEE-754 fp16 → fp32 conversion.  Handles ±0, normals, and ±inf/NaN.
// Subnormals (e==0, m!=0) are flushed to ±0 — acceptable for trained
// conv weights where we never see subnormals in practice.
//
// Layout reference:
//   fp16: [s:1] [e:5] [m:10]  bias = 15
//   fp32: [s:1] [e:8] [m:23]  bias = 127
static float fp16ToFp32(uint16_t h) {
    uint32_t s = (uint32_t)(h & 0x8000u) << 16;
    uint32_t e = (uint32_t)(h >> 10) & 0x1Fu;
    uint32_t m = (uint32_t)(h & 0x3FFu);
    uint32_t v;
    if (e == 0) {
        // ±0 (m==0) or subnormal (m!=0) → flush to ±0
        v = s;
    } else if (e == 31) {
        // inf (m==0) or NaN (m!=0)
        v = s | 0x7F800000u | (m << 13);
    } else {
        // normal: rebias exponent 15 → 127, shift mantissa 10 → 23
        v = s | ((e + (127 - 15)) << 23) | (m << 13);
    }
    float r;
    std::memcpy(&r, &v, sizeof(r));
    return r;
}

// §J.3.e.Y 4Y.5a — return raw .bin bytes (fp16 for Conv/Deconv
// weights, fp32 for biases / MemoryData) without unpacking.  Caller
// uses this when feeding a shader binding that declares
// `float16_t buf[]` so the buffer layout matches storage type.
struct TensorRaw {
    const uint8_t* data    = nullptr;
    size_t         bytes   = 0;
    bool           isFp16  = false;
};
TensorRaw getTensorRaw(const Model& m, const QString& tensorName) {
    TensorRaw r;
    auto it = m.tensorByName.find(tensorName);
    if (it == m.tensorByName.end()) return r;
    const WeightTensor& t = m.tensors[it->second];
    if (t.byteOffset > m.weightBlob.size()) return r;
    r.isFp16 = (t.dtype == TensorDType::Float16);
    size_t elemBytes = r.isFp16 ? sizeof(uint16_t) : sizeof(float);
    if (t.byteOffset + t.elemCount * elemBytes > m.weightBlob.size()) return r;
    r.data  = m.weightBlob.data() + t.byteOffset;
    r.bytes = t.elemCount * elemBytes;
    return r;
}

std::vector<float> getTensorAsFp32(const Model& m, const QString& tensorName) {
    auto it = m.tensorByName.find(tensorName);
    if (it == m.tensorByName.end()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] getTensorAsFp32: tensor '%s' not found",
                    qUtf8Printable(tensorName));
        return {};
    }
    const WeightTensor& t = m.tensors[it->second];
    std::vector<float> out;
    out.reserve(t.elemCount);
    if (t.byteOffset > m.weightBlob.size()) return {};
    if (t.dtype == TensorDType::Float32) {
        if (t.byteOffset + t.elemCount * sizeof(float) > m.weightBlob.size()) return {};
        const float* p = reinterpret_cast<const float*>(m.weightBlob.data() + t.byteOffset);
        out.assign(p, p + t.elemCount);
    } else { // Float16
        if (t.byteOffset + t.elemCount * sizeof(uint16_t) > m.weightBlob.size()) return {};
        const uint16_t* p = reinterpret_cast<const uint16_t*>(m.weightBlob.data() + t.byteOffset);
        for (size_t i = 0; i < t.elemCount; ++i) {
            out.push_back(fp16ToFp32(p[i]));
        }
    }
    return out;
}

void referenceConv2D(const float* in, int inW, int inH, int inC,
                     const float* weight, int outChan, int kernelH, int kernelW,
                     const float* bias,
                     int strideH, int strideW, int padH, int padW,
                     float leakyReluSlope,
                     float* out, int outW, int outH) {
    // weight layout: [N, C, kH, kW] (NCHW) — matches ncnn / PyTorch.
    // input layout : [C, H, W]
    // output layout: [N, outH, outW]
    //
    // Each output cell (n, oy, ox) accumulates inC * kH * kW MAC ops.
    // Boundary pixels (oy*stride - pad + ky outside [0, inH)) treated
    // as zero (zero-padded).  Bias added per-output-channel.
    for (int n = 0; n < outChan; ++n) {
        const float biasVal = bias ? bias[n] : 0.0f;
        for (int oy = 0; oy < outH; ++oy) {
            for (int ox = 0; ox < outW; ++ox) {
                float acc = biasVal;
                for (int c = 0; c < inC; ++c) {
                    for (int ky = 0; ky < kernelH; ++ky) {
                        int iy = oy * strideH + ky - padH;
                        if (iy < 0 || iy >= inH) continue;
                        for (int kx = 0; kx < kernelW; ++kx) {
                            int ix = ox * strideW + kx - padW;
                            if (ix < 0 || ix >= inW) continue;
                            float w = weight[((n * inC + c) * kernelH + ky) * kernelW + kx];
                            float v = in[(c * inH + iy) * inW + ix];
                            acc += w * v;
                        }
                    }
                }
                if (leakyReluSlope > 0.0f && acc < 0.0f) acc *= leakyReluSlope;
                out[(n * outH + oy) * outW + ox] = acc;
            }
        }
    }
}

// Phase 4e — Deconvolution (transposed conv) CPU reference.
// Weight layout: (in_ch, out_ch, kH, kW) — note ic OUTER, swapped vs Conv.
// Output dim: outH = (inH - 1) * strideH + kH - padH_top - padH_bottom
//             (assumes padTop == padBottom == padH; same for W).
void referenceDeconv2D(const float* in, int inW, int inH, int inC,
                       const float* weight, int outChan, int kernelH, int kernelW,
                       const float* bias,
                       int strideH, int strideW, int padH, int padW,
                       float* out, int outW, int outH) {
    for (int n = 0; n < outChan; ++n) {
        const float biasVal = bias ? bias[n] : 0.0f;
        for (int oy = 0; oy < outH; ++oy) {
            for (int ox = 0; ox < outW; ++ox) {
                float acc = biasVal;
                for (int c = 0; c < inC; ++c) {
                    for (int ky = 0; ky < kernelH; ++ky) {
                        int ihNum = oy + padH - ky;
                        if (ihNum < 0) continue;
                        if ((ihNum % strideH) != 0) continue;
                        int ih = ihNum / strideH;
                        if (ih >= inH) continue;
                        for (int kx = 0; kx < kernelW; ++kx) {
                            int iwNum = ox + padW - kx;
                            if (iwNum < 0) continue;
                            if ((iwNum % strideW) != 0) continue;
                            int iw = iwNum / strideW;
                            if (iw >= inW) continue;
                            // ncnn Deconv weight layout: out_ch OUTER (same as Conv).
                            float w = weight[((n * inC + c) * kernelH + ky) * kernelW + kx];
                            float v = in[(c * inH + ih) * inW + iw];
                            acc += w * v;
                        }
                    }
                }
                out[(n * outH + oy) * outW + ox] = acc;
            }
        }
    }
}

bool runConv2DCpuSmoke(const Model& m) {
    // Find Conv_16 — first conv in encoder branch (3 RGB → 16 ch, k=3
    // s=2 p=1, has bias, LeakyReLU 0.2).
    QString convName;
    for (const auto& L : m.layers) {
        if (L.kind == OpKind::Convolution && L.name == "Conv_16") {
            convName = L.name; break;
        }
    }
    if (convName.isEmpty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] CpuSmoke: Conv_16 not in graph (model layout changed?)");
        return false;
    }
    auto weight = getTensorAsFp32(m, "Conv_16/weight");
    auto bias   = getTensorAsFp32(m, "Conv_16/bias");
    if (weight.size() != 432 || bias.size() != 16) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] CpuSmoke: Conv_16 weight/bias size mismatch "
                     "(got %zu/%zu, expect 432/16)",
                     weight.size(), bias.size());
        return false;
    }

    // First fp16 weight from raw inspection was 0x28B3 = 0.036712.
    // Verify our unpack matches.
    const float kExpectedFirst = 0.036712f;
    float diff0 = std::abs(weight[0] - kExpectedFirst);
    if (diff0 > 1e-4f) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] CpuSmoke: fp16 unpack mismatch — got "
                     "weight[0]=%.6f, expect ~%.6f (delta=%.6f). "
                     "Either fp16 layout flag was misread, or our unpack has a bug.",
                     weight[0], kExpectedFirst, diff0);
        return false;
    }

    // Deterministic 64×64×3 RGB input via xorshift32 seeded on a
    // constant — so re-runs across machines / builds produce bit-identical
    // input and we can compare GPU output to CPU output later.
    constexpr int W = 64, H = 64, C = 3;
    constexpr int OUT_W = 32, OUT_H = 32, N = 16; // stride 2 pad 1 kernel 3
    std::vector<float> input((size_t)C * H * W);
    uint32_t st = 0x13371337u; // seed
    for (auto& v : input) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        v = (float)(st & 0xFFFFFF) / (float)0xFFFFFF;
    }
    std::vector<float> output((size_t)N * OUT_H * OUT_W);
    referenceConv2D(input.data(), W, H, C,
                    weight.data(), N, 3, 3,
                    bias.data(),
                    2, 2, 1, 1,
                    0.2f,
                    output.data(), OUT_W, OUT_H);

    // Sanity stats: no NaN, no Inf, plausible magnitudes.
    float lo = output[0], hi = output[0], sumAbs = 0.0f;
    int nanCount = 0, infCount = 0;
    for (float v : output) {
        if (std::isnan(v)) { nanCount++; continue; }
        if (std::isinf(v)) { infCount++; continue; }
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        sumAbs += std::abs(v);
    }
    float meanAbs = sumAbs / (float)output.size();
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] CpuSmoke Conv_16: weight[0]=%.6f (✓ matches fp16 0x28B3) "
                "bias[0]=%.6f, output 16×32×32 lo=%.4f hi=%.4f mean|·|=%.4f "
                "(NaN=%d Inf=%d)",
                weight[0], bias[0], lo, hi, meanAbs, nanCount, infCount);
    bool pass = (nanCount == 0 && infCount == 0
                 && meanAbs > 1e-4f && meanAbs < 100.0f
                 && hi > lo);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] CpuSmoke verdict: %s",
                pass ? "PASS" : "FAIL");
    // Dump first 5 output values so we can later compare to GPU output.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] CpuSmoke output sample [0..4]: %.6f %.6f %.6f %.6f %.6f",
                output[0], output[1], output[2], output[3], output[4]);
    return pass;
}

// Helper: integer-typed param accessor with default.  ncnn writes ints
// without a decimal point so our parser stored them as Int.
static int64_t getInt(const Layer& L, int id, int64_t def = 0) {
    auto it = L.params.find(id);
    if (it == L.params.end()) return def;
    if (it->second.kind == ParamValue::Int)   return it->second.i;
    if (it->second.kind == ParamValue::Float) return (int64_t)it->second.f;
    return def;
}

bool loadWeights(const QString& binPath, Model& m) {
    QFile f(binPath);
    if (!f.open(QIODevice::ReadOnly)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] loadWeights: cannot open %s",
                     qUtf8Printable(binPath));
        return false;
    }
    const qint64 fileSize = f.size();
    m.weightBlob.resize((size_t)fileSize);
    if (f.read(reinterpret_cast<char*>(m.weightBlob.data()), fileSize) != fileSize) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] loadWeights: short read from %s",
                     qUtf8Printable(binPath));
        m.weightBlob.clear();
        return false;
    }

    m.tensors.clear();
    m.tensorByName.clear();
    size_t cursor = 0;

    // ncnn fp16 magic: when a Convolution/Deconvolution weight tensor is
    // saved from ncnn2bin in fp16 mode, its block in .bin starts with this
    // 4-byte little-endian flag, then weight_data_size fp16 values.  Bias
    // tensors and MemoryData stay raw fp32 (no flag).  Verified empirically
    // for rife-v4.25-lite/flownet.bin (16128 fp32 MemoryData + 63 weight
    // tensors with fp16 flag + 63 fp32 biases = 11,276,252 bytes exactly).
    constexpr uint32_t kFp16Flag = 0x01306B47u;

    auto pushFp32Tensor = [&](WeightTensor&& wt) {
        wt.dtype     = TensorDType::Float32;
        wt.elemCount = (size_t)wt.n * (size_t)wt.c * (size_t)wt.h * (size_t)wt.w;
        wt.byteOffset = cursor;
        cursor += wt.elemCount * sizeof(float);
        m.tensorByName[wt.name] = (int)m.tensors.size();
        m.tensors.push_back(std::move(wt));
    };
    auto pushConvWeightTensor = [&](WeightTensor&& wt) -> bool {
        // Read the 4-byte flag first.
        if (cursor + 4 > m.weightBlob.size()) return false;
        uint32_t flag;
        std::memcpy(&flag, m.weightBlob.data() + cursor, sizeof(flag));
        cursor += 4;
        if (flag != kFp16Flag && flag != 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] loadWeights: unexpected weight flag 0x%08X "
                        "for layer '%s' (expected 0x01306B47 fp16 or 0x00000000 fp32)",
                        flag, qUtf8Printable(wt.name));
        }
        wt.dtype     = (flag == kFp16Flag) ? TensorDType::Float16 : TensorDType::Float32;
        wt.elemCount = (size_t)wt.n * (size_t)wt.c * (size_t)wt.h * (size_t)wt.w;
        wt.byteOffset = cursor;
        size_t bytesPerElem = (wt.dtype == TensorDType::Float16) ? 2 : 4;
        cursor += wt.elemCount * bytesPerElem;
        m.tensorByName[wt.name] = (int)m.tensors.size();
        m.tensors.push_back(std::move(wt));
        return true;
    };

    for (int idx = 0; idx < (int)m.layers.size(); ++idx) {
        const Layer& L = m.layers[idx];
        if (cursor > (size_t)fileSize) break;

        if (L.kind == OpKind::MemoryData) {
            // ncnn MemoryData params: 0=w, 1=h, 2=c.  Default 0 → 1.
            int64_t w = std::max<int64_t>(1, getInt(L, 0, 1));
            int64_t h = std::max<int64_t>(1, getInt(L, 1, 1));
            int64_t c = std::max<int64_t>(1, getInt(L, 2, 1));
            WeightTensor wt;
            wt.name     = L.name;
            wt.layerIdx = idx;
            wt.n = (int)c; wt.c = 1; wt.h = (int)h; wt.w = (int)w;
            pushFp32Tensor(std::move(wt));
        } else if (L.kind == OpKind::Convolution || L.kind == OpKind::Deconvolution) {
            // ncnn Convolution params:
            //   0=num_output  1=kernel_w  (defaults: 11=k_w as 1)
            //   2=dilation_w  3=stride_w  4=pad_left  5=bias_term
            //   6=weight_data_size  9=activation_type
            int64_t numOut = getInt(L, 0, 0);
            int64_t kernel = getInt(L, 1, 1);
            int64_t weightSize = getInt(L, 6, 0);
            int64_t hasBias = getInt(L, 5, 0);
            if (numOut <= 0 || weightSize <= 0) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-RIFE-VK] loadWeights: layer '%s' has bad numOut=%lld "
                            "weightSize=%lld — skipping",
                            qUtf8Printable(L.name), (long long)numOut, (long long)weightSize);
                continue;
            }
            int64_t inChan = weightSize / (numOut * kernel * kernel);
            if (inChan * numOut * kernel * kernel != weightSize) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-RIFE-VK] loadWeights: layer '%s' weight_size=%lld doesn't "
                            "factor as numOut*kernel*kernel*in (numOut=%lld kernel=%lld) — using "
                            "raw size, dim layout will be wrong",
                            qUtf8Printable(L.name), (long long)weightSize,
                            (long long)numOut, (long long)kernel);
                inChan = 1;
                kernel = (int64_t)std::sqrt((double)(weightSize / numOut));
                if (kernel <= 0) kernel = 1;
            }
            WeightTensor wt;
            wt.name     = L.name + "/weight";
            wt.layerIdx = idx;
            wt.n = (int)numOut;
            wt.c = (int)inChan;
            wt.h = (int)kernel;
            wt.w = (int)kernel;
            // Conv/Deconv weights have an fp16 flag header; biases don't.
            if (!pushConvWeightTensor(std::move(wt))) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] loadWeights: ran out of bytes reading "
                             "weight flag for layer '%s'", qUtf8Printable(L.name));
                return false;
            }
            if (hasBias) {
                WeightTensor wb;
                wb.name     = L.name + "/bias";
                wb.layerIdx = idx;
                wb.n = (int)numOut;
                wb.c = 1; wb.h = 1; wb.w = 1;
                pushFp32Tensor(std::move(wb));
            }
        }
        // Other op kinds (Input, Split, BinaryOp, ReLU, Crop, Concat,
        // Interp, PixelShuffle, Sigmoid, Eltwise, RifeWarp, Unknown)
        // do not consume .bin bytes.
    }

    if (cursor != (size_t)fileSize) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] loadWeights: byte mismatch — expected %lld bytes "
                     "from %zu tensors, got file size %lld (delta=%lld)",
                     (long long)cursor, m.tensors.size(),
                     (long long)fileSize, (long long)fileSize - (long long)cursor);
        return false;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] loadWeights OK: %zu tensors, %lld bytes (= .bin size)",
                m.tensors.size(), (long long)fileSize);
    return true;
}

// ============================================================================
// §J.3.e.X Phase 4g.1 — tensor shape inference.
//
// Given input shapes (in0/in1/in2), walks the layer graph in
// declaration order and computes (C, H, W) for every blob.  Returns
// false on any unknown op or shape rule failure.  Populates
// blobShapes (must be empty on entry).
//
// Per-op shape rules confirmed against rife-v4.25-lite/flownet.param
// (audit rounds in Phase 4a/4b/4c/4d/4e/4f), so this only covers what
// the model actually contains; future RIFE variants may need rule
// extensions (e.g. asymmetric padding, dilation > 1, Eltwise PROD).
// ============================================================================

bool inferBlobShapes(const Model& m,
                     const InferInputs& inputs,
                     std::unordered_map<QString, BlobShape>& blobShapes)
{
    // Map of blob name → shape.  Filled as we walk layers.
    auto get = [&](const QString& n, BlobShape& out) -> bool {
        auto it = blobShapes.find(n);
        if (it == blobShapes.end()) return false;
        out = it->second;
        return true;
    };

    // ncnn convolution kernel-extent helper accounting for dilation,
    // even though all 56 conv layers in this model are dilation=1.
    auto convKernelExtent = [](int k, int dilation) {
        return (k - 1) * dilation + 1;
    };

    // §REVIEW-1215 R064：畸形 .param 可能留下 inputs/outputs 不足的 layer，後續直接
    // 索引 [0] 會越界；每個 op 先檢查所需的最低輸入／輸出數量，不足就回報錯誤。
    auto requireIO = [](const Layer& L, size_t minIn, size_t minOut) -> bool {
        if (L.inputs.size() < minIn || L.outputs.size() < minOut) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] inferShapes: layer '%s' (%s) has %zu inputs / %zu outputs (need >=%zu/%zu)",
                         qUtf8Printable(L.name), qUtf8Printable(L.opType),
                         L.inputs.size(), L.outputs.size(), minIn, minOut);
            return false;
        }
        return true;
    };

    int inputIdx = 0;  // assigns in0/in1/in2 in declaration order
    for (const Layer& L : m.layers) {
        switch (L.kind) {
        case OpKind::Input: {
            if (L.outputs.size() != 1) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] inferShapes: Input '%s' has %d outputs (expect 1)",
                             qUtf8Printable(L.name), (int)L.outputs.size());
                return false;
            }
            BlobShape s;
            if      (inputIdx == 0) s = inputs.in0;
            else if (inputIdx == 1) s = inputs.in1;
            else if (inputIdx == 2) s = inputs.in2;
            else {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] inferShapes: more than 3 Input layers");
                return false;
            }
            if (!s.valid()) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] inferShapes: Input %d shape invalid (c=%d h=%d w=%d)",
                             inputIdx, s.c, s.h, s.w);
                return false;
            }
            blobShapes[L.outputs[0]] = s;
            ++inputIdx;
            break;
        }
        case OpKind::MemoryData: {
            // params: 0=w, 1=h, 2=c (defaults 0).  In flownet all are
            // (w=1, h=1, c=N) per-channel beta scalars.
            if (!requireIO(L, 0, 1)) return false;  // §REVIEW-1215 R064
            int w = paramInt(L, 0, 0);
            int h = paramInt(L, 1, 1);
            int c = paramInt(L, 2, 1);
            if (h == 0) h = 1;
            if (c == 0) c = 1;
            if (w <= 0 || h <= 0 || c <= 0) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] inferShapes: MemoryData '%s' invalid wxhxc=%dx%dx%d",
                             qUtf8Printable(L.name), w, h, c);
                return false;
            }
            blobShapes[L.outputs[0]] = { c, h, w };
            break;
        }
        case OpKind::Split: {
            // Replicate input shape to all outputs.
            if (!requireIO(L, 1, 0)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            for (const auto& o : L.outputs) blobShapes[o] = in;
            break;
        }
        case OpKind::Convolution: {
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            int outC   = paramInt(L, 0, 0);
            int kW     = paramInt(L, 1, 0);
            int kH     = paramInt(L, 11, kW);
            int dW     = paramInt(L, 2, 1);
            int dH     = paramInt(L, 12, dW);
            int sW     = paramInt(L, 3, 1);
            int sH     = paramInt(L, 13, sW);
            int padL   = paramInt(L, 4, 0);
            int padR   = paramInt(L, 14, padL);
            int padT   = paramInt(L, 15, padL);
            int padB   = paramInt(L, 16, padT);
            int kExtH  = convKernelExtent(kH, dH);
            int kExtW  = convKernelExtent(kW, dW);
            int outH   = (in.h + padT + padB - kExtH) / sH + 1;
            int outW   = (in.w + padL + padR - kExtW) / sW + 1;
            if (outC <= 0 || outH <= 0 || outW <= 0) return false;
            blobShapes[L.outputs[0]] = { outC, outH, outW };
            break;
        }
        case OpKind::Deconvolution: {
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            int outC = paramInt(L, 0, 0);
            int kW   = paramInt(L, 1, 0);
            int kH   = paramInt(L, 11, kW);
            int dW   = paramInt(L, 2, 1);
            int dH   = paramInt(L, 12, dW);
            int sW   = paramInt(L, 3, 1);
            int sH   = paramInt(L, 13, sW);
            int padL = paramInt(L, 4, 0);
            int padR = paramInt(L, 14, padL);
            int padT = paramInt(L, 15, padL);
            int padB = paramInt(L, 16, padT);
            int outPadR = paramInt(L, 18, 0);
            int outPadB = paramInt(L, 19, 0);
            int kExtH = convKernelExtent(kH, dH);
            int kExtW = convKernelExtent(kW, dW);
            int outH = (in.h - 1) * sH + kExtH - padT - padB + outPadB;
            int outW = (in.w - 1) * sW + kExtW - padL - padR + outPadR;
            // ncnn also has param 20/21 = absolute output size override.
            int absH = paramInt(L, 21, 0);
            int absW = paramInt(L, 20, 0);
            if (absH > 0) outH = absH;
            if (absW > 0) outW = absW;
            if (outC <= 0 || outH <= 0 || outW <= 0) return false;
            blobShapes[L.outputs[0]] = { outC, outH, outW };
            break;
        }
        case OpKind::BinaryOp: {
            // Output shape == input 0 (broadcast inputs match in this
            // model: tensor⊕tensor same-shape, tensor⊕beta channel-bcast,
            // tensor⊕scalar shape-preserving).
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            blobShapes[L.outputs[0]] = in;
            break;
        }
        case OpKind::ReLU:
        case OpKind::Sigmoid: {
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            blobShapes[L.outputs[0]] = in;
            break;
        }
        case OpKind::Crop: {
            // Audit: all 45 crops slice along channel axis only.
            // -23311=axes (1, 0)  -23309=starts  -23310=ends
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            auto itEnd = L.params.find(-23310);
            auto itStart = L.params.find(-23309);
            if (itEnd == L.params.end() || itStart == L.params.end()
                || itEnd->second.ia.size() < 1 || itStart->second.ia.size() < 1) {
                return false;
            }
            int s = (int)itStart->second.ia[0];
            int e = (int)itEnd->second.ia[0];
            if (e == 2147483647) e = in.c;
            int outC = e - s;
            if (outC <= 0) return false;
            blobShapes[L.outputs[0]] = { outC, in.h, in.w };
            break;
        }
        case OpKind::Concat: {
            // Default axis 0 = channel for ncnn 3D blobs.
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            int outC = 0;
            int outH = 0, outW = 0;
            for (int i = 0; i < (int)L.inputs.size(); ++i) {
                BlobShape in;
                if (!get(L.inputs[i], in)) return false;
                outC += in.c;
                if (i == 0) { outH = in.h; outW = in.w; }
            }
            blobShapes[L.outputs[0]] = { outC, outH, outW };
            break;
        }
        case OpKind::Interp: {
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            // params: 1=height_scale, 2=width_scale, 3=output_height,
            // 4=output_width.  3 layers in flownet have only 0=2 set
            // (no scale, no output dim) → identity.
            float hScale = 1.0f, wScale = 1.0f;
            auto itHs = L.params.find(1);
            auto itWs = L.params.find(2);
            if (itHs != L.params.end()) hScale = (float)itHs->second.f;
            if (itWs != L.params.end()) wScale = (float)itWs->second.f;
            int outH = paramInt(L, 3, 0);
            int outW = paramInt(L, 4, 0);
            if (outH == 0) outH = (int)((float)in.h * hScale + 0.5f);
            if (outW == 0) outW = (int)((float)in.w * wScale + 0.5f);
            if (outH <= 0) outH = in.h;
            if (outW <= 0) outW = in.w;
            blobShapes[L.outputs[0]] = { in.c, outH, outW };
            break;
        }
        case OpKind::PixelShuffle: {
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            int r = paramInt(L, 0, 1);
            if (r <= 0 || in.c % (r * r) != 0) return false;
            blobShapes[L.outputs[0]] = { in.c / (r * r), in.h * r, in.w * r };
            break;
        }
        case OpKind::Eltwise: {
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            blobShapes[L.outputs[0]] = in;
            break;
        }
        case OpKind::RifeWarp: {
            // Output shape == image (input 0); flow is input 1 and has
            // a different shape (2, H, W).
            if (!requireIO(L, 1, 1)) return false;  // §REVIEW-1215 R064
            BlobShape in;
            if (!get(L.inputs[0], in)) return false;
            blobShapes[L.outputs[0]] = in;
            break;
        }
        case OpKind::Unknown:
        default:
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] inferShapes: unknown op kind for layer '%s' (%s)",
                         qUtf8Printable(L.name), qUtf8Printable(L.opType));
            return false;
        }

        // Sanity: every output we just assigned must be valid.
        for (const auto& o : L.outputs) {
            auto it = blobShapes.find(o);
            if (it == blobShapes.end() || !it->second.valid()) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] inferShapes: layer '%s' output '%s' invalid",
                             qUtf8Printable(L.name), qUtf8Printable(o));
                return false;
            }
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] inferShapes: %zu blob shapes computed (model claims blobCount=%d)",
                blobShapes.size(), m.blobCount);
    return true;
}

void dumpModelSmoke(const QString& modelDir) {
    QString paramPath = modelDir + "/flownet.param";
    QString binPath   = modelDir + "/flownet.bin";

    QFileInfo binInfo(binPath);
    if (!binInfo.exists()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] flownet.bin missing at %s",
                     qUtf8Printable(binPath));
        return;
    }

    Model m;
    if (!parseParam(paramPath, m)) return;

    // Build sorted op-kind summary string.
    QString opSummary;
    auto add = [&](OpKind k) {
        auto it = m.opCounts.find(k);
        if (it == m.opCounts.end()) return;
        opSummary += QString(" %1=%2").arg(opKindName(k)).arg(it->second);
    };
    add(OpKind::Input);  add(OpKind::Convolution);  add(OpKind::Deconvolution);
    add(OpKind::BinaryOp); add(OpKind::Split); add(OpKind::ReLU);
    add(OpKind::MemoryData); add(OpKind::Crop); add(OpKind::Concat);
    add(OpKind::Interp); add(OpKind::PixelShuffle); add(OpKind::Sigmoid);
    add(OpKind::Eltwise); add(OpKind::RifeWarp); add(OpKind::Unknown);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] §J.3.e.X scaffold: parsed %s (magic=%d "
                "layerCount=%d blobCount=%d, .bin=%lld B)",
                qUtf8Printable(paramPath), m.magic, m.layerCount,
                m.blobCount, (long long)binInfo.size());
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] op distribution:%s",
                qUtf8Printable(opSummary));

    // Dump head + tail layers (terminal i/o tensors give us a sanity
    // check that input names are in0/in1/in2 and output is out0).
    auto layerLine = [](const Layer& L) -> QString {
        return QString("  [%1] %2 in=[%3] out=[%4]")
            .arg(opKindName(L.kind))
            .arg(L.name)
            .arg(L.inputs.join(','))
            .arg(L.outputs.join(','));
    };
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RIFE-VK] head 3 layers:");
    for (int i = 0; i < (int)m.layers.size() && i < 3; ++i) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s",
                    qUtf8Printable(layerLine(m.layers[i])));
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RIFE-VK] tail 3 layers:");
    for (int i = std::max(0, (int)m.layers.size() - 3); i < (int)m.layers.size(); ++i) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "%s",
                    qUtf8Printable(layerLine(m.layers[i])));
    }

    // §J.3.e.X Phase 2 — load weights and verify total bytes match.
    // Failure here signals .param/.bin out-of-sync (different model build).
    if (!loadWeights(binPath, m)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] weight load FAILED — Phase 2 won't proceed");
        return;
    }
    // Sample a few tensors so we can spot-check sizes line up with .param.
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RIFE-VK] first 3 weight tensors:");
    for (int i = 0; i < (int)m.tensors.size() && i < 3; ++i) {
        const auto& t = m.tensors[i];
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "  '%s' n=%d c=%d h=%d w=%d %s (%zu elems @ +%zu)",
                    qUtf8Printable(t.name), t.n, t.c, t.h, t.w,
                    t.dtype == TensorDType::Float16 ? "fp16" : "fp32",
                    t.elemCount, t.byteOffset);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RIFE-VK] last 3 weight tensors:");
    for (int i = std::max(0, (int)m.tensors.size() - 3); i < (int)m.tensors.size(); ++i) {
        const auto& t = m.tensors[i];
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "  '%s' n=%d c=%d h=%d w=%d %s (%zu elems @ +%zu)",
                    qUtf8Printable(t.name), t.n, t.c, t.h, t.w,
                    t.dtype == TensorDType::Float16 ? "fp16" : "fp32",
                    t.elemCount, t.byteOffset);
    }
    // Spot-check first MemoryData tensor's first 3 fp32 values against the
    // hex inspection (0.022, 0.103, 0.053) to confirm raw-fp32 layout.
    if (!m.tensors.empty()) {
        const auto& t0 = m.tensors[0];
        if (t0.byteOffset + 3 * sizeof(float) <= m.weightBlob.size()) {
            const float* p = reinterpret_cast<const float*>(m.weightBlob.data() + t0.byteOffset);
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] tensor[0] '%s' first 3 floats: %.6f %.6f %.6f "
                        "(expect ~0.022 ~0.103 ~0.053 from raw .bin inspection)",
                        qUtf8Printable(t0.name), p[0], p[1], p[2]);
        }
    }

    // §J.3.e.X Phase 3a — CPU reference Conv2D smoke against real
    // Conv_16 weights.  Verifies fp16 unpack + Conv math both correct
    // before we sink time into Vulkan dispatch infrastructure.
    runConv2DCpuSmoke(m);
}

// ============================================================================
// §J.3.e.X Phase 3b.2 — Vulkan GPU compute test
//
// Runs Conv_16 on the GPU via the kConv2DShaderGlsl compute shader,
// reads back the output, and compares to the trusted CPU reference
// (referenceConv2D from Phase 3a).  Self-contained: builds its own
// VkShaderModule / VkDescriptorSetLayout / VkPipeline / VkBuffers /
// VkCommandPool against caller-supplied VkDevice, dispatches once,
// verifies, tears everything down.
//
// Mimics the buildPipeline lambda pattern in vkfruc.cpp's
// createFrucComputeResources for consistency with existing VkFrucRenderer
// compute infrastructure.
// ============================================================================

namespace {

uint32_t findHostVisibleMemoryType(VkPhysicalDeviceMemoryProperties& mp,
                                    uint32_t typeBits) {
    // §J.3.e.Y 4Y.1a — prefer DEVICE_LOCAL | HOST_VISIBLE (BAR / ReBAR
    // memory) over plain HOST_VISIBLE for ~3-10× faster GPU access on
    // discrete GPUs.  RTX 30/40 + AMD RDNA2+ default-enable ReBAR which
    // exposes the entire VRAM as both device-local AND host-visible
    // (write-combined on the host side).  Falls back to plain HOST_VISIBLE
    // when BAR isn't available — same as v1.3.337 behaviour.
    // 沒有 ReBAR 的系統這塊只有約 256 MB，裝不下全部 blob：見 useDeviceLocalBlobs()。
    const VkMemoryPropertyFlags hostBits  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                          | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    const VkMemoryPropertyFlags preferred = hostBits | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(typeBits & (1u << i))) continue;
        if ((mp.memoryTypes[i].propertyFlags & preferred) == preferred) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(typeBits & (1u << i))) continue;
        if ((mp.memoryTypes[i].propertyFlags & hostBits) == hostBits) return i;
    }
    return UINT32_MAX;
}

// §J.3.e.Y 4Y.1b — find a memory type optimised for CPU READS (host-
// cached, NOT device-local).  GPU writes still happen via a
// vkCmdCopyBuffer from device-local source, so we don't need fast
// GPU access here.  HOST_CACHED gives full DDR4 read bandwidth via
// CPU cache; falls back to HOST_COHERENT (still cacheable on most
// platforms, just no explicit cache bit) when CACHED isn't exposed.
uint32_t findHostCachedMemoryType(VkPhysicalDeviceMemoryProperties& mp,
                                    uint32_t typeBits) {
    const VkMemoryPropertyFlags wantCached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                           | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const VkMemoryPropertyFlags wantPlain  = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    // Reject device-local — that's where the WC slow-read trap lives.
    auto isOk = [](VkMemoryPropertyFlags f, VkMemoryPropertyFlags want) {
        return (f & want) == want
            && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) == 0;
    };
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(typeBits & (1u << i))) continue;
        if (isOk(mp.memoryTypes[i].propertyFlags, wantCached)) return i;
    }
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if (!(typeBits & (1u << i))) continue;
        if (isOk(mp.memoryTypes[i].propertyFlags, wantPlain)) return i;
    }
    return UINT32_MAX;
}

struct GpuBuffer {
    VkBuffer        buf = VK_NULL_HANDLE;
    VkDeviceMemory  mem = VK_NULL_HANDLE;
    void*           mapped = nullptr;
    size_t          size = 0;
};

bool createHostBuffer(VkDevice device,
                      VkPhysicalDeviceMemoryProperties& mp,
                      PFN_vkCreateBuffer pfnCreateBuffer,
                      PFN_vkGetBufferMemoryRequirements pfnGetReq,
                      PFN_vkAllocateMemory pfnAlloc,
                      PFN_vkBindBufferMemory pfnBind,
                      PFN_vkMapMemory pfnMap,
                      VkDeviceSize size, GpuBuffer& out)
{
    out.size = (size_t)size;
    VkBufferCreateInfo bci = {};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size  = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
              | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
              | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (pfnCreateBuffer(device, &bci, nullptr, &out.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr = {};
    pfnGetReq(device, out.buf, &mr);
    uint32_t typeIdx = findHostVisibleMemoryType(mp, mr.memoryTypeBits);
    if (typeIdx == UINT32_MAX) return false;
    VkMemoryAllocateInfo mai = {};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize  = mr.size;
    mai.memoryTypeIndex = typeIdx;
    if (pfnAlloc(device, &mai, nullptr, &out.mem) != VK_SUCCESS) return false;
    if (pfnBind(device, out.buf, out.mem, 0) != VK_SUCCESS) return false;
    if (pfnMap(device, out.mem, 0, VK_WHOLE_SIZE, 0, &out.mapped) != VK_SUCCESS) return false;
    return true;
}

// §J.3.e.Y 4Y.1b — same as createHostBuffer but routes the allocation
// through findHostCachedMemoryType, picking host-cached system RAM
// (NOT BAR / device-local) so CPU reads hit DDR4 cache speed.  Used
// for the out0 readback staging.
bool createCachedHostBuffer(VkDevice device,
                            VkPhysicalDeviceMemoryProperties& mp,
                            PFN_vkCreateBuffer pfnCreateBuffer,
                            PFN_vkGetBufferMemoryRequirements pfnGetReq,
                            PFN_vkAllocateMemory pfnAlloc,
                            PFN_vkBindBufferMemory pfnBind,
                            PFN_vkMapMemory pfnMap,
                            VkDeviceSize size, GpuBuffer& out)
{
    out.size = (size_t)size;
    VkBufferCreateInfo bci = {};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size  = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
              | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
              | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (pfnCreateBuffer(device, &bci, nullptr, &out.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr = {};
    pfnGetReq(device, out.buf, &mr);
    uint32_t typeIdx = findHostCachedMemoryType(mp, mr.memoryTypeBits);
    if (typeIdx == UINT32_MAX) return false;
    VkMemoryAllocateInfo mai = {};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize  = mr.size;
    mai.memoryTypeIndex = typeIdx;
    if (pfnAlloc(device, &mai, nullptr, &out.mem) != VK_SUCCESS) return false;
    if (pfnBind(device, out.buf, out.mem, 0) != VK_SUCCESS) return false;
    if (pfnMap(device, out.mem, 0, VK_WHOLE_SIZE, 0, &out.mapped) != VK_SUCCESS) return false;
    return true;
}

// §RIFE-SMALLBAR（2026-12-19）：沒有 ReBAR 時，「CPU 可寫的顯示記憶體」只有約 256 MB，RIFE 的四百多個中間 blob 全放進去會配置失敗，
// 補幀就一直退回 block-match（GTX 1660 Ti 實測每次都失敗）。這種系統把只有 GPU 會碰的 blob 改放一般顯示記憶體。
// 有 ReBAR（或內顯）時維持原本的配置。VIPLE_RIFE_VK_DEVICE_LOCAL=0/1 是開發用覆寫，方便在有 ReBAR 的機器上驗這條路徑。
bool useDeviceLocalBlobs(const VkPhysicalDeviceMemoryProperties& mp)
{
    const QByteArray env = qgetenv("VIPLE_RIFE_VK_DEVICE_LOCAL");
    if (!env.isEmpty()) {
        return env != "0";
    }
    const VkMemoryPropertyFlags bar = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                    | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT
                                    | VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
        if ((mp.memoryTypes[i].propertyFlags & bar) == bar
            && mp.memoryHeaps[mp.memoryTypes[i].heapIndex].size >= (VkDeviceSize)1 << 30) {
            return false;
        }
    }
    return true;
}

// §RIFE-SMALLBAR：只給 GPU 用的 buffer，不 map（out.mapped 保持 nullptr）
bool createDeviceLocalBuffer(VkDevice device,
                             const VkPhysicalDeviceMemoryProperties& mp,
                             PFN_vkCreateBuffer pfnCreateBuffer,
                             PFN_vkGetBufferMemoryRequirements pfnGetReq,
                             PFN_vkAllocateMemory pfnAlloc,
                             PFN_vkBindBufferMemory pfnBind,
                             VkDeviceSize size, GpuBuffer& out)
{
    out.size = (size_t)size;
    VkBufferCreateInfo bci = {};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size  = size;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
              | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
              | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (pfnCreateBuffer(device, &bci, nullptr, &out.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements mr = {};
    pfnGetReq(device, out.buf, &mr);
    uint32_t typeIdx = UINT32_MAX;
    for (uint32_t i = 0; i < mp.memoryTypeCount && typeIdx == UINT32_MAX; ++i) {
        const VkMemoryPropertyFlags f = mp.memoryTypes[i].propertyFlags;
        if ((mr.memoryTypeBits & (1u << i)) && (f & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)
            && !(f & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) {
            typeIdx = i;
        }
    }
    if (typeIdx == UINT32_MAX) return false;
    VkMemoryAllocateInfo mai = {};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize  = mr.size;
    mai.memoryTypeIndex = typeIdx;
    if (pfnAlloc(device, &mai, nullptr, &out.mem) != VK_SUCCESS) return false;
    return pfnBind(device, out.buf, out.mem, 0) == VK_SUCCESS;
}

void destroyHostBuffer(VkDevice device,
                       PFN_vkUnmapMemory pfnUnmap,
                       PFN_vkDestroyBuffer pfnDestroyBuf,
                       PFN_vkFreeMemory pfnFreeMem,
                       GpuBuffer& b)
{
    if (b.mapped && pfnUnmap)        pfnUnmap(device, b.mem);
    if (b.buf  && pfnDestroyBuf)     pfnDestroyBuf(device, b.buf, nullptr);
    if (b.mem  && pfnFreeMem)        pfnFreeMem(device, b.mem, nullptr);
    b = {};
}

// §J.3.e.2.i.11 (v1.4.67) — cross-hardware FRUC auto-tier 的 GPU benchmark
// helper.  Definition lives OUTSIDE the anonymous namespace (line ~3414)
// so the symbol has external linkage and vkfruc.cpp can link to it.
// See declaration in rife_native_vk.h.

// ============================================================================
// §J.3.e.X Phase 4d helper — runComputeOnce.
// Wraps the full "compile shader → build pipeline → alloc buffers →
// dispatch → read back → tear down" boilerplate that Phase 3b/4a/4b/4c
// repeated inline.  New per-op tests (Phase 4d+) build on this so the
// per-op delta stays small.
// ============================================================================

struct ComputeBufferSpec {
    const float* hostInData = nullptr;  // null = leave zero-initialised
    size_t       elemCount  = 0;        // bytes = elemCount * sizeof(float); >0 required
    float*       readbackOut = nullptr; // null = skip readback for this binding
    // §J.3.e.Y 4Y.5a — when set (>0), buffer is sized to bytesOverride
    // and `hostInData` is treated as a raw byte pointer of that length.
    // Used to feed fp16 weight buffers from raw .bin bytes.  Readback
    // path still uses elemCount * sizeof(float) (output is fp32).
    size_t       bytesOverride = 0;
    const void*  hostInBytes   = nullptr;
};

struct RunComputeOptions {
    const char*       shaderGlsl   = nullptr;  // GLSL source (compile via ncnn glslang)
    // §J.3.e.Y 4Y.6 — alternative: pre-compiled SPIR-V binary.  Used
    // when ncnn glslang doesn't speak the required extension (e.g.
    // GL_KHR_cooperative_matrix).  When set, shaderGlsl is ignored.
    const uint32_t*   spirv        = nullptr;
    size_t            spirvWords   = 0;
    int               bindingCount = 0;
    ComputeBufferSpec buffers[8]   = {};
    const void*       pcData       = nullptr;
    size_t            pcSize       = 0;
    uint32_t          dispX        = 1;
    uint32_t          dispY        = 1;
    uint32_t          dispZ        = 1;
    // §J.3.e.2.i.11 (v1.4.73) — GPU dispatch-only wall-clock measurement
    // hook for the auto-tier benchmark.  When non-null, runComputeOnce
    // writes ns elapsed between vkQueueSubmit and WaitForFences return.
    // EXCLUDES shader compile / pipeline create / buffer alloc / cmd
    // record / cleanup (~490ms of those was wrongly classified as GPU
    // time in v1.4.68's benchmark, putting RTX 3060 Laptop in ENTRY tier
    // when it should be BALANCED).  Caller is responsible for ensuring
    // GPU side state is warm (do warmup dispatch first, ignore that ns).
    uint64_t*         outSubmitWaitNs = nullptr;
};

bool runComputeOnce(const VulkanCtx& ctx, const RunComputeOptions& opts) {
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto pd       = (VkPhysicalDevice)ctx.physicalDevice;
    auto device   = (VkDevice)ctx.device;
    auto queue    = (VkQueue)ctx.computeQueue;
    if (!pfnGetInstancePA || !instance || !pd || !device || !queue) return false;
    if (opts.bindingCount <= 0 || opts.bindingCount > 8) return false;

    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction {
        return pfnGetDevPa(device, n);
    };
#define LOAD(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) return false;
    LOAD(CreateShaderModule)        LOAD(DestroyShaderModule)
    LOAD(CreateDescriptorSetLayout) LOAD(DestroyDescriptorSetLayout)
    LOAD(CreatePipelineLayout)      LOAD(DestroyPipelineLayout)
    LOAD(CreateComputePipelines)    LOAD(DestroyPipeline)
    LOAD(CreateBuffer)              LOAD(DestroyBuffer)
    LOAD(GetBufferMemoryRequirements)
    LOAD(AllocateMemory)            LOAD(FreeMemory)
    LOAD(BindBufferMemory)
    LOAD(MapMemory)                 LOAD(UnmapMemory)
    LOAD(CreateDescriptorPool)      LOAD(DestroyDescriptorPool)
    LOAD(AllocateDescriptorSets)    LOAD(UpdateDescriptorSets)
    LOAD(CreateCommandPool)         LOAD(DestroyCommandPool)
    LOAD(AllocateCommandBuffers)
    LOAD(BeginCommandBuffer)        LOAD(EndCommandBuffer)
    LOAD(CmdBindPipeline)           LOAD(CmdBindDescriptorSets)
    LOAD(CmdPushConstants)          LOAD(CmdDispatch)
    LOAD(QueueSubmit)
    LOAD(CreateFence)               LOAD(DestroyFence)
    LOAD(WaitForFences)
#undef LOAD
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)pfnGetInstancePA(
        instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnGetPdMemProps) return false;
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(pd, &memProps);

    // §J.3.e.Y 4Y.6 — accept either pre-compiled SPIR-V binary (bypass
    // ncnn glslang for extensions it doesn't understand, e.g.
    // GL_KHR_cooperative_matrix) or GLSL source.
    std::vector<uint32_t> spirvOwned;
    const uint32_t* spirvPtr = nullptr;
    size_t spirvWords = 0;
    if (opts.spirv && opts.spirvWords > 0) {
        spirvPtr   = opts.spirv;
        spirvWords = opts.spirvWords;
    } else {
        // §J.3.e.Y 5Y (v1.4.60) — same BLOB_T / BLOB_R / BLOB_W macro
        // injection as buildPipelineCache; runComputeOnce is used by the
        // standalone gpu-test harness (runConv2DGpuTest etc.) which feeds
        // shader source through opts.shaderGlsl.  v1.4.60 fp32-only.
        const std::string transformedSrc =
            applyBlobMacros(opts.shaderGlsl, isFp16BlobEnabled());
        ncnn::Option opt;
        int rc = ncnn::compile_spirv_module(transformedSrc.c_str(), opt, spirvOwned);
        if (rc != 0 || spirvOwned.empty()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] runComputeOnce: compile_spirv_module failed (rc=%d, spv_size=%zu)",
                         rc, spirvOwned.size());
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] runComputeOnce: compile_spirv_module FAILED rc=%d spv_size=%zu\n",
                rc, spirvOwned.size());
            std::fflush(stderr);
            return false;
        }
        spirvPtr   = spirvOwned.data();
        spirvWords = spirvOwned.size();
    }

    VkShaderModule shaderMod = VK_NULL_HANDLE;
    {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spirvWords * sizeof(uint32_t);
        smCi.pCode = spirvPtr;
        VkResult vr = pfnCreateShaderModule(device, &smCi, nullptr, &shaderMod);
        if (vr != VK_SUCCESS) {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] runComputeOnce: vkCreateShaderModule FAILED rc=%d\n",
                (int)vr);
            std::fflush(stderr);
            return false;
        }
    }

    VkDescriptorSetLayoutBinding dslB[8] = {};
    for (int i = 0; i < opts.bindingCount; ++i) {
        dslB[i].binding = (uint32_t)i;
        dslB[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dslB[i].descriptorCount = 1;
        dslB[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    {
        VkDescriptorSetLayoutCreateInfo dslCi = {};
        dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslCi.bindingCount = (uint32_t)opts.bindingCount;
        dslCi.pBindings = dslB;
        if (pfnCreateDescriptorSetLayout(device, &dslCi, nullptr, &dsl) != VK_SUCCESS) {
            pfnDestroyShaderModule(device, shaderMod, nullptr);
            return false;
        }
    }

    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    // Round to 16-byte alignment.
    size_t pcSizeAligned = (opts.pcSize + 15) & ~size_t(15);
    pcRange.size = (uint32_t)pcSizeAligned;
    VkPipelineLayout pipeLay = VK_NULL_HANDLE;
    {
        VkPipelineLayoutCreateInfo plCi = {};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &dsl;
        plCi.pushConstantRangeCount = (opts.pcSize > 0) ? 1 : 0;
        plCi.pPushConstantRanges    = (opts.pcSize > 0) ? &pcRange : nullptr;
        if (pfnCreatePipelineLayout(device, &plCi, nullptr, &pipeLay) != VK_SUCCESS) {
            pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
            pfnDestroyShaderModule(device, shaderMod, nullptr);
            return false;
        }
    }

    VkPipeline pipeline = VK_NULL_HANDLE;
    {
        VkComputePipelineCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpCi.stage.module = shaderMod;
        cpCi.stage.pName = "main";
        cpCi.layout = pipeLay;
        if (pfnCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipeline) != VK_SUCCESS) {
            pfnDestroyPipelineLayout(device, pipeLay, nullptr);
            pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
            pfnDestroyShaderModule(device, shaderMod, nullptr);
            return false;
        }
    }

    GpuBuffer bufs[8] = {};
    bool ok = true;
    for (int i = 0; i < opts.bindingCount; ++i) {
        size_t bytes = opts.buffers[i].bytesOverride > 0
                       ? opts.buffers[i].bytesOverride
                       : opts.buffers[i].elemCount * sizeof(float);
        if (bytes == 0) bytes = sizeof(float);  // empty buffer placeholder
        if (!createHostBuffer(device, memProps,
                              pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                              pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                              bytes, bufs[i])) { ok = false; break; }
        if (opts.buffers[i].hostInBytes) {
            std::memcpy(bufs[i].mapped,
                        opts.buffers[i].hostInBytes,
                        opts.buffers[i].bytesOverride);
        } else if (opts.buffers[i].hostInData) {
            std::memcpy(bufs[i].mapped, opts.buffers[i].hostInData,
                        opts.buffers[i].elemCount * sizeof(float));
        } else {
            std::memset(bufs[i].mapped, 0, bufs[i].size);
        }
    }
    if (!ok) {
        for (int i = 0; i < 8; ++i)
            destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufs[i]);
        pfnDestroyPipeline(device, pipeline, nullptr);
        pfnDestroyPipelineLayout(device, pipeLay, nullptr);
        pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
        pfnDestroyShaderModule(device, shaderMod, nullptr);
        return false;
    }

    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkCommandPool cmdPool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    // §REVIEW-1215 SV-R064：descriptor pool／set、command pool／buffer、fence 建立失敗時原本拿 VK_NULL_HANDLE 繼續用；
    // 改成檢查回傳值，失敗就照函式尾端同樣的順序清理後回 false（Destroy* 接受 VK_NULL_HANDLE）
    auto failCleanup = [&]() -> bool {
        pfnDestroyFence(device, fence, nullptr);
        pfnDestroyCommandPool(device, cmdPool, nullptr);
        for (int i = 0; i < opts.bindingCount; ++i) {
            destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufs[i]);
        }
        pfnDestroyDescriptorPool(device, descPool, nullptr);
        pfnDestroyPipeline(device, pipeline, nullptr);
        pfnDestroyPipelineLayout(device, pipeLay, nullptr);
        pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
        pfnDestroyShaderModule(device, shaderMod, nullptr);
        return false;
    };
    {
        VkDescriptorPoolSize sz = {};
        sz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        sz.descriptorCount = (uint32_t)opts.bindingCount;
        VkDescriptorPoolCreateInfo dpCi = {};
        dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpCi.maxSets = 1;
        dpCi.poolSizeCount = 1;
        dpCi.pPoolSizes = &sz;
        if (pfnCreateDescriptorPool(device, &dpCi, nullptr, &descPool) != VK_SUCCESS) {
            return failCleanup();
        }
    }
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo dsai = {};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &dsl;
        if (pfnAllocateDescriptorSets(device, &dsai, &descSet) != VK_SUCCESS) {
            return failCleanup();
        }
    }
    {
        VkDescriptorBufferInfo dbi[8] = {};
        VkWriteDescriptorSet  wds[8] = {};
        for (int i = 0; i < opts.bindingCount; ++i) {
            dbi[i].buffer = bufs[i].buf;
            dbi[i].range  = VK_WHOLE_SIZE;
            wds[i].sType  = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds[i].dstSet = descSet;
            wds[i].dstBinding = (uint32_t)i;
            wds[i].descriptorCount = 1;
            wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wds[i].pBufferInfo = &dbi[i];
        }
        pfnUpdateDescriptorSets(device, (uint32_t)opts.bindingCount, wds, 0, nullptr);
    }

    {
        VkCommandPoolCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpCi.queueFamilyIndex = ctx.computeQueueFamily;
        cpCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (pfnCreateCommandPool(device, &cpCi, nullptr, &cmdPool) != VK_SUCCESS) {
            return failCleanup();
        }
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS) {
            return failCleanup();
        }
    }
    {
        VkCommandBufferBeginInfo cbbi = {};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        pfnBeginCommandBuffer(cmd, &cbbi);
    }
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    pfnCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLay, 0,
                             1, &descSet, 0, nullptr);
    if (opts.pcSize > 0) {
        pfnCmdPushConstants(cmd, pipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                            (uint32_t)opts.pcSize, opts.pcData);
    }
    pfnCmdDispatch(cmd, opts.dispX, opts.dispY, opts.dispZ);
    pfnEndCommandBuffer(cmd);

    {
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(device, &fci, nullptr, &fence) != VK_SUCCESS) {
            return failCleanup();
        }
    }
    VkResult vrSubmit;
    // §J.3.e.2.i.11 (v1.4.73) — wrap submit + wait in chrono::steady_clock
    // when caller requested GPU dispatch time measurement.  This excludes
    // shader compile / pipeline create / buffer alloc / cleanup, giving
    // a clean GPU dispatch time signal for the auto-tier benchmark.
    const auto submitT0 = (opts.outSubmitWaitNs != nullptr)
        ? std::chrono::steady_clock::now()
        : std::chrono::steady_clock::time_point{};
    {
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        vrSubmit = pfnQueueSubmit(queue, 1, &si, fence);
    }
    if (vrSubmit == VK_SUCCESS) {
        pfnWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
        if (opts.outSubmitWaitNs != nullptr) {
            const auto submitT1 = std::chrono::steady_clock::now();
            *opts.outSubmitWaitNs = (uint64_t)
                std::chrono::duration_cast<std::chrono::nanoseconds>(submitT1 - submitT0).count();
        }
        // Read back any bindings that asked for it.
        for (int i = 0; i < opts.bindingCount; ++i) {
            if (opts.buffers[i].readbackOut) {
                std::memcpy(opts.buffers[i].readbackOut, bufs[i].mapped,
                            opts.buffers[i].elemCount * sizeof(float));
            }
        }
    }

    pfnDestroyFence(device, fence, nullptr);
    pfnDestroyCommandPool(device, cmdPool, nullptr);
    for (int i = 0; i < opts.bindingCount; ++i) {
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufs[i]);
    }
    pfnDestroyDescriptorPool(device, descPool, nullptr);
    pfnDestroyPipeline(device, pipeline, nullptr);
    pfnDestroyPipelineLayout(device, pipeLay, nullptr);
    pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
    pfnDestroyShaderModule(device, shaderMod, nullptr);
    return vrSubmit == VK_SUCCESS;
}

// ============================================================================
// §J.3.e.X Phase 4g.2 — persistent pipeline cache.
//
// runComputeOnce (above) compiles shader → builds pipeline → dispatches
// → tears down on every call: fine for the per-op correctness gates
// where we run each shader twice or three times, but unworkable for
// the graph executor that dispatches 389 times PER FRAME.  The cache
// holds 9 cached pipelines (one per ShaderKind) plus their layouts /
// descriptor set layouts, built once at executor init.
//
// 4g.2 deliverable: build all 9 pipelines, verify all created without
// VK errors, tear down cleanly.  4g.3+ promotes the same data
// structures to executor-lifetime ownership.
// ============================================================================

enum class ShaderKind : int {
    Conv2D = 0,
    Deconv2D,
    BinaryOp,
    Activation,
    Copy,
    PixelShuffle,
    InterpBilinear,
    EltwiseSum,
    RifeWarp,
    Conv2D_3x3_s1,   // §J.3.e.Y 4Y.4         — tiled, k=3 stride=1 pad=1 dilation=1
    Conv2D_3x3_s2,   // §J.3.e.Y 4Y.4-stride2 — tiled, k=3 stride=2 pad=1 dilation=1
    Conv2D_CoopMat,  // §J.3.e.Y 4Y.6         — Tensor Core via VK_KHR_cooperative_matrix
    Fp32ToFp16Copy,  // §J.3.e.Y 5Y v1.4.61   — boundary cast (external fp32 → internal fp16)
    Fp16ToFp32Copy,  // §J.3.e.Y 5Y v1.4.61   — boundary cast (internal fp16 → external fp32)
    Count
};

struct ShaderSpec {
    const char*     name;
    const char*    (*sourceFn)();   // GLSL source for ncnn glslang (null if spirvBin set)
    int             bindingCount;
    uint32_t        pushConstantBytes;  // total push constant range size (already 16-byte aligned)
    // §J.3.e.Y 4Y.6 — alternative path: pre-compiled SPIR-V binary,
    // bypassing ncnn's bundled glslang (which doesn't speak
    // GL_KHR_cooperative_matrix).  When non-null, sourceFn is ignored.
    const uint32_t* spirvBin;
    size_t          spirvWords;
};

// Per-shader spec.  bindingCount + pushConstantBytes must match the
// GLSL declarations + the C++ structs in runConv2DGpuTest /
// runBinaryOpGpuTest / etc.  Drift here = pipeline build succeeds but
// dispatches go to wrong descriptor slots.
static const ShaderSpec kShaderSpecs[(int)ShaderKind::Count] = {
    // §J.3.e.Y 4Y.7 C.5 (v1.4.49) — Conv2D / Conv2D_3x3_s1 / Conv2D_3x3_s2
    // bumped bindings 5→6 (added residual_buf for Conv→Add→Act fusion) +
    // push constant 64→80 (added hasFusedAdd, fuseConvActKind, fuseConvActSlope).
    // Coopmat keeps 4 bindings / 64 B — analyzer skips coopmat-eligible Convs
    // for ALL fusions (C.1 + C.5), so no PC drift.
    { "Conv2D",         getConv2DShaderGlsl,         6, 80, nullptr,         0 },
    { "Deconv2D",       getDeconv2DShaderGlsl,       4, 48, nullptr,         0 },
    { "BinaryOp",       getBinaryOpShaderGlsl,       3, 32, nullptr,         0 },
    { "Activation",     getActivationShaderGlsl,     2, 16, nullptr,         0 },
    { "Copy",           getCopyShaderGlsl,           2, 16, nullptr,         0 },
    { "PixelShuffle",   getPixelShuffleShaderGlsl,   2, 16, nullptr,         0 },
    { "InterpBilinear", getInterpBilinearShaderGlsl, 2, 32, nullptr,         0 },
    { "EltwiseSum",     getEltwiseShaderGlsl,        3, 16, nullptr,         0 },
    { "RifeWarp",       getRifeWarpShaderGlsl,       3, 16, nullptr,         0 },
    { "Conv2D_3x3_s1",  getConv2D_3x3_s1_ShaderGlsl, 6, 80, nullptr,         0 },
    { "Conv2D_3x3_s2",  getConv2D_3x3_s2_ShaderGlsl, 6, 80, nullptr,         0 },
    { "Conv2D_CoopMat", nullptr,                     4, 64, kCoopMatConvSpv, kCoopMatConvSpvWords },
    // §J.3.e.Y 5Y v1.4.61 — fp16 boundary conversion (only built/used when
    // VIPLE_RIFE_VK_FP16 enabled; harmless to build in fp32 mode too).
    { "Fp32ToFp16Copy", getFp32ToFp16CopyShaderGlsl, 2, 16, nullptr,         0 },
    { "Fp16ToFp32Copy", getFp16ToFp32CopyShaderGlsl, 2, 16, nullptr,         0 },
};

struct CachedPipeline {
    VkShaderModule        module   = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl      = VK_NULL_HANDLE;
    VkPipelineLayout      layout   = VK_NULL_HANDLE;
    VkPipeline            pipeline = VK_NULL_HANDLE;
    int                   bindings = 0;
};

struct PipelineCache {
    VkDevice       device = VK_NULL_HANDLE;
    VkPipelineCache vkCache = VK_NULL_HANDLE;  // §J.3.e.X Final.2
    CachedPipeline pipelines[(int)ShaderKind::Count] = {};
    // Destroyer PFNs cached so cleanup doesn't re-load.
    PFN_vkDestroyShaderModule        pfnDestroyShader = nullptr;
    PFN_vkDestroyDescriptorSetLayout pfnDestroyDSL    = nullptr;
    PFN_vkDestroyPipelineLayout      pfnDestroyPL     = nullptr;
    PFN_vkDestroyPipeline            pfnDestroyPipe   = nullptr;
    PFN_vkDestroyPipelineCache       pfnDestroyVkCache = nullptr;
    PFN_vkGetPipelineCacheData       pfnGetVkCacheData = nullptr;
};

void destroyPipelineCache(PipelineCache& c) {
    if (c.device == VK_NULL_HANDLE) return;
    for (int i = 0; i < (int)ShaderKind::Count; ++i) {
        auto& cp = c.pipelines[i];
        if (cp.pipeline && c.pfnDestroyPipe) c.pfnDestroyPipe(c.device, cp.pipeline, nullptr);
        if (cp.layout   && c.pfnDestroyPL)   c.pfnDestroyPL  (c.device, cp.layout,   nullptr);
        if (cp.dsl      && c.pfnDestroyDSL)  c.pfnDestroyDSL (c.device, cp.dsl,      nullptr);
        if (cp.module   && c.pfnDestroyShader) c.pfnDestroyShader(c.device, cp.module, nullptr);
        cp = {};
    }
    if (c.vkCache && c.pfnDestroyVkCache) {
        c.pfnDestroyVkCache(c.device, c.vkCache, nullptr);
        c.vkCache = VK_NULL_HANDLE;
    }
    c.device = VK_NULL_HANDLE;
}

bool buildPipelineCache(const VulkanCtx& ctx, PipelineCache& out,
                        const std::vector<uint8_t>* initialCacheData = nullptr) {
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto device   = (VkDevice)ctx.device;
    if (!pfnGetInstancePA || !instance || !device) return false;
    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction { return pfnGetDevPa(device, n); };

#define LOAD(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) return false;
    LOAD(CreateShaderModule)        LOAD(DestroyShaderModule)
    LOAD(CreateDescriptorSetLayout) LOAD(DestroyDescriptorSetLayout)
    LOAD(CreatePipelineLayout)      LOAD(DestroyPipelineLayout)
    LOAD(CreateComputePipelines)    LOAD(DestroyPipeline)
    LOAD(CreatePipelineCache)       LOAD(DestroyPipelineCache)
    LOAD(GetPipelineCacheData)
#undef LOAD

    out.device            = device;
    out.pfnDestroyShader  = pfnDestroyShaderModule;
    out.pfnDestroyDSL     = pfnDestroyDescriptorSetLayout;
    out.pfnDestroyPL      = pfnDestroyPipelineLayout;
    out.pfnDestroyPipe    = pfnDestroyPipeline;
    out.pfnDestroyVkCache = pfnDestroyPipelineCache;
    out.pfnGetVkCacheData = pfnGetPipelineCacheData;

    // §β.12.fix — cooperative_matrix 硬體探測。
    // RADV RAVEN/GFX9 可建立包含 WMMA opcode 的 VkPipeline（SPIR-V 合法），
    // 但 GPU 執行到 v_wmma_f32_16x16x16_f16 時 ACO crash。
    // 只有在 device 真的有 VK_KHR/NV_cooperative_matrix 時才建立 Conv2D_CoopMat
    // pipeline，否則 dispatchConvolution 正確 fallback 到 tiled 路徑。
    bool deviceHasCoopMat = false;
    {
        auto physDev = (VkPhysicalDevice)ctx.physicalDevice;
        auto pfnEnumDevExts = (PFN_vkEnumerateDeviceExtensionProperties)
            pfnGetInstancePA(instance, "vkEnumerateDeviceExtensionProperties");
        if (physDev && pfnEnumDevExts) {
            uint32_t extCount = 0;
            pfnEnumDevExts(physDev, nullptr, &extCount, nullptr);
            std::vector<VkExtensionProperties> devExts(extCount);
            pfnEnumDevExts(physDev, nullptr, &extCount, devExts.data());
            for (const auto& ex : devExts) {
                if (std::strcmp(ex.extensionName, "VK_KHR_cooperative_matrix") == 0 ||
                    std::strcmp(ex.extensionName, "VK_NV_cooperative_matrix") == 0) {
                    deviceHasCoopMat = true;
                    break;
                }
            }
        }
    }

    // §J.3.e.X Final.2 — VkPipelineCache for cold-start latency.
    // Initial data must include valid header + GPU/driver fingerprint;
    // Vulkan validates this and silently rejects mismatched bytes
    // (cache stays usable, just empty until pipelines populate it).
    {
        VkPipelineCacheCreateInfo pcci = {};
        pcci.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO;
        if (initialCacheData && !initialCacheData->empty()) {
            pcci.initialDataSize = initialCacheData->size();
            pcci.pInitialData    = initialCacheData->data();
        }
        if (pfnCreatePipelineCache(device, &pcci, nullptr, &out.vkCache) != VK_SUCCESS) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] PipelineCache: vkCreatePipelineCache failed (continuing without cache)");
            out.vkCache = VK_NULL_HANDLE;
        }
    }

    for (int i = 0; i < (int)ShaderKind::Count; ++i) {
        const ShaderSpec& spec = kShaderSpecs[i];
        CachedPipeline& cp = out.pipelines[i];
        const bool isCoopMatSlot = (i == (int)ShaderKind::Conv2D_CoopMat);

        // §β.12.fix — 無 coopmat extension 時跳過 pipeline 建立（留 null）。
        // 原本只靠 vkCreateShaderModule / vkCreateComputePipelines 失敗作
        // fallback，但 RADV 能成功建立含 WMMA opcode 的 pipeline，要到
        // GPU 執行才 crash。提前 skip 才能讓 dispatchConvolution 真的走
        // tiled fallback。
        if (isCoopMatSlot && !deviceHasCoopMat) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] §β.12.fix: skipping Conv2D_CoopMat pipeline "
                "(no VK_KHR/NV_cooperative_matrix on device) — tiled path active.");
            continue;  // cp 維持 zeroed，pipeline=VK_NULL_HANDLE
        }

        // §J.3.e.Y 4Y.6 — Conv2D_CoopMat is best-effort: device may not
        // support cooperative_matrix, in which case shader module / pipeline
        // creation fails.  Disable just that entry (cp stays zeroed) and
        // dispatchConvolution falls back to the non-coopmat shader.  All
        // other shaders are mandatory — failure aborts.
        const bool optional = isCoopMatSlot;
        auto failOptional = [&](const char* stage, VkResult vr) {
            if (cp.layout)   { pfnDestroyPipelineLayout(device, cp.layout, nullptr);  cp.layout = VK_NULL_HANDLE; }
            if (cp.dsl)      { pfnDestroyDescriptorSetLayout(device, cp.dsl, nullptr); cp.dsl    = VK_NULL_HANDLE; }
            if (cp.module)   { pfnDestroyShaderModule(device, cp.module, nullptr);     cp.module = VK_NULL_HANDLE; }
            cp.pipeline = VK_NULL_HANDLE;
            cp.bindings = 0;
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] PipelineCache: %s %s failed (rc=%d) — "
                        "this is optional, falling back to non-coopmat path",
                        spec.name, stage, (int)vr);
        };

        // 1. Acquire SPIR-V — either pre-compiled (4Y.6 coopmat) or via
        //    ncnn glslang.
        std::vector<uint32_t> spirvOwned;
        const uint32_t* spirvPtr  = nullptr;
        size_t          spirvWords = 0;
        if (spec.spirvBin && spec.spirvWords > 0) {
            spirvPtr   = spec.spirvBin;
            spirvWords = spec.spirvWords;
        } else {
            // §J.3.e.Y 5Y (v1.4.60) — inject BLOB_T / BLOB_R / BLOB_W
            // macros after #version line so blob storage type can switch
            // between fp32 and fp16 at compile time without source
            // duplication.  v1.4.60 hard-codes useFp16Blob=false → fp32
            // substitution (identity macros) → bit-identical to v1.4.59.
            // v1.4.61 will wire the second arg to the env-gate-controlled
            // Impl::useFp16Blob flag.
            const std::string transformedSrc =
                applyBlobMacros(spec.sourceFn(), isFp16BlobEnabled());
            ncnn::Option opt;
            if (ncnn::compile_spirv_module(transformedSrc.c_str(), opt, spirvOwned) != 0
                || spirvOwned.empty()) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                             "[VIPLE-RIFE-VK] PipelineCache: %s compile failed",
                             spec.name);
                destroyPipelineCache(out);
                return false;
            }
            spirvPtr   = spirvOwned.data();
            spirvWords = spirvOwned.size();
        }

        // 2. VkShaderModule
        {
            VkShaderModuleCreateInfo smCi = {};
            smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            smCi.codeSize = spirvWords * sizeof(uint32_t);
            smCi.pCode = spirvPtr;
            VkResult vr = pfnCreateShaderModule(device, &smCi, nullptr, &cp.module);
            if (vr != VK_SUCCESS) {
                if (optional) { failOptional("CreateShaderModule", vr); continue; }
                destroyPipelineCache(out);
                return false;
            }
        }

        // 3. VkDescriptorSetLayout (N storage buffers)
        cp.bindings = spec.bindingCount;
        {
            VkDescriptorSetLayoutBinding dslB[8] = {};
            for (int b = 0; b < spec.bindingCount; ++b) {
                dslB[b].binding = (uint32_t)b;
                dslB[b].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                dslB[b].descriptorCount = 1;
                dslB[b].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo dslCi = {};
            dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            dslCi.bindingCount = (uint32_t)spec.bindingCount;
            dslCi.pBindings = dslB;
            VkResult vr = pfnCreateDescriptorSetLayout(device, &dslCi, nullptr, &cp.dsl);
            if (vr != VK_SUCCESS) {
                if (optional) { failOptional("CreateDescriptorSetLayout", vr); continue; }
                destroyPipelineCache(out);
                return false;
            }
        }

        // 4. VkPipelineLayout (push constant range)
        {
            VkPushConstantRange pcRange = {};
            pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            pcRange.size = spec.pushConstantBytes;
            VkPipelineLayoutCreateInfo plCi = {};
            plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plCi.setLayoutCount = 1;
            plCi.pSetLayouts = &cp.dsl;
            plCi.pushConstantRangeCount = (spec.pushConstantBytes > 0) ? 1 : 0;
            plCi.pPushConstantRanges    = (spec.pushConstantBytes > 0) ? &pcRange : nullptr;
            VkResult vr = pfnCreatePipelineLayout(device, &plCi, nullptr, &cp.layout);
            if (vr != VK_SUCCESS) {
                if (optional) { failOptional("CreatePipelineLayout", vr); continue; }
                destroyPipelineCache(out);
                return false;
            }
        }

        // 5. VkPipeline
        {
            VkComputePipelineCreateInfo cpCi = {};
            cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            cpCi.stage.module = cp.module;
            cpCi.stage.pName = "main";
            cpCi.layout = cp.layout;
            VkResult vr = pfnCreateComputePipelines(device, out.vkCache, 1, &cpCi, nullptr, &cp.pipeline);
            if (vr != VK_SUCCESS) {
                if (optional) { failOptional("CreateComputePipelines", vr); continue; }
                destroyPipelineCache(out);
                return false;
            }
        }
        if (optional) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] PipelineCache: %s built — Tensor Core path active",
                        spec.name);
        }
    }
    return true;
}

} // anonymous namespace

// §J.3.e.2.i.11 (v1.4.67) — cross-hardware FRUC auto-tier GPU benchmark.
// External linkage (lives in viple::rife_native_vk namespace, NOT anon).
// vkfruc.cpp::createFrucComputeResources links to this symbol.
//
// Dispatches InterpBilinear shader twice (warmup + measure):
//   in  = 256×256×16 fp32   (4 MB) - synthetic zero-init
//   out = 512×512×16 fp32   (16 MB)
//   workload = 4-tap bilinear × 16ch × 512×512 output ≈ 40M ops
// Wall-clock timing via std::chrono::steady_clock; CPU overhead ~0.5ms
// included.  Tier classifier should use range buckets, not expect µs
// precision.  Returns ns; 0 on dispatch failure.
uint64_t benchmarkInterpBilinearOnce(const VulkanCtx& ctx) {
    // §J.3.e.2.i.11 (v1.4.73) — fixed measurement scope.  v1.4.68-72 把
    // glslang compile (~250ms) + pipeline create (~100ms) + buffer alloc
    // (~50ms) 一起算進「GPU 時間」，RTX 3060 Laptop 量到 493ms 被誤分
    // 到 ENTRY tier。本版改用 outSubmitWaitNs hook，只量 vkQueueSubmit
    // 到 WaitForFences 回傳之間的 wall-clock — 排除 CPU setup overhead，
    // 主要 capture GPU dispatch + driver scheduling.
    //
    // Wrap shader source through applyBlobMacros to expand BLOB_T /
    // BLOB_R / BLOB_W markers (caller-side buffers are fp32, useFp16Blob=false).
    const std::string src = applyBlobMacros(getInterpBilinearShaderGlsl(),
                                             /*useFp16Blob*/ false);

    const int IN_W = 256, IN_H = 256, OUT_W = 512, OUT_H = 512, CH = 16;
    const size_t inCount  = (size_t)IN_W  * IN_H  * CH;
    const size_t outCount = (size_t)OUT_W * OUT_H * CH;

    std::vector<float> outScratch(outCount, 0.0f);  // dummy readback target

    RunComputeOptions opts = {};
    opts.shaderGlsl   = src.c_str();
    opts.bindingCount = 2;
    opts.buffers[0].elemCount   = inCount;             // input fp32 (zero-init)
    opts.buffers[1].elemCount   = outCount;
    opts.buffers[1].readbackOut = outScratch.data();   // force GPU wait
    struct InterpPC {
        int   inH, inW, outH, outW, channels;
        float scaleH, scaleW;
    } pc = {
        IN_H, IN_W, OUT_H, OUT_W, CH,
        (float)IN_H / (float)OUT_H,
        (float)IN_W / (float)OUT_W,
    };
    opts.pcData = &pc;
    opts.pcSize = sizeof(pc);
    opts.dispX  = (OUT_W + 7) / 8;
    opts.dispY  = (OUT_H + 7) / 8;
    opts.dispZ  = (uint32_t)CH;

    // Warmup pass: discard everything (cold driver state + cache miss).
    // Don't request outSubmitWaitNs — we throw this measurement away.
    if (!runComputeOnce(ctx, opts)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 warmup dispatch failed");
        return 0;
    }
    // Measure pass — request submit-wait time via outSubmitWaitNs.
    // runComputeOnce 仍然會 rebuild pipeline / alloc buffers (since each
    // call is independent)，但這部分的 CPU 時間 不算進 outSubmitWaitNs.
    // 量到的 ns ≈ GPU dispatch 真實時間 + driver scheduling overhead (~50us).
    uint64_t gpuNs = 0;
    opts.outSubmitWaitNs = &gpuNs;
    if (!runComputeOnce(ctx, opts)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 measure dispatch failed");
        return 0;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-VKFRUC-BENCH] §J.3.e.2.i.11 v1.4.73 InterpBilinear "
                "256x256x16 → 512x512x16: %.3f ms (GPU dispatch + driver "
                "scheduling, excludes shader compile / pipeline create / "
                "buffer alloc CPU overhead)",
                (double)gpuNs / 1.0e6);
    return gpuNs;
}

bool runPipelineCacheSmoke(const VulkanCtx& ctx) {
    PipelineCache cache;
    if (!buildPipelineCache(ctx, cache)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] PipelineCacheSmoke: build FAILED");
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] PipelineCacheSmoke: build FAILED\n");
        std::fflush(stderr);
        return false;
    }
    int built = 0;
    int missingRequired = 0;
    int optionalBuilt = 0;
    for (int i = 0; i < (int)ShaderKind::Count; ++i) {
        const bool isOptional = (i == (int)ShaderKind::Conv2D_CoopMat);
        const bool isBuilt = (cache.pipelines[i].pipeline != VK_NULL_HANDLE);
        if (isBuilt) ++built;
        if (isOptional) {
            if (isBuilt) ++optionalBuilt;
            continue;
        }
        if (!isBuilt) ++missingRequired;
    }
    // §REVIEW-1215 R064：Conv2D_CoopMat 在沒有 cooperative_matrix 擴充的裝置上是
    // 刻意跳過的 optional pipeline（buildPipelineCache 留 null 讓執行期 fallback），
    // 不能算進必要數量；pass 只要求所有非 optional pipeline 都建立成功。
    const bool pass = (missingRequired == 0);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] PipelineCacheSmoke: %d/%d pipelines built "
                "(optional coopmat: %d/1) — %s",
                built, (int)ShaderKind::Count, optionalBuilt, pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] PipelineCacheSmoke: %d/%d pipelines built "
        "(optional coopmat: %d/1) — %s\n",
        built, (int)ShaderKind::Count, optionalBuilt, pass ? "PASS" : "FAIL");
    std::fflush(stderr);
    destroyPipelineCache(cache);
    return pass;
}

// ============================================================================
// §J.3.e.X Phase 4g.3 — buffer pool + MemoryData / weight prefill.
//
// One host-visible mapped buffer per blob (485 entries) and one per
// weight/bias tensor (~118 entries).  Buffers are sized via the
// Phase 4g.1 shape inference output for blobs, and via WeightTensor
// elemCount for tensor buffers.  MemoryData blobs are filled from the
// .bin's pre-loaded fp32 array; Convolution / Deconvolution weight +
// bias buffers are filled from getTensorAsFp32 (handles fp16 unpack).
//
// Production executor will use device-local buffers + staging.  For
// correctness gates at 256×256 (≈ tens of MB total) host-visible is
// fast enough and simpler.
// ============================================================================

namespace {

struct BufferPool {
    VkDevice                                  device   = VK_NULL_HANDLE;
    PFN_vkUnmapMemory                         pfnUnmap = nullptr;
    PFN_vkDestroyBuffer                       pfnDestroyBuf = nullptr;
    PFN_vkFreeMemory                          pfnFreeMem = nullptr;
    std::unordered_map<QString, GpuBuffer>    blobs;
    std::unordered_map<QString, GpuBuffer>    tensors;
    // §J.3.e.Y 4Y.1b — host-cached staging for out0 readback.
    // GPU writes out0 to the BAR-resident blob buffer, then a final
    // vkCmdCopyBuffer at the tail of the command buffer mirrors it
    // here.  CPU memcpy-out reads cached system RAM (~25 GB/s)
    // instead of the WC BAR memory (~75 MB/s).
    GpuBuffer                                 outReadback;
};

void destroyBufferPool(BufferPool& p) {
    if (p.device == VK_NULL_HANDLE) return;
    for (auto& kv : p.blobs)   destroyHostBuffer(p.device, p.pfnUnmap, p.pfnDestroyBuf, p.pfnFreeMem, kv.second);
    for (auto& kv : p.tensors) destroyHostBuffer(p.device, p.pfnUnmap, p.pfnDestroyBuf, p.pfnFreeMem, kv.second);
    destroyHostBuffer(p.device, p.pfnUnmap, p.pfnDestroyBuf, p.pfnFreeMem, p.outReadback);
    p.blobs.clear();
    p.tensors.clear();
    p.device = VK_NULL_HANDLE;
}

bool buildBufferPool(const VulkanCtx& ctx,
                     const Model& m,
                     const std::unordered_map<QString, BlobShape>& shapes,
                     BufferPool& out)
{
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto pd       = (VkPhysicalDevice)ctx.physicalDevice;
    auto device   = (VkDevice)ctx.device;
    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction { return pfnGetDevPa(device, n); };
#define LOAD(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) return false;
    LOAD(CreateBuffer)              LOAD(DestroyBuffer)
    LOAD(GetBufferMemoryRequirements)
    LOAD(AllocateMemory)            LOAD(FreeMemory)
    LOAD(BindBufferMemory)
    LOAD(MapMemory)                 LOAD(UnmapMemory)
#undef LOAD
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)pfnGetInstancePA(
        instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnGetPdMemProps) return false;
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(pd, &memProps);

    out.device        = device;
    out.pfnUnmap      = pfnUnmapMemory;
    out.pfnDestroyBuf = pfnDestroyBuffer;
    out.pfnFreeMem    = pfnFreeMemory;

    // ---- Blob buffers (one per inferred shape) ----
    // §J.3.e.Y 5Y v1.4.61 — when VIPLE_RIFE_VK_FP16=1, blobs store fp16
    // (2 bytes/elem) instead of fp32 (4 bytes/elem).  Halve buffer size.
    // Weight/bias buffers are sized separately in createWeightBuffers via
    // r.isFp16 (already handled — fp16 weights existed pre-v1.4.60).
    const size_t blobElemBytes = isFp16BlobEnabled() ? sizeof(uint16_t)
                                                      : sizeof(float);
    // §RIFE-SMALLBAR：CPU 會碰的只有輸入、輸出與 MemoryData（預先填值）；其餘 blob 只有 shader 讀寫
    const bool deviceLocal = useDeviceLocalBlobs(memProps);
    std::unordered_set<QString> hostBlobs { QStringLiteral("in0"), QStringLiteral("in1"),
                                            QStringLiteral("in2"), QStringLiteral("out0") };
    for (const Layer& L : m.layers) {
        if (L.kind == OpKind::MemoryData && !L.outputs.isEmpty()) hostBlobs.insert(L.outputs[0]);
    }
    size_t gpuOnlyBytes = 0, hostBytes = 0;
    for (const auto& kv : shapes) {
        const QString& name = kv.first;
        const BlobShape& s = kv.second;
        size_t bytes = (size_t)s.c * s.h * s.w * blobElemBytes;
        if (bytes == 0) bytes = blobElemBytes;
        // §REVIEW-1213 H28：in2（timestep）改用 vkCmdUpdateBuffer 寫，dataSize 必須是 4 的倍數；
        // fp16 blob 時 in2 只有 2 bytes，補到 4。
        if (name == QLatin1String("in2") && bytes < 4) bytes = 4;
        GpuBuffer buf{};
        if (deviceLocal && hostBlobs.count(name) == 0) {
            if (createDeviceLocalBuffer(device, memProps,
                                        pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                                        pfnAllocateMemory, pfnBindBufferMemory, bytes, buf)) {
                gpuOnlyBytes += bytes;
                out.blobs.emplace(name, buf);
                continue;
            }
            // 配置不到就照原本的方式試
            destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, buf);
        }
        if (!createHostBuffer(device, memProps,
                              pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                              pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                              bytes, buf)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] BufferPool: blob '%s' alloc failed (%zu B)",
                         qUtf8Printable(name), bytes);
            destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, buf);  // §REVIEW-1103：半建好的也要釋放
            destroyBufferPool(out);
            return false;
        }
        std::memset(buf.mapped, 0, buf.size);
        hostBytes += bytes;
        out.blobs.emplace(name, buf);
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] BufferPool: blobs gpuOnly=%.1f MB hostVisible=%.1f MB (%s)",
                gpuOnlyBytes / 1048576.0, hostBytes / 1048576.0,
                deviceLocal ? "small BAR: intermediates in device-local memory" : "large BAR");

    // ---- §J.3.e.Y 4Y.1b out0 readback staging (host-cached) ----
    {
        auto outIt = out.blobs.find("out0");
        if (outIt != out.blobs.end()) {
            if (!createCachedHostBuffer(device, memProps,
                                        pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                                        pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                                        outIt->second.size, out.outReadback)) {
                // §REVIEW-1103：createCachedHostBuffer 失敗時 out.buf 可能已建立但沒綁記憶體（APU／iGPU 上
                // 所有 host-visible 型別都帶 DEVICE_LOCAL，findHostCachedMemoryType 必然失敗）。不清掉的話
                // runInference 看到 buf 非空就對未綁定的 buffer 下 vkCmdCopyBuffer → device lost。
                destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, out.outReadback);
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                            "[VIPLE-RIFE-VK] BufferPool: out0 staging alloc failed (continuing — readback will use BAR memory)");
            }
        }
    }

    // ---- Weight/bias tensor buffers (Conv / Deconv / MemoryData) ----
    // §J.3.e.Y 4Y.5a — Conv/Deconv WEIGHT tensors are stored fp16 in
    // .bin (with the 0x01306B47 fp16 flag header).  We now keep them
    // fp16 in the GPU buffer too (half the bytes, half the bandwidth)
    // and let the conv shaders read them as `float16_t` and cast to
    // fp32 for accumulation.  Bias / MemoryData stay fp32 (already
    // fp32 in .bin; small enough that bandwidth doesn't matter).
    for (const auto& t : m.tensors) {
        const bool isFp16 = (t.dtype == TensorDType::Float16);
        const size_t elemBytes = isFp16 ? sizeof(uint16_t) : sizeof(float);
        size_t bytes = t.elemCount * elemBytes;
        if (bytes == 0) bytes = sizeof(float);
        GpuBuffer buf{};
        if (!createHostBuffer(device, memProps,
                              pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                              pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                              bytes, buf)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] BufferPool: tensor '%s' alloc failed (%zu B)",
                         qUtf8Printable(t.name), bytes);
            destroyBufferPool(out);
            return false;
        }
        // Copy raw .bin bytes verbatim — for fp16 tensors that's the
        // packed half-floats (already past the 4-byte flag header in
        // byteOffset); for fp32 tensors that's the plain floats.
        if (t.elemCount > 0
            && t.byteOffset + t.elemCount * elemBytes <= m.weightBlob.size()) {
            std::memcpy(buf.mapped,
                        m.weightBlob.data() + t.byteOffset,
                        t.elemCount * elemBytes);
        }
        out.tensors.emplace(t.name, buf);
    }

    // ---- For MemoryData: also seed the matching BLOB buffer with the
    //      same fp32 data (the layer's "output blob" name == its
    //      tensor name, so dispatch handlers can read either; but
    //      Phase 4g.4 will treat MemoryData as a no-op layer that
    //      just relies on the blob being pre-filled).
    for (const Layer& L : m.layers) {
        if (L.kind != OpKind::MemoryData) continue;
        if (L.outputs.isEmpty()) continue;
        const QString& blobName = L.outputs[0];
        // The MemoryData blob name == the tensor name in this model.
        std::vector<float> fp32 = getTensorAsFp32(m, blobName);
        auto blobIt = out.blobs.find(blobName);
        // §REVIEW-1215 R064：fp16 blob 模式 blob 每元素只有 2 bytes，原本用 fp32
        // 位元組數檢查恆為 false（beta 全部留 0），且直接 memcpy fp32 位元組型別也不符。
        // 改依目標格式計算大小，fp16 時逐元素轉成 uint16_t 再寫入。
        if (blobIt != out.blobs.end() && !fp32.empty()) {
            if (blobElemBytes == sizeof(uint16_t)) {
                if (fp32.size() * sizeof(uint16_t) <= blobIt->second.size) {
                    uint16_t* dst = reinterpret_cast<uint16_t*>(blobIt->second.mapped);
                    for (size_t i = 0; i < fp32.size(); ++i) {
                        dst[i] = fp32ToFp16(fp32[i]);
                    }
                }
            } else if (fp32.size() * sizeof(float) <= blobIt->second.size) {
                std::memcpy(blobIt->second.mapped,
                            fp32.data(),
                            fp32.size() * sizeof(float));
            }
        }
    }
    return true;
}

} // namespace

bool runBlobBufferPoolSmoke(const VulkanCtx& ctx, const QString& modelDir) {
    Model m;
    if (!parseParam(modelDir + "/flownet.param", m)
        || !loadWeights(modelDir + "/flownet.bin", m)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] BufferPoolSmoke: model load failed");
        return false;
    }

    InferInputs in{};
    in.in0 = { 3, 256, 256 };
    in.in1 = { 3, 256, 256 };
    in.in2 = { 1,   1,   1 };
    std::unordered_map<QString, BlobShape> shapes;
    if (!inferBlobShapes(m, in, shapes)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] BufferPoolSmoke: shape inference failed");
        return false;
    }

    BufferPool pool;
    if (!buildBufferPool(ctx, m, shapes, pool)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] BufferPoolSmoke: pool build failed");
        return false;
    }

    bool pass = true;
    if ((int)pool.blobs.size() != m.blobCount) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] BufferPoolSmoke: blob count %zu != %d",
                     pool.blobs.size(), m.blobCount);
        pass = false;
    }
    if (pool.tensors.size() != m.tensors.size()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] BufferPoolSmoke: tensor count %zu != %zu",
                     pool.tensors.size(), m.tensors.size());
        pass = false;
    }

    // Spot check: MemoryData blob 'block0.convblock.0.beta' first 3 fp32
    // should be ~0.022, ~0.103, ~0.053 (matches dumpModelSmoke's Phase 2
    // anchor from raw .bin inspection).
    auto it = pool.blobs.find("block0.convblock.0.beta");
    if (it == pool.blobs.end()) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] BufferPoolSmoke: MemoryData blob missing ✗\n");
        pass = false;
    } else {
        // §REVIEW-1215 R064：fp16 blob 模式 blob 內容是 fp16，不能直接當成 float* 讀
        // （同 MemoryData 寫入的型別誤用）。
        float p[3] = { 0.0f, 0.0f, 0.0f };
        if (isFp16BlobEnabled()) {
            const uint16_t* p16 = (const uint16_t*)it->second.mapped;
            for (int i = 0; i < 3; ++i) p[i] = fp16ToFp32(p16[i]);
        } else {
            const float* p32 = (const float*)it->second.mapped;
            for (int i = 0; i < 3; ++i) p[i] = p32[i];
        }
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] BufferPoolSmoke: 'block0.convblock.0.beta' first 3 = "
            "%.6f %.6f %.6f (expect ~0.022 ~0.103 ~0.053)\n",
            (double)p[0], (double)p[1], (double)p[2]);
        // Anchor: matches the raw .bin first 3 fp32 from dumpModelSmoke.
        if (!(std::abs(p[0] - 0.022f) < 0.01f
              && std::abs(p[1] - 0.103f) < 0.01f
              && std::abs(p[2] - 0.053f) < 0.01f)) {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] BufferPoolSmoke: anchor mismatch ✗\n");
            pass = false;
        }
    }

    // Spot check: Conv_16/weight first value should match Phase 3a's
    // anchor (fp16 0x28B3 → ~0.036713).
    auto wit = pool.tensors.find("Conv_16/weight");
    if (wit == pool.tensors.end()) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] BufferPoolSmoke: Conv_16/weight tensor missing ✗\n");
        pass = false;
    } else {
        // §J.3.e.Y 4Y.5a — Conv weight buffers are now stored fp16.
        // Read first half-float and unpack to fp32 for the anchor check.
        const uint16_t* p16 = (const uint16_t*)wit->second.mapped;
        float v0 = fp16ToFp32(p16[0]);
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] BufferPoolSmoke: 'Conv_16/weight' [0] = %.6f (expect ~0.036713)\n",
            (double)v0);
        if (std::abs(v0 - 0.036713f) > 0.001f) {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] BufferPoolSmoke: weight anchor mismatch ✗\n");
            pass = false;
        }
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] BufferPoolSmoke: %zu blobs + %zu tensors — %s",
                pool.blobs.size(), pool.tensors.size(), pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] BufferPoolSmoke: %zu blobs + %zu tensors — %s\n",
        pool.blobs.size(), pool.tensors.size(), pass ? "PASS" : "FAIL");
    std::fflush(stderr);

    destroyBufferPool(pool);
    return pass;
}

// ============================================================================
// §J.3.e.X Phase 4g.4 — graph executor: dispatch all 389 layers.
//
// Combines PipelineCache (4g.2) + BufferPool (4g.3) + ShapeInference
// (4g.1) into a single command buffer that records per-OpKind
// dispatches in declaration order.  Compute-to-compute pipeline
// barriers between every layer dispatch.
// ============================================================================

namespace {

struct ExecState {
    VkDevice  device     = VK_NULL_HANDLE;
    VkQueue   queue      = VK_NULL_HANDLE;
    uint32_t  qfi        = 0;
    PipelineCache  pipelines;
    BufferPool     buffers;
    std::unordered_map<QString, BlobShape>* shapes = nullptr;
    // §J.3.e.Y 4Y.7 C.3 (v1.4.42) — Split elision. analyzeFuseableSplits()
    // populates this with { split_output_blob → split_input_blob } for
    // Splits whose input has exactly 1 consumer (= the Split) and whose
    // outputs have no other writers (downstream layers only READ those
    // blobs). findBlob() follows this map so dispatches that "read" the
    // Split outputs actually read the original input buffer — eliminating
    // ~56 Split layers' vkCmdCopyBuffer + barriers per RIFE-v4-lite
    // inference.  Aliased Splits are marked isFusedAway=true so the
    // dispatch loop skips them entirely.
    std::unordered_map<QString, QString> blobAlias;

    VkDescriptorPool descPool = VK_NULL_HANDLE;
    VkCommandPool    cmdPool  = VK_NULL_HANDLE;
    VkCommandBuffer  cmd      = VK_NULL_HANDLE;
    // Cached recording PFNs.
    PFN_vkAllocateDescriptorSets    pfnAllocDS  = nullptr;
    PFN_vkUpdateDescriptorSets      pfnUpdateDS = nullptr;
    PFN_vkCmdBindPipeline           pfnBindPipe = nullptr;
    PFN_vkCmdBindDescriptorSets     pfnBindDS   = nullptr;
    PFN_vkCmdPushConstants          pfnPushPC   = nullptr;
    PFN_vkCmdDispatch               pfnDispatch = nullptr;
    PFN_vkCmdCopyBuffer             pfnCopyBuf  = nullptr;
    PFN_vkCmdUpdateBuffer           pfnUpdateBuf = nullptr;  // §REVIEW-1213 H28：in2 timestep 改由 cmd buffer 寫入
    PFN_vkCmdPipelineBarrier        pfnBarrier  = nullptr;
    PFN_vkDestroyDescriptorPool     pfnDestroyDP = nullptr;
    PFN_vkDestroyCommandPool        pfnDestroyCP = nullptr;
};

void destroyExecState(ExecState& e) {
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)nullptr; // not needed — we cached destroyers
    if (e.descPool && e.pfnDestroyDP) e.pfnDestroyDP(e.device, e.descPool, nullptr);
    if (e.cmdPool  && e.pfnDestroyCP) e.pfnDestroyCP(e.device, e.cmdPool,  nullptr);
    destroyPipelineCache(e.pipelines);
    destroyBufferPool(e.buffers);
    e = {};
}

bool buildExecState(const VulkanCtx& ctx, const Model& m,
                    std::unordered_map<QString, BlobShape>& shapes,
                    ExecState& out,
                    const std::vector<uint8_t>* initialPipelineCacheData = nullptr)
{
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto device   = (VkDevice)ctx.device;
    out.device = device;
    out.queue  = (VkQueue)ctx.computeQueue;
    out.qfi    = ctx.computeQueueFamily;
    out.shapes = &shapes;

    if (!buildPipelineCache(ctx, out.pipelines, initialPipelineCacheData)) return false;
    if (!buildBufferPool(ctx, m, shapes, out.buffers)) {
        destroyPipelineCache(out.pipelines);
        return false;
    }

    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction { return pfnGetDevPa(device, n); };
#define LOAD(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) { destroyExecState(out); return false; }
    LOAD(CreateDescriptorPool)      LOAD(DestroyDescriptorPool)
    LOAD(AllocateDescriptorSets)    LOAD(UpdateDescriptorSets)
    LOAD(CreateCommandPool)         LOAD(DestroyCommandPool)
    LOAD(AllocateCommandBuffers)
    LOAD(BeginCommandBuffer)        LOAD(EndCommandBuffer)
    LOAD(CmdBindPipeline)           LOAD(CmdBindDescriptorSets)
    LOAD(CmdPushConstants)          LOAD(CmdDispatch)
    LOAD(CmdCopyBuffer)             LOAD(CmdPipelineBarrier)
    LOAD(CmdUpdateBuffer)
#undef LOAD

    // 1000 sets total, each with up to 4 storage buffer descriptors.
    {
        VkDescriptorPoolSize sz = {};
        sz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        sz.descriptorCount = 4 * 1000;
        VkDescriptorPoolCreateInfo dpCi = {};
        dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpCi.maxSets = 1000;
        dpCi.poolSizeCount = 1;
        dpCi.pPoolSizes = &sz;
        if (pfnCreateDescriptorPool(device, &dpCi, nullptr, &out.descPool) != VK_SUCCESS) {
            destroyExecState(out);
            return false;
        }
    }
    {
        VkCommandPoolCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpCi.queueFamilyIndex = out.qfi;
        cpCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (pfnCreateCommandPool(device, &cpCi, nullptr, &out.cmdPool) != VK_SUCCESS) {
            destroyExecState(out);
            return false;
        }
    }
    {
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = out.cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocateCommandBuffers(device, &cbai, &out.cmd) != VK_SUCCESS) {
            destroyExecState(out);
            return false;
        }
    }
    out.pfnAllocDS    = pfnAllocateDescriptorSets;
    out.pfnUpdateDS   = pfnUpdateDescriptorSets;
    out.pfnBindPipe   = pfnCmdBindPipeline;
    out.pfnBindDS     = pfnCmdBindDescriptorSets;
    out.pfnPushPC     = pfnCmdPushConstants;
    out.pfnDispatch   = pfnCmdDispatch;
    out.pfnCopyBuf    = pfnCmdCopyBuffer;
    out.pfnUpdateBuf  = pfnCmdUpdateBuffer;
    out.pfnBarrier    = pfnCmdPipelineBarrier;
    out.pfnDestroyDP  = pfnDestroyDescriptorPool;
    out.pfnDestroyCP  = pfnDestroyCommandPool;
    return true;
}

// Compute-to-compute pipeline barrier (read-after-write across
// dispatches).  Heavy-handed but correct.
void emitComputeBarrier(ExecState& e) {
    VkMemoryBarrier mb = {};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    // §REVIEW-1215 R064：srcStage 含 TRANSFER，Split 用 vkCmdCopyBuffer 寫入
    // （TRANSFER_WRITE），srcAccessMask 缺少 TRANSFER_WRITE_BIT 時 transfer 寫入
    // 對後續 compute shader 讀取沒有可見性保證。補上對應 access mask。
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT;
    e.pfnBarrier(e.cmd,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 1, &mb, 0, nullptr, 0, nullptr);
}

const GpuBuffer* findBlob(ExecState& e, const QString& name) {
    // §J.3.e.Y 4Y.7 C.3 — Split elision alias chain.  Follow up to 8 hops
    // (defensive — RIFE-v4-lite never chains splits more than 1 deep, but
    // future models might).  Cycle would be a bug; 8 caps it.
    QString resolved = name;
    for (int hops = 0; hops < 8; ++hops) {
        auto ait = e.blobAlias.find(resolved);
        if (ait == e.blobAlias.end()) break;
        if (ait->second == resolved) break;  // self-alias = paranoia
        resolved = ait->second;
    }
    auto it = e.buffers.blobs.find(resolved);
    return (it == e.buffers.blobs.end()) ? nullptr : &it->second;
}
const GpuBuffer* findTensor(ExecState& e, const QString& name) {
    auto it = e.buffers.tensors.find(name);
    return (it == e.buffers.tensors.end()) ? nullptr : &it->second;
}
const BlobShape* findShape(ExecState& e, const QString& name) {
    if (!e.shapes) return nullptr;
    auto it = e.shapes->find(name);
    return (it == e.shapes->end()) ? nullptr : &it->second;
}

// Allocate descriptor set + write N storage buffer bindings + bind it.
bool bindDispatch(ExecState& e, ShaderKind k,
                  const VkBuffer* buffers, int bindingCount,
                  const void* pcData, size_t pcSize,
                  uint32_t dx, uint32_t dy, uint32_t dz)
{
    const CachedPipeline& cp = e.pipelines.pipelines[(int)k];
    if (!cp.pipeline) return false;

    VkDescriptorSetAllocateInfo dsai = {};
    dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai.descriptorPool = e.descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &cp.dsl;
    VkDescriptorSet ds = VK_NULL_HANDLE;
    if (e.pfnAllocDS(e.device, &dsai, &ds) != VK_SUCCESS) return false;

    VkDescriptorBufferInfo dbi[8] = {};
    VkWriteDescriptorSet  wds[8] = {};
    for (int i = 0; i < bindingCount; ++i) {
        dbi[i].buffer = buffers[i];
        dbi[i].range  = VK_WHOLE_SIZE;
        wds[i].sType  = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        wds[i].dstSet = ds;
        wds[i].dstBinding = (uint32_t)i;
        wds[i].descriptorCount = 1;
        wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        wds[i].pBufferInfo = &dbi[i];
    }
    e.pfnUpdateDS(e.device, (uint32_t)bindingCount, wds, 0, nullptr);
    e.pfnBindPipe(e.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp.pipeline);
    e.pfnBindDS(e.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cp.layout, 0,
                1, &ds, 0, nullptr);
    if (pcData && pcSize > 0) {
        e.pfnPushPC(e.cmd, cp.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                    (uint32_t)pcSize, pcData);
    }
    e.pfnDispatch(e.cmd, dx, dy, dz);
    return true;
}

// §J.3.e.Y 4Y.7 C.1 — One-time analysis pass over the parsed model.
// Detects Conv → BinaryOp(Mul, channel-broadcast beta) pairs that can
// be fused into the Conv shader's epilogue.  Mutates the layer list:
//   • Conv gets fuseMulBetaBlob (beta blob name) + fuseMulOverrideOutput
//     (BinOp's output blob name), causing dispatchConvolution to bind
//     beta_buf as binding 4 and write output to BinOp's blob.
//   • BinOp gets isFusedAway=true, causing dispatchLayer to skip it.
//
// Fuses only when ALL of:
//   1. Layer at i is Convolution with exactly 1 output
//   2. Layer at i+1 is BinaryOp(op=Mul, mode=channelBcast)
//   3. BinOp inputs[0] = Conv's output (consumes Conv output)
//   4. BinOp inputs[1] shape = (convOutC, 1, 1) — per-channel broadcast
//   5. coopmat path is OFF (VIPLE_RIFE_VK_COOPMAT not set) — coopmat
//      shader has 4 bindings only and doesn't carry fusion support.
//
// Pattern in RIFE-v4.25-lite: 32 ResBlock Mul_NN per inference get
// folded → 32 fewer dispatches + 32 fewer barriers per frame ≈ 1.5-2 ms
// chain time savings on RTX 3060 Laptop.
//
// Returns count of fused pairs (logged for diagnostics).
int analyzeFuseableConvBinOps(Model& model,
                              const std::unordered_map<QString, BlobShape>& shapes)
{
    static const bool kCoopMatEnabled = []{
        const char* s = std::getenv("VIPLE_RIFE_VK_COOPMAT");
        return s && s[0] && s[0] != '0';
    }();
    if (kCoopMatEnabled) return 0;

    auto findS = [&](const QString& n) -> const BlobShape* {
        auto it = shapes.find(n);
        return it == shapes.end() ? nullptr : &it->second;
    };

    // Safety: blob with multiple consumers can't be fused (other readers
    // would see Conv's overridden-target buffer instead of the original).
    // ncnn convention auto-inserts Split for multi-consumer; if Conv's
    // output is consumed by exactly the next layer (1 consumer), no
    // Split was needed and fusion is safe.  Pre-compute consumer counts.
    std::unordered_map<QString, int> consumerCount;
    for (const Layer& L : model.layers) {
        for (const QString& in : L.inputs) {
            consumerCount[in] += 1;
        }
    }

    int fuseCount = 0;
    for (size_t i = 0; i + 1 < model.layers.size(); ++i) {
        Layer& conv = model.layers[i];
        if (conv.kind != OpKind::Convolution) continue;
        if (conv.outputs.size() != 1) continue;

        Layer& binop = model.layers[i + 1];
        if (binop.kind != OpKind::BinaryOp) continue;
        if (binop.inputs.size() != 2 || binop.outputs.size() != 1) continue;

        // BinaryOp op encoding (ncnn): 0=Add, 1=Sub, 2=Mul, 3=Div, ...
        auto pit = binop.params.find(0);
        if (pit == binop.params.end() || (int)pit->second.i != 2) continue;

        if (binop.inputs[0] != conv.outputs[0]) continue;

        // Conv output must have exactly 1 consumer (this BinOp).  Otherwise
        // some downstream reader expects the un-multiplied value.
        auto cit = consumerCount.find(conv.outputs[0]);
        if (cit == consumerCount.end() || cit->second != 1) continue;

        const BlobShape* aS = findS(conv.outputs[0]);
        const BlobShape* bS = findS(binop.inputs[1]);
        if (!aS || !bS) continue;
        if (bS->c != aS->c || bS->h != 1 || bS->w != 1) continue;

        conv.fuseMulBetaBlob       = binop.inputs[1];
        conv.fuseMulOverrideOutput = binop.outputs[0];
        binop.isFusedAway          = true;
        ++fuseCount;
    }

    if (fuseCount > 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] 4Y.7 C.1 fusion: %d Conv→Mul(channel-bcast) "
                    "pairs folded into Conv shader epilogue",
                    fuseCount);
    }
    return fuseCount;
}

// §J.3.e.Y 4Y.7 C.5 (v1.4.49) — Conv → BinOp(Add residual) → Activation
// triple fusion.  Runs AFTER analyzeFuseableConvBinOps (C.1) so we operate
// on the post-C.1 graph state — each Conv we consider already has a
// fuseMulOverrideOutput pointing at the BinOp(Mul) output blob (= where
// Conv now writes after C.1 absorbed the Mul).
//
// Pattern (RIFE-v4-lite ResBlock tail):
//   Conv[i] {fuseMul OK} → BinOp(Mul, ch-bcast) [isFusedAway by C.1]
//     ↓ output via Conv.fuseMulOverrideOutput = BinOp(Mul).outputs[0]
//   BinOp(Add)[j]  (residual = ResBlock input from a Split fanout)
//     ↓ outputs single
//   ReLU/LeakyReLU/Sigmoid[k]
//     ↓ outputs final ResBlock output
//
// We fold the BinOp(Add) + Activation into Conv:
//   Conv.fuseAddResidualBlob   = BinOp(Add).inputs[1]  (residual blob)
//   Conv.fuseConvActKind       = 1 (ReLU/LeakyReLU) or 2 (Sigmoid)
//   Conv.fuseConvActSlope      = activation slope (LeakyReLU 0.2 or 0 = ReLU)
//   Conv.fuseMulOverrideOutput = Activation.outputs[0]  (was BinOp(Mul) output)
//   BinOp(Add).isFusedAway     = true
//   Activation.isFusedAway     = true
//
// Safety checks:
//   1. Conv has fuseMulBetaBlob set (= C.1 already fused).
//   2. Consumer count of Conv.fuseMulOverrideOutput == 1.
//   3. That consumer is BinOp(Add) with op_type=0 (or implicit default).
//   4. BinOp(Add).outputs[0] has consumer count == 1.
//   5. That consumer is Activation (ReLU/LeakyReLU/Sigmoid).
//   6. The residual blob (BinOp(Add).inputs[1]) is computed BEFORE Conv —
//      verified by checking that the layer that writes it has index < Conv's.
//      (Required because Conv shader reads residual_buf during dispatch.)
//
// Returns count of C.5 fusions performed.
int analyzeFuseableConvAddAct(Model& model) {
    static const bool kCoopMatEnabled = []{
        const char* s = std::getenv("VIPLE_RIFE_VK_COOPMAT");
        return s && s[0] && s[0] != '0';
    }();
    if (kCoopMatEnabled) return 0;  // coopmat doesn't carry fusions

    // Pre-compute: for each blob, who writes it (layer index) and consumer count.
    std::unordered_map<QString, int> writerIdx;
    std::unordered_map<QString, int> consumerCount;
    for (size_t i = 0; i < model.layers.size(); ++i) {
        const Layer& L = model.layers[i];
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        if (L.isFusedAway) continue;
        for (const QString& out : L.outputs) writerIdx[out] = (int)i;
        if (!L.fuseMulOverrideOutput.isEmpty()) writerIdx[L.fuseMulOverrideOutput] = (int)i;
        for (const QString& in : L.inputs) consumerCount[in] += 1;
    }

    int fuseCount = 0;
    int fuseRelu = 0, fuseSigmoid = 0;
    for (size_t i = 0; i + 2 < model.layers.size(); ++i) {
        Layer& conv = model.layers[i];
        if (conv.kind != OpKind::Convolution) continue;
        if (conv.isFusedAway) continue;
        // C.5 requires C.1 already fused (we extend the C.1 epilogue).
        if (conv.fuseMulBetaBlob.isEmpty()) continue;
        if (conv.fuseMulOverrideOutput.isEmpty()) continue;

        // The blob Conv currently writes (after C.1) must have exactly 1 consumer.
        auto cit = consumerCount.find(conv.fuseMulOverrideOutput);
        if (cit == consumerCount.end() || cit->second != 1) continue;

        // Find that consumer — search forward from i+1 (BinOp(Mul) at i+1 is
        // isFusedAway, but next non-fused layer reading the override output is
        // our target).
        Layer* binAdd = nullptr;
        size_t binAddIdx = 0;
        for (size_t j = i + 1; j < model.layers.size(); ++j) {
            Layer& cand = model.layers[j];
            if (cand.isFusedAway) continue;
            if (cand.kind == OpKind::Input || cand.kind == OpKind::MemoryData) continue;
            // Check if cand reads the override output blob.
            bool readsConv = false;
            for (const QString& in : cand.inputs) {
                if (in == conv.fuseMulOverrideOutput) { readsConv = true; break; }
            }
            if (readsConv) {
                binAdd = &cand;
                binAddIdx = j;
            }
            break;
        }
        if (!binAdd) continue;
        if (binAdd->kind != OpKind::BinaryOp) continue;
        if (binAdd->inputs.size() != 2 || binAdd->outputs.size() != 1) continue;

        // op_type param 0; default = 0 = ADD when omitted.
        int op = 0;
        auto opIt = binAdd->params.find(0);
        if (opIt != binAdd->params.end()) op = (int)opIt->second.i;
        if (op != 0) continue;  // only ADD

        // BinOp(Add) input 0 = Conv's output, input 1 = residual.
        if (binAdd->inputs[0] != conv.fuseMulOverrideOutput) continue;
        const QString& residual = binAdd->inputs[1];

        // Residual must be written by a layer with index < Conv's (so it's
        // already produced before Conv runs).  writerIdx tracks the latest
        // writer.  If the writer is the same as residual's name (Split / Input),
        // writerIdx may not include it — accept Input or MemoryData (whose
        // values are seeded once and never overwritten).
        auto rit = writerIdx.find(residual);
        if (rit != writerIdx.end() && rit->second >= (int)i) continue;

        // BinOp(Add) output has exactly 1 consumer.
        auto bcit = consumerCount.find(binAdd->outputs[0]);
        if (bcit == consumerCount.end() || bcit->second != 1) continue;

        // Find activation = next non-fused layer reading BinOp(Add) output.
        Layer* act = nullptr;
        for (size_t k = binAddIdx + 1; k < model.layers.size(); ++k) {
            Layer& cand = model.layers[k];
            if (cand.isFusedAway) continue;
            if (cand.kind == OpKind::Input || cand.kind == OpKind::MemoryData) continue;
            bool readsBin = false;
            for (const QString& in : cand.inputs) {
                if (in == binAdd->outputs[0]) { readsBin = true; break; }
            }
            if (readsBin) act = &cand;
            break;
        }
        if (!act) continue;
        if (act->inputs.size() != 1 || act->outputs.size() != 1) continue;

        int actKind = -1;
        float actSlope = 0.0f;
        if (act->kind == OpKind::ReLU) {
            actKind = 1;
            auto sit = act->params.find(0);
            if (sit != act->params.end()) actSlope = (float)sit->second.f;
        } else if (act->kind == OpKind::Sigmoid) {
            actKind = 2;
        }
        if (actKind < 0) continue;

        // Got all 3 conditions.  Fold.
        conv.fuseAddResidualBlob   = residual;
        conv.fuseConvActKind       = actKind;
        conv.fuseConvActSlope      = actSlope;
        conv.fuseMulOverrideOutput = act->outputs[0];  // Conv now writes final ResBlock output
        binAdd->isFusedAway        = true;
        act->isFusedAway           = true;
        if (actKind == 1) ++fuseRelu; else ++fuseSigmoid;
        ++fuseCount;
    }

    if (fuseCount > 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] 4Y.7 C.5 fusion: %d Conv→Add→Act triples folded "
                    "(%d ReLU/LeakyReLU + %d Sigmoid); %d BinOp(Add)+Activation pairs "
                    "removed from dispatch chain",
                    fuseCount, fuseRelu, fuseSigmoid, fuseCount * 2);
    }
    return fuseCount;
}

// §J.3.e.Y 4Y.7 C.2 — analogous to analyzeFuseableConvBinOps but for the
// BinaryOp → Activation pattern (covers all 40 standalone ReLU layers in
// RIFE-v4.25-lite since the model emits BinaryOp→ReLU after every
// ResBlock residual sum).  Marks BinaryOp.fuseActKind / fuseActSlope +
// fuseMulOverrideOutput (so BinOp writes directly into the Activation's
// output blob) and Activation.isFusedAway = true.
//
// Fuses only when ALL of:
//   1. Layer at i is BinaryOp with exactly 1 output.
//   2. Layer at i+1 is Activation (kind ReLU/LeakyReLU = 0, or Sigmoid = 1).
//   3. Activation reads BinOp's output blob.
//   4. BinOp output has exactly 1 consumer (this Activation).
//   5. The BinOp is not already marked isFusedAway (defensive — C.1 doesn't
//      fuse-away BinaryOps but a future fusion class might).
//
// Per-frame win: ~40 fewer dispatches + ~40 fewer barriers in
// RIFE-v4-lite.  Per-fusion saving on RTX 3060 Laptop ≈ 50 µs each based
// on the C.1 measurement (32 fusions → ~1.5-2 ms), so C.2 ceiling ≈ 2 ms
// out of 19.83 ms current native GPU time = ~10% chain reduction.
//
// Returns count of fused pairs (logged for diagnostics).
int analyzeFuseableBinOpAct(Model& model) {
    static const bool kCoopMatEnabled = []{
        const char* s = std::getenv("VIPLE_RIFE_VK_COOPMAT");
        return s && s[0] && s[0] != '0';
    }();
    (void)kCoopMatEnabled;  // BinaryOp shader is not the coopmat path; fusion always safe here

    // Pre-compute blob consumer counts (same approach as C.1).
    std::unordered_map<QString, int> consumerCount;
    for (const Layer& L : model.layers) {
        for (const QString& in : L.inputs) {
            consumerCount[in] += 1;
        }
    }

    int fuseCount = 0;
    int fuseRelu = 0, fuseSigmoid = 0;
    for (size_t i = 0; i + 1 < model.layers.size(); ++i) {
        Layer& binop = model.layers[i];
        if (binop.kind != OpKind::BinaryOp) continue;
        if (binop.outputs.size() != 1) continue;
        if (binop.isFusedAway) continue;

        Layer& act = model.layers[i + 1];
        // Activation OpKinds that the BinaryOp shader epilogue supports.
        // ReLU/LeakyReLU = OpKind::ReLU (ncnn lumps both).  Sigmoid = OpKind::Sigmoid.
        // OpKind::Activation (generic) covers other types we don't fuse.
        int actKind = -1;
        float actSlope = 0.0f;
        if (act.kind == OpKind::ReLU) {
            actKind = 0;
            // ncnn ReLU param 0 = slope (default 0 = pure ReLU; 0.2 = LeakyReLU 0.2).
            auto it = act.params.find(0);
            if (it != act.params.end()) actSlope = (float)it->second.f;
        } else if (act.kind == OpKind::Sigmoid) {
            actKind = 1;
        }
        if (actKind < 0) continue;

        if (act.inputs.size() != 1 || act.outputs.size() != 1) continue;
        if (act.inputs[0] != binop.outputs[0]) continue;

        // BinOp output must have exactly 1 consumer (this Activation).
        auto cit = consumerCount.find(binop.outputs[0]);
        if (cit == consumerCount.end() || cit->second != 1) continue;

        binop.fuseActKind         = actKind;
        binop.fuseActSlope        = actSlope;
        binop.fuseMulOverrideOutput = act.outputs[0];
        act.isFusedAway           = true;
        if (actKind == 0) ++fuseRelu; else ++fuseSigmoid;
        ++fuseCount;
    }

    if (fuseCount > 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] 4Y.7 C.2 fusion: %d BinaryOp→Activation pairs "
                    "folded (%d ReLU/LeakyReLU + %d Sigmoid)",
                    fuseCount, fuseRelu, fuseSigmoid);
    }
    return fuseCount;
}

// §J.3.e.Y 4Y.7 C.3 — Split elision via blob aliasing.
//
// ncnn graphs insert Split layers whenever a tensor has > 1 consumer, to
// give each consumer its own blob ID.  At runtime that's vkCmdCopyBuffer
// from input → each output blob — ~3 copies + 2 barriers per Split on
// average, ~56 Splits in RIFE-v4-lite = ~150 copy ops + ~110 barriers per
// inference.  Each copy is small (256×256 fp32 ≈ 256 KB) but barrier
// overhead and command-buffer recording dominate.
//
// Safe to elide a Split if BOTH:
//   1. Its single input has exactly 1 consumer (= this Split).  Otherwise
//      some other reader expects a separate blob name.
//   2. All of its outputs have no OTHER writer in the graph (no layer
//      writes to a Split output blob via L.outputs or
//      fuseMulOverrideOutput).  Otherwise aliasing would let that
//      writer's value bleed into the original input blob.
//   3. The Split's input blob is not subsequently overwritten by any
//      later layer.  Otherwise the alias would silently change value.
//
// When safe: mark Split.isFusedAway=true and add { each output → input }
// to alias map.  findBlob() then resolves "X_split_N" → original input
// blob's VkBuffer.
//
// `analyze*` runs AFTER C.1 + C.2 so we see the post-fusion graph (some
// BinaryOps now write to former-ReLU output blobs via
// fuseMulOverrideOutput; we treat those as actual writers).
//
// Returns count of elided Splits.
int analyzeFuseableSplits(Model& model,
                          std::unordered_map<QString, QString>& blobAlias) {
    // 1) Per-blob: how many layers consume it (= count of input references)
    //              how many layers write it (= count of output references +
    //              fuseMulOverrideOutput from non-fused layers)
    std::unordered_map<QString, int> consumerCount;
    std::unordered_map<QString, int> writerCount;
    for (const Layer& L : model.layers) {
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        if (L.isFusedAway) continue;
        for (const QString& in : L.inputs) consumerCount[in] += 1;
        for (const QString& out : L.outputs) writerCount[out] += 1;
        if (!L.fuseMulOverrideOutput.isEmpty()) writerCount[L.fuseMulOverrideOutput] += 1;
    }

    // 2) Per-blob: the index of the latest layer that writes to it.
    //              Used to check the input blob isn't overwritten AFTER
    //              the Split.
    std::unordered_map<QString, int> latestWrite;
    for (size_t i = 0; i < model.layers.size(); ++i) {
        const Layer& L = model.layers[i];
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        if (L.isFusedAway) continue;
        for (const QString& out : L.outputs) latestWrite[out] = (int)i;
        if (!L.fuseMulOverrideOutput.isEmpty()) latestWrite[L.fuseMulOverrideOutput] = (int)i;
    }

    int elideCount = 0;
    int totalOutputs = 0;
    for (size_t i = 0; i < model.layers.size(); ++i) {
        Layer& L = model.layers[i];
        if (L.kind != OpKind::Split) continue;
        if (L.isFusedAway) continue;
        if (L.inputs.size() != 1) continue;
        const QString& src = L.inputs[0];

        // (1) src must have exactly 1 consumer (this Split).
        auto cit = consumerCount.find(src);
        if (cit == consumerCount.end() || cit->second != 1) continue;

        // (2) Each output must have writerCount == 1 (just this Split).
        bool safe = true;
        for (const QString& out : L.outputs) {
            auto wit = writerCount.find(out);
            if (wit == writerCount.end() || wit->second != 1) { safe = false; break; }
        }
        if (!safe) continue;

        // (3) src must not be overwritten AFTER this Split.
        auto lit = latestWrite.find(src);
        if (lit != latestWrite.end() && lit->second > (int)i) continue;

        // All safe — alias and elide.
        for (const QString& out : L.outputs) {
            blobAlias[out] = src;
        }
        L.isFusedAway = true;
        ++elideCount;
        totalOutputs += (int)L.outputs.size();
    }

    if (elideCount > 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] 4Y.7 C.3 Split elision: %d Splits elided "
                    "(%d copy ops + barriers eliminated, alias map %zu entries)",
                    elideCount, totalOutputs, blobAlias.size());
    }
    return elideCount;
}

// §J.3.e.Y 4Y.7 C.6 (v1.4.52) — Crop elision via blob aliasing for the
// channel-slice-starting-at-zero case.
//
// ncnn Crop with param 9 (-23309) = 0 (start) means the output blob's
// data is bytewise identical to the input blob's first N×H×W floats
// (where N = -23310 value = end channel).  Consumer reads inC=N channels
// from the output blob; aliasing output → input lets consumer read
// directly from the input's first N×H×W bytes WITHOUT any copy.
//
// RIFE-v4-lite has 45 Crop layers; 27 of them have start=0 — directly
// alias-able. The remaining 18 (start ∈ {2, 4, 5}) need a channel offset
// hint to each consumer's shader, deferred to a future C.6.1 patch
// (would require per-shader push-constant + dispatch update across Conv /
// BinaryOp / Concat / etc).
//
// Safety checks (same shape as C.3 Splits):
//   1. Crop has 1 input + 1 output (regular crop, not a multi-output split).
//   2. Crop's start channel param == 0 (otherwise data offset != 0 alias breaks).
//   3. Crop's input blob has exactly 1 consumer (= this Crop).
//   4. Crop's output blob has no other writers.
//   5. Input blob is not overwritten by any layer AFTER this Crop.
//
// Each elided Crop saves 1 vkCmdCopyBuffer (via dispatchCropOrCopy) +
// 1 emitComputeBarrier per inference.
//
// Returns count of elided Crops.
int analyzeFuseableCrops(Model& model,
                         std::unordered_map<QString, QString>& blobAlias) {
    // Re-compute consumer/writer/latestWrite (analyzeFuseableSplits already
    // ran and marked some layers isFusedAway; we want post-Split state).
    std::unordered_map<QString, int> consumerCount;
    std::unordered_map<QString, int> writerCount;
    std::unordered_map<QString, int> latestWrite;
    for (size_t i = 0; i < model.layers.size(); ++i) {
        const Layer& L = model.layers[i];
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        if (L.isFusedAway) continue;
        for (const QString& in : L.inputs) consumerCount[in] += 1;
        for (const QString& out : L.outputs) {
            writerCount[out] += 1;
            latestWrite[out] = (int)i;
        }
        if (!L.fuseMulOverrideOutput.isEmpty()) {
            writerCount[L.fuseMulOverrideOutput] += 1;
            latestWrite[L.fuseMulOverrideOutput] = (int)i;
        }
    }

    int elideCount = 0;
    int elideOpsRemoved = 0;
    for (size_t i = 0; i < model.layers.size(); ++i) {
        Layer& L = model.layers[i];
        if (L.kind != OpKind::Crop) continue;
        if (L.isFusedAway) continue;
        if (L.inputs.size() != 1 || L.outputs.size() != 1) continue;

        // (2) start channel param == 0
        //   ncnn Crop encodes per-dim start in array param -23309
        //   (negative ID kept literally as map key — see leakyReluSlopeOf
        //   for the same pattern at -23310).  Layout: "-23309=1,<start>".
        //   parseParamToken classifies as IntArray when values have no
        //   '.', otherwise FloatArray — accept either since integer "0"
        //   reads as int but channel offsets are conceptually integers.
        auto sit = L.params.find(-23309);
        if (sit == L.params.end()) continue;
        int startCh = -1;
        if (sit->second.kind == ParamValue::IntArray && !sit->second.ia.empty()) {
            startCh = (int)sit->second.ia[0];
        } else if (sit->second.kind == ParamValue::FloatArray && !sit->second.fa.empty()) {
            startCh = (int)sit->second.fa[0];
        }
        if (startCh != 0) continue;

        const QString& src = L.inputs[0];

        // (3) src must have exactly 1 consumer (= this Crop).
        auto cit = consumerCount.find(src);
        if (cit == consumerCount.end() || cit->second != 1) continue;

        // (4) Crop's output blob has no other writer.
        auto wit = writerCount.find(L.outputs[0]);
        if (wit == writerCount.end() || wit->second != 1) continue;

        // (5) src must not be overwritten AFTER this Crop.
        auto lit = latestWrite.find(src);
        if (lit != latestWrite.end() && lit->second > (int)i) continue;

        // All safe — alias output → input.  Consumer sees same first
        // N×H×W bytes, knows inC=N from inferred shape, iterates correctly.
        blobAlias[L.outputs[0]] = src;
        L.isFusedAway = true;
        ++elideCount;
        ++elideOpsRemoved;  // 1 copy + 1 barrier per Crop
    }

    if (elideCount > 0) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] 4Y.7 C.6 Crop elision (start=0): %d Crops elided "
                    "(%d copy ops + barriers eliminated)",
                    elideCount, elideOpsRemoved);
    }
    return elideCount;
}

bool dispatchConvolution(ExecState& e, const Layer& L) {
    const Layer& Lref = L;
    int N      = paramInt(Lref, 0, 0);
    int kW     = paramInt(Lref, 1, 0);
    int kH     = paramInt(Lref, 11, kW);
    int sW     = paramInt(Lref, 3, 1);
    int sH     = paramInt(Lref, 13, sW);
    int pad    = paramInt(Lref, 4, 0);
    int hasB   = paramInt(Lref, 5, 0);
    float lr   = leakyReluSlopeOf(Lref);

    const GpuBuffer* in     = findBlob(e, L.inputs[0]);
    const GpuBuffer* w      = findTensor(e, L.name + "/weight");
    const GpuBuffer* b      = hasB ? findTensor(e, L.name + "/bias") : nullptr;

    // §J.3.e.Y 4Y.7 C.1 — fused Conv→Mul(per-channel beta).  When this
    // Conv was paired with an immediately-following BinaryOp(Mul) by the
    // graph analyzer, write to the BinOp's output blob and multiply by
    // the per-channel beta vector inside the Conv shader epilogue.
    bool fuseBeta = !L.fuseMulBetaBlob.isEmpty()
                 && !L.fuseMulOverrideOutput.isEmpty();
    QString outBlobName = fuseBeta ? L.fuseMulOverrideOutput : L.outputs[0];
    const GpuBuffer* out  = findBlob(e, outBlobName);
    const BlobShape* inS  = findShape(e, L.inputs[0]);
    const BlobShape* outS = findShape(e, outBlobName);
    if (!in || !w || !out || !inS || !outS) return false;
    if (hasB && !b) return false;

    // Locate the beta blob (per-channel scale) when fused.  Fall back
    // to weight buffer as a placeholder when no fusion (binding still
    // required by descriptor set layout but shader will skip via
    // hasFusedBeta=0).
    const GpuBuffer* beta = nullptr;
    if (fuseBeta) {
        beta = findBlob(e, L.fuseMulBetaBlob);
        if (!beta) {
            // Beta blob missing — fall back to non-fused dispatch.  Will
            // produce incorrect output unless the BinOp also runs (it
            // won't if marked isFusedAway).  Log + abort to surface bug.
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] Conv fusion: beta blob '%s' not found "
                "for layer '%s' — fusion broken\n",
                qUtf8Printable(L.fuseMulBetaBlob),
                qUtf8Printable(L.name));
            return false;
        }
    }

    // §J.3.e.Y 4Y.7 C.5 (v1.4.49) — fused Conv → BinOp(Add residual) →
    // outer Activation.  Requires C.1 fuseBeta also active.  Reads
    // residual from L.fuseAddResidualBlob, applies outer activation
    // per fuseConvActKind / fuseConvActSlope.  When fuseAdd is engaged,
    // fuseMulOverrideOutput points at the Activation's output blob (was
    // BinOp(Mul) output before C.5 ran on top of C.1).
    bool fuseAdd = !L.fuseAddResidualBlob.isEmpty();
    const GpuBuffer* residual = nullptr;
    if (fuseAdd) {
        residual = findBlob(e, L.fuseAddResidualBlob);
        if (!residual) {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] Conv C.5 fusion: residual blob '%s' "
                "not found for layer '%s' — fusion broken\n",
                qUtf8Printable(L.fuseAddResidualBlob),
                qUtf8Printable(L.name));
            return false;
        }
    }

    // Bias / beta / residual buffer required by binding even when their
    // respective fusion is off; reuse weight buffer as harmless placeholder
    // — shader skips reads via PC flags.
    VkBuffer bufs[6] = {
        in->buf,
        w->buf,
        b ? b->buf : w->buf,
        out->buf,
        beta ? beta->buf : w->buf,
        residual ? residual->buf : w->buf,
    };
    struct PC {
        int32_t inDims[4]; int32_t outDims[4]; int32_t conv[4];
        float   lr;
        int32_t hasFusedBeta;       // §J.3.e.Y 4Y.7 C.1
        int32_t hasFusedAdd;        // §J.3.e.Y 4Y.7 C.5
        int32_t fuseConvActKind;    // §J.3.e.Y 4Y.7 C.5 — 0/1/2
        float   fuseConvActSlope;   // §J.3.e.Y 4Y.7 C.5
    } pc{};
    pc.inDims[0]  = inS->w;  pc.inDims[1]  = inS->h;
    pc.inDims[2]  = inS->c;  pc.inDims[3]  = hasB;
    pc.outDims[0] = outS->w; pc.outDims[1] = outS->h; pc.outDims[2] = outS->c;
    pc.conv[0] = kW; pc.conv[1] = kH; pc.conv[2] = sW; pc.conv[3] = pad;
    pc.lr = lr;
    pc.hasFusedBeta     = fuseBeta ? 1 : 0;
    pc.hasFusedAdd      = fuseAdd ? 1 : 0;
    pc.fuseConvActKind  = L.fuseConvActKind;
    pc.fuseConvActSlope = L.fuseConvActSlope;

    // §J.3.e.Y 4Y.6 — Tensor Core via cooperative_matrix, opt-in.
    //
    // Status: shader correctly produces output (validated against CPU
    // referenceConv2D, runConv2DCoopMatGpuTest PASS at ~7.8e-4 max abs
    // err on Conv_18/Conv_50).  But end-to-end RIFE-v4-lite has 40
    // conv layers in the coopmat path, and the per-layer fp16
    // quantisation of matB (im2col cast fp32→fp16) compounds through
    // the network: Final.1 vs-ncnn jumps from mean=4.7e-5 max=0.013
    // (PASS) to mean=3.2e-3 max=0.53 (FAIL — visible artifacts at
    // worst pixels).  Net speedup is also marginal (~7%, 19.25 →
    // 17.95 ms median on RTX 3060 at 256×256), because RIFE-v4-lite's
    // conv layers are small and the per-tile im2col + fp32→fp16 cost
    // eats most of the Tensor Core throughput win.
    //
    // Default-OFF until the precision regression is fixed.  Set
    // VIPLE_RIFE_VK_COOPMAT=1 to opt in for benchmarking.
    static const bool kCoopMatEnabled = []{
        const char* s = std::getenv("VIPLE_RIFE_VK_COOPMAT");
        return s && s[0] && s[0] != '0';
    }();
    if (kCoopMatEnabled && !fuseBeta) {
        // §J.3.e.Y 4Y.7 C.1 — coopmat path doesn't carry fusion (its
        // shader has 4 bindings + the precision-regressed im2col path).
        // Analyzer should have refused fusion for any Conv that would
        // route here, but defence-in-depth: never engage coopmat when
        // fusion is set, since hasFusedBeta would silently get ignored.
        const int    K     = inS->c * kH * kW;
        const int    outHW = outS->h * outS->w;
        const bool   align = (outS->c % 16 == 0)
                          && (outHW    % 16 == 0)
                          && (K        % 16 == 0)
                          && (sW == sH);
        if (align
            && e.pipelines.pipelines[(int)ShaderKind::Conv2D_CoopMat].pipeline
               != VK_NULL_HANDLE)
        {
            // §REVIEW-1215 R064：CoopMat pipeline layout 與 SPIR-V 的 push constant
            // block 只有 64 bytes；共用 PC 在 C.5 後是 68 bytes，直接推 sizeof(pc)
            // 會超出範圍（Vulkan 無效使用）。改推 64-byte 專用結構（不含 fusion 欄位）。
            struct PC64 {
                int32_t inDims[4];
                int32_t outDims[4];
                int32_t conv[4];
                float   leakyReluSlope;
                int32_t _pad[3];
            } pc64{};
            static_assert(sizeof(PC64) == 64, "CoopMat push constant must be 64 bytes");
            for (int i = 0; i < 4; ++i) {
                pc64.inDims[i]  = pc.inDims[i];
                pc64.outDims[i] = pc.outDims[i];
                pc64.conv[i]    = pc.conv[i];
            }
            pc64.leakyReluSlope = pc.lr;
            return bindDispatch(e, ShaderKind::Conv2D_CoopMat, bufs, 4, &pc64, sizeof(pc64),
                                (uint32_t)(outS->c / 16),
                                (uint32_t)(outHW    / 16),
                                1u);
        }
    }

    // §J.3.e.Y 4Y.4 — tiled k=3 s=1 specialised path covers 44 of 56
    // conv layers in flownet (the dominant case).  Stride=2 (12
    // layers) deliberately stays on generic shader: see 4Y.4-stride2
    // experiment notes — for s=2 layers in this model the generic
    // shader is faster than the naive tiled version because
    // per-channel barrier overhead dominates when output spatial size
    // is small (Conv_50 output 16×16 = 1 workgroup × 96 channels ×
    // 192 = 18K barriers per frame just from that one layer).
    //
    // v1.4.51 re-tested with output >= 32 filter (post C.1/C.5 dispatch
    // chain 50% shorter) — STILL ~+11% regression in mean per-fwd
    // (16.16 → ~18 ms).  Verdict: original 4Y.4-stride2 conclusion holds
    // even post-fusion; barrier overhead dominates for the s2 shapes
    // we have, not just at 16×16.  Negative-result, not re-enabling.
    const bool dilation1 = (paramInt(Lref, 2,  1) == 1
                         && paramInt(Lref, 12, 1) == 1);
    const bool tiled_k3p1d1_s1 = (kW == 3 && kH == 3 && pad == 1 && dilation1
                                  && sW == 1 && sH == 1);
    if (tiled_k3p1d1_s1) {
        return bindDispatch(e, ShaderKind::Conv2D_3x3_s1, bufs, 6, &pc, sizeof(pc),
                            (uint32_t)((outS->w + 15) / 16),
                            (uint32_t)((outS->h + 15) / 16),
                            (uint32_t)outS->c);
    }
    return bindDispatch(e, ShaderKind::Conv2D, bufs, 6, &pc, sizeof(pc),
                        (uint32_t)((outS->w + 7) / 8),
                        (uint32_t)((outS->h + 7) / 8),
                        (uint32_t)outS->c);
}

bool dispatchDeconvolution(ExecState& e, const Layer& L) {
    int N      = paramInt(L, 0, 0);
    int kW     = paramInt(L, 1, 0);
    int kH     = paramInt(L, 11, kW);
    int sW     = paramInt(L, 3, 1);
    int sH     = paramInt(L, 13, sW);
    int pad    = paramInt(L, 4, 0);
    int hasB   = paramInt(L, 5, 0);
    const GpuBuffer* in   = findBlob(e, L.inputs[0]);
    const GpuBuffer* w    = findTensor(e, L.name + "/weight");
    const GpuBuffer* b    = hasB ? findTensor(e, L.name + "/bias") : nullptr;
    const GpuBuffer* out  = findBlob(e, L.outputs[0]);
    const BlobShape* inS  = findShape(e, L.inputs[0]);
    const BlobShape* outS = findShape(e, L.outputs[0]);
    if (!in || !w || !out || !inS || !outS) return false;
    if (hasB && !b) return false;
    VkBuffer bufs[4] = { in->buf, w->buf, b ? b->buf : w->buf, out->buf };
    struct PC { int32_t inDims[4]; int32_t outDims[4]; int32_t conv[4]; } pc{};
    pc.inDims[0]  = inS->w;  pc.inDims[1]  = inS->h;
    pc.inDims[2]  = inS->c;  pc.inDims[3]  = hasB;
    pc.outDims[0] = outS->w; pc.outDims[1] = outS->h; pc.outDims[2] = outS->c;
    pc.conv[0] = kW; pc.conv[1] = kH; pc.conv[2] = sW; pc.conv[3] = pad;
    return bindDispatch(e, ShaderKind::Deconv2D, bufs, 4, &pc, sizeof(pc),
                        (uint32_t)((outS->w + 7) / 8),
                        (uint32_t)((outS->h + 7) / 8),
                        (uint32_t)outS->c);
}

bool dispatchBinaryOp(ExecState& e, const Layer& L) {
    int op           = paramInt(L, 0, 0);
    int withScalar   = paramInt(L, 1, 0);
    auto bIt = L.params.find(2);
    float scalarB = (bIt != L.params.end()) ? (float)bIt->second.f : 0.0f;

    const GpuBuffer* a = findBlob(e, L.inputs[0]);
    // §J.3.e.Y 4Y.7 C.2 — when fused with a trailing Activation, write
    // directly into the Activation's output blob (skipping the BinOp's
    // nominal output blob which has no other consumer).  Falls through to
    // L.outputs[0] when no fusion.
    QString outName = L.fuseMulOverrideOutput.isEmpty() ? L.outputs[0] : L.fuseMulOverrideOutput;
    const GpuBuffer* out = findBlob(e, outName);
    if (!a || !out) return false;
    const BlobShape* aS = findShape(e, L.inputs[0]);
    if (!aS) return false;
    size_t count = (size_t)aS->c * aS->h * aS->w;

    int mode = 2;  // scalar
    int channels = 1, hw = 1;
    const GpuBuffer* bbuf = nullptr;
    if (withScalar == 0 && L.inputs.size() >= 2) {
        bbuf = findBlob(e, L.inputs[1]);
        if (!bbuf) return false;
        const BlobShape* bS = findShape(e, L.inputs[1]);
        if (!bS) return false;
        bool sameShape    = (aS->c == bS->c && aS->h == bS->h && aS->w == bS->w);
        bool channelBcast = (bS->c == aS->c && bS->h == 1 && bS->w == 1);
        bool planeBcast   = (bS->c == 1 && bS->h == aS->h && bS->w == aS->w);
        if (sameShape) {
            mode = 0;
        } else if (channelBcast) {
            mode = 1; channels = aS->c; hw = aS->h * aS->w;
        } else if (planeBcast) {
            mode = 3; channels = aS->c; hw = aS->h * aS->w;
        } else {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] dispatchBinaryOp: unsupported broadcast for '%s' "
                "a=(%d,%d,%d) b=(%d,%d,%d)\n",
                qUtf8Printable(L.name),
                aS->c, aS->h, aS->w, bS->c, bS->h, bS->w);
            return false;
        }
    } else {
        // Scalar form: binding 1 still needs a valid buffer; reuse a's.
        bbuf = a;
    }

    VkBuffer bufs[3] = { a->buf, bbuf->buf, out->buf };
    // §J.3.e.Y 4Y.7 C.2 — replaced _pad[2] with fuse_act_kind + fuse_act_slope.
    // Same total size (32 bytes); zero-init = no fusion, matching the
    // standalone BinaryOp test PC layout (existing tests pass through unchanged).
    struct PC {
        uint32_t count, hw, channels;
        int32_t  op, mode;
        float    scalar;
        int32_t  fuse_act_kind;
        float    fuse_act_slope;
    } pc{};
    pc.count = (uint32_t)count;
    pc.hw = (uint32_t)hw;
    pc.channels = (uint32_t)channels;
    pc.op = op;
    pc.mode = mode;
    pc.scalar = scalarB;
    pc.fuse_act_kind  = L.fuseActKind;
    pc.fuse_act_slope = L.fuseActSlope;
    return bindDispatch(e, ShaderKind::BinaryOp, bufs, 3, &pc, sizeof(pc),
                        (uint32_t)((count + 63) / 64), 1, 1);
}

bool dispatchActivation(ExecState& e, const Layer& L, int actType) {
    const GpuBuffer* in = findBlob(e, L.inputs[0]);
    const GpuBuffer* out = findBlob(e, L.outputs[0]);
    const BlobShape* s = findShape(e, L.inputs[0]);
    if (!in || !out || !s) return false;
    size_t count = (size_t)s->c * s->h * s->w;

    float slope = 0.0f;
    if (actType == 0 /*ReLU*/) {
        // ncnn ReLU param 0 = slope (default 0 = pure ReLU; nonzero = LeakyReLU).
        auto it = L.params.find(0);
        if (it != L.params.end()) slope = (float)it->second.f;
    }
    VkBuffer bufs[2] = { in->buf, out->buf };
    struct PC { uint32_t count; int32_t actType; float slope; uint32_t _pad; } pc{};
    pc.count = (uint32_t)count; pc.actType = actType; pc.slope = slope;
    return bindDispatch(e, ShaderKind::Activation, bufs, 2, &pc, sizeof(pc),
                        (uint32_t)((count + 63) / 64), 1, 1);
}

bool dispatchPixelShuffle(ExecState& e, const Layer& L) {
    int r = paramInt(L, 0, 1);
    const GpuBuffer* in = findBlob(e, L.inputs[0]);
    const GpuBuffer* out = findBlob(e, L.outputs[0]);
    const BlobShape* inS = findShape(e, L.inputs[0]);
    const BlobShape* outS = findShape(e, L.outputs[0]);
    if (!in || !out || !inS || !outS || r <= 0) return false;
    VkBuffer bufs[2] = { in->buf, out->buf };
    struct PC { int32_t inH, inW, outC, r; } pc{};
    pc.inH = inS->h; pc.inW = inS->w; pc.outC = outS->c; pc.r = r;
    return bindDispatch(e, ShaderKind::PixelShuffle, bufs, 2, &pc, sizeof(pc),
                        (uint32_t)((outS->w + 7) / 8),
                        (uint32_t)((outS->h + 7) / 8),
                        (uint32_t)outS->c);
}

bool dispatchInterp(ExecState& e, const Layer& L) {
    const GpuBuffer* in = findBlob(e, L.inputs[0]);
    const GpuBuffer* out = findBlob(e, L.outputs[0]);
    const BlobShape* inS = findShape(e, L.inputs[0]);
    const BlobShape* outS = findShape(e, L.outputs[0]);
    if (!in || !out || !inS || !outS) return false;
    // 3 layers in flownet have only 0=2 set → identity (no scale, no
    // output dim).  inferBlobShapes already resolved outDim = inDim
    // for those, so a trivial dispatch with scale 1.0 produces the
    // input verbatim.
    VkBuffer bufs[2] = { in->buf, out->buf };
    struct PC {
        int32_t inH, inW, outH, outW, channels;
        float   scaleH, scaleW;
        uint32_t _pad;
    } pc{};
    pc.inH = inS->h; pc.inW = inS->w;
    pc.outH = outS->h; pc.outW = outS->w;
    pc.channels = inS->c;
    pc.scaleH = (float)inS->h / (float)outS->h;
    pc.scaleW = (float)inS->w / (float)outS->w;
    return bindDispatch(e, ShaderKind::InterpBilinear, bufs, 2, &pc, sizeof(pc),
                        (uint32_t)((outS->w + 7) / 8),
                        (uint32_t)((outS->h + 7) / 8),
                        (uint32_t)inS->c);
}

bool dispatchEltwise(ExecState& e, const Layer& L) {
    // Only SUM (op=1) with coeffs is reachable in flownet.
    const GpuBuffer* a = findBlob(e, L.inputs[0]);
    const GpuBuffer* b = findBlob(e, L.inputs[1]);
    const GpuBuffer* out = findBlob(e, L.outputs[0]);
    const BlobShape* s = findShape(e, L.inputs[0]);
    if (!a || !b || !out || !s) return false;
    auto coeffIt = L.params.find(-23301);
    float c0 = 1.0f, c1 = 1.0f;
    if (coeffIt != L.params.end() && coeffIt->second.fa.size() >= 2) {
        c0 = (float)coeffIt->second.fa[0];
        c1 = (float)coeffIt->second.fa[1];
    }
    size_t count = (size_t)s->c * s->h * s->w;
    VkBuffer bufs[3] = { a->buf, b->buf, out->buf };
    struct PC { uint32_t count; float c0, c1; uint32_t _pad; } pc{};
    pc.count = (uint32_t)count; pc.c0 = c0; pc.c1 = c1;
    return bindDispatch(e, ShaderKind::EltwiseSum, bufs, 3, &pc, sizeof(pc),
                        (uint32_t)((count + 63) / 64), 1, 1);
}

bool dispatchRifeWarp(ExecState& e, const Layer& L) {
    const GpuBuffer* image = findBlob(e, L.inputs[0]);
    const GpuBuffer* flow  = findBlob(e, L.inputs[1]);
    const GpuBuffer* out   = findBlob(e, L.outputs[0]);
    const BlobShape* s     = findShape(e, L.inputs[0]);
    if (!image || !flow || !out || !s) return false;
    VkBuffer bufs[3] = { image->buf, flow->buf, out->buf };
    struct PC { int32_t w, h, c; uint32_t _pad; } pc{};
    pc.w = s->w; pc.h = s->h; pc.c = s->c;
    return bindDispatch(e, ShaderKind::RifeWarp, bufs, 3, &pc, sizeof(pc),
                        (uint32_t)((s->w + 7) / 8),
                        (uint32_t)((s->h + 7) / 8),
                        (uint32_t)s->c);
}

bool dispatchCropOrCopy(ExecState& e, const Layer& L) {
    // Crop in flownet: channel-axis slice [start:end].  Copy
    // out[i] = in[start*hw + i] for i in [0, outElems).
    const GpuBuffer* in = findBlob(e, L.inputs[0]);
    const GpuBuffer* out = findBlob(e, L.outputs[0]);
    const BlobShape* inS = findShape(e, L.inputs[0]);
    const BlobShape* outS = findShape(e, L.outputs[0]);
    if (!in || !out || !inS || !outS) return false;
    auto itStart = L.params.find(-23309);
    int cStart = 0;
    if (itStart != L.params.end() && !itStart->second.ia.empty())
        cStart = (int)itStart->second.ia[0];
    size_t hw = (size_t)inS->h * inS->w;
    size_t count = (size_t)outS->c * hw;
    VkBuffer bufs[2] = { in->buf, out->buf };
    struct PC { uint32_t count, srcOff, dstOff; uint32_t _pad; } pc{};
    pc.count  = (uint32_t)count;
    pc.srcOff = (uint32_t)((size_t)cStart * hw);
    pc.dstOff = 0;
    return bindDispatch(e, ShaderKind::Copy, bufs, 2, &pc, sizeof(pc),
                        (uint32_t)((count + 63) / 64), 1, 1);
}

// Concat: N copy dispatches, each writing one input contiguously into
// the output at a growing channel offset.  Barrier after each so
// downstream ops see the full output.
bool dispatchConcat(ExecState& e, const Layer& L) {
    const GpuBuffer* out = findBlob(e, L.outputs[0]);
    const BlobShape* outS = findShape(e, L.outputs[0]);
    if (!out || !outS) return false;
    size_t hw = (size_t)outS->h * outS->w;
    size_t dstOffset = 0;
    for (int i = 0; i < (int)L.inputs.size(); ++i) {
        const GpuBuffer* in = findBlob(e, L.inputs[i]);
        const BlobShape* inS = findShape(e, L.inputs[i]);
        if (!in || !inS) return false;
        size_t inElems = (size_t)inS->c * hw;
        VkBuffer bufs[2] = { in->buf, out->buf };
        struct PC { uint32_t count, srcOff, dstOff; uint32_t _pad; } pc{};
        pc.count  = (uint32_t)inElems;
        pc.srcOff = 0;
        pc.dstOff = (uint32_t)dstOffset;
        if (!bindDispatch(e, ShaderKind::Copy, bufs, 2, &pc, sizeof(pc),
                          (uint32_t)((inElems + 63) / 64), 1, 1)) {
            return false;
        }
        // Barrier between sub-dispatches so the next sub-dispatch sees
        // the output as committed (copy in-place is technically RAW
        // safe within a single dispatch, but we mix dispatches across
        // different input tensors).
        if (i + 1 < (int)L.inputs.size()) emitComputeBarrier(e);
        dstOffset += inElems;
    }
    return true;
}

// Split: one input → N outputs, each identical.  Use vkCmdCopyBuffer
// (cheaper than compute dispatch for raw memcpy).
bool dispatchSplit(ExecState& e, const Layer& L) {
    const GpuBuffer* in = findBlob(e, L.inputs[0]);
    const BlobShape* s = findShape(e, L.inputs[0]);
    if (!in || !s) return false;
    // §REVIEW-1215 R064：原本固定用 sizeof(float)，fp16 blob 模式會超量讀寫半大小
    // buffer。改依 blob 實際元素大小計算，並以來源／目的 buffer 大小為上限。
    const size_t elemBytes = isFp16BlobEnabled() ? sizeof(uint16_t) : sizeof(float);
    const size_t bytes = (size_t)s->c * s->h * s->w * elemBytes;
    for (const auto& outName : L.outputs) {
        const GpuBuffer* out = findBlob(e, outName);
        if (!out) return false;
        VkBufferCopy region = {};
        region.srcOffset = 0;
        region.dstOffset = 0;
        region.size = std::min(bytes, std::min(in->size, out->size));
        e.pfnCopyBuf(e.cmd, in->buf, out->buf, 1, &region);
    }
    return true;
}

bool dispatchLayer(ExecState& e, const Layer& L) {
    // §J.3.e.Y 4Y.7 C.1 — layers folded into a previous Conv's epilogue
    // by analyzeFuseableConvBinOps() get marked isFusedAway and are
    // skipped here.  They are NOT removed from the layer vector to keep
    // shape-inference / blob-name resolution intact for downstream layers
    // that still reference the fused layer's nominal output blob (the
    // Conv writes there directly via fuseMulOverrideOutput).
    if (L.isFusedAway) return true;

    switch (L.kind) {
    case OpKind::Input:        return true;  // pre-uploaded
    case OpKind::MemoryData:   return true;  // pre-filled at boot
    case OpKind::Split:        return dispatchSplit(e, L);
    case OpKind::Convolution:  return dispatchConvolution(e, L);
    case OpKind::Deconvolution:return dispatchDeconvolution(e, L);
    case OpKind::BinaryOp:     return dispatchBinaryOp(e, L);
    case OpKind::ReLU:         return dispatchActivation(e, L, /*ReLU*/0);
    case OpKind::Sigmoid:      return dispatchActivation(e, L, /*Sigmoid*/1);
    case OpKind::Crop:         return dispatchCropOrCopy(e, L);
    case OpKind::Concat:       return dispatchConcat(e, L);
    case OpKind::Interp:       return dispatchInterp(e, L);
    case OpKind::PixelShuffle: return dispatchPixelShuffle(e, L);
    case OpKind::Eltwise:      return dispatchEltwise(e, L);
    case OpKind::RifeWarp:     return dispatchRifeWarp(e, L);
    case OpKind::Unknown:
    default:
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] dispatchLayer: unknown kind for '%s'",
                     qUtf8Printable(L.name));
        return false;
    }
}

} // namespace

bool runGraphExecutorSmoke(const VulkanCtx& ctx, const QString& modelDir) {
    std::fprintf(stderr, "[VIPLE-RIFE-VK] GraphExecSmoke: start\n");
    std::fflush(stderr);
    // Load model + infer shapes.
    Model m;
    if (!parseParam(modelDir + "/flownet.param", m)
        || !loadWeights(modelDir + "/flownet.bin", m)) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] GraphExecSmoke: model load failed\n");
        return false;
    }
    InferInputs in{};
    in.in0 = { 3, 256, 256 };
    in.in1 = { 3, 256, 256 };
    in.in2 = { 1,   1,   1 };
    std::unordered_map<QString, BlobShape> shapes;
    if (!inferBlobShapes(m, in, shapes)) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] GraphExecSmoke: inferBlobShapes failed\n");
        return false;
    }

    ExecState e;
    if (!buildExecState(ctx, m, shapes, e)) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] GraphExecSmoke: buildExecState failed\n");
        return false;
    }

    // Build deterministic fp32 input data once, in std::vector form, so
    // we can memcpy the *same* bytes into native blob buffers AND into
    // ncnn::Mat for the 4g.6 vs-ncnn comparison.  Single source of truth.
    auto buildSyntheticInput = [](size_t count, uint32_t seed) {
        std::vector<float> v(count);
        uint32_t st = seed;
        for (auto& x : v) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            x = (float)(st & 0xFFFFFF) / (float)0xFFFFFF;
        }
        return v;
    };
    std::vector<float> in0Data = buildSyntheticInput((size_t)in.in0.c * in.in0.h * in.in0.w, 0xA1A1A1A1u);
    std::vector<float> in1Data = buildSyntheticInput((size_t)in.in1.c * in.in1.h * in.in1.w, 0xB2B2B2B2u);
    std::vector<float> in2Data = { 0.5f };  // timestep (mid-point)

    auto seedBlob = [&](const QString& name, const std::vector<float>& src) {
        auto it = e.buffers.blobs.find(name);
        if (it == e.buffers.blobs.end()) return;
        size_t bytes = std::min(it->second.size, src.size() * sizeof(float));
        std::memcpy(it->second.mapped, src.data(), bytes);
    };
    seedBlob("in0", in0Data);
    seedBlob("in1", in1Data);
    seedBlob("in2", in2Data);

    // Begin command buffer + record all 389 layer dispatches in order.
    VkCommandBufferBeginInfo cbbi = {};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    auto pfnBegin = (PFN_vkBeginCommandBuffer)((PFN_vkGetDeviceProcAddr)((PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr)((VkInstance)ctx.instance, "vkGetDeviceProcAddr"))(e.device, "vkBeginCommandBuffer");
    auto pfnEnd   = (PFN_vkEndCommandBuffer)((PFN_vkGetDeviceProcAddr)((PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr)((VkInstance)ctx.instance, "vkGetDeviceProcAddr"))(e.device, "vkEndCommandBuffer");
    auto pfnSubmit = (PFN_vkQueueSubmit)((PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr)((VkInstance)ctx.instance, "vkQueueSubmit");
    if (!pfnBegin || !pfnEnd || !pfnSubmit) {
        destroyExecState(e);
        return false;
    }
    if (pfnBegin(e.cmd, &cbbi) != VK_SUCCESS) {
        destroyExecState(e);
        return false;
    }

    int recorded = 0;
    int skipped = 0;
    for (const Layer& L : m.layers) {
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) {
            ++skipped;
            continue;
        }
        if (!dispatchLayer(e, L)) {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] GraphExecSmoke: dispatch FAILED at layer '%s' (%s) inputs=%d outputs=%d\n",
                qUtf8Printable(L.name), opKindName(L.kind),
                (int)L.inputs.size(), (int)L.outputs.size());
            for (int j = 0; j < (int)L.inputs.size(); ++j) {
                std::fprintf(stderr, "    in[%d]='%s'\n", j, qUtf8Printable(L.inputs[j]));
            }
            for (int j = 0; j < (int)L.outputs.size(); ++j) {
                std::fprintf(stderr, "    out[%d]='%s'\n", j, qUtf8Printable(L.outputs[j]));
            }
            std::fflush(stderr);
            pfnEnd(e.cmd);
            destroyExecState(e);
            return false;
        }
        emitComputeBarrier(e);
        ++recorded;
    }
    pfnEnd(e.cmd);

    // Submit + fence wait.
    auto pfnCreateFence = (PFN_vkCreateFence)((PFN_vkGetDeviceProcAddr)((PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr)((VkInstance)ctx.instance, "vkGetDeviceProcAddr"))(e.device, "vkCreateFence");
    auto pfnWaitFences  = (PFN_vkWaitForFences)((PFN_vkGetDeviceProcAddr)((PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr)((VkInstance)ctx.instance, "vkGetDeviceProcAddr"))(e.device, "vkWaitForFences");
    auto pfnDestroyFence= (PFN_vkDestroyFence)((PFN_vkGetDeviceProcAddr)((PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr)((VkInstance)ctx.instance, "vkGetDeviceProcAddr"))(e.device, "vkDestroyFence");
    VkFence fence = VK_NULL_HANDLE;
    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    pfnCreateFence(e.device, &fci, nullptr, &fence);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &e.cmd;
    VkResult sr = pfnSubmit(e.queue, 1, &si, fence);
    if (sr == VK_SUCCESS) pfnWaitFences(e.device, 1, &fence, VK_TRUE, UINT64_MAX);
    pfnDestroyFence(e.device, fence, nullptr);
    bool pass = (sr == VK_SUCCESS);

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] GraphExecSmoke: recorded=%d skipped=%d (Input+MemoryData) submit_rc=%d — %s",
                recorded, skipped, (int)sr, pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] GraphExecSmoke: recorded=%d skipped=%d submit_rc=%d — %s\n",
        recorded, skipped, (int)sr, pass ? "PASS" : "FAIL");

    // ---- Phase 4g.5: read back final output blob 'out0' + sanity-check.
    std::vector<float> nativeOut0;
    if (pass) {
        auto outIt = e.buffers.blobs.find("out0");
        if (outIt == e.buffers.blobs.end()) {
            std::fprintf(stderr, "[VIPLE-RIFE-VK] 4g.5: out0 blob missing ✗\n");
            pass = false;
        } else {
            const float* p = (const float*)outIt->second.mapped;
            size_t count = outIt->second.size / sizeof(float);
            nativeOut0.assign(p, p + count);
            int nanCount = 0, infCount = 0;
            float lo = std::numeric_limits<float>::infinity();
            float hi = -std::numeric_limits<float>::infinity();
            double sumAbs = 0.0;
            for (size_t i = 0; i < count; ++i) {
                float v = p[i];
                if (std::isnan(v)) { ++nanCount; continue; }
                if (std::isinf(v)) { ++infCount; continue; }
                if (v < lo) lo = v;
                if (v > hi) hi = v;
                sumAbs += std::abs(v);
            }
            double meanAbs = sumAbs / (double)count;
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] 4g.5: out0 (count=%zu) lo=%.6f hi=%.6f mean|.|=%.6f NaN=%d Inf=%d\n",
                count, (double)lo, (double)hi, meanAbs, nanCount, infCount);
            std::fflush(stderr);
            bool sane = (nanCount == 0 && infCount == 0
                         && std::isfinite(lo) && std::isfinite(hi)
                         && std::abs(lo) < 1e6 && std::abs(hi) < 1e6);
            if (!sane) pass = false;
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] 4g.5 sanity check: %s\n",
                sane ? "PASS" : "FAIL");
            std::fflush(stderr);
        }
    }

    // ---- Phase 4g.6: run the SAME inputs through ncnn's full graph
    // and compare the two out0 blobs pixel-by-pixel.  ncnn is the
    // production reference (already shipping; ncnn_rife_warp.cpp
    // registers our RifeWarp custom layer).  Force fp32 storage +
    // arithmetic so accumulator precision matches ours and the diff
    // reflects only computational order / shader formulation
    // differences (vs fp16 quantisation).  Expected magnitude after
    // 389 sequential layers: ~1e-3 worst-case.
    if (pass && !nativeOut0.empty()) {
        ncnn::Net net;
        net.opt.use_vulkan_compute  = true;
        net.opt.use_fp16_storage    = false;
        net.opt.use_fp16_arithmetic = false;
        net.opt.use_fp16_packed     = false;
        net.opt.use_packing_layout  = false;  // force pack1 throughout
        net.opt.use_shader_pack8    = false;
        net.opt.num_threads         = 1;
        if (net.register_custom_layer("rife.Warp",
                                      viple::createRifeWarp,
                                      viple::destroyRifeWarp) != 0) {
            std::fprintf(stderr, "[VIPLE-RIFE-VK] 4g.6: register_custom_layer failed\n");
            pass = false;
        } else {
            QString paramPath = modelDir + "/flownet.param";
            QString binPath   = modelDir + "/flownet.bin";
            if (net.load_param(qUtf8Printable(paramPath)) != 0
                || net.load_model(qUtf8Printable(binPath)) != 0) {
                std::fprintf(stderr, "[VIPLE-RIFE-VK] 4g.6: ncnn model load failed\n");
                pass = false;
            } else {
                // ncnn::Mat layout for 3D blob is (W, H, C) constructor.
                // Memory order is CHW (channel slowest) — matches our
                // native NCHW layout when batch=1.  We can therefore
                // memcpy the same buffer into ncnn::Mat::data.
                ncnn::Mat in0M(in.in0.w, in.in0.h, in.in0.c);
                ncnn::Mat in1M(in.in1.w, in.in1.h, in.in1.c);
                ncnn::Mat in2M(in.in2.w, in.in2.h, in.in2.c);
                std::memcpy(in0M.data, in0Data.data(), in0Data.size() * sizeof(float));
                std::memcpy(in1M.data, in1Data.data(), in1Data.size() * sizeof(float));
                std::memcpy(in2M.data, in2Data.data(), in2Data.size() * sizeof(float));

                ncnn::Extractor ex = net.create_extractor();
                ex.set_num_threads(1);
                int rc0 = ex.input("in0", in0M);
                int rc1 = ex.input("in1", in1M);
                int rc2 = ex.input("in2", in2M);
                ncnn::Mat out0M;
                int rcEx = ex.extract("out0", out0M);
                if (rc0 != 0 || rc1 != 0 || rc2 != 0 || rcEx != 0) {
                    std::fprintf(stderr,
                        "[VIPLE-RIFE-VK] 4g.6: ncnn extract failed (in=%d/%d/%d ex=%d)\n",
                        rc0, rc1, rc2, rcEx);
                    pass = false;
                } else {
                    size_t ncnnCount = (size_t)out0M.c * out0M.h * out0M.w;
                    if (ncnnCount != nativeOut0.size()) {
                        std::fprintf(stderr,
                            "[VIPLE-RIFE-VK] 4g.6: count mismatch native=%zu ncnn=%zu\n",
                            nativeOut0.size(), ncnnCount);
                        pass = false;
                    } else {
                        const float* nP = nativeOut0.data();
                        const float* rP = (const float*)out0M.data;
                        float maxErr = 0.0f;
                        int worst = 0;
                        double sumDiff = 0.0;
                        size_t over1e3 = 0, over1e2 = 0, over1e1 = 0;
                        for (size_t i = 0; i < ncnnCount; ++i) {
                            float d = std::abs(nP[i] - rP[i]);
                            sumDiff += d;
                            if (d > maxErr) { maxErr = d; worst = (int)i; }
                            if (d > 1e-3f) ++over1e3;
                            if (d > 1e-2f) ++over1e2;
                            if (d > 1e-1f) ++over1e1;
                        }
                        double meanDiff = sumDiff / (double)ncnnCount;
                        // Tolerance reasoning: 389-layer fp32 graph
                        // accumulates ~1 ULP/MAC across ~75 conv ×
                        // 252 MACs each, plus sigmoid steepness near
                        // 0-crossings amplifies a few outlier pixels.
                        // For visual equivalence (RIFE in 8-bit
                        // display pipeline), pixel-wise diffs ≤ 0.01
                        // are sub-LSB invisible.  Realistic gates:
                        //   mean ≤ 1e-3    (overall convergence)
                        //   frac > 1e-2 ≤ 1%
                        //   max  ≤ 0.2    (rare outliers near sigmoid 0)
                        constexpr float  MEAN_TOL          = 1.0e-3f;
                        constexpr float  MAX_TOL           = 2.0e-1f;
                        constexpr double FRAC_OVER_1E2_TOL = 0.01;  // 1%
                        double fracOver1e2 = (double)over1e2 / (double)ncnnCount;
                        bool match = (meanDiff <= MEAN_TOL)
                                  && (maxErr <= MAX_TOL)
                                  && (fracOver1e2 <= FRAC_OVER_1E2_TOL);
                        if (!match) pass = false;
                        std::fprintf(stderr,
                            "[VIPLE-RIFE-VK] 4g.6 native-vs-ncnn out0 diff: "
                            "max=%.4e mean=%.4e worst_idx=%d "
                            "native=%.6f ncnn=%.6f\n",
                            (double)maxErr, meanDiff, worst,
                            (double)nP[worst], (double)rP[worst]);
                        std::fprintf(stderr,
                            "[VIPLE-RIFE-VK] 4g.6 error histogram (count=%zu): "
                            ">1e-3: %zu (%.2f%%)  >1e-2: %zu (%.2f%%)  >1e-1: %zu (%.4f%%)\n",
                            ncnnCount,
                            over1e3, 100.0 * (double)over1e3 / (double)ncnnCount,
                            over1e2, 100.0 * fracOver1e2,
                            over1e1, 100.0 * (double)over1e1 / (double)ncnnCount);
                        std::fprintf(stderr,
                            "[VIPLE-RIFE-VK] 4g.6 verdict: mean<=%.1e && max<=%.1e && frac>1e-2<=%.1f%% — %s\n",
                            (double)MEAN_TOL, (double)MAX_TOL,
                            100.0 * FRAC_OVER_1E2_TOL,
                            match ? "PASS" : "FAIL");
                        std::fprintf(stderr,
                            "[VIPLE-RIFE-VK] 4g.6 first 5 elements: "
                            "native=[%.6f %.6f %.6f %.6f %.6f] "
                            "ncnn=[%.6f %.6f %.6f %.6f %.6f]\n",
                            (double)nP[0], (double)nP[1], (double)nP[2],
                            (double)nP[3], (double)nP[4],
                            (double)rP[0], (double)rP[1], (double)rP[2],
                            (double)rP[3], (double)rP[4]);
                        // ncnn out0 sanity statistics for comparison
                        float ncnnLo = std::numeric_limits<float>::infinity();
                        float ncnnHi = -std::numeric_limits<float>::infinity();
                        double ncnnSumAbs = 0;
                        for (size_t i = 0; i < ncnnCount; ++i) {
                            float v = rP[i];
                            if (std::isfinite(v)) {
                                if (v < ncnnLo) ncnnLo = v;
                                if (v > ncnnHi) ncnnHi = v;
                                ncnnSumAbs += std::abs(v);
                            }
                        }
                        std::fprintf(stderr,
                            "[VIPLE-RIFE-VK] 4g.6 ncnn out0: lo=%.6f hi=%.6f mean|.|=%.6f\n",
                            (double)ncnnLo, (double)ncnnHi, ncnnSumAbs / (double)ncnnCount);
                        std::fflush(stderr);
                    }
                }
            }
        }
    }

    destroyExecState(e);
    return pass;
}

bool runConv2DGpuTest(const VulkanCtx& ctx,
                     const Model& m,
                     const QString& layerName,
                     float tolerance) {
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto pd       = (VkPhysicalDevice)ctx.physicalDevice;
    auto device   = (VkDevice)ctx.device;
    auto queue    = (VkQueue)ctx.computeQueue;
    if (!pfnGetInstancePA || !instance || !pd || !device || !queue) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] GpuTest: VulkanCtx incomplete; skipping");
        return false;
    }

    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction {
        return pfnGetDevPa(device, n);
    };

#define LOAD_PFN(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) { \
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "[VIPLE-RIFE-VK] GpuTest: missing vk" #NAME); \
            return false; \
        }
    LOAD_PFN(CreateShaderModule)
    LOAD_PFN(DestroyShaderModule)
    LOAD_PFN(CreateDescriptorSetLayout)
    LOAD_PFN(DestroyDescriptorSetLayout)
    LOAD_PFN(CreatePipelineLayout)
    LOAD_PFN(DestroyPipelineLayout)
    LOAD_PFN(CreateComputePipelines)
    LOAD_PFN(DestroyPipeline)
    LOAD_PFN(CreateBuffer)
    LOAD_PFN(DestroyBuffer)
    LOAD_PFN(GetBufferMemoryRequirements)
    LOAD_PFN(AllocateMemory)
    LOAD_PFN(FreeMemory)
    LOAD_PFN(BindBufferMemory)
    LOAD_PFN(MapMemory)
    LOAD_PFN(UnmapMemory)
    LOAD_PFN(CreateDescriptorPool)
    LOAD_PFN(DestroyDescriptorPool)
    LOAD_PFN(AllocateDescriptorSets)
    LOAD_PFN(UpdateDescriptorSets)
    LOAD_PFN(CreateCommandPool)
    LOAD_PFN(DestroyCommandPool)
    LOAD_PFN(AllocateCommandBuffers)
    LOAD_PFN(BeginCommandBuffer)
    LOAD_PFN(EndCommandBuffer)
    LOAD_PFN(CmdBindPipeline)
    LOAD_PFN(CmdBindDescriptorSets)
    LOAD_PFN(CmdPushConstants)
    LOAD_PFN(CmdDispatch)
    LOAD_PFN(QueueSubmit)
    LOAD_PFN(QueueWaitIdle)
    LOAD_PFN(CreateFence)
    LOAD_PFN(DestroyFence)
    LOAD_PFN(WaitForFences)
#undef LOAD_PFN
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)pfnGetInstancePA(
        instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnGetPdMemProps) return false;
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(pd, &memProps);

    // §REVIEW-1215 R064：集中宣告所有 Vulkan 物件與 cleanup lambda，錯誤路徑統一
    // 走 cleanup 釋放已建立物件，避免中途 return 造成 VkBuffer／Pipeline／Module 洩漏。
    VkShaderModule        shaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl       = VK_NULL_HANDLE;
    VkPipelineLayout      pipeLay   = VK_NULL_HANDLE;
    VkPipeline            pipeline  = VK_NULL_HANDLE;
    GpuBuffer             bufIn = {}, bufW = {}, bufB = {}, bufOut = {};
    VkDescriptorPool      descPool  = VK_NULL_HANDLE;
    VkCommandPool         cmdPool   = VK_NULL_HANDLE;
    VkFence               fence     = VK_NULL_HANDLE;
    auto cleanup = [&]() {
        if (fence)    pfnDestroyFence(device, fence, nullptr);
        if (cmdPool)  pfnDestroyCommandPool(device, cmdPool, nullptr);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufIn);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufW);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufB);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufOut);
        if (descPool) pfnDestroyDescriptorPool(device, descPool, nullptr);
        if (pipeline) pfnDestroyPipeline(device, pipeline, nullptr);
        if (pipeLay)  pfnDestroyPipelineLayout(device, pipeLay, nullptr);
        if (dsl)      pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
        if (shaderMod) pfnDestroyShaderModule(device, shaderMod, nullptr);
        fence = VK_NULL_HANDLE; cmdPool = VK_NULL_HANDLE;
        descPool = VK_NULL_HANDLE; pipeline = VK_NULL_HANDLE;
        pipeLay = VK_NULL_HANDLE; dsl = VK_NULL_HANDLE;
        shaderMod = VK_NULL_HANDLE;
    };

    // ---- 1. Look up the layer + extract its conv hyperparameters ----
    const Layer* L = findLayerByName(m, layerName);
    if (!L || L->kind != OpKind::Convolution) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] GpuTest: layer '%s' not found or not Convolution",
                     qUtf8Printable(layerName));
        return false;
    }
    const int N        = paramInt(*L, 0, 0);          // num_output
    const int kW       = paramInt(*L, 1, 0);
    const int kH       = paramInt(*L, 11, kW);
    const int strideW  = paramInt(*L, 3, 1);
    const int strideH  = paramInt(*L, 13, strideW);
    const int pad      = paramInt(*L, 4, 0);
    const int hasBias  = paramInt(*L, 5, 0);
    const int wsize    = paramInt(*L, 6, 0);
    const float lrSlope = leakyReluSlopeOf(*L);
    if (N <= 0 || kW <= 0 || kH <= 0 || wsize <= 0 || N * kH * kW <= 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] GpuTest %s: invalid conv params (N=%d kHkW=%dx%d wsize=%d)",
                     qUtf8Printable(layerName), N, kH, kW, wsize);
        return false;
    }
    const int C = wsize / (N * kH * kW);  // input channels
    auto weight = getTensorAsFp32(m, layerName + "/weight");
    auto bias   = hasBias ? getTensorAsFp32(m, layerName + "/bias")
                          : std::vector<float>{};
    if ((int)weight.size() != wsize) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] GpuTest %s: weight size %zu != param wsize %d",
                     qUtf8Printable(layerName), weight.size(), wsize);
        return false;
    }
    if (hasBias && (int)bias.size() != N) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] GpuTest %s: bias size %zu != N %d",
                     qUtf8Printable(layerName), bias.size(), N);
        return false;
    }

    // ---- 2. Generate deterministic 64×64×C input ----
    constexpr int W = 64, H = 64;
    const int OUT_W = (W + 2 * pad - kW) / strideW + 1;
    const int OUT_H = (H + 2 * pad - kH) / strideH + 1;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] GpuTest %s: in=%dx%dx%d → out=%dx%dx%d "
                "(k=%dx%d s=%dx%d p=%d bias=%d lr=%.2f)",
                qUtf8Printable(layerName), W, H, C, OUT_W, OUT_H, N,
                kW, kH, strideW, strideH, pad, hasBias, (double)lrSlope);
    std::vector<float> input((size_t)C * H * W);
    uint32_t st = 0x13371337u;
    for (auto& v : input) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        v = (float)(st & 0xFFFFFF) / (float)0xFFFFFF;
    }
    std::vector<float> cpuOut((size_t)N * OUT_H * OUT_W);
    referenceConv2D(input.data(), W, H, C,
                    weight.data(), N, kH, kW,
                    hasBias ? bias.data() : nullptr,
                    strideH, strideW, pad, pad,
                    lrSlope,
                    cpuOut.data(), OUT_W, OUT_H);

    // ---- 3. Compile shader to SPIR-V ----
    std::vector<uint32_t> spirv;
    {
        // §J.3.e.Y 5Y (v1.4.60) — fp32 macro injection (consistent with
        // buildPipelineCache / runComputeOnce sites).
        const std::string transformedSrc =
            applyBlobMacros(getConv2DShaderGlsl(), isFp16BlobEnabled());
        ncnn::Option opt;
        if (ncnn::compile_spirv_module(transformedSrc.c_str(), opt, spirv) != 0
            || spirv.empty()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] GpuTest: compile_spirv_module failed "
                         "(ncnn::create_gpu_instance not called?)");
            return false;
        }
    }

    // ---- 4. Build pipeline + buffers ----
    {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spirv.size() * sizeof(uint32_t);
        smCi.pCode = spirv.data();
        if (pfnCreateShaderModule(device, &smCi, nullptr, &shaderMod) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    // §J.3.e.Y 4Y.7 C.5 (v1.4.49) — Conv2D shaders carry 6 bindings
    // (in/W/B/out/beta/residual).  Test harness runs with all fuse flags=0
    // so bindings 4 (beta) and 5 (residual) just need valid storage buffers
    // (shader skips reads when flags = 0).  Reuse weight buffer as placeholder
    // for both, mirroring the pattern from C.1.
    VkDescriptorSetLayoutBinding dslB[6] = {};
    for (int i = 0; i < 6; ++i) {
        dslB[i].binding = (uint32_t)i;
        dslB[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dslB[i].descriptorCount = 1;
        dslB[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    {
        VkDescriptorSetLayoutCreateInfo dslCi = {};
        dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslCi.bindingCount = 6;
        dslCi.pBindings = dslB;
        if (pfnCreateDescriptorSetLayout(device, &dslCi, nullptr, &dsl) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    // §J.3.e.Y 4Y.7 C.5 — PC now 80 bytes (was 64): 3 ivec4 + 1 float + 3 int + 1 float = 76, pad to 80.
    pcRange.size = 80;
    {
        VkPipelineLayoutCreateInfo plCi = {};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &dsl;
        plCi.pushConstantRangeCount = 1;
        plCi.pPushConstantRanges = &pcRange;
        if (pfnCreatePipelineLayout(device, &plCi, nullptr, &pipeLay) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    {
        VkComputePipelineCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpCi.stage.module = shaderMod;
        cpCi.stage.pName = "main";
        cpCi.layout = pipeLay;
        if (pfnCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipeline) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    // §J.3.e.Y 4Y.5a — Conv2D shader now reads weight as float16_t,
    // so we feed it raw fp16 bytes from .bin (Conv weights are
    // stored fp16 there).  CPU reference still gets fp32-unpacked
    // weights via `weight` for the trusted comparison path.
    TensorRaw wRaw = getTensorRaw(m, layerName + "/weight");
    if (!wRaw.data || !wRaw.isFp16) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] GpuTest %s: weight not stored as fp16",
                     qUtf8Printable(layerName));
        cleanup(); return false;
    }
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          input.size() * sizeof(float), bufIn)) { cleanup(); return false; }
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          wRaw.bytes, bufW)) { cleanup(); return false; }
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          bias.size() * sizeof(float), bufB)) { cleanup(); return false; }
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          cpuOut.size() * sizeof(float), bufOut)) { cleanup(); return false; }
    std::memcpy(bufIn.mapped,  input.data(),  bufIn.size);
    std::memcpy(bufW.mapped,   wRaw.data,     wRaw.bytes);
    std::memcpy(bufB.mapped,   bias.data(),   bufB.size);
    std::memset(bufOut.mapped, 0,             bufOut.size);

    // ---- 5. Descriptor set ----
    {
        VkDescriptorPoolSize sz = {};
        sz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        sz.descriptorCount = 6;  // §J.3.e.Y 4Y.7 C.5 (v1.4.49): bumped 5→6 (added residual_buf)
        VkDescriptorPoolCreateInfo dpCi = {};
        dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpCi.maxSets = 1;
        dpCi.poolSizeCount = 1;
        dpCi.pPoolSizes = &sz;
        if (pfnCreateDescriptorPool(device, &dpCi, nullptr, &descPool) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo dsai = {};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &dsl;
        if (pfnAllocateDescriptorSets(device, &dsai, &descSet) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        // §J.3.e.Y 4Y.7 C.5 (v1.4.49): 6 bindings (added residual_buf at binding 5).
        // Test runs with all fuse flags=0 so bindings 4 (beta) + 5 (residual) just
        // need valid storage buffers; reuse bufW as placeholder for both.
        VkDescriptorBufferInfo dbi[6] = {};
        dbi[0].buffer = bufIn.buf;  dbi[0].range = VK_WHOLE_SIZE;
        dbi[1].buffer = bufW.buf;   dbi[1].range = VK_WHOLE_SIZE;
        dbi[2].buffer = bufB.buf;   dbi[2].range = VK_WHOLE_SIZE;
        dbi[3].buffer = bufOut.buf; dbi[3].range = VK_WHOLE_SIZE;
        dbi[4].buffer = bufW.buf;   dbi[4].range = VK_WHOLE_SIZE;  // beta placeholder
        dbi[5].buffer = bufW.buf;   dbi[5].range = VK_WHOLE_SIZE;  // residual placeholder
        VkWriteDescriptorSet wds[6] = {};
        for (int i = 0; i < 6; ++i) {
            wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds[i].dstSet = descSet;
            wds[i].dstBinding = (uint32_t)i;
            wds[i].descriptorCount = 1;
            wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wds[i].pBufferInfo = &dbi[i];
        }
        pfnUpdateDescriptorSets(device, 6, wds, 0, nullptr);
    }

    // ---- 6. Command buffer + dispatch ----
    {
        VkCommandPoolCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpCi.queueFamilyIndex = ctx.computeQueueFamily;
        cpCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (pfnCreateCommandPool(device, &cpCi, nullptr, &cmdPool) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkCommandBufferBeginInfo cbbi = {};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (pfnBeginCommandBuffer(cmd, &cbbi) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    pfnCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLay, 0,
                             1, &descSet, 0, nullptr);
    // Push constants: 3 ivec4 + 1 float + hasFusedBeta + hasFusedAdd +
    // fuseConvActKind + fuseConvActSlope = 76 bytes, rounded to 80.
    // §J.3.e.Y 4Y.7 C.5 (v1.4.49) — added 3 fields after hasFusedBeta;
    // test runs with all 3 = 0 (no fusion, behaviour identical to pre-C.5).
    struct PC {
        int32_t inDims[4];        // (inW, inH, inC, hasBias)
        int32_t outDims[4];       // (outW, outH, outChan, _pad)
        int32_t conv[4];          // (kernelW, kernelH, stride, pad)
        float   leakyReluSlope;
        int32_t hasFusedBeta;     // §J.3.e.Y 4Y.7 C.1 — 0 = no fusion in test
        int32_t hasFusedAdd;      // §J.3.e.Y 4Y.7 C.5 — 0 = no fusion in test
        int32_t fuseConvActKind;  // §J.3.e.Y 4Y.7 C.5 — 0 = none
        float   fuseConvActSlope; // §J.3.e.Y 4Y.7 C.5 — unused when kind=0
    } pcVal = {};
    pcVal.inDims[0] = W; pcVal.inDims[1] = H; pcVal.inDims[2] = C; pcVal.inDims[3] = hasBias;
    pcVal.outDims[0] = OUT_W; pcVal.outDims[1] = OUT_H; pcVal.outDims[2] = N;
    // Note: shader's `conv` ivec4 is (kernelW, kernelH, stride, pad) and
    // assumes square stride / pad — verified by Phase 4a audit (all 56
    // Conv layers in flownet are kH==kW, strideH==strideW, symmetric pad).
    pcVal.conv[0] = kW; pcVal.conv[1] = kH; pcVal.conv[2] = strideW; pcVal.conv[3] = pad;
    pcVal.leakyReluSlope = lrSlope;
    // All 4 fusion fields = 0 → standalone test exercises pre-C.5 / pre-C.1 path.
    pcVal.hasFusedBeta      = 0;
    pcVal.hasFusedAdd       = 0;
    pcVal.fuseConvActKind   = 0;
    pcVal.fuseConvActSlope  = 0.0f;
    pfnCmdPushConstants(cmd, pipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                        sizeof(pcVal), &pcVal);
    pfnCmdDispatch(cmd, (OUT_W + 7) / 8, (OUT_H + 7) / 8, N);
    pfnEndCommandBuffer(cmd);

    {
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(device, &fci, nullptr, &fence) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        VkResult vr = pfnQueueSubmit(queue, 1, &si, fence);
        if (vr != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] GpuTest: vkQueueSubmit failed %d", (int)vr);
            cleanup(); return false;
        }
    }
    pfnWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);

    // ---- 7. Read GPU output, compare to CPU reference ----
    const float* gpuOut = reinterpret_cast<const float*>(bufOut.mapped);
    float maxAbsErr = 0.0f;
    int worstIdx = 0;
    for (size_t i = 0; i < cpuOut.size(); ++i) {
        float diff = std::abs(gpuOut[i] - cpuOut[i]);
        if (diff > maxAbsErr) { maxAbsErr = diff; worstIdx = (int)i; }
    }
    bool pass = maxAbsErr <= tolerance;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] GpuTest %s: max_abs_err=%.6e (worst idx=%d "
                "cpu=%.6f gpu=%.6f), tolerance=%.6e — %s",
                qUtf8Printable(layerName),
                (double)maxAbsErr, worstIdx,
                (double)cpuOut[worstIdx], (double)gpuOut[worstIdx],
                (double)tolerance, pass ? "PASS" : "FAIL");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] GpuTest %s output sample [0..4]: %.6f %.6f %.6f %.6f %.6f",
                qUtf8Printable(layerName),
                (double)gpuOut[0], (double)gpuOut[1], (double)gpuOut[2],
                (double)gpuOut[3], (double)gpuOut[4]);
    // SDL_Log on Windows can route to OutputDebugString instead of stderr
    // before our log handler is wired up.  fprintf gives the standalone
    // self-test (which runs pre-handler-install) a visible result line.
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] GpuTest %s: max_abs_err=%.6e (worst idx=%d "
        "cpu=%.6f gpu=%.6f), tolerance=%.6e — %s\n"
        "[VIPLE-RIFE-VK] GpuTest %s output sample [0..4]: %.6f %.6f %.6f %.6f %.6f\n",
        qUtf8Printable(layerName),
        (double)maxAbsErr, worstIdx,
        (double)cpuOut[worstIdx], (double)gpuOut[worstIdx],
        (double)tolerance, pass ? "PASS" : "FAIL",
        qUtf8Printable(layerName),
        (double)gpuOut[0], (double)gpuOut[1], (double)gpuOut[2],
        (double)gpuOut[3], (double)gpuOut[4]);
    std::fflush(stderr);

    // ---- 8. Cleanup ----
    // §REVIEW-1215 R064：與所有錯誤路徑共用 cleanup。
    cleanup();
    return pass;
}

// ============================================================================
// §J.3.e.X Phase 4b — BinaryOp CPU reference + GPU correctness gate.
// Self-contained from any model file; takes raw input arrays so the
// shader gets exercised independently of layer wiring.
// ============================================================================

void referenceBinaryOp(const BinaryOpDesc& desc,
                       const float* a, size_t aCount,
                       const float* b,
                       float* out)
{
    auto apply = [op = desc.opType](float aa, float bb) -> float {
        switch (op) {
            case 0: return aa + bb;
            case 1: return aa - bb;
            case 2: return aa * bb;
            case 3: return aa / bb;
            case 4: return std::max(aa, bb);
            case 5: return std::min(aa, bb);
            case 6: return std::pow(aa, bb);
            case 7: return bb - aa;          // RSUB
            case 8: return bb / aa;          // RDIV
            case 9: return std::pow(bb, aa); // RPOW
            default: return aa;
        }
    };
    if (desc.mode == 2) {
        const float bb = desc.scalarB;
        for (size_t i = 0; i < aCount; ++i) out[i] = apply(a[i], bb);
    } else if (desc.mode == 1) {
        const size_t hw = (size_t)desc.hw;
        const size_t C  = (size_t)desc.channels;
        for (size_t i = 0; i < aCount; ++i) {
            size_t ch = (i / hw) % C;
            out[i] = apply(a[i], b[ch]);
        }
    } else {
        for (size_t i = 0; i < aCount; ++i) out[i] = apply(a[i], b[i]);
    }
}

bool runBinaryOpGpuTest(const VulkanCtx& ctx,
                        const BinaryOpDesc& desc,
                        const std::vector<float>& a,
                        const std::vector<float>& b,
                        float tolerance)
{
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto pd       = (VkPhysicalDevice)ctx.physicalDevice;
    auto device   = (VkDevice)ctx.device;
    auto queue    = (VkQueue)ctx.computeQueue;
    if (!pfnGetInstancePA || !instance || !pd || !device || !queue) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] BinOpTest: VulkanCtx incomplete; skipping");
        return false;
    }

    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction {
        return pfnGetDevPa(device, n);
    };
#define LOAD_PFN(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) { return false; }
    LOAD_PFN(CreateShaderModule)
    LOAD_PFN(DestroyShaderModule)
    LOAD_PFN(CreateDescriptorSetLayout)
    LOAD_PFN(DestroyDescriptorSetLayout)
    LOAD_PFN(CreatePipelineLayout)
    LOAD_PFN(DestroyPipelineLayout)
    LOAD_PFN(CreateComputePipelines)
    LOAD_PFN(DestroyPipeline)
    LOAD_PFN(CreateBuffer)
    LOAD_PFN(DestroyBuffer)
    LOAD_PFN(GetBufferMemoryRequirements)
    LOAD_PFN(AllocateMemory)
    LOAD_PFN(FreeMemory)
    LOAD_PFN(BindBufferMemory)
    LOAD_PFN(MapMemory)
    LOAD_PFN(UnmapMemory)
    LOAD_PFN(CreateDescriptorPool)
    LOAD_PFN(DestroyDescriptorPool)
    LOAD_PFN(AllocateDescriptorSets)
    LOAD_PFN(UpdateDescriptorSets)
    LOAD_PFN(CreateCommandPool)
    LOAD_PFN(DestroyCommandPool)
    LOAD_PFN(AllocateCommandBuffers)
    LOAD_PFN(BeginCommandBuffer)
    LOAD_PFN(EndCommandBuffer)
    LOAD_PFN(CmdBindPipeline)
    LOAD_PFN(CmdBindDescriptorSets)
    LOAD_PFN(CmdPushConstants)
    LOAD_PFN(CmdDispatch)
    LOAD_PFN(QueueSubmit)
    LOAD_PFN(CreateFence)
    LOAD_PFN(DestroyFence)
    LOAD_PFN(WaitForFences)
#undef LOAD_PFN
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)pfnGetInstancePA(
        instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnGetPdMemProps) return false;
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(pd, &memProps);

    // §REVIEW-1215 R064：集中宣告 Vulkan 物件與 cleanup lambda，錯誤路徑統一釋放。
    VkShaderModule        shaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl       = VK_NULL_HANDLE;
    VkPipelineLayout      pipeLay   = VK_NULL_HANDLE;
    VkPipeline            pipeline  = VK_NULL_HANDLE;
    GpuBuffer             bufA = {}, bufB = {}, bufOut = {};
    VkDescriptorPool      descPool  = VK_NULL_HANDLE;
    VkCommandPool         cmdPool   = VK_NULL_HANDLE;
    VkFence               fence     = VK_NULL_HANDLE;
    auto cleanup = [&]() {
        if (fence)    pfnDestroyFence(device, fence, nullptr);
        if (cmdPool)  pfnDestroyCommandPool(device, cmdPool, nullptr);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufA);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufB);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufOut);
        if (descPool) pfnDestroyDescriptorPool(device, descPool, nullptr);
        if (pipeline) pfnDestroyPipeline(device, pipeline, nullptr);
        if (pipeLay)  pfnDestroyPipelineLayout(device, pipeLay, nullptr);
        if (dsl)      pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
        if (shaderMod) pfnDestroyShaderModule(device, shaderMod, nullptr);
        fence = VK_NULL_HANDLE; cmdPool = VK_NULL_HANDLE;
        descPool = VK_NULL_HANDLE; pipeline = VK_NULL_HANDLE;
        pipeLay = VK_NULL_HANDLE; dsl = VK_NULL_HANDLE;
        shaderMod = VK_NULL_HANDLE;
    };

    // ---- 1. CPU reference ----
    std::vector<float> cpuOut(a.size());
    referenceBinaryOp(desc, a.data(), a.size(),
                      desc.mode == 2 ? nullptr : b.data(),
                      cpuOut.data());

    // ---- 2. Compile shader ----
    std::vector<uint32_t> spirv;
    {
        // §J.3.e.Y 5Y (v1.4.60) — fp32 macro injection.
        const std::string transformedSrc =
            applyBlobMacros(getBinaryOpShaderGlsl(), isFp16BlobEnabled());
        ncnn::Option opt;
        if (ncnn::compile_spirv_module(transformedSrc.c_str(), opt, spirv) != 0
            || spirv.empty()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] BinOpTest: compile_spirv_module failed");
            return false;
        }
    }

    {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spirv.size() * sizeof(uint32_t);
        smCi.pCode = spirv.data();
        if (pfnCreateShaderModule(device, &smCi, nullptr, &shaderMod) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    // 3 storage buffer bindings: a, b, out
    VkDescriptorSetLayoutBinding dslB[3] = {};
    for (int i = 0; i < 3; ++i) {
        dslB[i].binding = (uint32_t)i;
        dslB[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dslB[i].descriptorCount = 1;
        dslB[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    {
        VkDescriptorSetLayoutCreateInfo dslCi = {};
        dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslCi.bindingCount = 3;
        dslCi.pBindings = dslB;
        if (pfnCreateDescriptorSetLayout(device, &dslCi, nullptr, &dsl) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.size = 32;  // 6 fields × 4 bytes = 24, round up to 32
    {
        VkPipelineLayoutCreateInfo plCi = {};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &dsl;
        plCi.pushConstantRangeCount = 1;
        plCi.pPushConstantRanges = &pcRange;
        if (pfnCreatePipelineLayout(device, &plCi, nullptr, &pipeLay) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    {
        VkComputePipelineCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpCi.stage.module = shaderMod;
        cpCi.stage.pName = "main";
        cpCi.layout = pipeLay;
        if (pfnCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipeline) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    // ---- 3. Buffers ----
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          a.size() * sizeof(float), bufA)) { cleanup(); return false; }
    // For mode==2 (scalar) we still need a non-zero buffer for binding
    // 1; allocate a 1-float dummy.  Otherwise size from b.
    size_t bBytes = (desc.mode == 2 ? sizeof(float) : b.size() * sizeof(float));
    if (bBytes == 0) bBytes = sizeof(float);
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          bBytes, bufB)) { cleanup(); return false; }
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          a.size() * sizeof(float), bufOut)) { cleanup(); return false; }
    std::memcpy(bufA.mapped, a.data(), bufA.size);
    if (desc.mode != 2 && !b.empty()) {
        std::memcpy(bufB.mapped, b.data(), b.size() * sizeof(float));
    } else {
        float dummy = 0.0f;
        std::memcpy(bufB.mapped, &dummy, sizeof(float));
    }
    std::memset(bufOut.mapped, 0, bufOut.size);

    // ---- 4. Descriptor set ----
    {
        VkDescriptorPoolSize sz = {};
        sz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        sz.descriptorCount = 3;
        VkDescriptorPoolCreateInfo dpCi = {};
        dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpCi.maxSets = 1;
        dpCi.poolSizeCount = 1;
        dpCi.pPoolSizes = &sz;
        if (pfnCreateDescriptorPool(device, &dpCi, nullptr, &descPool) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo dsai = {};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &dsl;
        if (pfnAllocateDescriptorSets(device, &dsai, &descSet) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkDescriptorBufferInfo dbi[3] = {};
        dbi[0].buffer = bufA.buf;   dbi[0].range = VK_WHOLE_SIZE;
        dbi[1].buffer = bufB.buf;   dbi[1].range = VK_WHOLE_SIZE;
        dbi[2].buffer = bufOut.buf; dbi[2].range = VK_WHOLE_SIZE;
        VkWriteDescriptorSet wds[3] = {};
        for (int i = 0; i < 3; ++i) {
            wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds[i].dstSet = descSet;
            wds[i].dstBinding = (uint32_t)i;
            wds[i].descriptorCount = 1;
            wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wds[i].pBufferInfo = &dbi[i];
        }
        pfnUpdateDescriptorSets(device, 3, wds, 0, nullptr);
    }

    // ---- 5. Command buffer ----
    {
        VkCommandPoolCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpCi.queueFamilyIndex = ctx.computeQueueFamily;
        cpCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (pfnCreateCommandPool(device, &cpCi, nullptr, &cmdPool) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkCommandBufferBeginInfo cbbi = {};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (pfnBeginCommandBuffer(cmd, &cbbi) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    pfnCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLay, 0,
                             1, &descSet, 0, nullptr);
    struct PC {
        uint32_t count;
        uint32_t hw;
        uint32_t channels;
        int32_t  opType;
        int32_t  mode;
        float    scalarB;
        // §J.3.e.Y 4Y.7 C.2 — formerly _pad[2].  Standalone BinOpTest
        // explicitly disables the fused-activation epilogue by setting
        // fuse_act_kind = -1 (so we exercise pre-C.2 behavior here).
        int32_t  fuse_act_kind;
        float    fuse_act_slope;
    } pcVal = {};
    pcVal.count    = (uint32_t)a.size();
    pcVal.hw       = (uint32_t)desc.hw;
    pcVal.channels = (uint32_t)desc.channels;
    pcVal.opType   = desc.opType;
    pcVal.mode     = desc.mode;
    pcVal.scalarB  = desc.scalarB;
    pcVal.fuse_act_kind  = -1;   // no fusion
    pcVal.fuse_act_slope = 0.0f;
    pfnCmdPushConstants(cmd, pipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                        sizeof(pcVal), &pcVal);
    uint32_t groups = (uint32_t)((a.size() + 63) / 64);
    pfnCmdDispatch(cmd, groups, 1, 1);
    pfnEndCommandBuffer(cmd);

    {
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(device, &fci, nullptr, &fence) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (pfnQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    pfnWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);

    // ---- 6. Compare ----
    const float* gpuOut = reinterpret_cast<const float*>(bufOut.mapped);
    float maxAbsErr = 0.0f;
    int worstIdx = 0;
    for (size_t i = 0; i < cpuOut.size(); ++i) {
        float diff = std::abs(gpuOut[i] - cpuOut[i]);
        if (diff > maxAbsErr) { maxAbsErr = diff; worstIdx = (int)i; }
    }
    bool pass = maxAbsErr <= tolerance;
    const char* opNames[] = { "ADD","SUB","MUL","DIV","MAX","MIN","POW","RSUB","RDIV","RPOW" };
    const char* opName = (desc.opType >= 0 && desc.opType < 10) ? opNames[desc.opType] : "?";
    const char* modeNames[] = { "same", "chan-bcast", "scalar" };
    const char* modeName = (desc.mode >= 0 && desc.mode < 3) ? modeNames[desc.mode] : "?";
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] BinOpTest %s/%s (count=%zu c=%d hw=%d): "
                "max_abs_err=%.6e — %s",
                opName, modeName, a.size(), desc.channels, desc.hw,
                (double)maxAbsErr, pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] BinOpTest %s/%s (count=%zu c=%d hw=%d): "
        "max_abs_err=%.6e (worst idx=%d cpu=%.6f gpu=%.6f) — %s\n",
        opName, modeName, a.size(), desc.channels, desc.hw,
        (double)maxAbsErr, worstIdx,
        (double)cpuOut[worstIdx], (double)gpuOut[worstIdx],
        pass ? "PASS" : "FAIL");
    std::fflush(stderr);

    // ---- 7. Cleanup ----
    // §REVIEW-1215 R064：與所有錯誤路徑共用 cleanup。
    cleanup();
    return pass;
}

// ============================================================================
// §J.3.e.X Phase 4c — Activation CPU reference + GPU correctness gate.
// ============================================================================

void referenceActivation(const ActivationDesc& desc,
                         const float* a, size_t aCount,
                         float* out)
{
    if (desc.actType == 0) {
        const float s = desc.slope;
        for (size_t i = 0; i < aCount; ++i) out[i] = a[i] < 0.0f ? a[i] * s : a[i];
    } else if (desc.actType == 1) {
        for (size_t i = 0; i < aCount; ++i) out[i] = 1.0f / (1.0f + std::exp(-a[i]));
    } else {
        for (size_t i = 0; i < aCount; ++i) out[i] = a[i];
    }
}

bool runActivationGpuTest(const VulkanCtx& ctx,
                          const ActivationDesc& desc,
                          const std::vector<float>& a,
                          float tolerance)
{
    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)ctx.getInstanceProcAddr;
    auto instance = (VkInstance)ctx.instance;
    auto pd       = (VkPhysicalDevice)ctx.physicalDevice;
    auto device   = (VkDevice)ctx.device;
    auto queue    = (VkQueue)ctx.computeQueue;
    if (!pfnGetInstancePA || !instance || !pd || !device || !queue) return false;

    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(instance, "vkGetDeviceProcAddr");
    if (!pfnGetDevPa) return false;
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction {
        return pfnGetDevPa(device, n);
    };
#define LOAD_PFN(NAME) auto pfn ## NAME = (PFN_vk ## NAME)getDev("vk" #NAME); \
        if (!pfn ## NAME) { return false; }
    LOAD_PFN(CreateShaderModule)        LOAD_PFN(DestroyShaderModule)
    LOAD_PFN(CreateDescriptorSetLayout) LOAD_PFN(DestroyDescriptorSetLayout)
    LOAD_PFN(CreatePipelineLayout)      LOAD_PFN(DestroyPipelineLayout)
    LOAD_PFN(CreateComputePipelines)    LOAD_PFN(DestroyPipeline)
    LOAD_PFN(CreateBuffer)              LOAD_PFN(DestroyBuffer)
    LOAD_PFN(GetBufferMemoryRequirements)
    LOAD_PFN(AllocateMemory)            LOAD_PFN(FreeMemory)
    LOAD_PFN(BindBufferMemory)
    LOAD_PFN(MapMemory)                 LOAD_PFN(UnmapMemory)
    LOAD_PFN(CreateDescriptorPool)      LOAD_PFN(DestroyDescriptorPool)
    LOAD_PFN(AllocateDescriptorSets)    LOAD_PFN(UpdateDescriptorSets)
    LOAD_PFN(CreateCommandPool)         LOAD_PFN(DestroyCommandPool)
    LOAD_PFN(AllocateCommandBuffers)
    LOAD_PFN(BeginCommandBuffer)        LOAD_PFN(EndCommandBuffer)
    LOAD_PFN(CmdBindPipeline)           LOAD_PFN(CmdBindDescriptorSets)
    LOAD_PFN(CmdPushConstants)          LOAD_PFN(CmdDispatch)
    LOAD_PFN(QueueSubmit)
    LOAD_PFN(CreateFence)               LOAD_PFN(DestroyFence)
    LOAD_PFN(WaitForFences)
#undef LOAD_PFN
    auto pfnGetPdMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)pfnGetInstancePA(
        instance, "vkGetPhysicalDeviceMemoryProperties");
    if (!pfnGetPdMemProps) return false;
    VkPhysicalDeviceMemoryProperties memProps = {};
    pfnGetPdMemProps(pd, &memProps);

    // §REVIEW-1215 R064：集中宣告 Vulkan 物件與 cleanup lambda，錯誤路徑統一釋放。
    VkShaderModule        shaderMod = VK_NULL_HANDLE;
    VkDescriptorSetLayout dsl       = VK_NULL_HANDLE;
    VkPipelineLayout      pipeLay   = VK_NULL_HANDLE;
    VkPipeline            pipeline  = VK_NULL_HANDLE;
    GpuBuffer             bufIn = {}, bufOut = {};
    VkDescriptorPool      descPool  = VK_NULL_HANDLE;
    VkCommandPool         cmdPool   = VK_NULL_HANDLE;
    VkFence               fence     = VK_NULL_HANDLE;
    auto cleanup = [&]() {
        if (fence)    pfnDestroyFence(device, fence, nullptr);
        if (cmdPool)  pfnDestroyCommandPool(device, cmdPool, nullptr);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufIn);
        destroyHostBuffer(device, pfnUnmapMemory, pfnDestroyBuffer, pfnFreeMemory, bufOut);
        if (descPool) pfnDestroyDescriptorPool(device, descPool, nullptr);
        if (pipeline) pfnDestroyPipeline(device, pipeline, nullptr);
        if (pipeLay)  pfnDestroyPipelineLayout(device, pipeLay, nullptr);
        if (dsl)      pfnDestroyDescriptorSetLayout(device, dsl, nullptr);
        if (shaderMod) pfnDestroyShaderModule(device, shaderMod, nullptr);
        fence = VK_NULL_HANDLE; cmdPool = VK_NULL_HANDLE;
        descPool = VK_NULL_HANDLE; pipeline = VK_NULL_HANDLE;
        pipeLay = VK_NULL_HANDLE; dsl = VK_NULL_HANDLE;
        shaderMod = VK_NULL_HANDLE;
    };

    std::vector<float> cpuOut(a.size());
    referenceActivation(desc, a.data(), a.size(), cpuOut.data());

    std::vector<uint32_t> spirv;
    {
        // §J.3.e.Y 5Y (v1.4.60) — fp32 macro injection.
        const std::string transformedSrc =
            applyBlobMacros(getActivationShaderGlsl(), isFp16BlobEnabled());
        ncnn::Option opt;
        if (ncnn::compile_spirv_module(transformedSrc.c_str(), opt, spirv) != 0
            || spirv.empty()) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] ActTest: compile_spirv_module failed");
            return false;
        }
    }

    {
        VkShaderModuleCreateInfo smCi = {};
        smCi.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        smCi.codeSize = spirv.size() * sizeof(uint32_t);
        smCi.pCode = spirv.data();
        if (pfnCreateShaderModule(device, &smCi, nullptr, &shaderMod) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    VkDescriptorSetLayoutBinding dslB[2] = {};
    for (int i = 0; i < 2; ++i) {
        dslB[i].binding = (uint32_t)i;
        dslB[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        dslB[i].descriptorCount = 1;
        dslB[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    {
        VkDescriptorSetLayoutCreateInfo dslCi = {};
        dslCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        dslCi.bindingCount = 2;
        dslCi.pBindings = dslB;
        if (pfnCreateDescriptorSetLayout(device, &dslCi, nullptr, &dsl) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    VkPushConstantRange pcRange = {};
    pcRange.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcRange.size = 16;  // count (u32) + actType (i32) + slope (f32) = 12, round to 16
    {
        VkPipelineLayoutCreateInfo plCi = {};
        plCi.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        plCi.setLayoutCount = 1;
        plCi.pSetLayouts = &dsl;
        plCi.pushConstantRangeCount = 1;
        plCi.pPushConstantRanges = &pcRange;
        if (pfnCreatePipelineLayout(device, &plCi, nullptr, &pipeLay) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    {
        VkComputePipelineCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        cpCi.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        cpCi.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        cpCi.stage.module = shaderMod;
        cpCi.stage.pName = "main";
        cpCi.layout = pipeLay;
        if (pfnCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpCi, nullptr, &pipeline) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }

    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          a.size() * sizeof(float), bufIn)) { cleanup(); return false; }
    if (!createHostBuffer(device, memProps, pfnCreateBuffer, pfnGetBufferMemoryRequirements,
                          pfnAllocateMemory, pfnBindBufferMemory, pfnMapMemory,
                          a.size() * sizeof(float), bufOut)) { cleanup(); return false; }
    std::memcpy(bufIn.mapped, a.data(), bufIn.size);
    std::memset(bufOut.mapped, 0, bufOut.size);

    {
        VkDescriptorPoolSize sz = {};
        sz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        sz.descriptorCount = 2;
        VkDescriptorPoolCreateInfo dpCi = {};
        dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        dpCi.maxSets = 1;
        dpCi.poolSizeCount = 1;
        dpCi.pPoolSizes = &sz;
        if (pfnCreateDescriptorPool(device, &dpCi, nullptr, &descPool) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    VkDescriptorSet descSet = VK_NULL_HANDLE;
    {
        VkDescriptorSetAllocateInfo dsai = {};
        dsai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        dsai.descriptorPool = descPool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &dsl;
        if (pfnAllocateDescriptorSets(device, &dsai, &descSet) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkDescriptorBufferInfo dbi[2] = {};
        dbi[0].buffer = bufIn.buf;  dbi[0].range = VK_WHOLE_SIZE;
        dbi[1].buffer = bufOut.buf; dbi[1].range = VK_WHOLE_SIZE;
        VkWriteDescriptorSet wds[2] = {};
        for (int i = 0; i < 2; ++i) {
            wds[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            wds[i].dstSet = descSet;
            wds[i].dstBinding = (uint32_t)i;
            wds[i].descriptorCount = 1;
            wds[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            wds[i].pBufferInfo = &dbi[i];
        }
        pfnUpdateDescriptorSets(device, 2, wds, 0, nullptr);
    }

    {
        VkCommandPoolCreateInfo cpCi = {};
        cpCi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpCi.queueFamilyIndex = ctx.computeQueueFamily;
        cpCi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (pfnCreateCommandPool(device, &cpCi, nullptr, &cmdPool) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    {
        VkCommandBufferAllocateInfo cbai = {};
        cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cbai.commandPool = cmdPool;
        cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cbai.commandBufferCount = 1;
        if (pfnAllocateCommandBuffers(device, &cbai, &cmd) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkCommandBufferBeginInfo cbbi = {};
        cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (pfnBeginCommandBuffer(cmd, &cbbi) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    pfnCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    pfnCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeLay, 0,
                             1, &descSet, 0, nullptr);
    struct PC {
        uint32_t count;
        int32_t  actType;
        float    slope;
        uint32_t _pad;
    } pcVal = {};
    pcVal.count   = (uint32_t)a.size();
    pcVal.actType = desc.actType;
    pcVal.slope   = desc.slope;
    pfnCmdPushConstants(cmd, pipeLay, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                        sizeof(pcVal), &pcVal);
    uint32_t groups = (uint32_t)((a.size() + 63) / 64);
    pfnCmdDispatch(cmd, groups, 1, 1);
    pfnEndCommandBuffer(cmd);

    {
        VkFenceCreateInfo fci = {};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        if (pfnCreateFence(device, &fci, nullptr, &fence) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    {
        VkSubmitInfo si = {};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (pfnQueueSubmit(queue, 1, &si, fence) != VK_SUCCESS) {
            cleanup(); return false;
        }
    }
    pfnWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);

    const float* gpuOut = reinterpret_cast<const float*>(bufOut.mapped);
    float maxAbsErr = 0.0f;
    int worstIdx = 0;
    for (size_t i = 0; i < cpuOut.size(); ++i) {
        float diff = std::abs(gpuOut[i] - cpuOut[i]);
        if (diff > maxAbsErr) { maxAbsErr = diff; worstIdx = (int)i; }
    }
    bool pass = maxAbsErr <= tolerance;
    const char* actName = (desc.actType == 0)
        ? (desc.slope == 0.0f ? "ReLU" : "LeakyReLU")
        : (desc.actType == 1 ? "Sigmoid" : "?");
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] ActTest %s slope=%.2f (count=%zu): "
                "max_abs_err=%.6e — %s",
                actName, (double)desc.slope, a.size(),
                (double)maxAbsErr, pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] ActTest %s slope=%.2f (count=%zu): "
        "max_abs_err=%.6e (worst idx=%d cpu=%.6f gpu=%.6f) — %s\n",
        actName, (double)desc.slope, a.size(),
        (double)maxAbsErr, worstIdx,
        (double)cpuOut[worstIdx], (double)gpuOut[worstIdx],
        pass ? "PASS" : "FAIL");
    std::fflush(stderr);

    // §REVIEW-1215 R064：與所有錯誤路徑共用 cleanup。
    cleanup();
    return pass;
}

// ============================================================================
// §J.3.e.X Phase 4d — CPU references + GPU correctness gates for the 5
// shape ops.  Each test uses runComputeOnce (above) so the per-op delta
// is small (~50 LOC each).
// ============================================================================

void referenceCopy(const float* in, float* out,
                   size_t count, size_t srcOffset, size_t dstOffset)
{
    for (size_t i = 0; i < count; ++i) out[dstOffset + i] = in[srcOffset + i];
}

void referencePixelShuffle(const float* in, float* out,
                           int inC, int inH, int inW, int r)
{
    int outC = inC / (r * r);
    int outH = inH * r;
    int outW = inW * r;
    for (int oc = 0; oc < outC; ++oc) {
        for (int oh = 0; oh < outH; ++oh) {
            for (int ow = 0; ow < outW; ++ow) {
                int ic = oc * (r * r) + (oh % r) * r + (ow % r);
                int ih = oh / r;
                int iw = ow / r;
                out[(oc * outH + oh) * outW + ow] =
                    in[(ic * inH + ih) * inW + iw];
            }
        }
    }
}

void referenceInterpBilinear(const float* in, float* out,
                             int channels, int inH, int inW,
                             int outH, int outW)
{
    const float scaleH = (float)inH / (float)outH;
    const float scaleW = (float)inW / (float)outW;
    for (int c = 0; c < channels; ++c) {
        for (int oh = 0; oh < outH; ++oh) {
            for (int ow = 0; ow < outW; ++ow) {
                float inh_f = ((float)oh + 0.5f) * scaleH - 0.5f;
                float inw_f = ((float)ow + 0.5f) * scaleW - 0.5f;
                int ih0 = (int)std::floor(inh_f);
                int iw0 = (int)std::floor(inw_f);
                float fh = inh_f - (float)ih0;
                float fw = inw_f - (float)iw0;
                int ih1 = ih0 + 1;
                int iw1 = iw0 + 1;
                ih0 = std::max(0, std::min(ih0, inH - 1));
                ih1 = std::max(0, std::min(ih1, inH - 1));
                iw0 = std::max(0, std::min(iw0, inW - 1));
                iw1 = std::max(0, std::min(iw1, inW - 1));
                int planeBase = c * inH * inW;
                float v00 = in[planeBase + ih0 * inW + iw0];
                float v01 = in[planeBase + ih0 * inW + iw1];
                float v10 = in[planeBase + ih1 * inW + iw0];
                float v11 = in[planeBase + ih1 * inW + iw1];
                float v0  = v00 * (1.0f - fw) + v01 * fw;
                float v1  = v10 * (1.0f - fw) + v11 * fw;
                out[(c * outH + oh) * outW + ow]
                    = v0 * (1.0f - fh) + v1 * fh;
            }
        }
    }
}

void referenceEltwiseSum(const float* a, const float* b, float* out,
                         size_t count, float c0, float c1)
{
    for (size_t i = 0; i < count; ++i) out[i] = c0 * a[i] + c1 * b[i];
}

// Phase 4f — rife.Warp CPU reference (mirror of ncnn_rife_warp.cpp's
// CPU fallback at line 338-371; verbatim algorithm).
void referenceRifeWarp(const float* image, const float* flow,
                       float* out, int channels, int H, int W) {
    const int hw = H * W;
    const float* fxptr_base = flow;            // flow channel 0
    const float* fyptr_base = flow + hw;       // flow channel 1
    for (int q = 0; q < channels; ++q) {
        const float* imgPlane = image + (size_t)q * hw;
        float* outPlane = out + (size_t)q * hw;
        for (int y = 0; y < H; ++y) {
            for (int x = 0; x < W; ++x) {
                float fx = fxptr_base[y * W + x];
                float fy = fyptr_base[y * W + x];
                float sx = (float)x + fx;
                float sy = (float)y + fy;
                int x0 = (int)std::floor(sx);
                int y0 = (int)std::floor(sy);
                int x1 = x0 + 1, y1 = y0 + 1;
                x0 = std::max(0, std::min(x0, W - 1));
                y0 = std::max(0, std::min(y0, H - 1));
                x1 = std::max(0, std::min(x1, W - 1));
                y1 = std::max(0, std::min(y1, H - 1));
                float alpha = sx - (float)x0;
                float beta  = sy - (float)y0;
                float v0 = imgPlane[y0 * W + x0];
                float v1 = imgPlane[y0 * W + x1];
                float v2 = imgPlane[y1 * W + x0];
                float v3 = imgPlane[y1 * W + x1];
                float v4 = v0 * (1.0f - alpha) + v1 * alpha;
                float v5 = v2 * (1.0f - alpha) + v3 * alpha;
                outPlane[y * W + x] = v4 * (1.0f - beta) + v5 * beta;
            }
        }
    }
}

namespace {

// Generate `n` deterministic random floats centered on 0 with magnitude
// roughly 0.5.  Shared by the 5 shape-op tests so each call site stays
// short.
std::vector<float> deterministicInput(size_t n, uint32_t seed) {
    std::vector<float> v(n);
    uint32_t st = seed ? seed : 0x12345678u;
    for (auto& x : v) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        x = (float)(st & 0xFFFFFF) / (float)0xFFFFFF - 0.5f;
    }
    return v;
}

void logOpResult(const char* label,
                 float maxErr, int worstIdx,
                 float cpuVal, float gpuVal,
                 float tolerance, bool pass)
{
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] %s: max_abs_err=%.6e — %s",
                label, (double)maxErr, pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] %s: max_abs_err=%.6e (worst idx=%d cpu=%.6f gpu=%.6f) — %s\n",
        label, (double)maxErr, worstIdx,
        (double)cpuVal, (double)gpuVal, pass ? "PASS" : "FAIL");
    std::fflush(stderr);
}

float compareF32(const float* a, const float* b, size_t n, int* worstOut) {
    float maxErr = 0.0f; int wi = 0;
    for (size_t i = 0; i < n; ++i) {
        float d = std::abs(a[i] - b[i]);
        if (d > maxErr) { maxErr = d; wi = (int)i; }
    }
    if (worstOut) *worstOut = wi;
    return maxErr;
}

} // anonymous namespace

bool runCropGpuTest(const VulkanCtx& ctx,
                    int inC, int inH, int inW,
                    int cStart, int cEnd,
                    float tolerance)
{
    const int outC = cEnd - cStart;
    const size_t hw = (size_t)inH * inW;
    const size_t inCount  = (size_t)inC  * hw;
    const size_t outCount = (size_t)outC * hw;
    auto in = deterministicInput(inCount, 0xC0DEC0DEu);
    std::vector<float> cpuOut(outCount);
    referenceCopy(in.data(), cpuOut.data(), outCount, (size_t)cStart * hw, 0);

    std::vector<float> gpuOut(outCount, 0.0f);
    struct PC { uint32_t count, srcOff, dstOff; uint32_t _pad; } pc{};
    pc.count  = (uint32_t)outCount;
    pc.srcOff = (uint32_t)((size_t)cStart * hw);
    pc.dstOff = 0;

    RunComputeOptions opts{};
    opts.shaderGlsl   = getCopyShaderGlsl();
    opts.bindingCount = 2;
    opts.buffers[0]   = { in.data(),       inCount,  nullptr };
    opts.buffers[1]   = { nullptr,         outCount, gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    opts.dispX        = (uint32_t)((outCount + 63) / 64);
    if (!runComputeOnce(ctx, opts)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), outCount, &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "CropTest [%d:%d]/%d c=%dx%dx%d", cStart, cEnd, inC, outC, inH, inW);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

bool runConcatGpuTest(const VulkanCtx& ctx,
                      int inA_C, int inB_C, int H, int W,
                      float tolerance)
{
    const size_t hw = (size_t)H * W;
    const size_t aCount = (size_t)inA_C * hw;
    const size_t bCount = (size_t)inB_C * hw;
    const size_t outCount = aCount + bCount;
    auto inA = deterministicInput(aCount, 0xAAAA1234u);
    auto inB = deterministicInput(bCount, 0xBBBB5678u);
    std::vector<float> cpuOut(outCount);
    referenceCopy(inA.data(), cpuOut.data(), aCount, 0, 0);
    referenceCopy(inB.data(), cpuOut.data(), bCount, 0, aCount);

    // Two dispatches, each writing one input into output.  We need to
    // re-use runComputeOnce twice — but the helper allocates new
    // buffers each call.  For correctness gate purposes that's fine;
    // the graph executor will manage shared buffers across dispatches.
    std::vector<float> gpuOut(outCount, 0.0f);

    auto dispatchOne = [&](const std::vector<float>& src,
                           size_t dstOffset) -> bool {
        struct PC { uint32_t count, srcOff, dstOff; uint32_t _pad; } pc{};
        pc.count  = (uint32_t)src.size();
        pc.srcOff = 0;
        pc.dstOff = (uint32_t)dstOffset;

        // To verify Concat we need to *compose* the result across two
        // dispatches: feed `gpuOut`-so-far as the output of pass 2 (so
        // pass 2's writes leave pass 1's writes untouched).  The
        // helper takes hostInData for buffer 1 as initial values.
        RunComputeOptions opts{};
        opts.shaderGlsl   = getCopyShaderGlsl();
        opts.bindingCount = 2;
        opts.buffers[0]   = { src.data(), src.size(), nullptr };
        opts.buffers[1]   = { gpuOut.data(), outCount, gpuOut.data() };
        opts.pcData       = &pc;
        opts.pcSize       = sizeof(pc);
        opts.dispX        = (uint32_t)((src.size() + 63) / 64);
        return runComputeOnce(ctx, opts);
    };
    if (!dispatchOne(inA, 0))      return false;
    if (!dispatchOne(inB, aCount)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), outCount, &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "ConcatTest %d+%d=%dch hw=%dx%d", inA_C, inB_C, inA_C+inB_C, H, W);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

bool runPixelShuffleGpuTest(const VulkanCtx& ctx,
                            int inC, int inH, int inW, int r,
                            float tolerance)
{
    if (inC % (r * r) != 0) return false;
    const int outC = inC / (r * r);
    const int outH = inH * r;
    const int outW = inW * r;
    const size_t inCount  = (size_t)inC  * inH * inW;
    const size_t outCount = (size_t)outC * outH * outW;
    auto in = deterministicInput(inCount, 0xD2D2D2D2u);
    std::vector<float> cpuOut(outCount);
    referencePixelShuffle(in.data(), cpuOut.data(), inC, inH, inW, r);

    std::vector<float> gpuOut(outCount, 0.0f);
    struct PC { int32_t inH, inW, outC, r; } pc{};
    pc.inH = inH; pc.inW = inW; pc.outC = outC; pc.r = r;

    RunComputeOptions opts{};
    opts.shaderGlsl   = getPixelShuffleShaderGlsl();
    opts.bindingCount = 2;
    opts.buffers[0]   = { in.data(), inCount,  nullptr };
    opts.buffers[1]   = { nullptr,    outCount, gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    opts.dispX        = (uint32_t)((outW + 7) / 8);
    opts.dispY        = (uint32_t)((outH + 7) / 8);
    opts.dispZ        = (uint32_t)outC;
    if (!runComputeOnce(ctx, opts)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), outCount, &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "PixelShuffle r=%d in=%dx%dx%d → %dx%dx%d",
                  r, inC, inH, inW, outC, outH, outW);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

bool runInterpBilinearGpuTest(const VulkanCtx& ctx,
                              int channels, int inH, int inW,
                              int outH, int outW,
                              float tolerance)
{
    const size_t inCount  = (size_t)channels * inH  * inW;
    const size_t outCount = (size_t)channels * outH * outW;
    auto in = deterministicInput(inCount, 0xE3E3E3E3u);
    std::vector<float> cpuOut(outCount);
    referenceInterpBilinear(in.data(), cpuOut.data(),
                            channels, inH, inW, outH, outW);

    std::vector<float> gpuOut(outCount, 0.0f);
    struct PC {
        int32_t inH, inW, outH, outW, channels;
        float   scaleH, scaleW;
        uint32_t _pad;
    } pc{};
    pc.inH = inH; pc.inW = inW; pc.outH = outH; pc.outW = outW;
    pc.channels = channels;
    pc.scaleH = (float)inH / (float)outH;
    pc.scaleW = (float)inW / (float)outW;

    RunComputeOptions opts{};
    opts.shaderGlsl   = getInterpBilinearShaderGlsl();
    opts.bindingCount = 2;
    opts.buffers[0]   = { in.data(), inCount,  nullptr };
    opts.buffers[1]   = { nullptr,    outCount, gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    opts.dispX        = (uint32_t)((outW + 7) / 8);
    opts.dispY        = (uint32_t)((outH + 7) / 8);
    opts.dispZ        = (uint32_t)channels;
    if (!runComputeOnce(ctx, opts)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), outCount, &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "InterpBilinear c=%d %dx%d → %dx%d",
                  channels, inH, inW, outH, outW);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

bool runRifeWarpGpuTest(const VulkanCtx& ctx,
                        int channels, int H, int W,
                        float tolerance)
{
    const size_t hw = (size_t)H * W;
    const size_t imgCount  = (size_t)channels * hw;
    const size_t flowCount = (size_t)2 * hw;
    auto image = deterministicInput(imgCount,  0xF1F1F1F1u);
    // Flow magnitude ~[-1.5, +1.5] so we exercise both +/- direction
    // and edge-clamp.  RIFE optical flow is in pixel units.
    auto flow  = deterministicInput(flowCount, 0xF2F2F2F2u);
    for (auto& v : flow) v *= 3.0f;

    std::vector<float> cpuOut(imgCount);
    referenceRifeWarp(image.data(), flow.data(), cpuOut.data(),
                      channels, H, W);

    std::vector<float> gpuOut(imgCount, 0.0f);
    struct PC { int32_t w, h, c; uint32_t _pad; } pc{};
    pc.w = W; pc.h = H; pc.c = channels;

    RunComputeOptions opts{};
    opts.shaderGlsl   = getRifeWarpShaderGlsl();
    opts.bindingCount = 3;
    opts.buffers[0]   = { image.data(), imgCount,  nullptr };
    opts.buffers[1]   = { flow.data(),  flowCount, nullptr };
    opts.buffers[2]   = { nullptr,       imgCount,  gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    opts.dispX        = (uint32_t)((W + 7) / 8);
    opts.dispY        = (uint32_t)((H + 7) / 8);
    opts.dispZ        = (uint32_t)channels;
    if (!runComputeOnce(ctx, opts)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), imgCount, &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "RifeWarp c=%d %dx%d", channels, H, W);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

// ============================================================================
// §J.3.e.Y 4Y.6 Step 2 — minimal coopmat 16×16 GEMM correctness gate.
// Self-contained: synthesises 16×16 fp16 A and B, dispatches 1
// workgroup of 32 threads through kCoopMatHelloShaderGlsl, reads
// back fp32 C, compares to CPU GEMM.  Validates that the GLSL
// extension chain (KHR_cooperative_matrix + memory_scope_semantics +
// fp16 storage) compiles and runs correctly on the live device.
// ============================================================================

static void cpuRefGemm16(const uint16_t* a, const uint16_t* b, float* c) {
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) {
            float acc = 0.0f;
            for (int k = 0; k < 16; ++k) {
                float aij = fp16ToFp32(a[i * 16 + k]);
                float bjk = fp16ToFp32(b[k * 16 + j]);
                acc += aij * bjk;
            }
            c[i * 16 + j] = acc;
        }
    }
}

bool runCoopMatHelloSmoke(const VulkanCtx& ctx) {
    std::fprintf(stderr, "[VIPLE-RIFE-VK] 4Y.6 Step 2 CoopMat hello: start\n");
    std::fflush(stderr);

    // Deterministic 16×16 fp16 input data — small enough to inspect
    // by hand if anything goes wrong.  Use values in [-1, 1] range so
    // GEMM accumulator output stays well under fp16 saturation and
    // CPU vs GPU comparisons aren't dominated by overflow corner cases.
    auto buildFp16Matrix = [](uint32_t seed) {
        std::vector<uint16_t> v(16 * 16);
        uint32_t st = seed;
        for (auto& x : v) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            float f = (float)(st & 0xFFFFFF) / (float)0xFFFFFF * 2.0f - 1.0f;
            // Convert fp32 → fp16 (round-to-nearest).  Quick path using
            // float bits — for our range this is exact-enough.
            uint32_t bits;
            std::memcpy(&bits, &f, 4);
            uint32_t sign = (bits >> 16) & 0x8000u;
            int32_t  e32  = ((bits >> 23) & 0xFF) - 127;
            uint32_t m23  = bits & 0x7FFFFFu;
            uint16_t h;
            if (e32 < -14) h = (uint16_t)sign;  // subnormal → 0
            else if (e32 > 15) h = (uint16_t)(sign | 0x7C00u);  // inf
            else {
                int32_t e16 = e32 + 15;
                uint32_t m10 = m23 >> 13;
                h = (uint16_t)(sign | (uint32_t)(e16 << 10) | m10);
            }
            x = h;
        }
        return v;
    };
    auto aH = buildFp16Matrix(0xA1A1A1A1u);
    auto bH = buildFp16Matrix(0xB2B2B2B2u);

    std::vector<float> cpuC(16 * 16);
    cpuRefGemm16(aH.data(), bH.data(), cpuC.data());

    std::vector<float> gpuC(16 * 16, 0.0f);
    RunComputeOptions opts{};
    opts.spirv        = kCoopMatHelloSpv;
    opts.spirvWords   = kCoopMatHelloSpvWords;
    opts.bindingCount = 3;
    opts.buffers[0]   = {};
    opts.buffers[0].bytesOverride = aH.size() * sizeof(uint16_t);
    opts.buffers[0].hostInBytes   = aH.data();
    opts.buffers[1]   = {};
    opts.buffers[1].bytesOverride = bH.size() * sizeof(uint16_t);
    opts.buffers[1].hostInBytes   = bH.data();
    opts.buffers[2]   = { nullptr, gpuC.size(), gpuC.data() };
    opts.pcSize       = 0;  // no push constants
    opts.dispX        = 1;
    opts.dispY        = 1;
    opts.dispZ        = 1;
    if (!runComputeOnce(ctx, opts)) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] 4Y.6 Step 2 CoopMat hello: runComputeOnce FAILED "
            "(shader compile or pipeline build error?)\n");
        return false;
    }

    int worst = 0;
    float err = compareF32(cpuC.data(), gpuC.data(), gpuC.size(), &worst);
    // Tolerance: GEMM 16x16 with fp16 inputs and fp32 accumulator,
    // worst-case 16 MACs of ~0.5 magnitude with 5e-4 relative fp16
    // error → ~4e-3 absolute.  Tensor Core internal fp32 acc is exact;
    // the error comes from the fp16 input quantisation.
    constexpr float TOL = 5e-3f;
    bool pass = err <= TOL;
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] 4Y.6 Step 2 CoopMat hello: max_abs_err=%.6e "
        "(worst idx=%d cpu=%.6f gpu=%.6f) tol=%.1e — %s\n",
        (double)err, worst, (double)cpuC[worst], (double)gpuC[worst],
        (double)TOL, pass ? "PASS" : "FAIL");
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] 4Y.6 Step 2 first 5 elements: "
        "cpu=[%.4f %.4f %.4f %.4f %.4f] gpu=[%.4f %.4f %.4f %.4f %.4f]\n",
        (double)cpuC[0], (double)cpuC[1], (double)cpuC[2], (double)cpuC[3], (double)cpuC[4],
        (double)gpuC[0], (double)gpuC[1], (double)gpuC[2], (double)gpuC[3], (double)gpuC[4]);
    std::fflush(stderr);
    return pass;
}

// §J.3.e.Y 4Y.6 Step 3 — Conv2D via cooperative_matrix GEMM smoke test.
// Compares output of the kCoopMatConvSpv shader against the trusted CPU
// referenceConv2D() over a deterministic 64×64 input.  Skips (returns
// true) if the layer's dimensions don't satisfy the coopmat alignment
// constraints — the dispatcher will fall back to the 4Y.4 tiled path
// for those layers anyway, so failing the smoke would be misleading.
bool runConv2DCoopMatGpuTest(const VulkanCtx& ctx,
                             const Model& m,
                             const QString& layerName,
                             float tolerance)
{
    const Layer* L = findLayerByName(m, layerName);
    if (!L || L->kind != OpKind::Convolution) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] CoopMatConvTest: layer '%s' not found / not Convolution",
                     qUtf8Printable(layerName));
        return false;
    }
    const int N        = paramInt(*L, 0, 0);
    const int kW       = paramInt(*L, 1, 0);
    const int kH       = paramInt(*L, 11, kW);
    const int strideW  = paramInt(*L, 3, 1);
    const int strideH  = paramInt(*L, 13, strideW);
    const int pad      = paramInt(*L, 4, 0);
    const int hasBias  = paramInt(*L, 5, 0);
    const int wsize    = paramInt(*L, 6, 0);
    const float lrSlope = leakyReluSlopeOf(*L);
    if (N <= 0 || kW <= 0 || kH <= 0 || wsize <= 0) return false;
    // The shader dispatches per-axis with stride==strideW==strideH; the
    // 4Y.4 tiled path supports rectangular strides via separate sx/sy
    // params, but this initial coopmat shader pins them equal because
    // RIFE-v4 only ever uses square strides.  Add a guard to be safe.
    if (strideW != strideH) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] CoopMatConvTest %s: SKIP (strideW=%d != strideH=%d)\n",
            qUtf8Printable(layerName), strideW, strideH);
        return true;
    }
    const int C = wsize / (N * kH * kW);
    auto weight = getTensorAsFp32(m, layerName + "/weight");
    auto bias   = hasBias ? getTensorAsFp32(m, layerName + "/bias")
                          : std::vector<float>{};
    if ((int)weight.size() != wsize) return false;
    if (hasBias && (int)bias.size() != N) return false;

    constexpr int W = 64, H = 64;
    const int OUT_W = (W + 2 * pad - kW) / strideW + 1;
    const int OUT_H = (H + 2 * pad - kH) / strideH + 1;
    const int OUT_HW = OUT_H * OUT_W;
    const int K = C * kH * kW;
    if ((N % 16) != 0 || (OUT_HW % 16) != 0 || (K % 16) != 0) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] CoopMatConvTest %s: SKIP — alignment "
            "(outChan=%d outHW=%d K=%d, need %%16 on all)\n",
            qUtf8Printable(layerName), N, OUT_HW, K);
        return true;
    }
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] CoopMatConvTest %s: in=%dx%dx%d → out=%dx%dx%d "
                "(k=%dx%d s=%dx%d p=%d bias=%d lr=%.2f K=%d outHW=%d)",
                qUtf8Printable(layerName), W, H, C, OUT_W, OUT_H, N,
                kW, kH, strideW, strideH, pad, hasBias, (double)lrSlope,
                K, OUT_HW);

    auto input = deterministicInput((size_t)C * H * W, 0x13371337u);
    // deterministicInput is mean-zero (range [-0.5,+0.5]); runConv2DGpuTest
    // uses positive-only [0,1] so it stresses the LeakyReLU=0 path.  We
    // mirror that pattern here so error magnitudes are comparable.
    {
        uint32_t st = 0x13371337u;
        for (auto& v : input) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            v = (float)(st & 0xFFFFFF) / (float)0xFFFFFF;
        }
    }
    std::vector<float> cpuOut((size_t)N * OUT_H * OUT_W);
    referenceConv2D(input.data(), W, H, C,
                    weight.data(), N, kH, kW,
                    hasBias ? bias.data() : nullptr,
                    strideH, strideW, pad, pad,
                    lrSlope,
                    cpuOut.data(), OUT_W, OUT_H);

    TensorRaw wRaw = getTensorRaw(m, layerName + "/weight");
    if (!wRaw.data || !wRaw.isFp16) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] CoopMatConvTest %s: weight not stored as fp16",
                     qUtf8Printable(layerName));
        return false;
    }

    std::vector<float> biasFallback(N, 0.0f);
    const float* biasPtr = hasBias ? bias.data() : biasFallback.data();
    std::vector<float> gpuOut(cpuOut.size(), 0.0f);

    struct PC {
        int32_t inDims[4];
        int32_t outDims[4];
        int32_t conv[4];
        float   leakyReluSlope;
        float   _pad[3];
    } pc{};
    pc.inDims[0] = W; pc.inDims[1] = H; pc.inDims[2] = C; pc.inDims[3] = hasBias;
    pc.outDims[0] = OUT_W; pc.outDims[1] = OUT_H; pc.outDims[2] = N; pc.outDims[3] = 0;
    pc.conv[0] = kW; pc.conv[1] = kH; pc.conv[2] = strideW; pc.conv[3] = pad;
    pc.leakyReluSlope = lrSlope;

    RunComputeOptions opts{};
    opts.spirv        = kCoopMatConvSpv;
    opts.spirvWords   = kCoopMatConvSpvWords;
    opts.bindingCount = 4;
    opts.buffers[0]   = { input.data(), (size_t)C * H * W, nullptr };
    opts.buffers[1]   = {};
    opts.buffers[1].bytesOverride = wRaw.bytes;
    opts.buffers[1].hostInBytes   = wRaw.data;
    opts.buffers[2]   = { biasPtr, (size_t)N, nullptr };
    opts.buffers[3]   = { nullptr, (size_t)N * OUT_H * OUT_W, gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    // Workgroup grid: (outChan/16, outHW/16, 1).  Each WG = 1 subgroup
    // (32 NV threads, local_size_x=32) producing one 16×16 output tile.
    opts.dispX        = (uint32_t)(N / 16);
    opts.dispY        = (uint32_t)(OUT_HW / 16);
    opts.dispZ        = 1;
    if (!runComputeOnce(ctx, opts)) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] CoopMatConvTest %s: runComputeOnce FAILED\n",
            qUtf8Printable(layerName));
        return false;
    }

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), cpuOut.size(), &worst);
    // Tolerance: the coopmat path quantises BOTH matrix A (weight, fp16
    // already on disk) AND matrix B (im2col input, cast fp32→fp16 in the
    // shader) before the Tensor Core multiply.  The non-coopmat 4Y.4
    // tiled path only quantises the weight side — input stays fp32.  So
    // a layer that hits ~9e-5 error on the tiled path lands around
    // ~8e-4 here purely from input fp16-rounding.  2e-3 absolute is
    // tight enough to catch wrong indexing / wrong shader output but
    // loose enough to accept the expected precision floor.  This is the
    // accepted accuracy cost of using Tensor Cores; downstream RIFE
    // verification (Final.1 vs-ncnn) is the load-bearing correctness gate.
    const float coopMatTol = std::max(tolerance, 2e-3f);
    bool pass = err <= coopMatTol;
    char label[128];
    std::snprintf(label, sizeof(label),
                  "CoopMatConvTest %s n=%d ic=%d K=%d outHW=%d",
                  qUtf8Printable(layerName), N, C, K, OUT_HW);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], coopMatTol, pass);
    return pass;
}

bool runDeconv2DGpuTest(const VulkanCtx& ctx,
                        const Model& m,
                        const QString& layerName,
                        float tolerance)
{
    const Layer* L = findLayerByName(m, layerName);
    if (!L || L->kind != OpKind::Deconvolution) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] DeconvTest: layer '%s' not found / not Deconvolution",
                     qUtf8Printable(layerName));
        return false;
    }
    const int N       = paramInt(*L, 0, 0);
    const int kW      = paramInt(*L, 1, 0);
    const int kH      = paramInt(*L, 11, kW);
    const int strideW = paramInt(*L, 3, 1);
    const int strideH = paramInt(*L, 13, strideW);
    const int pad     = paramInt(*L, 4, 0);
    const int hasBias = paramInt(*L, 5, 0);
    const int wsize   = paramInt(*L, 6, 0);
    if (N <= 0 || kW <= 0 || kH <= 0 || wsize <= 0) return false;
    const int C = wsize / (N * kH * kW);  // input channels (ic-outer)
    auto weight = getTensorAsFp32(m, layerName + "/weight");
    auto bias   = hasBias ? getTensorAsFp32(m, layerName + "/bias")
                          : std::vector<float>{};
    if ((int)weight.size() != wsize) return false;

    // Use a 16×16 input — outputs 32×32, modest memory.
    constexpr int W = 16, H = 16;
    const int OUT_H = (H - 1) * strideH + kH - 2 * pad;
    const int OUT_W = (W - 1) * strideW + kW - 2 * pad;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] DeconvTest %s: in=%dx%dx%d → out=%dx%dx%d "
                "(k=%dx%d s=%dx%d p=%d bias=%d)",
                qUtf8Printable(layerName), W, H, C, OUT_W, OUT_H, N,
                kW, kH, strideW, strideH, pad, hasBias);

    auto input = deterministicInput((size_t)C * H * W, 0xDECDEC42u);
    std::vector<float> cpuOut((size_t)N * OUT_H * OUT_W);
    referenceDeconv2D(input.data(), W, H, C,
                      weight.data(), N, kH, kW,
                      hasBias ? bias.data() : nullptr,
                      strideH, strideW, pad, pad,
                      cpuOut.data(), OUT_W, OUT_H);

    std::vector<float> gpuOut(cpuOut.size(), 0.0f);
    struct PC {
        int32_t inDims[4];
        int32_t outDims[4];
        int32_t conv[4];
    } pc{};
    pc.inDims[0]  = W; pc.inDims[1]  = H; pc.inDims[2]  = C; pc.inDims[3]  = hasBias;
    pc.outDims[0] = OUT_W; pc.outDims[1] = OUT_H; pc.outDims[2] = N;
    pc.conv[0]    = kW; pc.conv[1]    = kH; pc.conv[2]    = strideW; pc.conv[3] = pad;

    // Bias buffer must be non-empty even when hasBias=0 (binding 2).
    std::vector<float> biasFallback(N, 0.0f);
    const float* biasPtr = hasBias ? bias.data() : biasFallback.data();

    // §J.3.e.Y 4Y.5a — Deconv2D shader reads weights as float16_t.
    // Feed raw fp16 bytes from .bin (Deconv weights are fp16 there).
    TensorRaw wRaw = getTensorRaw(m, layerName + "/weight");
    if (!wRaw.data || !wRaw.isFp16) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] DeconvTest %s: weight not stored as fp16",
                     qUtf8Printable(layerName));
        return false;
    }

    RunComputeOptions opts{};
    opts.shaderGlsl   = getDeconv2DShaderGlsl();
    opts.bindingCount = 4;
    opts.buffers[0]   = { input.data(),   (size_t)C * H * W,                nullptr };
    opts.buffers[1]   = {};
    opts.buffers[1].bytesOverride = wRaw.bytes;
    opts.buffers[1].hostInBytes   = wRaw.data;
    opts.buffers[2]   = { biasPtr,        (size_t)N,                         nullptr };
    opts.buffers[3]   = { nullptr,        (size_t)N * OUT_H * OUT_W,         gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    opts.dispX        = (uint32_t)((OUT_W + 7) / 8);
    opts.dispY        = (uint32_t)((OUT_H + 7) / 8);
    opts.dispZ        = (uint32_t)N;
    if (!runComputeOnce(ctx, opts)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), cpuOut.size(), &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "DeconvTest %s n=%d ic=%d", qUtf8Printable(layerName), N, C);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

bool runEltwiseSumGpuTest(const VulkanCtx& ctx,
                          size_t count, float c0, float c1,
                          float tolerance)
{
    auto a = deterministicInput(count, 0xFEEDF00Du);
    auto b = deterministicInput(count, 0xDEADBEEFu);
    std::vector<float> cpuOut(count);
    referenceEltwiseSum(a.data(), b.data(), cpuOut.data(), count, c0, c1);

    std::vector<float> gpuOut(count, 0.0f);
    struct PC { uint32_t count; float c0, c1; uint32_t _pad; } pc{};
    pc.count = (uint32_t)count; pc.c0 = c0; pc.c1 = c1;

    RunComputeOptions opts{};
    opts.shaderGlsl   = getEltwiseShaderGlsl();
    opts.bindingCount = 3;
    opts.buffers[0]   = { a.data(), count, nullptr };
    opts.buffers[1]   = { b.data(), count, nullptr };
    opts.buffers[2]   = { nullptr,   count, gpuOut.data() };
    opts.pcData       = &pc;
    opts.pcSize       = sizeof(pc);
    opts.dispX        = (uint32_t)((count + 63) / 64);
    if (!runComputeOnce(ctx, opts)) return false;

    int worst = 0;
    float err = compareF32(cpuOut.data(), gpuOut.data(), count, &worst);
    bool pass = err <= tolerance;
    char label[96];
    std::snprintf(label, sizeof(label),
                  "EltwiseSum count=%zu c0=%.2f c1=%.2f", count, (double)c0, (double)c1);
    logOpResult(label, err, worst, cpuOut[worst], gpuOut[worst], tolerance, pass);
    return pass;
}

// ============================================================================
// Phase 3b.2 standalone — replicates ncnnfruc::runExternalApiProbe's Vulkan
// init pattern, hands handles to ncnn, runs runConv2DGpuTest, tears down.
// Side-effect: claims+releases the ncnn process-singleton (same caveat as
// runExternalApiProbe — env var is dev-only, must abort streaming after
// invoking).
//
// VipleStream §K.X — gated to _WIN32 because the body relies on
// `ncnn::create_gpu_instance_external` (line ~6190), which only the
// VipleStream-fork ncnn build (Windows) exports.  Linux WSL pipeline
// pulls upstream Tencent ncnn 20240820 which lacks it, so the Linux
// link step would fail.  Standalone test is dev-only (gated by
// VIPLE_RIFE_NATIVE_VK_TEST=1 + immediate exit), losing it on Linux is
// acceptable.  See memory `reference_linux_build_pipeline.md` for the
// fix-options list when re-enabling on Linux.
// ============================================================================

#if defined(_WIN32)

bool runConv2DGpuTestStandalone(const QString& modelDir, float tolerance) {
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] standalone GpuTest: starting (modelDir='%s')",
                qUtf8Printable(modelDir));

#ifdef _WIN32
    HMODULE vkLib = ::GetModuleHandleW(L"vulkan-1.dll");
    if (!vkLib) vkLib = ::LoadLibraryW(L"vulkan-1.dll");
    if (!vkLib) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: vulkan-1.dll not loadable");
        return false;
    }
    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        ::GetProcAddress(vkLib, "vkGetInstanceProcAddr"));
#else
    void* vkLib = dlopen("libvulkan.so.1", RTLD_NOW);
    if (!vkLib) vkLib = dlopen("libvulkan.so", RTLD_NOW);
    if (!vkLib) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: libvulkan not loadable");
        return false;
    }
    auto pfnGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(vkLib, "vkGetInstanceProcAddr"));
#endif
    if (!pfnGetInstanceProcAddr) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: vkGetInstanceProcAddr missing");
        return false;
    }
    auto pfnCreateInstance = reinterpret_cast<PFN_vkCreateInstance>(
        pfnGetInstanceProcAddr(nullptr, "vkCreateInstance"));
    if (!pfnCreateInstance) return false;

    VkInstance vkInstance = VK_NULL_HANDLE;
    VkPhysicalDevice vkPhys = VK_NULL_HANDLE;
    VkDevice vkDevice = VK_NULL_HANDLE;
    VkQueue vkQueue = VK_NULL_HANDLE;
    uint32_t computeQF = UINT32_MAX;

    PFN_vkDestroyInstance pfnDestroyInstance = nullptr;
    PFN_vkDestroyDevice   pfnDestroyDevice   = nullptr;

    auto teardown = [&]() {
        if (vkDevice && pfnDestroyDevice) {
            pfnDestroyDevice(vkDevice, nullptr);
            vkDevice = VK_NULL_HANDLE;
        }
        if (vkInstance && pfnDestroyInstance) {
            pfnDestroyInstance(vkInstance, nullptr);
            vkInstance = VK_NULL_HANDLE;
        }
    };

    // ---- VkInstance ----
    {
        VkApplicationInfo ai = {};
        ai.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        ai.pApplicationName = "VipleStream-RifeNativeVkSelfTest";
        ai.apiVersion = VK_API_VERSION_1_2;
        const char* exts[] = { "VK_KHR_get_physical_device_properties2" };
        VkInstanceCreateInfo ici = {};
        ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
        ici.pApplicationInfo = &ai;
        ici.enabledExtensionCount = 1;
        ici.ppEnabledExtensionNames = exts;
        if (pfnCreateInstance(&ici, nullptr, &vkInstance) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] standalone: vkCreateInstance failed");
            return false;
        }
    }
    pfnDestroyInstance = (PFN_vkDestroyInstance)pfnGetInstanceProcAddr(vkInstance, "vkDestroyInstance");

    // ---- Physical device + queue family ----
    auto pfnEnumPhys = (PFN_vkEnumeratePhysicalDevices)pfnGetInstanceProcAddr(vkInstance, "vkEnumeratePhysicalDevices");
    auto pfnGetPhysProps = (PFN_vkGetPhysicalDeviceProperties)pfnGetInstanceProcAddr(vkInstance, "vkGetPhysicalDeviceProperties");
    auto pfnGetQFProps = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)pfnGetInstanceProcAddr(vkInstance, "vkGetPhysicalDeviceQueueFamilyProperties");
    auto pfnCreateDevice = (PFN_vkCreateDevice)pfnGetInstanceProcAddr(vkInstance, "vkCreateDevice");
    if (!pfnEnumPhys || !pfnGetPhysProps || !pfnGetQFProps || !pfnCreateDevice) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: missing instance entries");
        teardown();
        return false;
    }
    uint32_t physCount = 0;
    pfnEnumPhys(vkInstance, &physCount, nullptr);
    if (physCount == 0) { teardown(); return false; }
    std::vector<VkPhysicalDevice> phys(physCount);
    pfnEnumPhys(vkInstance, &physCount, phys.data());
    vkPhys = phys[0];
    VkPhysicalDeviceProperties physProps;
    pfnGetPhysProps(vkPhys, &physProps);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] standalone: picked '%s' (api=%u.%u)",
                physProps.deviceName,
                VK_VERSION_MAJOR(physProps.apiVersion),
                VK_VERSION_MINOR(physProps.apiVersion));
    uint32_t qfCount = 0;
    pfnGetQFProps(vkPhys, &qfCount, nullptr);
    std::vector<VkQueueFamilyProperties> qfp(qfCount);
    pfnGetQFProps(vkPhys, &qfCount, qfp.data());
    for (uint32_t i = 0; i < qfCount; i++) {
        if (qfp[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { computeQF = i; break; }
    }
    if (computeQF == UINT32_MAX) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: no compute queue family");
        teardown();
        return false;
    }

    // §J.3.e.Y 4Y.6 — probe cooperative_matrix support BEFORE device
    // creation.  ncnn's bundled glslang (20220729) doesn't speak the
    // KHR variant (GL_KHR_cooperative_matrix is 2023+), so the actual
    // shader path uses the older GL_NV_cooperative_matrix which targets
    // VK_NV_cooperative_matrix.  We probe both because future glslang
    // upgrades + cross-vendor work would want KHR; for now NV is what
    // gets wired into the dispatch.
    bool coopmatKhrExtAvailable = false;
    bool coopmatNvExtAvailable = false;
    bool memoryModelExtAvailable = false;
    bool subgroupExtAvailable = false;
    {
        auto pfnEnumDevExts = (PFN_vkEnumerateDeviceExtensionProperties)pfnGetInstanceProcAddr(
            vkInstance, "vkEnumerateDeviceExtensionProperties");
        uint32_t extCount = 0;
        pfnEnumDevExts(vkPhys, nullptr, &extCount, nullptr);
        std::vector<VkExtensionProperties> exts(extCount);
        pfnEnumDevExts(vkPhys, nullptr, &extCount, exts.data());
        for (const auto& e : exts) {
            if (std::strcmp(e.extensionName, "VK_KHR_cooperative_matrix") == 0)
                coopmatKhrExtAvailable = true;
            if (std::strcmp(e.extensionName, "VK_NV_cooperative_matrix") == 0)
                coopmatNvExtAvailable = true;
            if (std::strcmp(e.extensionName, "VK_KHR_vulkan_memory_model") == 0)
                memoryModelExtAvailable = true;
            if (std::strcmp(e.extensionName, "VK_KHR_shader_subgroup_extended_types") == 0)
                subgroupExtAvailable = true;
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] 4Y.6 probe: KHR_cooperative_matrix=%d "
                    "NV_cooperative_matrix=%d vulkan_memory_model=%d "
                    "subgroup_extended_types=%d",
                    coopmatKhrExtAvailable, coopmatNvExtAvailable,
                    memoryModelExtAvailable, subgroupExtAvailable);
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] 4Y.6 probe: KHR_cooperative_matrix=%d "
            "NV_cooperative_matrix=%d vulkan_memory_model=%d "
            "subgroup_extended_types=%d\n",
            coopmatKhrExtAvailable, coopmatNvExtAvailable,
            memoryModelExtAvailable, subgroupExtAvailable);
        std::fflush(stderr);
    }
    // We need NV variant for current ncnn-glslang compatibility.  KHR
    // is also probed so future tuners can switch when glslang is
    // upgraded.  memoryModel + subgroupExtendedTypes are required by
    // both extensions.
    const bool coopmatPathEnable = coopmatNvExtAvailable
                                && memoryModelExtAvailable
                                && subgroupExtAvailable;

    // ---- VkDevice ----
    {
        float prio = 1.0f;
        VkDeviceQueueCreateInfo qci = {};
        qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qci.queueFamilyIndex = computeQF;
        qci.queueCount = 1;
        qci.pQueuePriorities = &prio;

        // §J.3.e.Y 4Y.5a — storageBuffer16BitAccess for fp16 weight buffers.
        VkPhysicalDevice16BitStorageFeatures features16 = {};
        features16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
        features16.storageBuffer16BitAccess = VK_TRUE;

        // §J.3.e.Y 4Y.6 — vulkanMemoryModel + cooperativeMatrix.
        // Chain: features16 → vulkanMemoryModel → coopmat features.
        VkPhysicalDeviceVulkanMemoryModelFeatures memoryModelFeat = {};
        memoryModelFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES;
        memoryModelFeat.vulkanMemoryModel = VK_TRUE;

        VkPhysicalDeviceCooperativeMatrixFeaturesKHR coopmatFeat = {};
        coopmatFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR;
        coopmatFeat.cooperativeMatrix = VK_TRUE;

        VkPhysicalDeviceCooperativeMatrixFeaturesNV coopmatFeatNV = {};
        coopmatFeatNV.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_NV;
        coopmatFeatNV.cooperativeMatrix = VK_TRUE;

        VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures subgroupFeat = {};
        subgroupFeat.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES;
        subgroupFeat.shaderSubgroupExtendedTypes = VK_TRUE;

        if (coopmatPathEnable) {
            features16.pNext      = &memoryModelFeat;
            memoryModelFeat.pNext = &subgroupFeat;
            subgroupFeat.pNext    = &coopmatFeatNV;
            coopmatFeatNV.pNext   = coopmatKhrExtAvailable ? (void*)&coopmatFeat : nullptr;
        }

        std::vector<const char*> deviceExts;
        if (coopmatPathEnable) {
            // Enable BOTH KHR (for future) and NV (for current shader path).
            // Driver reports both for RTX cards; future cross-vendor work
            // would walk back to KHR-only.
            deviceExts.push_back("VK_NV_cooperative_matrix");
            if (coopmatKhrExtAvailable) {
                deviceExts.push_back("VK_KHR_cooperative_matrix");
            }
            deviceExts.push_back("VK_KHR_vulkan_memory_model");
            deviceExts.push_back("VK_KHR_shader_subgroup_extended_types");
        }

        VkDeviceCreateInfo dci = {};
        dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
        dci.pNext = &features16;
        dci.queueCreateInfoCount = 1;
        dci.pQueueCreateInfos = &qci;
        dci.enabledExtensionCount = (uint32_t)deviceExts.size();
        dci.ppEnabledExtensionNames = deviceExts.empty() ? nullptr : deviceExts.data();
        if (pfnCreateDevice(vkPhys, &dci, nullptr, &vkDevice) != VK_SUCCESS) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] standalone: vkCreateDevice failed "
                         "(coopmatPath=%d storageBuffer16BitAccess?)",
                         coopmatPathEnable);
            teardown();
            return false;
        }
    }
    pfnDestroyDevice = (PFN_vkDestroyDevice)pfnGetInstanceProcAddr(vkInstance, "vkDestroyDevice");

    // §J.3.e.Y 4Y.6 — query supported cooperative matrix shapes after
    // device is created.  We're looking for (M=16, N=16, K=16, A=fp16,
    // B=fp16, C=fp32, result=fp32, scope=Subgroup) which is the canonical
    // shape NV Tensor Cores expose.  Log all shapes found so future
    // tuners can see what other variants the driver supports.
    if (coopmatPathEnable) {
        auto pfnGetCoopMatProps = (PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR)
            pfnGetInstanceProcAddr(vkInstance, "vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR");
        if (!pfnGetCoopMatProps) {
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] 4Y.6: GetCoopMatProps PFN missing; coopmat path disabled\n");
        } else {
            uint32_t cmCount = 0;
            pfnGetCoopMatProps(vkPhys, &cmCount, nullptr);
            std::vector<VkCooperativeMatrixPropertiesKHR> cmProps(cmCount);
            for (auto& p : cmProps) p.sType = VK_STRUCTURE_TYPE_COOPERATIVE_MATRIX_PROPERTIES_KHR;
            pfnGetCoopMatProps(vkPhys, &cmCount, cmProps.data());
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] 4Y.6: %u cooperative_matrix shape(s) supported:\n",
                cmCount);
            bool wanted_shape_found = false;
            for (uint32_t i = 0; i < cmCount; ++i) {
                const auto& p = cmProps[i];
                std::fprintf(stderr,
                    "  [%u] M=%u N=%u K=%u  A=%d B=%d C=%d Result=%d  scope=%d  saturating=%d\n",
                    i, p.MSize, p.NSize, p.KSize,
                    (int)p.AType, (int)p.BType, (int)p.CType, (int)p.ResultType,
                    (int)p.scope, p.saturatingAccumulation ? 1 : 0);
                if (p.MSize == 16 && p.NSize == 16 && p.KSize == 16
                    && p.AType == VK_COMPONENT_TYPE_FLOAT16_KHR
                    && p.BType == VK_COMPONENT_TYPE_FLOAT16_KHR
                    && p.CType == VK_COMPONENT_TYPE_FLOAT32_KHR
                    && p.ResultType == VK_COMPONENT_TYPE_FLOAT32_KHR
                    && p.scope == VK_SCOPE_SUBGROUP_KHR) {
                    wanted_shape_found = true;
                }
            }
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] 4Y.6: 16x16x16 fp16-A/B fp32-C/D Subgroup-scope shape "
                "→ %s\n",
                wanted_shape_found ? "AVAILABLE" : "NOT AVAILABLE");
            std::fflush(stderr);
        }
    }

    auto pfnGetDeviceProcAddr = (PFN_vkGetDeviceProcAddr)pfnGetInstanceProcAddr(vkInstance, "vkGetDeviceProcAddr");
    auto pfnGetDeviceQueue = (PFN_vkGetDeviceQueue)pfnGetDeviceProcAddr(vkDevice, "vkGetDeviceQueue");
    pfnGetDeviceQueue(vkDevice, computeQF, 0, &vkQueue);

    // ---- Hand to ncnn so compile_spirv_module works ----
    int rc = ncnn::create_gpu_instance_external(
        vkInstance, vkPhys, vkDevice,
        computeQF, 1,
        computeQF, 1,
        computeQF, 1);
    if (rc != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: create_gpu_instance_external rc=%d", rc);
        teardown();
        return false;
    }

    // ---- Load model once + run correctness gates against the trusted
    //      CPU reference for representative Conv layers covering both
    //      stride values, the ic=3 RGB entry path, the dominant
    //      stride=1 path (44/56 conv layers), and the largest channel
    //      count present in the model (n=192).  Phase 4a coverage. ----
    Model m;
    if (!parseParam(modelDir + "/flownet.param", m)
        || !loadWeights(modelDir + "/flownet.bin", m)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] standalone: model load failed");
        ncnn::destroy_gpu_instance();
        teardown();
        return false;
    }
    VulkanCtx ctx{};
    ctx.instance            = vkInstance;
    ctx.physicalDevice      = vkPhys;
    ctx.device              = vkDevice;
    ctx.computeQueueFamily  = computeQF;
    ctx.computeQueue        = vkQueue;
    ctx.getInstanceProcAddr = (void*)pfnGetInstanceProcAddr;
    bool pass = true;
    // ---- §J.3.e.Y 4Y.6 Step 2 — coopmat hello-world ----
    // Validates GLSL → SPIR-V → driver pipeline for VK_KHR_cooperative_matrix
    // before we tackle the full im2col + Conv reformulation in Step 3.
    pass &= runCoopMatHelloSmoke(ctx);

    pass &= runConv2DGpuTest(ctx, m, "Conv_16", tolerance);  // s=2 ic=3  n=16  LeakyReLU
    pass &= runConv2DGpuTest(ctx, m, "Conv_18", tolerance);  // s=1 ic=16 n=16  LeakyReLU
    pass &= runConv2DGpuTest(ctx, m, "Conv_50", tolerance);  // s=2 ic=96 n=192 LeakyReLU

    // ---- §J.3.e.Y 4Y.6 Step 3 — Conv2D via cooperative_matrix GEMM ----
    // Conv_16 (K=27) doesn't satisfy K%16==0 → skipped silently.
    // Conv_18 (K=144, outHW=4096, n=16) and Conv_50 (K=864, outHW=1024,
    // n=192) both align — these exercise the small-channel and
    // large-channel branches of the Tensor Core path.  Tolerance
    // matches 4Y.5a runConv2DGpuTest (fp16 weight × fp32 input × fp32
    // accumulator — same numerics as the non-coopmat path).
    pass &= runConv2DCoopMatGpuTest(ctx, m, "Conv_16", tolerance);
    pass &= runConv2DCoopMatGpuTest(ctx, m, "Conv_18", tolerance);
    pass &= runConv2DCoopMatGpuTest(ctx, m, "Conv_50", tolerance);

    // ---- Phase 4b BinaryOp coverage: 3 broadcast modes × representative ops ----
    {
        // Synthesize NCHW = (1, 16, 8, 8) deterministic input.
        constexpr int C = 16, HW = 64;       // hw = 8*8
        constexpr int N = C * HW;            // 1024 elements
        std::vector<float> a(N), b_same(N), b_chan(C);
        uint32_t st = 0x42424242u;
        auto next = [&]() {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            return (float)(st & 0xFFFFFF) / (float)0xFFFFFF - 0.5f;
        };
        for (auto& v : a)      v = next();
        for (auto& v : b_same) v = next();
        for (auto& v : b_chan) v = next() + 0.6f;  // keep > 0 so DIV won't blow up

        // 1. same-shape ADD (residual skip)
        BinaryOpDesc d1{}; d1.opType = 0; d1.mode = 0;
        pass &= runBinaryOpGpuTest(ctx, d1, a, b_same, tolerance);
        // 2. channel-broadcast MUL × beta
        BinaryOpDesc d2{}; d2.opType = 2; d2.mode = 1;
        d2.channels = C; d2.hw = HW;
        pass &= runBinaryOpGpuTest(ctx, d2, a, b_chan, tolerance);
        // 3. scalar DIV (Div_146 pattern: x / 16.0)
        BinaryOpDesc d3{}; d3.opType = 3; d3.mode = 2; d3.scalarB = 16.0f;
        pass &= runBinaryOpGpuTest(ctx, d3, a, {}, tolerance);
        // 4. scalar RSUB (Sub_519 pattern: 1.0 - x)
        BinaryOpDesc d4{}; d4.opType = 7; d4.mode = 2; d4.scalarB = 1.0f;
        pass &= runBinaryOpGpuTest(ctx, d4, a, {}, tolerance);
    }

    // ---- Phase 4c Activation coverage: LeakyReLU 0.2 (40 layers) + Sigmoid (1) ----
    {
        constexpr int N = 1024;
        std::vector<float> a(N);
        uint32_t st = 0xCAFEBABEu;
        // Centered range [-3, +3] so we exercise both branches of ReLU
        // and a meaningful slice of Sigmoid's curve.
        for (auto& v : a) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            v = ((float)(st & 0xFFFFFF) / (float)0xFFFFFF - 0.5f) * 6.0f;
        }
        // 1. Pure ReLU (slope=0)
        ActivationDesc r1{}; r1.actType = 0; r1.slope = 0.0f;
        pass &= runActivationGpuTest(ctx, r1, a, tolerance);
        // 2. LeakyReLU 0.2 (the 40-layer case)
        ActivationDesc r2{}; r2.actType = 0; r2.slope = 0.2f;
        pass &= runActivationGpuTest(ctx, r2, a, tolerance);
        // 3. Sigmoid — fp32 transcendental, expect slightly looser tolerance
        ActivationDesc r3{}; r3.actType = 1;
        pass &= runActivationGpuTest(ctx, r3, a, 1e-6f);
    }

    // ---- Phase 4d shape-op coverage ----
    // Crop  — slice channels [2:5] from a (8, 4, 4) tensor (covers
    //         the largest distinct param sig in the audit: ic=8, slice
    //         contiguous channel range).
    pass &= runCropGpuTest(ctx, /*inC*/8, /*inH*/4, /*inW*/4,
                                /*cStart*/2, /*cEnd*/5);
    // Concat — concatenate (3,4,4) + (5,4,4) along channels.
    pass &= runConcatGpuTest(ctx, /*inA_C*/3, /*inB_C*/5,
                                  /*H*/4, /*W*/4);
    // PixelShuffle r=2 — (16, 4, 4) → (4, 8, 8).
    pass &= runPixelShuffleGpuTest(ctx, /*inC*/16, /*inH*/4, /*inW*/4, /*r*/2);
    // Interp bilinear — (4, 8, 8) → (4, 16, 16) and (4, 16, 16) → (4, 4, 4).
    pass &= runInterpBilinearGpuTest(ctx, /*c*/4, /*inH*/8,  /*inW*/8,
                                          /*outH*/16, /*outW*/16);
    pass &= runInterpBilinearGpuTest(ctx, /*c*/4, /*inH*/16, /*inW*/16,
                                          /*outH*/4,  /*outW*/4);
    // EltwiseSum — covers the 3 RIFE coeff variants [1.0, k] for k ∈ {4,8,16}.
    pass &= runEltwiseSumGpuTest(ctx, /*count*/512, /*c0*/1.0f, /*c1*/4.0f);
    pass &= runEltwiseSumGpuTest(ctx, /*count*/512, /*c0*/1.0f, /*c1*/8.0f);
    pass &= runEltwiseSumGpuTest(ctx, /*count*/512, /*c0*/1.0f, /*c1*/16.0f);

    // ---- Phase 4e Deconvolution coverage: smallest + largest weight ----
    pass &= runDeconv2DGpuTest(ctx, m, "ConvTranspose_22");   // n=4   ic=16
    pass &= runDeconv2DGpuTest(ctx, m, "ConvTranspose_84");   // n=52  ic=192

    // ---- Phase 4f rife.Warp coverage: 1 case (math is shape-agnostic) ----
    pass &= runRifeWarpGpuTest(ctx, /*channels*/8, /*H*/16, /*W*/16);

    // ---- Phase 4g.2 pipeline cache smoke ----
    pass &= runPipelineCacheSmoke(ctx);

    // ---- Phase 4g.3 buffer pool smoke ----
    pass &= runBlobBufferPoolSmoke(ctx, modelDir);

    // ---- Phase 4g.4 graph executor smoke (records + dispatches all
    //      389 layers as one command buffer; no value check yet) ----
    pass &= runGraphExecutorSmoke(ctx, modelDir);

    // ---- §J.3.e.X Final.1 — production API class smoke ----
    pass &= runProductionApiSmoke(ctx, modelDir);

    // ---- §J.3.e.X Final.3a — native vs ncnn latency benchmark ----
    // §J.3.e.Y 4Y.7 C.5 (v1.4.42) — bumped warmup 3→15, iterations 15→50 for
    // cleaner per-fwd statistics.  v1.4.42 C.2/C.3 testing showed bimodal
    // variance (fast-run med ~16.5 ms vs slow-run med ~20 ms) at warmup=3
    // because the first 3 hot iterations weren't enough to settle GPU
    // driver pipeline cache / power state.  At warmup=15 the cold-start
    // outliers fall out of the measurement window; iterations=50 gives
    // more samples for a robust median.  Cost: smoke now takes ~1 s longer
    // (~50 ms × 50 iter × 2 engines vs ~17 ms × 15 iter × 2), tolerable.
    pass &= runProductionApiBenchmark(ctx, modelDir, /*warmup*/15, /*iterations*/50);

    // ---- Phase 4g.1 shape inference smoke ----
    {
        InferInputs in{};
        in.in0 = { 3, 256, 256 };   // prev RGB at 256×256
        in.in1 = { 3, 256, 256 };   // curr RGB at 256×256
        in.in2 = { 1,   1,   1 };   // timestep scalar
        std::unordered_map<QString, BlobShape> blobShapes;
        if (!inferBlobShapes(m, in, blobShapes)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] Phase 4g.1: inferBlobShapes FAILED");
            pass = false;
        } else {
            // Sanity-check shapes we know from the audit:
            //   Conv_16 output: (16, 128, 128) — 1st conv stride=2
            //   Conv_18 output: (16, 128, 128) — stride=1
            //   Conv_50 output: (192, 32, 32)  — bigger channel
            //   ConvTranspose_22 output: (4, 256, 256) — 2× upsample
            auto check = [&](const char* layerName,
                             const char* outName,
                             BlobShape want) {
                auto it = blobShapes.find(outName);
                if (it == blobShapes.end()) {
                    std::fprintf(stderr,
                        "[VIPLE-RIFE-VK] 4g.1: blob '%s' for layer '%s' not found ✗\n",
                        outName, layerName);
                    pass = false;
                    return;
                }
                if (!(it->second == want)) {
                    std::fprintf(stderr,
                        "[VIPLE-RIFE-VK] 4g.1 anchor %s '%s' = (%d,%d,%d), want (%d,%d,%d) ✗\n",
                        layerName, outName,
                        it->second.c, it->second.h, it->second.w,
                        want.c, want.h, want.w);
                    pass = false;
                } else {
                    std::fprintf(stderr,
                        "[VIPLE-RIFE-VK] 4g.1 anchor %s '%s' = (%d,%d,%d) ✓\n",
                        layerName, outName,
                        it->second.c, it->second.h, it->second.w);
                }
            };
            // Look up the actual output blob name for each anchor layer:
            auto resolveOutput = [&](const char* layerName) -> QString {
                for (const auto& L : m.layers) {
                    if (L.name == layerName && !L.outputs.isEmpty()) return L.outputs[0];
                }
                return {};
            };
            QString c16Out  = resolveOutput("Conv_16");
            QString c18Out  = resolveOutput("Conv_18");
            QString ct22Out = resolveOutput("ConvTranspose_22");
            // Hand-checked anchors (RIFE pipeline is too branchy to
            // mentally trace beyond the first 2 conv + the matching
            // upsample; 485-count match below is the real correctness
            // signal):
            //   Conv_16 (s=2):           (3, 256, 256) → (16, 128, 128)
            //   Conv_18 (s=1):           (16, 128, 128) → (16, 128, 128)
            //   ConvTranspose_22 (s=2):  (16, 128, 128) → (4, 256, 256)
            check("Conv_16",          qUtf8Printable(c16Out),  { 16, 128, 128 });
            check("Conv_18",          qUtf8Printable(c18Out),  { 16, 128, 128 });
            check("ConvTranspose_22", qUtf8Printable(ct22Out), {  4, 256, 256 });
            std::fprintf(stderr,
                "[VIPLE-RIFE-VK] 4g.1: %zu blob shapes inferred (model claims %d) — %s\n",
                blobShapes.size(), m.blobCount, pass ? "PASS" : "FAIL");
            std::fflush(stderr);
        }
    }

    // ---- Cleanup ----
    ncnn::destroy_gpu_instance();
    teardown();

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] standalone GpuTest: %s",
                pass ? "PASS" : "FAIL");
    return pass;
}

#endif  // defined(_WIN32) — runConv2DGpuTestStandalone Linux gating end

// ============================================================================
// §J.3.e.X Final.1 — RifeNativeExecutor production API.
//
// Wraps the graph executor lifecycle:
//   initialize(): load model + infer shapes + build pipelines/buffers
//                 + descriptor pool + command pool.  Heavy work (~10s
//                 of ms; shader compile is the bottleneck).
//   runInference(): memcpy inputs into in0/in1/in2 blob buffers,
//                   record a fresh command buffer (descriptor sets
//                   allocated from a per-call reset of the pool),
//                   submit + fence wait, memcpy out0 back.
//   shutdown(): tear down everything.
//
// Notes vs runGraphExecutorSmoke:
//   - state lives across many runInference() calls (vs single-shot
//     test that allocates+frees on every call)
//   - descriptor pool is reset between frames (no per-set destroy)
//   - command pool is reset between frames (free of all cmd buffers)
//   - no ncnn dependency in the run path (only Vulkan)
//
// Future Final.2/3/4 work will (a) plumb a VkPipelineCache for cold-
// start, (b) wire this into VkFrucRenderer in place of the ncnn FRUC
// path, (c) drop the ncnn DLL from build deps once Final.3 ships
// without regression.
// ============================================================================

struct RifeNativeExecutor::Impl {
    InitOptions opts;
    Model       model;
    std::unordered_map<QString, BlobShape> shapes;
    ExecState   state;
    bool        initialized = false;

    // Cached PFNs needed at runtime that aren't in ExecState already.
    PFN_vkResetDescriptorPool       pfnResetDP   = nullptr;
    PFN_vkResetCommandPool          pfnResetCP   = nullptr;
    PFN_vkBeginCommandBuffer        pfnBegin     = nullptr;
    PFN_vkEndCommandBuffer          pfnEnd       = nullptr;
    PFN_vkQueueSubmit               pfnSubmit    = nullptr;
    PFN_vkCreateFence               pfnCreateFc  = nullptr;
    PFN_vkDestroyFence              pfnDestroyFc = nullptr;
    PFN_vkWaitForFences             pfnWaitFc    = nullptr;
    PFN_vkResetFences               pfnResetFc   = nullptr;
    PFN_vkCreateDescriptorPool      pfnCreateDP  = nullptr;
    PFN_vkDestroyDescriptorPool     pfnDestroyDP = nullptr;
    VkFence                         fence        = VK_NULL_HANDLE;
    BlobShape                       outShape{};
    RifeNativeExecutor::LastTiming  lastTiming{};

    // §J.3.e.X Path β.2 — per-frame-slot descriptor pools.  Empty when
    // numFrameSlots <= 1 (synchronous runInference path uses state.descPool
    // exclusively).  When > 1, runInferenceGpu(slotIdx) swaps state.descPool
    // to slotDescPools[slotIdx % size()]; beginFrame(slotIdx) resets it once
    // per frame (caller's fence wait guarantees safety of the reset).
    // state.descPool stays as the original
    // synchronous pool (kept for runInference compatibility — never freed
    // mid-flight by the GPU path).
    std::vector<VkDescriptorPool>   slotDescPools;
};

RifeNativeExecutor::RifeNativeExecutor() : m_impl(new Impl) {}
RifeNativeExecutor::~RifeNativeExecutor() { shutdown(); delete m_impl; }
bool RifeNativeExecutor::initialized() const { return m_impl && m_impl->initialized; }
BlobShape RifeNativeExecutor::outputShape() const {
    return m_impl ? m_impl->outShape : BlobShape{};
}

bool RifeNativeExecutor::initialize(const InitOptions& opts) {
    if (!m_impl) return false;
    if (m_impl->initialized) shutdown();
    m_impl->opts = opts;

    if (!parseParam(opts.modelDir + "/flownet.param", m_impl->model)
        || !loadWeights(opts.modelDir + "/flownet.bin", m_impl->model)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] RifeNativeExecutor: model load failed");
        return false;
    }

    InferInputs in{};
    in.in0 = opts.in0Shape;
    in.in1 = opts.in1Shape;
    in.in2 = opts.in2Shape;
    if (!inferBlobShapes(m_impl->model, in, m_impl->shapes)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] RifeNativeExecutor: shape inference failed");
        return false;
    }

    // §J.3.e.Y 4Y.7 C.1 — fold Conv→Mul(per-channel beta) into Conv
    // shader epilogue.  Mutates model.layers in-place: marks fused
    // BinOp layers isFusedAway, sets Conv layers' fuseMulBetaBlob /
    // fuseMulOverrideOutput.  No-op when VIPLE_RIFE_VK_COOPMAT=1.
    analyzeFuseableConvBinOps(m_impl->model, m_impl->shapes);

    // §J.3.e.Y 4Y.7 C.5 (v1.4.49) — Conv → BinOp(Add residual) → Activation
    // triple fusion.  Runs AFTER C.1 (extends Conv epilogue), BEFORE C.2
    // (so the BinOp(Add) that C.5 absorbs is unavailable to C.2's
    // BinOp→Act fusion).  RIFE-v4-lite ResBlock tail is the primary
    // target — ~40 BinOp(Add)+ReLU pairs removed from dispatch chain.
    analyzeFuseableConvAddAct(m_impl->model);

    // §J.3.e.Y 4Y.7 C.2 (v1.4.42) — fold BinaryOp→Activation pairs (e.g.
    // ResBlock residual-sum + ReLU) into BinaryOp shader epilogue.  Must
    // run AFTER C.1 / C.5 because those already mark BinOps that are
    // themselves fused-away; we skip those to avoid wrong chained-fusion
    // semantics.
    analyzeFuseableBinOpAct(m_impl->model);

    // §J.3.e.X Final.2 — load VkPipelineCache bytes from disk if available.
    std::vector<uint8_t> initialCacheBytes;
    if (!opts.pipelineCachePath.isEmpty()) {
        QFile cacheFile(opts.pipelineCachePath);
        if (cacheFile.open(QIODevice::ReadOnly)) {
            QByteArray data = cacheFile.readAll();
            initialCacheBytes.assign((const uint8_t*)data.constData(),
                                     (const uint8_t*)data.constData() + data.size());
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] RifeNativeExecutor: loaded %zu bytes pipeline cache from %s",
                        initialCacheBytes.size(),
                        qUtf8Printable(opts.pipelineCachePath));
        }
    }

    if (!buildExecState(opts.ctx, m_impl->model, m_impl->shapes, m_impl->state,
                        initialCacheBytes.empty() ? nullptr : &initialCacheBytes)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "[VIPLE-RIFE-VK] RifeNativeExecutor: buildExecState failed");
        return false;
    }

    // §J.3.e.Y 4Y.7 C.3 (v1.4.42) — Split elision via blob aliasing.  Runs
    // AFTER buildExecState so the blob storage is already allocated (a
    // small slack — aliased Split-output blobs sit unused, ~5-10 MB
    // GPU memory waste).  findBlob() consults state.blobAlias.
    analyzeFuseableSplits(m_impl->model, m_impl->state.blobAlias);

    // §J.3.e.Y 4Y.7 C.6 (v1.4.52) — Crop elision for channel-slice-from-zero
    // cases.  Runs AFTER C.3 (so blobAlias map already has Split aliases —
    // re-uses same plumbing).  RIFE-v4-lite: 27 of 45 Crops are start=0
    // and pass safety checks.
    analyzeFuseableCrops(m_impl->model, m_impl->state.blobAlias);

    // §J.3.e.Y 4Y.7 (v1.4.53) — diagnostic: dispatch-count breakdown by
    // OpKind after ALL fusion analysis passes (C.1 / C.5 / C.2 / C.3 / C.6).
    // Lets future optimization work see at-a-glance which shader is the
    // remaining bottleneck.  Logged once per executor init.
    {
        std::unordered_map<OpKind, int> dispatchCount;
        int totalDispatches = 0;
        for (const Layer& L : m_impl->model.layers) {
            if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
            if (L.isFusedAway) continue;
            dispatchCount[L.kind] += 1;
            totalDispatches += 1;
        }
        // Print sorted-by-count descending (most-dispatched first).
        std::vector<std::pair<OpKind, int>> sorted(dispatchCount.begin(), dispatchCount.end());
        std::sort(sorted.begin(), sorted.end(),
                  [](const auto& a, const auto& b) { return a.second > b.second; });
        QString summary;
        for (size_t i = 0; i < sorted.size() && i < 12; ++i) {
            if (!summary.isEmpty()) summary += ", ";
            summary += QString::asprintf("%s=%d", opKindName(sorted[i].first), sorted[i].second);
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] post-fusion dispatch count: %d total (%s)",
                    totalDispatches, qUtf8Printable(summary));
    }

    auto pfnGetInstancePA = (PFN_vkGetInstanceProcAddr)opts.ctx.getInstanceProcAddr;
    auto pfnGetDevPa = (PFN_vkGetDeviceProcAddr)pfnGetInstancePA(
        (VkInstance)opts.ctx.instance, "vkGetDeviceProcAddr");
    auto getDev = [&](const char* n) -> PFN_vkVoidFunction {
        return pfnGetDevPa(m_impl->state.device, n);
    };
    m_impl->pfnResetDP   = (PFN_vkResetDescriptorPool)getDev("vkResetDescriptorPool");
    m_impl->pfnResetCP   = (PFN_vkResetCommandPool)getDev("vkResetCommandPool");
    m_impl->pfnBegin     = (PFN_vkBeginCommandBuffer)getDev("vkBeginCommandBuffer");
    m_impl->pfnEnd       = (PFN_vkEndCommandBuffer)getDev("vkEndCommandBuffer");
    m_impl->pfnSubmit    = (PFN_vkQueueSubmit)pfnGetInstancePA(
        (VkInstance)opts.ctx.instance, "vkQueueSubmit");
    m_impl->pfnCreateFc  = (PFN_vkCreateFence)getDev("vkCreateFence");
    m_impl->pfnDestroyFc = (PFN_vkDestroyFence)getDev("vkDestroyFence");
    m_impl->pfnWaitFc    = (PFN_vkWaitForFences)getDev("vkWaitForFences");
    m_impl->pfnResetFc   = (PFN_vkResetFences)getDev("vkResetFences");
    m_impl->pfnCreateDP  = (PFN_vkCreateDescriptorPool)getDev("vkCreateDescriptorPool");
    m_impl->pfnDestroyDP = (PFN_vkDestroyDescriptorPool)getDev("vkDestroyDescriptorPool");
    if (!m_impl->pfnResetDP || !m_impl->pfnResetCP
        || !m_impl->pfnBegin || !m_impl->pfnEnd  || !m_impl->pfnSubmit
        || !m_impl->pfnCreateFc || !m_impl->pfnDestroyFc
        || !m_impl->pfnWaitFc || !m_impl->pfnResetFc
        || !m_impl->pfnCreateDP || !m_impl->pfnDestroyDP) {
        shutdown();
        return false;
    }

    // §J.3.e.X Path β.2 — when numFrameSlots > 1, allocate one
    // descPool per slot.  Pool size matches buildExecState's: 1000 maxSets
    // / 4000 storage descriptors — plenty for the 389 dispatches RIFE
    // emits per frame.
    if (opts.numFrameSlots > 1) {
        m_impl->slotDescPools.assign((size_t)opts.numFrameSlots, VK_NULL_HANDLE);
        for (int s = 0; s < opts.numFrameSlots; ++s) {
            VkDescriptorPoolSize sz = {};
            sz.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            sz.descriptorCount = 4 * 1000;
            VkDescriptorPoolCreateInfo dpCi = {};
            dpCi.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            dpCi.maxSets = 1000;
            dpCi.poolSizeCount = 1;
            dpCi.pPoolSizes = &sz;
            if (m_impl->pfnCreateDP(m_impl->state.device, &dpCi, nullptr,
                                     &m_impl->slotDescPools[s]) != VK_SUCCESS) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] init: failed to allocate slot descPool %d/%d",
                    s, opts.numFrameSlots);
                shutdown();
                return false;
            }
        }
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] β.2 per-slot descPools ready (%d slots × 1000 sets each)",
            opts.numFrameSlots);
    }

    VkFenceCreateInfo fci = {};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (m_impl->pfnCreateFc(m_impl->state.device, &fci, nullptr, &m_impl->fence) != VK_SUCCESS) {
        shutdown();
        return false;
    }

    auto outIt = m_impl->shapes.find("out0");
    if (outIt == m_impl->shapes.end()) {
        shutdown();
        return false;
    }
    m_impl->outShape = outIt->second;
    m_impl->initialized = true;
    return true;
}

void RifeNativeExecutor::shutdown() {
    if (!m_impl) return;

    // §J.3.e.X Final.2 — persist VkPipelineCache bytes to disk.  The
    // accumulated cache may include new entries added since init (e.g.
    // if the driver chose different optimisations after the first
    // dispatch), so we save on shutdown rather than init.
    if (m_impl->initialized
        && !m_impl->opts.pipelineCachePath.isEmpty()
        && m_impl->state.pipelines.vkCache != VK_NULL_HANDLE
        && m_impl->state.pipelines.pfnGetVkCacheData != nullptr)
    {
        size_t cacheSize = 0;
        m_impl->state.pipelines.pfnGetVkCacheData(
            m_impl->state.device, m_impl->state.pipelines.vkCache,
            &cacheSize, nullptr);
        if (cacheSize > 0) {
            std::vector<uint8_t> bytes(cacheSize);
            if (m_impl->state.pipelines.pfnGetVkCacheData(
                    m_impl->state.device, m_impl->state.pipelines.vkCache,
                    &cacheSize, bytes.data()) == VK_SUCCESS) {
                QFile cacheFile(m_impl->opts.pipelineCachePath);
                if (cacheFile.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
                    cacheFile.write((const char*)bytes.data(), (qint64)cacheSize);
                    cacheFile.close();
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                                "[VIPLE-RIFE-VK] RifeNativeExecutor: wrote %zu bytes pipeline cache to %s",
                                cacheSize,
                                qUtf8Printable(m_impl->opts.pipelineCachePath));
                }
            }
        }
    }

    if (m_impl->fence != VK_NULL_HANDLE && m_impl->pfnDestroyFc) {
        m_impl->pfnDestroyFc(m_impl->state.device, m_impl->fence, nullptr);
        m_impl->fence = VK_NULL_HANDLE;
    }
    // §J.3.e.X Path β.2 — release per-slot descPools (created lazily when
    // numFrameSlots > 1; vector is empty for synchronous-only setups).
    if (m_impl->pfnDestroyDP) {
        for (VkDescriptorPool& p : m_impl->slotDescPools) {
            if (p != VK_NULL_HANDLE) {
                m_impl->pfnDestroyDP(m_impl->state.device, p, nullptr);
                p = VK_NULL_HANDLE;
            }
        }
    }
    m_impl->slotDescPools.clear();
    destroyExecState(m_impl->state);
    m_impl->shapes.clear();
    m_impl->model = {};
    m_impl->initialized = false;
}

bool RifeNativeExecutor::runInference(const float* in0Data,
                                      const float* in1Data,
                                      float        timestep,
                                      float*       out0Data)
{
    if (!m_impl || !m_impl->initialized) return false;
    if (!in0Data || !in1Data || !out0Data) return false;
    // §REVIEW-1103：fp16 blob（VIPLE_RIFE_VK_FP16）只有 runInferenceGpuFlow 做了 fp32↔fp16 邊界轉換，
    // 這條路徑直接按位元組複製會把張量弄壞；明確拒絕，讓呼叫端走原本的失敗處理。
    if (isFp16BlobEnabled()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] %s does not support fp16 blobs (VIPLE_RIFE_VK_FP16); refusing", "runInference");
        }
        return false;
    }

    using clk = std::chrono::high_resolution_clock;
    auto ms = [](clk::duration d) {
        return std::chrono::duration<double, std::milli>(d).count();
    };
    auto t0 = clk::now();

    auto seed = [&](const QString& name, const float* src, size_t count) {
        auto it = m_impl->state.buffers.blobs.find(name);
        if (it == m_impl->state.buffers.blobs.end()) return;
        size_t bytes = std::min(it->second.size, count * sizeof(float));
        std::memcpy(it->second.mapped, src, bytes);
    };
    seed("in0", in0Data,
         (size_t)m_impl->opts.in0Shape.c * m_impl->opts.in0Shape.h * m_impl->opts.in0Shape.w);
    seed("in1", in1Data,
         (size_t)m_impl->opts.in1Shape.c * m_impl->opts.in1Shape.h * m_impl->opts.in1Shape.w);
    seed("in2", &timestep, 1);
    auto tSeed = clk::now();

    // Reset descriptor + command pools so we can rebuild this frame's
    // dispatch sequence cleanly.
    m_impl->pfnResetDP(m_impl->state.device, m_impl->state.descPool, 0);
    m_impl->pfnResetCP(m_impl->state.device, m_impl->state.cmdPool, 0);

    VkCommandBufferBeginInfo cbbi = {};
    cbbi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (m_impl->pfnBegin(m_impl->state.cmd, &cbbi) != VK_SUCCESS) return false;

    for (const Layer& L : m_impl->model.layers) {
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        // §J.3.e.Y 4Y.7 C.4 — skip the per-layer compute barrier when the
        // layer is fused-away (C.1 BinOp / C.2 Activation / C.3 Split) —
        // those don't write anything new to a blob, so the next real
        // dispatch's WRITE→READ barrier is redundant.  Eliminates ~136
        // unnecessary vkCmdPipelineBarrier calls per inference (40 + 40 +
        // 56 from C.1 / C.2 / C.3 in RIFE-v4-lite).
        if (L.isFusedAway) continue;
        if (!dispatchLayer(m_impl->state, L)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "[VIPLE-RIFE-VK] runInference: dispatch FAILED at '%s' (%s)",
                         qUtf8Printable(L.name), opKindName(L.kind));
            m_impl->pfnEnd(m_impl->state.cmd);
            return false;
        }
        emitComputeBarrier(m_impl->state);
    }
    // §J.3.e.Y 4Y.1b — copy out0 from BAR-resident blob to host-cached
    // staging buffer so the post-fence CPU read hits cacheable memory.
    if (m_impl->state.buffers.outReadback.buf != VK_NULL_HANDLE) {
        auto outIt = m_impl->state.buffers.blobs.find("out0");
        if (outIt != m_impl->state.buffers.blobs.end()) {
            VkBufferCopy region = {};
            region.srcOffset = 0;
            region.dstOffset = 0;
            region.size = outIt->second.size;
            m_impl->state.pfnCopyBuf(m_impl->state.cmd,
                                     outIt->second.buf,
                                     m_impl->state.buffers.outReadback.buf,
                                     1, &region);
        }
    }
    m_impl->pfnEnd(m_impl->state.cmd);
    auto tRecord = clk::now();

    m_impl->pfnResetFc(m_impl->state.device, 1, &m_impl->fence);
    VkSubmitInfo si = {};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &m_impl->state.cmd;
    if (m_impl->pfnSubmit(m_impl->state.queue, 1, &si, m_impl->fence) != VK_SUCCESS) return false;
    m_impl->pfnWaitFc(m_impl->state.device, 1, &m_impl->fence, VK_TRUE, UINT64_MAX);
    auto tWait = clk::now();

    size_t outBytes = (size_t)m_impl->outShape.c * m_impl->outShape.h
                                                  * m_impl->outShape.w * sizeof(float);
    // §J.3.e.Y 4Y.1b — read from host-cached staging when available
    // (~25 GB/s cache), fall through to BAR-resident blob when the
    // staging alloc was unavailable on this platform.
    const GpuBuffer* readSrc = nullptr;
    if (m_impl->state.buffers.outReadback.mapped != nullptr) {
        readSrc = &m_impl->state.buffers.outReadback;
    } else {
        auto outIt = m_impl->state.buffers.blobs.find("out0");
        if (outIt == m_impl->state.buffers.blobs.end()) return false;
        readSrc = &outIt->second;
    }
    std::memcpy(out0Data, readSrc->mapped, std::min(outBytes, readSrc->size));
    auto tEnd = clk::now();

    m_impl->lastTiming.seedMs     = ms(tSeed   - t0);
    m_impl->lastTiming.recordMs   = ms(tRecord - tSeed);
    m_impl->lastTiming.gpuWaitMs  = ms(tWait   - tRecord);
    m_impl->lastTiming.readbackMs = ms(tEnd    - tWait);
    return true;
}

// §REVIEW-1213 H28：in2（timestep）原本在「錄製時」用 host 指標 memcpy 寫進 mapped 記憶體。TRIPLE 在同一個
// cmd buffer 錄兩次推論（t=1/3、t=2/3），第二次 memcpy 在送出前就蓋掉第一次，兩張補幀都用 2/3；
// 上一幀還在 GPU 上讀 in2 時被 host 改也沒有同步。改用 vkCmdUpdateBuffer 錄進 cmd buffer，寫入與讀取
// 都照命令順序。呼叫端隨後的 barrier 要把 in2 的來源設成 TRANSFER_WRITE／TRANSFER stage（回傳 true 時）。
static bool recordIn2Timestep(ExecState& st, VkCommandBuffer cmd, const GpuBuffer& in2,
                              float timestep, bool fp16Mode)
{
    uint32_t word = 0;
    if (fp16Mode) {
        // 模型只用 in2[0]；補到 4 bytes（vkCmdUpdateBuffer 的 dataSize 要 4 的倍數），兩半都填同一個值
        const uint16_t ts16 = fp32ToFp16(timestep);
        word = (uint32_t)ts16 | ((uint32_t)ts16 << 16);
    } else {
        std::memcpy(&word, &timestep, sizeof(word));
    }
    // §REVIEW-1213 H28 診斷：只在前 12 次推論印出錄進 cmd buffer 的 timestep（TRIPLE 應該 1/3、2/3 交替，
    // DUAL 是 0.5），確認兩張補幀不再共用同一個值。
    {
        static std::atomic<int> s_tsLogCount{0};
        const int n = s_tsLogCount.fetch_add(1, std::memory_order_relaxed);
        if (n < 12) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-TS] call=%d t=%.4f fp16=%d word=0x%08x via=%s",
                        n, (double)timestep, fp16Mode ? 1 : 0, (unsigned)word,
                        (st.pfnUpdateBuf && in2.buf != VK_NULL_HANDLE && in2.size >= sizeof(word))
                            ? "cmdUpdateBuffer" : "hostWrite");
        }
    }
    if (st.pfnUpdateBuf && in2.buf != VK_NULL_HANDLE && in2.size >= sizeof(word)) {
        // 先前（同一 cmd buffer 的上一次推論、或之前的提交）還在讀 in2 的 compute shader 必須先跑完
        // 再覆寫（WAR，只需要執行相依）。
        st.pfnBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 0, nullptr, 0, nullptr);
        st.pfnUpdateBuf(cmd, in2.buf, 0, sizeof(word), &word);
        return true;
    }
    // 退路（理論上走不到）：維持舊的 host 寫入
    if (in2.mapped) {
        if (fp16Mode) {
            const uint16_t ts16 = (uint16_t)(word & 0xFFFFu);
            std::memcpy(in2.mapped, &ts16, sizeof(ts16));
        } else {
            std::memcpy(in2.mapped, &timestep, sizeof(float));
        }
    } else {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] in2 blob not writable — timestep update skipped (stale t)");
    }
    return false;
}

// §RIFE-FRAME：一幀只重設一次，理由見標頭
bool RifeNativeExecutor::beginFrame(uint32_t slotIdx)
{
    if (!m_impl || !m_impl->initialized) return false;
    if (m_impl->slotDescPools.empty()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] beginFrame requires InitOptions::numFrameSlots>1");
        return false;
    }
    const uint32_t slot = slotIdx % (uint32_t)m_impl->slotDescPools.size();
    m_impl->pfnResetDP(m_impl->state.device, m_impl->slotDescPools[slot], 0);
    return true;
}

// §J.3.e.X Path β.2 — GPU-resident inference: record dispatches into
// caller's cmd buffer instead of running our own submit/fence-wait cycle.
// Used by VkFrucRenderer::runRifeNativeStage to fold RIFE inference into
// the FRUC compute chain's existing single-submit cadence.
bool RifeNativeExecutor::runInferenceGpu(void* cmdRaw,
                                         uint32_t slotIdx,
                                         void* in0BufRaw,
                                         void* in1BufRaw,
                                         float timestep,
                                         void* out0BufRaw)
{
    if (!m_impl || !m_impl->initialized) return false;
    // §REVIEW-1103：fp16 blob（VIPLE_RIFE_VK_FP16）只有 runInferenceGpuFlow 做了 fp32↔fp16 邊界轉換，
    // 這條路徑直接按位元組複製會把張量弄壞；明確拒絕，讓呼叫端走原本的失敗處理。
    if (isFp16BlobEnabled()) {
        static bool warned = false;
        if (!warned) {
            warned = true;
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "[VIPLE-RIFE-VK] %s does not support fp16 blobs (VIPLE_RIFE_VK_FP16); refusing", "runInferenceGpu");
        }
        return false;
    }
    auto cmd     = (VkCommandBuffer)cmdRaw;
    auto in0Buf  = (VkBuffer)in0BufRaw;
    auto in1Buf  = (VkBuffer)in1BufRaw;
    auto out0Buf = (VkBuffer)out0BufRaw;
    if (cmd == VK_NULL_HANDLE
        || in0Buf  == VK_NULL_HANDLE
        || in1Buf  == VK_NULL_HANDLE
        || out0Buf == VK_NULL_HANDLE) {
        return false;
    }
    if (m_impl->slotDescPools.empty()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] runInferenceGpu requires InitOptions::numFrameSlots>1");
        return false;
    }
    const uint32_t slot = slotIdx % (uint32_t)m_impl->slotDescPools.size();

    auto& st = m_impl->state;

    // β.2 per-slot descPool: swap state.descPool to this slot's pool.
    // Other slots' pools are untouched, so cmd buffers for those slots stay
    // valid.  §RIFE-FRAME：這裡不重設 pool，由呼叫端每幀用 beginFrame() 重設一次（同一個 cmd 可能推論兩次）。
    VkDescriptorPool savedDescPool = st.descPool;
    st.descPool = m_impl->slotDescPools[slot];

    auto in0It = st.buffers.blobs.find(QStringLiteral("in0"));
    auto in1It = st.buffers.blobs.find(QStringLiteral("in1"));
    auto in2It = st.buffers.blobs.find(QStringLiteral("in2"));
    auto outIt = st.buffers.blobs.find(QStringLiteral("out0"));
    if (in0It == st.buffers.blobs.end() || in1It == st.buffers.blobs.end()
        || in2It == st.buffers.blobs.end() || outIt == st.buffers.blobs.end()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] runInferenceGpu: in0/in1/in2/out0 blob missing");
        st.descPool = savedDescPool;
        return false;
    }

    // Swap caller's cmd buffer in temporarily so dispatchLayer records into
    // it.  Restored before return.
    VkCommandBuffer savedCmd = st.cmd;
    st.cmd = cmd;

    // Stage in0/in1 from caller's buffers into RIFE's blob buffers.  These
    // are DEVICE_LOCAL so we use vkCmdCopyBuffer rather than CPU memcpy.
    // Caller is responsible for placing in0/in1 in TRANSFER_SRC before
    // calling (we add the TRANSFER_SRC barrier ourselves on out0Buf below).
    {
        VkBufferCopy r0 = {}; r0.size = in0It->second.size;
        VkBufferCopy r1 = {}; r1.size = in1It->second.size;
        st.pfnCopyBuf(cmd, in0Buf, in0It->second.buf, 1, &r0);
        st.pfnCopyBuf(cmd, in1Buf, in1It->second.buf, 1, &r1);
    }

    // in2 is a single fp32 — write via mapped pointer (DEVICE_LOCAL with
    // BAR-resident host pointer is the executor's standard config).  HOST
    // write needs a HOST→COMPUTE_SHADER barrier visible to in2's storage
    // buffer load.
    // §REVIEW-1213 H28：改由 cmd buffer 寫入（見 recordIn2Timestep）
    const bool in2ViaTransfer = recordIn2Timestep(st, cmd, in2It->second, timestep, /*fp16Mode*/false);

    // Barrier to make TRANSFER_WRITE on in0/in1 + HOST_WRITE on in2 visible
    // to first compute dispatch.
    {
        VkBufferMemoryBarrier bmb[3] = {};
        for (int i = 0; i < 3; ++i) {
            bmb[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bmb[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb[i].size = VK_WHOLE_SIZE;
            bmb[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        }
        bmb[0].buffer        = in0It->second.buf;
        bmb[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bmb[1].buffer        = in1It->second.buf;
        bmb[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        bmb[2].buffer        = in2It->second.buf;
        bmb[2].srcAccessMask = in2ViaTransfer ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_HOST_WRITE_BIT;
        st.pfnBarrier(cmd,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 3, bmb, 0, nullptr);
    }

    // Run all 389 layers' dispatches.  emitComputeBarrier inserts the
    // necessary read-after-write fence between consecutive dispatches.
    bool dispatchOk = true;
    for (const Layer& L : m_impl->model.layers) {
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        if (L.isFusedAway) continue;  // §J.3.e.Y 4Y.7 C.4 — skip redundant barrier too
        if (!dispatchLayer(st, L)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] runInferenceGpu: dispatch FAILED at '%s' (%s)",
                qUtf8Printable(L.name), opKindName(L.kind));
            dispatchOk = false;
            break;
        }
        emitComputeBarrier(st);
    }

    if (dispatchOk) {
        // Barrier out0 blob SHADER_WRITE → TRANSFER_READ then copy into
        // caller's out0Buf.  Caller is responsible for any further barrier
        // (e.g. TRANSFER_WRITE → SHADER_READ for downstream display).
        VkBufferMemoryBarrier obar = {};
        obar.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        obar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        obar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        obar.size = VK_WHOLE_SIZE;
        obar.buffer        = outIt->second.buf;
        obar.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
        obar.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        st.pfnBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &obar, 0, nullptr);

        VkBufferCopy outRegion = {};
        outRegion.size = outIt->second.size;
        st.pfnCopyBuf(cmd, outIt->second.buf, out0Buf, 1, &outRegion);
    }

    st.cmd      = savedCmd;
    st.descPool = savedDescPool;
    return dispatchOk;
}

// §J.3.e.X Path β.5 — flow + mask extraction variant.  Identical to
// runInferenceGpu in its dispatch sequence (run all 389 layers), differs
// only in what gets copied to caller buffers at the end:
//   • tensor "714" → flowOutBuf  (4ch fp32 = flow_prev_xy + flow_curr_xy)
//   • tensor "727" → maskOutBuf  (1ch fp32 = blend mask, post-Sigmoid)
// Caller does its own warp+blend at native source res using these.
bool RifeNativeExecutor::runInferenceGpuFlow(void* cmdRaw,
                                              uint32_t slotIdx,
                                              void* in0BufRaw,
                                              void* in1BufRaw,
                                              float timestep,
                                              void* flowOutBufRaw,
                                              void* maskOutBufRaw)
{
    if (!m_impl || !m_impl->initialized) return false;
    auto cmd        = (VkCommandBuffer)cmdRaw;
    auto in0Buf     = (VkBuffer)in0BufRaw;
    auto in1Buf     = (VkBuffer)in1BufRaw;
    auto flowOutBuf = (VkBuffer)flowOutBufRaw;
    auto maskOutBuf = (VkBuffer)maskOutBufRaw;
    if (cmd == VK_NULL_HANDLE
        || in0Buf  == VK_NULL_HANDLE
        || in1Buf  == VK_NULL_HANDLE
        || flowOutBuf == VK_NULL_HANDLE
        || maskOutBuf == VK_NULL_HANDLE) {
        return false;
    }
    if (m_impl->slotDescPools.empty()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] runInferenceGpuFlow requires InitOptions::numFrameSlots>1");
        return false;
    }
    const uint32_t slot = slotIdx % (uint32_t)m_impl->slotDescPools.size();
    auto& st = m_impl->state;

    // §RIFE-FRAME：這裡不重設 pool。TRIPLE 在同一個 cmd、同一個 slot 連呼叫兩次，重設會讓第一次已綁定的 set 失效；
    // 由呼叫端每幀用 beginFrame() 重設一次。
    VkDescriptorPool savedDescPool = st.descPool;
    st.descPool = m_impl->slotDescPools[slot];

    // Find blob buffers we need.  in0/in1/in2 for input seeding;
    // tensor "714" for flow, "727" for mask, on the way out.
    auto in0It    = st.buffers.blobs.find(QStringLiteral("in0"));
    auto in1It    = st.buffers.blobs.find(QStringLiteral("in1"));
    auto in2It    = st.buffers.blobs.find(QStringLiteral("in2"));
    auto flowIt   = st.buffers.blobs.find(QStringLiteral("714"));
    auto maskIt   = st.buffers.blobs.find(QStringLiteral("727"));
    if (in0It == st.buffers.blobs.end() || in1It == st.buffers.blobs.end()
        || in2It == st.buffers.blobs.end() || flowIt == st.buffers.blobs.end()
        || maskIt == st.buffers.blobs.end()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
            "[VIPLE-RIFE-VK] runInferenceGpuFlow: in0/in1/in2/714/727 blob missing "
            "(model schema mismatch — RIFE-v4.25-lite expected)");
        st.descPool = savedDescPool;
        return false;
    }

    VkCommandBuffer savedCmd = st.cmd;
    st.cmd = cmd;

    // §J.3.e.Y 5Y v1.4.61 — fp16 mode replaces external→internal byte copy
    // with a compute dispatch that casts fp32→fp16.  Element count comes
    // from external buffer size (caller-allocated as fp32, 4 B/elem); the
    // internal blob (in0It->second.buf) is fp16-allocated (2 B/elem) at
    // half the byte size but same element count.  Dispatch local size 64.
    const bool fp16Mode = isFp16BlobEnabled();
    if (fp16Mode) {
        // §REVIEW-1215 R064：fp16 分支以 compute shader 讀外部 in0Buf/in1Buf，
        // 呼叫端只把它們轉成 TRANSFER_READ（COMPUTE→TRANSFER 的 barrier），沒有
        // 涵蓋 SHADER_READ；這裡補上對 COMPUTE_SHADER 讀取的 visibility barrier。
        {
            VkBufferMemoryBarrier inBar[2] = {};
            for (int i = 0; i < 2; ++i) {
                inBar[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                inBar[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                inBar[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                inBar[i].size = VK_WHOLE_SIZE;
                inBar[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
                inBar[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            }
            inBar[0].buffer = in0Buf;
            inBar[1].buffer = in1Buf;
            st.pfnBarrier(cmd,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                0, 0, nullptr, 2, inBar, 0, nullptr);
        }
        // Element count = internal blob fp16 size / 2 B = external fp32 size / 4 B.
        const uint32_t elemCountIn0 =
            (uint32_t)(in0It->second.size / sizeof(uint16_t));
        const uint32_t elemCountIn1 =
            (uint32_t)(in1It->second.size / sizeof(uint16_t));
        struct PCFp16Cast { uint32_t count; } pc0 = { elemCountIn0 };
        struct PCFp16Cast pc1 = { elemCountIn1 };
        VkBuffer bufs0[2] = { in0Buf, in0It->second.buf };
        VkBuffer bufs1[2] = { in1Buf, in1It->second.buf };
        if (!bindDispatch(st, ShaderKind::Fp32ToFp16Copy, bufs0, 2,
                           &pc0, sizeof(pc0), (elemCountIn0 + 63) / 64, 1, 1)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] runInferenceGpuFlow: Fp32ToFp16Copy in0 dispatch failed");
            st.cmd = savedCmd; st.descPool = savedDescPool;
            return false;
        }
        if (!bindDispatch(st, ShaderKind::Fp32ToFp16Copy, bufs1, 2,
                           &pc1, sizeof(pc1), (elemCountIn1 + 63) / 64, 1, 1)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] runInferenceGpuFlow: Fp32ToFp16Copy in1 dispatch failed");
            st.cmd = savedCmd; st.descPool = savedDescPool;
            return false;
        }
    } else {
        // fp32 path — straight byte copy as v1.4.60.
        VkBufferCopy r0 = {}; r0.size = in0It->second.size;
        VkBufferCopy r1 = {}; r1.size = in1It->second.size;
        st.pfnCopyBuf(cmd, in0Buf, in0It->second.buf, 1, &r0);
        st.pfnCopyBuf(cmd, in1Buf, in1It->second.buf, 1, &r1);
    }
    // in2 timestep via mapped HOST_COHERENT pointer.  fp16 mode: write 2 B
    // fp16 (only first element matters — model uses in2[0] as scalar broadcast).
    // §REVIEW-1213 H28：改由 cmd buffer 寫入（TRIPLE 同一 cmd 錄兩次推論，host 寫入會被第二次蓋掉）
    const bool in2ViaTransfer = recordIn2Timestep(st, cmd, in2It->second, timestep, fp16Mode);
    // Writes → COMPUTE_SHADER reads barrier.  fp16 mode src stage =
    // COMPUTE_SHADER (Fp32ToFp16Copy dispatch wrote in0/in1) + HOST (in2);
    // fp32 mode src stage = TRANSFER (vkCmdCopyBuffer) + HOST.
    {
        VkBufferMemoryBarrier bmb[3] = {};
        for (int i = 0; i < 3; ++i) {
            bmb[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            bmb[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            bmb[i].size = VK_WHOLE_SIZE;
            bmb[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        }
        const VkAccessFlags inSrcMask = fp16Mode
            ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
        const VkPipelineStageFlags inSrcStage = fp16Mode
            ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
        bmb[0].buffer        = in0It->second.buf;
        bmb[0].srcAccessMask = inSrcMask;
        bmb[1].buffer        = in1It->second.buf;
        bmb[1].srcAccessMask = inSrcMask;
        bmb[2].buffer        = in2It->second.buf;
        bmb[2].srcAccessMask = in2ViaTransfer ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_HOST_WRITE_BIT;
        st.pfnBarrier(cmd,
            inSrcStage | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            0, 0, nullptr, 3, bmb, 0, nullptr);
    }

    // Run all 389 dispatches (same as runInferenceGpu).  We could stop after
    // Sigmoid_516 but the savings (~4 of 389 layers) aren't worth the
    // model-version coupling.
    bool dispatchOk = true;
    for (const Layer& L : m_impl->model.layers) {
        if (L.kind == OpKind::Input || L.kind == OpKind::MemoryData) continue;
        if (L.isFusedAway) continue;  // §J.3.e.Y 4Y.7 C.4 — skip redundant barrier too
        if (!dispatchLayer(st, L)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                "[VIPLE-RIFE-VK] runInferenceGpuFlow: dispatch FAILED at '%s' (%s)",
                qUtf8Printable(L.name), opKindName(L.kind));
            dispatchOk = false;
            break;
        }
        emitComputeBarrier(st);
    }

    if (dispatchOk) {
        // §J.3.e.Y 5Y v1.4.61 — fp16 mode: barrier dst stage = COMPUTE
        // (Fp16ToFp32Copy reads internal fp16 blob via SHADER_READ);
        // fp32 mode: barrier dst stage = TRANSFER (vkCmdCopyBuffer).
        VkBufferMemoryBarrier obar[2] = {};
        for (int i = 0; i < 2; ++i) {
            obar[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            obar[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            obar[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            obar[i].size = VK_WHOLE_SIZE;
            obar[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            obar[i].dstAccessMask = fp16Mode
                ? VK_ACCESS_SHADER_READ_BIT : VK_ACCESS_TRANSFER_READ_BIT;
        }
        obar[0].buffer = flowIt->second.buf;
        obar[1].buffer = maskIt->second.buf;
        st.pfnBarrier(cmd,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            fp16Mode ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                     : VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 2, obar, 0, nullptr);

        if (fp16Mode) {
            // §REVIEW-1215 R064：fp16 分支改由 compute shader 寫外部 flowOutBuf／
            // maskOutBuf。呼叫端後續依 fp32 契約只以 TRANSFER_WRITE→SHADER_READ
            // 等待，涵蓋不到 COMPUTE_SHADER 的 SHADER_WRITE。這裡先補 WAR barrier
            // （前一次 warp 等 compute 讀取要結束），cast 後再補 SHADER_WRITE 的
            // visibility barrier（給後續 compute 讀取／transfer 重用）。
            {
                VkBufferMemoryBarrier outWar[2] = {};
                for (int i = 0; i < 2; ++i) {
                    outWar[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    outWar[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    outWar[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    outWar[i].size = VK_WHOLE_SIZE;
                    outWar[i].srcAccessMask = VK_ACCESS_SHADER_READ_BIT
                                            | VK_ACCESS_SHADER_WRITE_BIT
                                            | VK_ACCESS_TRANSFER_WRITE_BIT;
                    outWar[i].dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                }
                outWar[0].buffer = flowOutBuf;
                outWar[1].buffer = maskOutBuf;
                st.pfnBarrier(cmd,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    0, 0, nullptr, 2, outWar, 0, nullptr);
            }
            // Cast internal fp16 flow/mask back to caller's fp32 buffers.
            const uint32_t elemCountFlow =
                (uint32_t)(flowIt->second.size / sizeof(uint16_t));
            const uint32_t elemCountMask =
                (uint32_t)(maskIt->second.size / sizeof(uint16_t));
            struct PCFp16Cast { uint32_t count; } pcF = { elemCountFlow };
            struct PCFp16Cast pcM = { elemCountMask };
            VkBuffer bufsF[2] = { flowIt->second.buf, flowOutBuf };
            VkBuffer bufsM[2] = { maskIt->second.buf, maskOutBuf };
            if (!bindDispatch(st, ShaderKind::Fp16ToFp32Copy, bufsF, 2,
                               &pcF, sizeof(pcF), (elemCountFlow + 63) / 64, 1, 1)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] runInferenceGpuFlow: Fp16ToFp32Copy flow dispatch failed");
                dispatchOk = false;
            }
            if (dispatchOk && !bindDispatch(st, ShaderKind::Fp16ToFp32Copy, bufsM, 2,
                                              &pcM, sizeof(pcM), (elemCountMask + 63) / 64, 1, 1)) {
                SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                    "[VIPLE-RIFE-VK] runInferenceGpuFlow: Fp16ToFp32Copy mask dispatch failed");
                dispatchOk = false;
            }
            if (dispatchOk) {
                // §REVIEW-1215 R064：CAST 以 COMPUTE_SHADER SHADER_WRITE 寫外部 buffer，
                // 對後續 compute 讀取與 transfer 重用發出 visibility barrier。
                VkBufferMemoryBarrier outRaw[2] = {};
                for (int i = 0; i < 2; ++i) {
                    outRaw[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                    outRaw[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    outRaw[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    outRaw[i].size = VK_WHOLE_SIZE;
                    outRaw[i].srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                    outRaw[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT
                                            | VK_ACCESS_TRANSFER_WRITE_BIT;
                }
                outRaw[0].buffer = flowOutBuf;
                outRaw[1].buffer = maskOutBuf;
                st.pfnBarrier(cmd,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                    0, 0, nullptr, 2, outRaw, 0, nullptr);
            }
        } else {
            // fp32 path — straight byte copy as v1.4.60.
            VkBufferCopy flowCopy = {}; flowCopy.size = flowIt->second.size;
            VkBufferCopy maskCopy = {}; maskCopy.size = maskIt->second.size;
            st.pfnCopyBuf(cmd, flowIt->second.buf, flowOutBuf, 1, &flowCopy);
            st.pfnCopyBuf(cmd, maskIt->second.buf, maskOutBuf, 1, &maskCopy);
        }
    }

    st.cmd      = savedCmd;
    st.descPool = savedDescPool;
    return dispatchOk;
}

RifeNativeExecutor::LastTiming RifeNativeExecutor::lastTiming() const {
    return (m_impl && m_impl->initialized) ? m_impl->lastTiming : LastTiming{};
}

// ============================================================================
// Final.1 smoke: lifecycle + determinism + vs-ncnn correctness
// ============================================================================

bool runProductionApiSmoke(const VulkanCtx& ctx, const QString& modelDir) {
    std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1 ProductionApi: start\n");
    std::fflush(stderr);

    // Final.2 — exercise pipeline cache path: 2 init/shutdown cycles
    // sharing the same disk-persisted VkPipelineCache.  First cycle
    // writes the cache, second loads it.  We verify file is created
    // with non-zero bytes and that the second init uses the loaded
    // cache without errors.
    QString cachePath = QDir::tempPath() + "/viplestream_rife_pipeline_cache.bin";
    QFile::remove(cachePath);  // start clean

    RifeNativeExecutor exec;
    RifeNativeExecutor::InitOptions opts;
    opts.ctx               = ctx;
    opts.modelDir          = modelDir;
    opts.in0Shape          = { 3, 256, 256 };
    opts.in1Shape          = { 3, 256, 256 };
    opts.in2Shape          = { 1,   1,   1 };
    opts.pipelineCachePath = cachePath;
    if (!exec.initialize(opts)) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: initialize FAILED\n");
        return false;
    }
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.1 init OK: outShape=(%d,%d,%d)\n",
        exec.outputShape().c, exec.outputShape().h, exec.outputShape().w);

    // Build deterministic synthetic inputs (same as 4g.6 path).
    auto buildInput = [](size_t count, uint32_t seed) {
        std::vector<float> v(count);
        uint32_t st = seed;
        for (auto& x : v) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            x = (float)(st & 0xFFFFFF) / (float)0xFFFFFF;
        }
        return v;
    };
    auto in0 = buildInput((size_t)opts.in0Shape.c * opts.in0Shape.h * opts.in0Shape.w, 0xA1A1A1A1u);
    auto in1 = buildInput((size_t)opts.in1Shape.c * opts.in1Shape.h * opts.in1Shape.w, 0xB2B2B2B2u);

    BlobShape outS = exec.outputShape();
    size_t outCount = (size_t)outS.c * outS.h * outS.w;
    std::vector<float> outA(outCount, 0.0f), outB(outCount, 0.0f);

    // Run twice with same input — outputs must be identical (no state leak).
    if (!exec.runInference(in0.data(), in1.data(), 0.5f, outA.data())) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: runInference #1 FAILED\n");
        return false;
    }
    if (!exec.runInference(in0.data(), in1.data(), 0.5f, outB.data())) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: runInference #2 FAILED\n");
        return false;
    }
    float maxAB = 0.0f;
    for (size_t i = 0; i < outCount; ++i) {
        float d = std::abs(outA[i] - outB[i]);
        if (d > maxAB) maxAB = d;
    }
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.1 determinism: max diff between two identical-input runs = %.6e\n",
        (double)maxAB);

    bool deterministic = (maxAB == 0.0f);
    if (!deterministic) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: non-deterministic — FAIL\n");
        return false;
    }

    // vs-ncnn correctness gate (same tolerance as 4g.6).
    ncnn::Net net;
    net.opt.use_vulkan_compute  = true;
    net.opt.use_fp16_storage    = false;
    net.opt.use_fp16_arithmetic = false;
    net.opt.use_fp16_packed     = false;
    net.opt.use_packing_layout  = false;
    net.opt.use_shader_pack8    = false;
    net.opt.num_threads         = 1;
    if (net.register_custom_layer("rife.Warp",
                                  viple::createRifeWarp,
                                  viple::destroyRifeWarp) != 0) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: register_custom_layer failed\n");
        return false;
    }
    if (net.load_param(qUtf8Printable(modelDir + "/flownet.param")) != 0
        || net.load_model(qUtf8Printable(modelDir + "/flownet.bin")) != 0) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: ncnn model load failed\n");
        return false;
    }
    ncnn::Mat in0M(opts.in0Shape.w, opts.in0Shape.h, opts.in0Shape.c);
    ncnn::Mat in1M(opts.in1Shape.w, opts.in1Shape.h, opts.in1Shape.c);
    ncnn::Mat in2M(opts.in2Shape.w, opts.in2Shape.h, opts.in2Shape.c);
    std::memcpy(in0M.data, in0.data(), in0.size() * sizeof(float));
    std::memcpy(in1M.data, in1.data(), in1.size() * sizeof(float));
    *(float*)in2M.data = 0.5f;

    ncnn::Extractor ex = net.create_extractor();
    ex.set_num_threads(1);
    ex.input("in0", in0M);
    ex.input("in1", in1M);
    ex.input("in2", in2M);
    ncnn::Mat ncnnOut;
    if (ex.extract("out0", ncnnOut) != 0) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: ncnn extract failed\n");
        return false;
    }
    size_t ncnnCount = (size_t)ncnnOut.c * ncnnOut.h * ncnnOut.w;
    if (ncnnCount != outCount) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.1: count mismatch %zu vs %zu\n",
                     ncnnCount, outCount);
        return false;
    }

    const float* nP = outA.data();
    const float* rP = (const float*)ncnnOut.data;
    float maxErr = 0.0f;
    double sumDiff = 0.0;
    size_t over1e2 = 0;
    for (size_t i = 0; i < outCount; ++i) {
        float d = std::abs(nP[i] - rP[i]);
        sumDiff += d;
        if (d > maxErr) maxErr = d;
        if (d > 1e-2f) ++over1e2;
    }
    double meanDiff = sumDiff / (double)outCount;
    double fracOver = (double)over1e2 / (double)outCount;

    constexpr float  MEAN_TOL = 1.0e-3f;
    constexpr float  MAX_TOL  = 2.0e-1f;
    constexpr double FRAC_TOL = 0.01;
    bool match = meanDiff <= MEAN_TOL && maxErr <= MAX_TOL && fracOver <= FRAC_TOL;

    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.1 vs-ncnn: mean=%.4e max=%.4e frac>1e-2=%.2f%% — %s\n",
        meanDiff, (double)maxErr, 100.0 * fracOver,
        match ? "PASS" : "FAIL");
    std::fflush(stderr);

    exec.shutdown();

    // Final.2 — first-cycle assertion: cache file should exist + non-empty.
    QFileInfo cacheInfo(cachePath);
    qint64 firstCacheSize = cacheInfo.size();
    if (!cacheInfo.exists() || firstCacheSize <= 0) {
        std::fprintf(stderr,
            "[VIPLE-RIFE-VK] Final.2: cache file not created (path='%s' size=%lld) ✗\n",
            qUtf8Printable(cachePath), (long long)firstCacheSize);
        return false;
    }
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.2 cache write: %lld bytes at %s ✓\n",
        (long long)firstCacheSize, qUtf8Printable(cachePath));

    // Second init/run cycle to exercise the load path.  Output must
    // still match (cached pipeline ≡ freshly compiled pipeline).
    RifeNativeExecutor exec2;
    if (!exec2.initialize(opts)) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.2: 2nd initialize FAILED\n");
        return false;
    }
    std::vector<float> outC(outCount, 0.0f);
    if (!exec2.runInference(in0.data(), in1.data(), 0.5f, outC.data())) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.2: 2nd runInference FAILED\n");
        return false;
    }
    float maxAC = 0.0f;
    for (size_t i = 0; i < outCount; ++i) {
        float d = std::abs(outA[i] - outC[i]);
        if (d > maxAC) maxAC = d;
    }
    bool cacheConsistent = (maxAC == 0.0f);
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.2 cache reload: max diff vs first run = %.6e — %s\n",
        (double)maxAC, cacheConsistent ? "PASS" : "FAIL");
    exec2.shutdown();

    return deterministic && match && cacheConsistent;
}

// ============================================================================
// §J.3.e.X Final.3a — native vs ncnn per-frame latency benchmark.
//
// Measures wall-clock ms for a single forward pass at production input
// shape (256×256 RGB pair + scalar timestep), comparing native
// (RifeNativeExecutor) and ncnn (full-fp32 forward).  Reports
// min / median / max over `iterations` runs after `warmup` discarded
// runs.  Cache files are pre-warmed (Final.2 path) so the native
// numbers reflect steady-state per-frame cost without cold-start
// pipeline-build overhead.
//
// This phase is informational — the latency delta drives the
// Final.3b decision (swap default to native if faster, else keep ncnn
// while we optimise).  No pass/fail gate.
// ============================================================================

bool runProductionApiBenchmark(const VulkanCtx& ctx,
                               const QString& modelDir,
                               int warmup,
                               int iterations)
{
    using clock = std::chrono::high_resolution_clock;
    auto ms = [](clock::duration d) {
        return std::chrono::duration<double, std::milli>(d).count();
    };

    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.3a benchmark: warmup=%d iterations=%d (256×256 RGB)\n",
        warmup, iterations);
    std::fflush(stderr);

    // Deterministic synthetic input shared by both engines.
    auto buildInput = [](size_t count, uint32_t seed) {
        std::vector<float> v(count);
        uint32_t st = seed;
        for (auto& x : v) {
            st ^= st << 13; st ^= st >> 17; st ^= st << 5;
            x = (float)(st & 0xFFFFFF) / (float)0xFFFFFF;
        }
        return v;
    };
    constexpr int W = 256, H = 256, C = 3;
    auto in0 = buildInput((size_t)C * H * W, 0xA1A1A1A1u);
    auto in1 = buildInput((size_t)C * H * W, 0xB2B2B2B2u);

    // ---- Native side ----
    QString cachePath = QDir::tempPath() + "/viplestream_rife_pipeline_cache.bin";
    RifeNativeExecutor exec;
    RifeNativeExecutor::InitOptions opts;
    opts.ctx               = ctx;
    opts.modelDir          = modelDir;
    opts.in0Shape          = { C, H, W };
    opts.in1Shape          = { C, H, W };
    opts.in2Shape          = { 1, 1, 1 };
    opts.pipelineCachePath = cachePath;
    auto nativeInitT0 = clock::now();
    if (!exec.initialize(opts)) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.3a: native initialize FAILED\n");
        return false;
    }
    double nativeInitMs = ms(clock::now() - nativeInitT0);

    BlobShape outS = exec.outputShape();
    size_t outCount = (size_t)outS.c * outS.h * outS.w;
    std::vector<float> outBuf(outCount, 0.0f);

    auto runOne = [&]() -> double {
        auto t0 = clock::now();
        bool ok = exec.runInference(in0.data(), in1.data(), 0.5f, outBuf.data());
        auto t1 = clock::now();
        return ok ? ms(t1 - t0) : -1.0;
    };

    for (int i = 0; i < warmup; ++i) (void)runOne();
    std::vector<double> nativeMs;
    nativeMs.reserve(iterations);
    // §J.3.e.Y 4Y.0 — aggregate per-phase timing across iterations.
    double seedSum = 0, recordSum = 0, gpuSum = 0, readSum = 0;
    for (int i = 0; i < iterations; ++i) {
        double t = runOne();
        if (t < 0) {
            std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.3a: native run %d FAILED\n", i);
            exec.shutdown();
            return false;
        }
        nativeMs.push_back(t);
        auto lt = exec.lastTiming();
        seedSum   += lt.seedMs;
        recordSum += lt.recordMs;
        gpuSum    += lt.gpuWaitMs;
        readSum   += lt.readbackMs;
    }
    double seedAvg   = seedSum   / iterations;
    double recordAvg = recordSum / iterations;
    double gpuAvg    = gpuSum    / iterations;
    double readAvg   = readSum   / iterations;
    exec.shutdown();

    auto stats = [](std::vector<double>& v) {
        std::sort(v.begin(), v.end());
        struct S { double minV, medV, maxV, meanV; } s{};
        s.minV = v.front();
        s.maxV = v.back();
        s.medV = v[v.size() / 2];
        double sum = 0;
        for (double x : v) sum += x;
        s.meanV = sum / (double)v.size();
        return s;
    };
    auto nat = stats(nativeMs);

    // ---- ncnn side (same model, same inputs, full fp32) ----
    auto ncnnInitT0 = clock::now();
    ncnn::Net net;
    net.opt.use_vulkan_compute  = true;
    net.opt.use_fp16_storage    = false;
    net.opt.use_fp16_arithmetic = false;
    net.opt.use_fp16_packed     = false;
    net.opt.use_packing_layout  = false;
    net.opt.use_shader_pack8    = false;
    net.opt.num_threads         = 1;
    if (net.register_custom_layer("rife.Warp",
                                  viple::createRifeWarp,
                                  viple::destroyRifeWarp) != 0
        || net.load_param(qUtf8Printable(modelDir + "/flownet.param")) != 0
        || net.load_model(qUtf8Printable(modelDir + "/flownet.bin")) != 0) {
        std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.3a: ncnn init FAILED\n");
        return false;
    }
    double ncnnInitMs = ms(clock::now() - ncnnInitT0);

    ncnn::Mat in0M(W, H, C);
    ncnn::Mat in1M(W, H, C);
    ncnn::Mat in2M(1, 1, 1);
    std::memcpy(in0M.data, in0.data(), in0.size() * sizeof(float));
    std::memcpy(in1M.data, in1.data(), in1.size() * sizeof(float));
    *(float*)in2M.data = 0.5f;

    auto runOneNcnn = [&]() -> double {
        ncnn::Extractor ex = net.create_extractor();
        ex.set_num_threads(1);
        ex.input("in0", in0M);
        ex.input("in1", in1M);
        ex.input("in2", in2M);
        ncnn::Mat out;
        auto t0 = clock::now();
        int rc = ex.extract("out0", out);
        auto t1 = clock::now();
        return rc == 0 ? ms(t1 - t0) : -1.0;
    };

    for (int i = 0; i < warmup; ++i) (void)runOneNcnn();
    std::vector<double> ncnnMs;
    ncnnMs.reserve(iterations);
    for (int i = 0; i < iterations; ++i) {
        double t = runOneNcnn();
        if (t < 0) {
            std::fprintf(stderr, "[VIPLE-RIFE-VK] Final.3a: ncnn run %d FAILED\n", i);
            return false;
        }
        ncnnMs.push_back(t);
    }
    auto nc = stats(ncnnMs);

    double speedupMed = nc.medV / nat.medV;
    std::fprintf(stderr,
        "[VIPLE-RIFE-VK] Final.3a results @ 256x256 over %d iter (warmup=%d):\n"
        "  init    native=%.1f ms   ncnn=%.1f ms\n"
        "  per-fwd native  min=%.2f  med=%.2f  max=%.2f  mean=%.2f ms\n"
        "  per-fwd ncnn    min=%.2f  med=%.2f  max=%.2f  mean=%.2f ms\n"
        "  median speedup native vs ncnn = %.2fx\n"
        "  4Y.0 per-phase native (avg ms): seed=%.2f  record=%.2f  gpu=%.2f  readback=%.2f\n",
        iterations, warmup,
        nativeInitMs, ncnnInitMs,
        nat.minV, nat.medV, nat.maxV, nat.meanV,
        nc.minV,  nc.medV,  nc.maxV,  nc.meanV,
        speedupMed,
        seedAvg, recordAvg, gpuAvg, readAvg);
    std::fflush(stderr);

    return true;
}

} // namespace viple::rife_native_vk
