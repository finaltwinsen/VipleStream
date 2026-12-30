/**
 * @file src/platform/linux/nvenc_cuda.cpp
 * @brief dlopen libcuda.so.1 與 libnvidia-encode.so.1，匯入 opaque fd，PTX 轉 NV12，再交 HEVC（Windows runtime 路徑另可 AV1，§VR-WIN-AV1）。
 *
 * 函式庫載入成功就留在行程裡，不 dlclose。匯入失敗的 fd 由我們 close；匯入成功的 fd 歸 CUDA，不能再 close。
 */
#include "src/platform/linux/nvenc_cuda.h"

#include "src/nvenc/nvenc_api.h"  // §NVENC-API-PIN：nvEncodeAPI.h，API 版本固定 13.0
#include "src/nvenc/av1_seq_header.h"  // §VR-WIN-AV1：AV1 level 固定（只依賴標準函式庫）
#include "src/nvenc/nvenc_open_lock.h"  // §REVIEW-1223 R5-2：宣告版本與開 session 的共用鎖（只依賴標準函式庫）
#include "src/nvenc/nvenc_cuda_tune.h"  // §VR-CUDA-TUNE：使用者的 NVENC 設定（只依賴標準函式庫）
#include "src/nvenc/nvenc_periph_qp.h"  // §VR-FOVEA-QP：周邊加粗的 QP 差分圖（跟 nvenc_base 同一份；只依賴標準函式庫）
#include "src/nvenc/nvenc_vr_vbv.h"  // §VR-AV1-IDR-QUALITY：VR＋AV1 的 VBV 幀數（只依賴標準函式庫，跟 nvenc_base 同一條式子）
#include "src/nvenc/nvenc_rfi_range.h"  // §VR-RFI：作廢參考的範圍規則（跟 nvenc_base 共用；只依賴標準函式庫）
#include "src/platform/linux/vr_linux_log.h"
#include "src/retry_load.h"  // §REVIEW-1223 R5-3（只依賴標準函式庫）
#include "src/vr/vr_compat_health.h"  // luma_row（只依賴標準函式庫）
#include "src/vr/vr_dual_tiles.h"
#include "src/vr/vr_mv_dual.h"  // §VR-DUAL-MV：eye_grid（只依賴標準函式庫）

// standard includes
#include <algorithm>
#include <chrono>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <thread>
#include <utility>

// platform includes
#if defined(_WIN32)
  // §VR-WIN-RUNTIME（異色瞳 Windows M1）：同一份編碼器在 Windows 用 nvcuda.dll／nvEncodeAPI64.dll（LoadLibrary），
  // 擷取環是 OPAQUE_WIN32 的 NT handle（temp/agents/1208/w6 驗過：SYSTEM 的 server 匯入使用者遊戲行程的影像）
  #include <windows.h>
#else
  #include <dlfcn.h>
  #include <unistd.h>
#endif
#include <ffnvcodec/dynlink_cuda.h>

#ifndef CUDA_ARRAY3D_SURFACE_LDST
  #define CUDA_ARRAY3D_SURFACE_LDST 0x02
#endif
#ifndef CUDA_EXTERNAL_MEMORY_DEDICATED
  #define CUDA_EXTERNAL_MEMORY_DEDICATED 0x1
#endif
#ifndef CU_MEMHOSTALLOC_PORTABLE
  #define CU_MEMHOSTALLOC_PORTABLE 0x01u
#endif

// 建置用的 ffnvcodec 有兩份，較舊的那份沒有 tcuMemsetD2D8Async。符號本身在 libcuda.so.1。
typedef CUresult CUDAAPI viple_tcuMemsetD2D8Async(CUdeviceptr dstDevice, size_t dstPitch, unsigned char uc, size_t Width, size_t Height, CUstream hStream);

typedef unsigned long long CUsurfObject;
typedef CUresult CUDAAPI tcuSurfObjectCreate(CUsurfObject *, const CUDA_RESOURCE_DESC *);
typedef CUresult CUDAAPI tcuSurfObjectDestroy(CUsurfObject);
// §REVIEW-1203 #27：自己宣告，不依賴 ffnvcodec 的版本（符號在 libcuda.so.1）。
typedef CUresult CUDAAPI viple_tcuMipmappedArrayDestroy(CUmipmappedArray);
// §VR-COMPAT：亮度取樣用的小拷貝（自己宣告，符號在 libcuda.so.1／nvcuda.dll）。
typedef CUresult CUDAAPI viple_tcuMemcpyDtoHAsync(void *dstHost, CUdeviceptr srcDevice, size_t ByteCount, CUstream hStream);
// §VR-DUAL-CONSIST：釘住的 host 緩衝（pageable 記憶體的 D2H 會由驅動先轉到暫存，32 次小拷貝約 0.5 ms）。
typedef CUresult CUDAAPI viple_tcuMemHostAlloc(void **pp, size_t bytesize, unsigned int Flags);
typedef CUresult CUDAAPI viple_tcuMemFreeHost(void *p);
// §VR-DUAL-MV：一整塊線性記憶體，以及量 GPU 時間的 event（event 缺了只是量不到時間）。
typedef CUresult CUDAAPI viple_tcuMemAlloc(CUdeviceptr *dptr, size_t bytesize);
typedef CUresult CUDAAPI viple_tcuStreamQuery(CUstream hStream);
typedef CUresult CUDAAPI viple_tcuEventCreate(CUevent *phEvent, unsigned int Flags);
typedef CUresult CUDAAPI viple_tcuEventRecord(CUevent hEvent, CUstream hStream);
typedef CUresult CUDAAPI viple_tcuEventElapsedTime(float *pMilliseconds, CUevent hStart, CUevent hEnd);
typedef CUresult CUDAAPI viple_tcuEventDestroy(CUevent hEvent);

// ffnvcodec 的 CUdevice_attribute 子集未列出 CU_DEVICE_ATTRIBUTE_MAX_PITCH（CUDA Driver API 值固定為 11）。
constexpr CUdevice_attribute kCuDeviceAttributeMaxPitch = static_cast<CUdevice_attribute>(11);

namespace platf::linux_vr {
  namespace {

    void close_library(void *&lib) {
      if (lib == nullptr) {
        return;
      }
#if defined(_WIN32)
      FreeLibrary(static_cast<HMODULE>(lib));
#else
      dlclose(lib);
#endif
      lib = nullptr;
    }

    struct CudaApi {
      void *lib = nullptr;
      bool ready = false;
      std::string error;
      tcuInit *cuInit = nullptr;
      tcuDeviceGetCount *cuDeviceGetCount = nullptr;
      tcuDeviceGet *cuDeviceGet = nullptr;
      tcuDeviceGetName *cuDeviceGetName = nullptr;
      tcuDeviceGetUuid *cuDeviceGetUuid = nullptr;
      tcuCtxCreate_v2 *cuCtxCreate = nullptr;
      tcuCtxDestroy_v2 *cuCtxDestroy = nullptr;
      tcuCtxPushCurrent_v2 *cuCtxPushCurrent = nullptr;
      tcuCtxPopCurrent_v2 *cuCtxPopCurrent = nullptr;
      tcuMemAllocPitch_v2 *cuMemAllocPitch = nullptr;
      tcuMemFree_v2 *cuMemFree = nullptr;
      tcuStreamCreate *cuStreamCreate = nullptr;
      tcuStreamDestroy_v2 *cuStreamDestroy = nullptr;
      tcuStreamSynchronize *cuStreamSynchronize = nullptr;
      tcuModuleLoadData *cuModuleLoadData = nullptr;
      tcuModuleUnload *cuModuleUnload = nullptr;
      tcuModuleGetFunction *cuModuleGetFunction = nullptr;
      tcuLaunchKernel *cuLaunchKernel = nullptr;
      tcuImportExternalMemory *cuImportExternalMemory = nullptr;
      tcuDestroyExternalMemory *cuDestroyExternalMemory = nullptr;
      tcuExternalMemoryGetMappedMipmappedArray *cuExternalMemoryGetMappedMipmappedArray = nullptr;
      tcuMipmappedArrayGetLevel *cuMipmappedArrayGetLevel = nullptr;
      tcuSurfObjectCreate *cuSurfObjectCreate = nullptr;
      tcuSurfObjectDestroy *cuSurfObjectDestroy = nullptr;
      viple_tcuMemsetD2D8Async *cuMemsetD2D8Async = nullptr;
      viple_tcuMipmappedArrayDestroy *cuMipmappedArrayDestroy = nullptr;
      viple_tcuMemcpyDtoHAsync *cuMemcpyDtoHAsync = nullptr;  // 找不到只是不取亮度
      viple_tcuMemHostAlloc *cuMemHostAlloc = nullptr;        // §VR-DUAL-CONSIST：找不到就退回 pageable
      viple_tcuMemFreeHost *cuMemFreeHost = nullptr;
      // §VR-DUAL-MV：都可以缺
      viple_tcuMemAlloc *cuMemAlloc = nullptr;
      viple_tcuStreamQuery *cuStreamQuery = nullptr;
      viple_tcuEventCreate *cuEventCreate = nullptr;
      viple_tcuEventRecord *cuEventRecord = nullptr;
      viple_tcuEventElapsedTime *cuEventElapsedTime = nullptr;
      viple_tcuEventDestroy *cuEventDestroy = nullptr;
      tcuMemcpy2DAsync_v2 *cuMemcpy2DAsync = nullptr;         // §DUAL-CONSIST-AREA：找不到就退回逐列 cuMemcpyDtoHAsync
      tcuDeviceGetAttribute *cuDeviceGetAttribute = nullptr;  // §DUAL-CONSIST-AREA：查 CU_DEVICE_ATTRIBUTE_MAX_PITCH
      tcuDeviceGetPCIBusId *cuDeviceGetPCIBusId = nullptr;    // §XID-ATTRIB：找不到只是判斷不了 Xid 是哪張卡
#if defined(_WIN32)
      tcuDeviceGetLuid *cuDeviceGetLuid = nullptr;
#endif

      /// 可以缺的符號：找不到留 nullptr，不記錯誤
      template<class Fn>
      void bind_optional(Fn &fn, const char *symbol) {
#if defined(_WIN32)
        fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), symbol)));
#else
        fn = reinterpret_cast<Fn>(dlsym(lib, symbol));
#endif
      }

#if defined(_WIN32)
      template<class Fn>
      bool bind(Fn &fn, const char *symbol) {
        fn = reinterpret_cast<Fn>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), symbol)));
        if (fn == nullptr) {
          error = std::string("nvcuda.dll missing ") + symbol;
          return false;
        }
        return true;
      }
#else
      template<class Fn>
      bool bind(Fn &fn, const char *symbol) {
        fn = reinterpret_cast<Fn>(dlsym(lib, symbol));
        if (fn == nullptr) {
          error = std::string("libcuda.so.1 missing ") + symbol;
          return false;
        }
        return true;
      }
#endif

      bool load() {
        ready = load_library();
        if (!ready) {
          close_library(lib);  // §REVIEW-1223 R5-3：之後會用新的物件再試，開了一半的要關掉
        }
        return ready;
      }

      bool load_library() {
#if defined(_WIN32)
        // 只從 System32 載（驅動裝在那裡）：不讓執行檔目錄或目前目錄裡的同名 DLL 被 SYSTEM 的 server 載入
        lib = reinterpret_cast<void *>(LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (lib == nullptr) {
          error = "LoadLibrary nvcuda.dll: error " + std::to_string(GetLastError());
          return false;
        }
#else
        lib = dlopen("libcuda.so.1", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) {
          // §REVIEW-1215 R008：dlerror() 第一次呼叫就清除錯誤狀態，再呼叫會回 NULL，不可呼叫兩次。
          const char *dl_err = dlerror();
          error = std::string("dlopen libcuda.so.1: ") + (dl_err != nullptr ? dl_err : "unknown");
          return false;
        }
#endif
        bool ok = bind(cuInit, "cuInit") && bind(cuDeviceGetCount, "cuDeviceGetCount") && bind(cuDeviceGet, "cuDeviceGet") && bind(cuDeviceGetName, "cuDeviceGetName") && bind(cuDeviceGetUuid, "cuDeviceGetUuid") && bind(cuCtxCreate, "cuCtxCreate_v2") && bind(cuCtxDestroy, "cuCtxDestroy_v2") && bind(cuCtxPushCurrent, "cuCtxPushCurrent_v2") && bind(cuCtxPopCurrent, "cuCtxPopCurrent_v2") && bind(cuMemAllocPitch, "cuMemAllocPitch_v2") && bind(cuMemFree, "cuMemFree_v2") && bind(cuStreamCreate, "cuStreamCreate") && bind(cuStreamDestroy, "cuStreamDestroy_v2") && bind(cuStreamSynchronize, "cuStreamSynchronize") && bind(cuModuleLoadData, "cuModuleLoadData") && bind(cuModuleUnload, "cuModuleUnload") && bind(cuModuleGetFunction, "cuModuleGetFunction") && bind(cuLaunchKernel, "cuLaunchKernel") && bind(cuImportExternalMemory, "cuImportExternalMemory") && bind(cuDestroyExternalMemory, "cuDestroyExternalMemory") && bind(cuExternalMemoryGetMappedMipmappedArray, "cuExternalMemoryGetMappedMipmappedArray") && bind(cuMipmappedArrayGetLevel, "cuMipmappedArrayGetLevel") && bind(cuSurfObjectCreate, "cuSurfObjectCreate") && bind(cuSurfObjectDestroy, "cuSurfObjectDestroy") && bind(cuMemsetD2D8Async, "cuMemsetD2D8Async");
        // §REVIEW-1203 #27：映射到 external memory 上的 mipmapped array 要另外釋放（cuDestroyExternalMemory 不會代為釋放）。
        // 找不到也不擋（只是回到原本的洩漏）。
        if (ok) {
#if defined(_WIN32)
          cuMipmappedArrayDestroy = reinterpret_cast<viple_tcuMipmappedArrayDestroy *>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "cuMipmappedArrayDestroy")));
          cuMemcpyDtoHAsync = reinterpret_cast<viple_tcuMemcpyDtoHAsync *>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "cuMemcpyDtoHAsync_v2")));
          cuMemHostAlloc = reinterpret_cast<viple_tcuMemHostAlloc *>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "cuMemHostAlloc")));
          cuMemFreeHost = reinterpret_cast<viple_tcuMemFreeHost *>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "cuMemFreeHost")));
          cuDeviceGetPCIBusId = reinterpret_cast<tcuDeviceGetPCIBusId *>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "cuDeviceGetPCIBusId")));
          // §VR-WIN-RUNTIME：暖機時用 LUID 對 DXGI adapter（找不到只是少了這個猜測，不擋）
          cuDeviceGetLuid = reinterpret_cast<tcuDeviceGetLuid *>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "cuDeviceGetLuid")));
#else
          cuMipmappedArrayDestroy = reinterpret_cast<viple_tcuMipmappedArrayDestroy *>(dlsym(lib, "cuMipmappedArrayDestroy"));
          cuMemcpyDtoHAsync = reinterpret_cast<viple_tcuMemcpyDtoHAsync *>(dlsym(lib, "cuMemcpyDtoHAsync_v2"));
          cuMemHostAlloc = reinterpret_cast<viple_tcuMemHostAlloc *>(dlsym(lib, "cuMemHostAlloc"));
          cuMemFreeHost = reinterpret_cast<viple_tcuMemFreeHost *>(dlsym(lib, "cuMemFreeHost"));
          cuDeviceGetPCIBusId = reinterpret_cast<tcuDeviceGetPCIBusId *>(dlsym(lib, "cuDeviceGetPCIBusId"));
#endif
        }
        if (ok) {
          bind_optional(cuMemAlloc, "cuMemAlloc_v2");
          bind_optional(cuStreamQuery, "cuStreamQuery");
          bind_optional(cuEventCreate, "cuEventCreate");
          bind_optional(cuEventRecord, "cuEventRecord");
          bind_optional(cuEventElapsedTime, "cuEventElapsedTime");
          bind_optional(cuEventDestroy, "cuEventDestroy_v2");
          bind_optional(cuMemcpy2DAsync, "cuMemcpy2DAsync_v2");
          bind_optional(cuDeviceGetAttribute, "cuDeviceGetAttribute");
        }
        return ok;
      }
    };

    struct NvencApi {
      void *lib = nullptr;
      bool ready = false;
      std::string error;
      NV_ENCODE_API_FUNCTION_LIST fn {};

      bool load() {
        ready = load_library();
        if (!ready) {
          close_library(lib);
        }
        return ready;
      }

      bool load_library() {
#if defined(_WIN32)
        lib = reinterpret_cast<void *>(LoadLibraryExW(L"nvEncodeAPI64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (lib == nullptr) {
          error = "LoadLibrary nvEncodeAPI64.dll: error " + std::to_string(GetLastError());
          return false;
        }
        auto *create = reinterpret_cast<NVENCSTATUS(NVENCAPI *)(NV_ENCODE_API_FUNCTION_LIST *)>(reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(lib), "NvEncodeAPICreateInstance")));
        if (create == nullptr) {
          error = "nvEncodeAPI64.dll missing NvEncodeAPICreateInstance";
          return false;
        }
#else
        lib = dlopen("libnvidia-encode.so.1", RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) {
          // §REVIEW-1215 R008：同上，只取一次 dlerror() 結果。
          const char *dl_err = dlerror();
          error = std::string("dlopen libnvidia-encode.so.1: ") + (dl_err != nullptr ? dl_err : "unknown");
          return false;
        }
        auto *create = reinterpret_cast<NVENCSTATUS(NVENCAPI *)(NV_ENCODE_API_FUNCTION_LIST *)>(dlsym(lib, "NvEncodeAPICreateInstance"));
        if (create == nullptr) {
          error = "libnvidia-encode.so.1 missing NvEncodeAPICreateInstance";
          return false;
        }
#endif
        fn = {};
        fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        NVENCSTATUS created;
        {
          std::lock_guard lock {::nvenc::version_mutex()};  // §REVIEW-1223 R5-2：建表就是宣告版本，不可以插進別人的「宣告→開」之間
          created = create(&fn);
        }
        if (created != NV_ENC_SUCCESS || fn.nvEncOpenEncodeSessionEx == nullptr) {
          error = "NvEncodeAPICreateInstance failed";
          return false;
        }
        create_instance = create;
        return true;
      }

      NVENCSTATUS(NVENCAPI *create_instance)(NV_ENCODE_API_FUNCTION_LIST *) = nullptr;

      /// §VR-WIN-RUNTIME：Windows 的 nvEncodeAPI64.dll 以「最後一次 NvEncodeAPICreateInstance 的函式表版本」為準，跟 session 的
      /// apiVersion 不一致時 NvEncOpenEncodeSessionEx 回 NV_ENC_ERR_INVALID_VERSION（15）。server 自己的 D3D11 NVENC
      /// （nvenc_d3d11::init_library，每個編碼器、每次探測都會呼叫）用 SDK 12 的版本建表 → 第一場之後我們快取的 13.0 表就失效
      /// （2026-12-08 host 實測：service 重啟後第一場成功、之後每場都 status 15）。開 session 前用 13.0 再宣告一次；
      /// 結果寫進暫存表，不動 fn（別的執行緒可能正在用）
      /// §NVENC-REASSERT（2026-12-23）：Linux 的 libnvidia-encode 也一樣。2D 的原生編碼（nvenc_cuda_flat）每次都用 SDK 12 的版本建表，
      /// 所以「VR → 2D → VR」的第二場 VR 一律開不起編碼器，client 看到 503，重啟服務才好
      /// 呼叫端持有 nvenc::version_mutex()
      void reassert_version() {
        if (create_instance == nullptr) {
          return;
        }
        NV_ENCODE_API_FUNCTION_LIST again {};
        again.version = NV_ENCODE_API_FUNCTION_LIST_VER;
        create_instance(&again);
      }

      /// 宣告版本、開 session。跟 2D 的 nvenc_base 共用一把鎖，兩步之間不會被插進來；鎖管不到的（FFmpeg 的 NVENC）
      /// 剛好在中間宣告時會回版本不符，再宣告一次重試（§REVIEW-1223 R5-2）
      NVENCSTATUS open_session_ex(NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS &session, void **encoder) {
        return ::nvenc::declare_and_open(
          NV_ENC_ERR_INVALID_VERSION,
          [&] {
            reassert_version();
          },
          [&] {
            *encoder = nullptr;
            return fn.nvEncOpenEncodeSessionEx(&session, encoder);
          }
        );
      }
    };

    // §REVIEW-1223 R5-3：第一次載入失敗不當成最後結果（retry_load.h）。不解構：行程結束時可能還有編碼執行緒在用
    CudaApi &cuda_api() {
      static auto *api = new retry_load::holder_t<CudaApi>;
      return api->get();
    }

    NvencApi &nvenc_api() {
      static auto *api = new retry_load::holder_t<NvencApi>;
      return api->get();
    }

    uint32_t buffer_format_of(PixelInput pixel) {
      switch (pixel) {
        case PixelInput::Nv12:
          return kBufferNv12;
        case PixelInput::Argb:
          return kBufferArgb;
        case PixelInput::Abgr:
          return kBufferAbgr;
        case PixelInput::Abgr10:
          return kBufferAbgr10;
        case PixelInput::Argb10:
          return kBufferArgb10;
      }
      return kBufferNv12;
    }

    const char *pixel_name(PixelInput pixel) {
      switch (pixel) {
        case PixelInput::Nv12:
          return "nv12";
        case PixelInput::Argb:
          return "argb";
        case PixelInput::Abgr:
          return "abgr";
        case PixelInput::Abgr10:
          return "abgr10";
        case PixelInput::Argb10:
          return "argb10";
      }
      return "unknown";
    }

    void apply_hevc(NV_ENC_CONFIG &cfg, NV_ENC_INITIALIZE_PARAMS &ip, const HevcParams &params) {
      cfg.version = NV_ENC_CONFIG_VER;
      cfg.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
      cfg.gopLength = params.gop_length;
      cfg.frameIntervalP = static_cast<int32_t>(params.frame_interval_p);
      cfg.rcParams.rateControlMode = static_cast<NV_ENC_PARAMS_RC_MODE>(params.rate_control_mode);
      cfg.rcParams.averageBitRate = params.average_bitrate_bps;
      cfg.rcParams.maxBitRate = params.max_bitrate_bps;
      cfg.rcParams.vbvBufferSize = params.vbv_buffer_size;
      cfg.rcParams.vbvInitialDelay = params.vbv_initial_delay;

      NV_ENC_CONFIG_HEVC &hevc = cfg.encodeCodecConfig.hevcConfig;
      hevc.repeatSPSPPS = params.repeat_sps_pps ? 1u : 0u;
      hevc.idrPeriod = params.idr_period;
      hevc.chromaFormatIDC = params.chroma_format_idc;
      hevc.maxNumRefFramesInDPB = params.max_num_ref_frames;
      hevc.numRefL0 = static_cast<NV_ENC_NUM_REF_FRAMES>(params.num_ref_l0);
      hevc.enableIntraRefresh = params.enable_intra_refresh ? 1u : 0u;
      hevc.intraRefreshCnt = params.intra_refresh_cnt;
      hevc.intraRefreshPeriod = params.intra_refresh_period;
      hevc.singleSliceIntraRefresh = params.single_slice_intra_refresh ? 1u : 0u;
      hevc.outputRecoveryPointSEI = params.output_recovery_point_sei ? 1u : 0u;
      hevc.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      hevc.inputBitDepth = NV_ENC_BIT_DEPTH_8;

      // §VR-COLOR-RANGE：照 Windows nvenc_base 的 fill_h264_hevc_vui 寫 video_signal_type 與 chroma 位置。
      // reconfigure_bitrate 用 open() 留下的 stored_cfg，這段不會在改碼率時掉。
      NV_ENC_CONFIG_HEVC_VUI_PARAMETERS &vui = hevc.hevcVUIParameters;
      vui.videoSignalTypePresentFlag = params.video_signal_type_present ? 1u : 0u;
      vui.videoFormat = static_cast<decltype(vui.videoFormat)>(params.video_format);
      vui.videoFullRangeFlag = params.full_range ? 1u : 0u;
      vui.colourDescriptionPresentFlag = params.colour_description_present ? 1u : 0u;
      vui.colourPrimaries = static_cast<decltype(vui.colourPrimaries)>(params.colour_primaries);
      vui.transferCharacteristics = static_cast<decltype(vui.transferCharacteristics)>(params.transfer_characteristics);
      vui.colourMatrix = static_cast<decltype(vui.colourMatrix)>(params.colour_matrix);
      vui.chromaSampleLocationFlag = 1;
      vui.chromaSampleLocationTop = 0;
      vui.chromaSampleLocationBot = 0;

      ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
      ip.encodeGUID = NV_ENC_CODEC_HEVC_GUID;
      ip.presetGUID = NV_ENC_PRESET_P1_GUID;
      ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
      ip.encodeWidth = params.width;
      ip.darWidth = params.width;
      ip.maxEncodeWidth = params.width;
      ip.encodeHeight = params.height;
      ip.darHeight = params.height;
      ip.maxEncodeHeight = params.height;
      ip.frameRateNum = params.fps;
      ip.frameRateDen = 1;
      ip.enablePTD = params.enable_ptd ? 1u : 0u;
      ip.encodeConfig = &cfg;
    }

    // §VR-WIN-AV1：AV1 版的 apply_hevc，欄位照 nvenc_base.cpp 的 case 2（VR、8-bit、4:2:0）。HEVC 的 apply_hevc 不動。
    // 位元流維持預設的 low-overhead OBU（outputAnnexBFormat=0，含 temporal delimiter），跟 D3D11 的 AV1 一樣原樣進 VR 串流
    void apply_av1(NV_ENC_CONFIG &cfg, NV_ENC_INITIALIZE_PARAMS &ip, const HevcParams &params) {
      cfg.version = NV_ENC_CONFIG_VER;
      cfg.profileGUID = NV_ENC_AV1_PROFILE_MAIN_GUID;
      cfg.gopLength = params.gop_length;
      cfg.frameIntervalP = static_cast<int32_t>(params.frame_interval_p);
      cfg.rcParams.rateControlMode = static_cast<NV_ENC_PARAMS_RC_MODE>(params.rate_control_mode);
      cfg.rcParams.averageBitRate = params.average_bitrate_bps;
      cfg.rcParams.maxBitRate = params.max_bitrate_bps;
      cfg.rcParams.vbvBufferSize = params.vbv_buffer_size;
      cfg.rcParams.vbvInitialDelay = params.vbv_initial_delay;

      NV_ENC_CONFIG_AV1 &av1 = cfg.encodeCodecConfig.av1Config;
      av1.repeatSeqHdr = params.repeat_sps_pps ? 1u : 0u;  // 每張 key frame 都帶 sequence header
      av1.idrPeriod = params.idr_period;
      av1.chromaFormatIDC = params.chroma_format_idc;
      av1.maxNumRefFramesInDPB = params.max_num_ref_frames;
      av1.numFwdRefs = static_cast<NV_ENC_NUM_REF_FRAMES>(params.num_ref_l0);
      av1.enableIntraRefresh = params.enable_intra_refresh ? 1u : 0u;
      av1.intraRefreshCnt = params.intra_refresh_cnt;
      av1.intraRefreshPeriod = params.intra_refresh_period;
      av1.outputBitDepth = NV_ENC_BIT_DEPTH_8;
      av1.inputBitDepth = NV_ENC_BIT_DEPTH_8;
      // §VR-COLOR-RANGE：AV1 的色彩描述在 sequence header（對應 HEVC 的 VUI）
      av1.colorPrimaries = static_cast<NV_ENC_VUI_COLOR_PRIMARIES>(params.colour_primaries);
      av1.transferCharacteristics = static_cast<NV_ENC_VUI_TRANSFER_CHARACTERISTIC>(params.transfer_characteristics);
      av1.matrixCoefficients = static_cast<NV_ENC_VUI_MATRIX_COEFFS>(params.colour_matrix);
      av1.colorRange = params.full_range ? 1u : 0u;
      av1.chromaSamplePosition = 1;

      ip.version = NV_ENC_INITIALIZE_PARAMS_VER;
      ip.encodeGUID = NV_ENC_CODEC_AV1_GUID;
      ip.presetGUID = NV_ENC_PRESET_P1_GUID;
      ip.tuningInfo = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;
      ip.encodeWidth = params.width;
      ip.darWidth = params.width;
      ip.maxEncodeWidth = params.width;
      ip.encodeHeight = params.height;
      ip.darHeight = params.height;
      ip.maxEncodeHeight = params.height;
      ip.frameRateNum = params.fps;
      ip.frameRateDen = 1;
      ip.enablePTD = params.enable_ptd ? 1u : 0u;
      ip.encodeConfig = &cfg;
    }

    GUID preset_guid(int preset) {
      switch (preset) {
        case 2:
          return NV_ENC_PRESET_P2_GUID;
        case 3:
          return NV_ENC_PRESET_P3_GUID;
        case 4:
          return NV_ENC_PRESET_P4_GUID;
        case 5:
          return NV_ENC_PRESET_P5_GUID;
        case 6:
          return NV_ENC_PRESET_P6_GUID;
        case 7:
          return NV_ENC_PRESET_P7_GUID;
        default:
          return NV_ENC_PRESET_P1_GUID;
      }
    }

    // §VR-CUDA-TUNE：apply_hevc／apply_av1 之後呼叫。內建值時 presetGUID 仍是 P1、其他欄位都不碰。
    // 跟 nvenc_base 刻意不同的地方寫在 nvenc_cuda_tune.h 檔頭。
    void apply_tune(NV_ENC_CONFIG &cfg, NV_ENC_INITIALIZE_PARAMS &ip, const ::nvenc::cuda_tune::tune_t &tune) {
      ip.presetGUID = preset_guid(tune.preset);
      if (tune.preset > 1) {
        // 照 nvenc_base：較慢的 preset 不可以帶進 lookahead 或重排，VR 一張都不能多等。P1 維持它原本帶的值
        cfg.rcParams.enableLookahead = 0;
        cfg.rcParams.zeroReorderDelay = 1;
        cfg.rcParams.lowDelayKeyFrameScale = 1;
      }
      if (tune.two_pass) {
        cfg.rcParams.multiPass = *tune.two_pass == ::nvenc::nvenc_two_pass::quarter_resolution ? NV_ENC_TWO_PASS_QUARTER_RESOLUTION :
                                 *tune.two_pass == ::nvenc::nvenc_two_pass::full_resolution    ? NV_ENC_TWO_PASS_FULL_RESOLUTION :
                                                                                                 NV_ENC_MULTI_PASS_DISABLED;
      }
      if (tune.spatial_aq) {
        cfg.rcParams.enableAQ = *tune.spatial_aq ? 1u : 0u;
      }
#if NVENCAPI_MAJOR_VERSION >= 13
      switch (tune.split) {
        case ::nvenc::nvenc_split_encode::disabled:
          break;
        case ::nvenc::nvenc_split_encode::auto_mode:
          ip.splitEncodeMode = NV_ENC_SPLIT_AUTO_MODE;
          break;
        case ::nvenc::nvenc_split_encode::auto_forced:
          ip.splitEncodeMode = NV_ENC_SPLIT_AUTO_FORCED_MODE;
          break;
        case ::nvenc::nvenc_split_encode::two:
          ip.splitEncodeMode = NV_ENC_SPLIT_TWO_FORCED_MODE;
          break;
        case ::nvenc::nvenc_split_encode::three:
          ip.splitEncodeMode = NV_ENC_SPLIT_THREE_FORCED_MODE;
          break;
        case ::nvenc::nvenc_split_encode::native_off:
          ip.splitEncodeMode = NV_ENC_SPLIT_DISABLE_MODE;
          break;
      }
#endif
    }

    // §VR-CUDA-TUNE：退過的級數（整個行程共用，nvenc_cuda_tune.h 的 level_memory_t）。鍵是裝置、尺寸、幀率、格式與使用者的設定
    struct TuneMemory {
      std::mutex mu;
      ::nvenc::cuda_tune::level_memory_t levels;
    };

    TuneMemory &tune_memory() {
      static TuneMemory memory;
      return memory;
    }

    double steady_seconds() {
      return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    GUID codec_guid(VideoCodec codec) {
      return codec == VideoCodec::Av1 ? NV_ENC_CODEC_AV1_GUID : NV_ENC_CODEC_HEVC_GUID;
    }

    const char *codec_label(VideoCodec codec) {
      return codec == VideoCodec::Av1 ? "av1" : "hevc";
    }

    /// §VR-WIN-AV1：已開的 NVENC session 支援的 encode GUID 裡有沒有 want。查不到清單回 -1
    int session_has_codec(NvencApi &nv, void *encoder, const GUID &want) {
      if (nv.fn.nvEncGetEncodeGUIDCount == nullptr || nv.fn.nvEncGetEncodeGUIDs == nullptr) {
        return -1;
      }
      uint32_t count = 0;
      if (nv.fn.nvEncGetEncodeGUIDCount(encoder, &count) != NV_ENC_SUCCESS) {
        return -1;
      }
      std::vector<GUID> guids(count);
      uint32_t got = 0;
      if (count > 0 && nv.fn.nvEncGetEncodeGUIDs(encoder, guids.data(), count, &got) != NV_ENC_SUCCESS) {
        return -1;
      }
      for (uint32_t i = 0; i < got && i < count; ++i) {
        if (std::memcmp(&guids[i], &want, sizeof(GUID)) == 0) {
          return 1;
        }
      }
      return 0;
    }

    void disable_intra(HevcParams &params) {
      params.enable_intra_refresh = false;
      params.single_slice_intra_refresh = false;
      params.output_recovery_point_sei = false;
      params.intra_refresh_cnt = 0;
      params.intra_refresh_period = 0;
      params.periodic_intra_refresh = false;
    }

  }  // namespace

  HevcParams assemble_hevc_params(const EncoderRequest &request) {
    HevcParams params;
    params.cuda_device = request.cuda_device;
    params.width = request.width;
    params.height = request.height;
    params.fps = request.fps;
    params.buffer_format = buffer_format_of(request.pixel);
    if (request.width == 0 || request.height == 0 || request.width > 16384 || request.height > 16384) {
      params.error = "width or height out of range";
      return params;
    }
    if ((request.width % 2u) != 0u || (request.height % 2u) != 0u) {
      params.error = "width and height must be even";
      return params;
    }
    if (request.fps < 1 || request.fps > 240) {
      params.error = "fps out of range";
      return params;
    }
    if (request.bitrate_kbps == 0 || request.bitrate_kbps > 800000u) {
      params.error = "bitrate_kbps out of range";
      return params;
    }
    if (request.cuda_device < 0) {
      params.error = "cuda device out of range";
      return params;
    }

    params.average_bitrate_bps = request.bitrate_kbps * 1000u;
    params.max_bitrate_bps = params.average_bitrate_bps;
    params.tune = request.tune;
    // 內建值是 +0%＝一張（§VR-CUDA-TUNE：nvenc_vbv_increase 有寫才放大）
    params.vbv_buffer_size = ::nvenc::vbv_bits(params.average_bitrate_bps, static_cast<int>(request.fps), ::nvenc::vbv_percentage_increase_for(false, request.tune.vbv_increase_pct));
    params.vbv_initial_delay = params.vbv_buffer_size;
    params.gop_length = kGopInfinite;
    params.frame_interval_p = 1;
    params.idr_period = kGopInfinite;
    params.repeat_sps_pps = true;
    params.chroma_format_idc = 1;
    params.max_num_ref_frames = request.max_ref_frames == 0 ? 5u : std::clamp<uint32_t>(request.max_ref_frames, 2u, 15u);
    params.num_ref_l0 = 1;
    params.rate_control_mode = kRateControlCbr;
    params.enable_ptd = true;
    params.video_signal_type_present = true;
    params.video_format = kVuiVideoFormatUnspecified;
    params.full_range = request.full_range;
    params.periph_qp_delta = request.periph_qp_delta;  // §VR-FOVEA-QP
    params.periph_rows = request.periph_rows;
    params.colour_description_present = true;
    params.colour_primaries = kVuiBt709;
    params.transfer_characteristics = kVuiBt709;
    params.colour_matrix = kVuiBt709;

    if (request.vr_intra_refresh) {
      uint32_t cnt = request.intra_refresh_cnt == 0 ? 8u : request.intra_refresh_cnt;
      if (cnt < 2u) {
        cnt = 2u;
      }
      if (cnt > 60u) {
        cnt = 60u;
      }
      params.periodic_intra_refresh = request.intra_refresh_period > 0;
      uint32_t period = params.periodic_intra_refresh ? request.intra_refresh_period : kIntraPeriodOff;
      if (period <= cnt) {
        period = cnt + 1u;
      }
      params.enable_intra_refresh = true;
      params.intra_refresh_cnt = cnt;
      params.intra_refresh_period = period;
      params.single_slice_intra_refresh = true;
      params.output_recovery_point_sei = true;
    }
    if (request.codec == VideoCodec::Av1) {
      // §VR-WIN-AV1：比照 nvenc_base.cpp 的 §VR-AV1-CBR（VR 場次的 AV1）。HEVC 上面的值不動
      params.codec = VideoCodec::Av1;
      params.average_bitrate_bps = av1_cbr_average_bps(params.max_bitrate_bps);
      // §VR-AV1-IDR-QUALITY（2026-12-14，Windows nvenc_base 的 c776a943 補到這條路）：VBV 從縮放後的一張改成兩張。
      // CBR＋單幀 VBV 時恢復 IDR 只拿得到一張 P 幀的預算（host 離線量 46 KB、比前後掉 8.3 dB；2 幀 96 KB、掉 3.5 dB）。
      // 這個編碼器只有 VR 用，AV1 分支一定是 VR＋AV1；HEVC 維持一張（test_nvenc_params 鎖著）
      params.vbv_buffer_size = ::nvenc::vbv_bits(params.average_bitrate_bps, static_cast<int>(request.fps), ::nvenc::vbv_percentage_increase_for(true, 0));
      params.vbv_initial_delay = params.vbv_buffer_size;
      // AV1 沒有 singleSliceIntraRefresh／recovery point SEI
      params.single_slice_intra_refresh = false;
      params.output_recovery_point_sei = false;
    }
    params.ok = true;
    return params;
  }

  PicParams assemble_pic_params(const HevcParams &session, bool force_idr, uint32_t force_intra_refresh_frames) {
    PicParams pic;
    if (!session.ok) {
      pic.error = session.error != nullptr ? session.error : "encoder params not ok";
      return pic;
    }
    if (force_idr) {
      pic.force_idr = true;
      pic.encode_pic_flags = kPicFlagForceIdr | kPicFlagOutputSpsPps;
      pic.force_intra_refresh_with_frame_cnt = 0;
      pic.ok = true;
      return pic;
    }
    if (force_intra_refresh_frames > 0 && session.enable_intra_refresh) {
      pic.force_intra_refresh_with_frame_cnt = force_intra_refresh_frames;
    }
    pic.ok = true;
    return pic;
  }

  // §REVIEW-1204 U002#2：與 nvenc_base.cpp 的 pin_level_for_reconfigure 同一套抽取（HEVC 部分）。
  // 找 nal_unit_type 33（SPS），跳過 2 bytes NAL 標頭，去掉 emulation prevention（00 00 03 的 03）後取前 13 bytes：
  // [0] vps_id／max_sub_layers／nesting，[1] profile_space(2) tier(1) profile_idc(5)，[2..5] compatibility flags，
  // [6..11] constraint flags，[12] general_level_idc。
  HevcLevelTier parse_hevc_sps_level_tier(const uint8_t *data, size_t size) {
    HevcLevelTier result;
    if (data == nullptr) {
      return result;
    }
    for (size_t i = 0; i + 3 < size; ++i) {
      if (data[i] != 0 || data[i + 1] != 0 || data[i + 2] != 1) {
        continue;
      }
      const size_t nal = i + 3;
      if (((data[nal] >> 1) & 0x3Fu) != 33u) {
        continue;
      }
      uint8_t rbsp[13] {};
      size_t got = 0;
      int zeros = 0;
      for (size_t k = nal + 2; k < size && got < sizeof(rbsp); ++k) {
        if (zeros >= 2 && data[k] <= 1) {
          break;  // 下一個 NAL 的 start code（00 00 00／00 00 01）
        }
        if (zeros >= 2 && data[k] == 3) {
          zeros = 0;
          continue;
        }
        zeros = data[k] == 0 ? zeros + 1 : 0;
        rbsp[got++] = data[k];
      }
      if (got < sizeof(rbsp)) {
        return result;
      }
      result.high_tier = ((rbsp[1] >> 5) & 1u) != 0;
      result.level_idc = rbsp[12];
      result.ok = result.level_idc > 0;
      return result;
    }
    return result;
  }

  struct NvencCuda::Impl {
    std::string error;
    HevcParams params;
    int device_index = -1;
    bool source_bgr = false;
    uint32_t src_width = 0;
    uint32_t src_height = 0;
    CUcontext ctx = nullptr;
    CUstream stream = nullptr;
    CUstream xfer_stream = nullptr;  ///< §VR-ENC-OFFLOAD：強卡→釘住中繼、中繼→第二張卡的 2D 複製，不跟轉換與向量的 stream 排隊
    bool convert_only = false;       ///< §VR-ENC-OFFLOAD：只用來轉 NV12，沒有 NVENC session
    CUmodule module = nullptr;
    CUfunction kernel = nullptr;
    CUfunction kernel_rect = nullptr;  ///< §VR-DUAL-EYE：bgra_to_nv12_rect（有 _v2 時取 _v2），第一次用到才取
    bool kernel_v2 = false;  ///< §VR-COLOR-RANGE：kernel 是 bgra_to_nv12_v2（多一個 full 參數）
    uint32_t rect_x = 0;
    uint32_t rect_w = 0;  ///< 0＝整張
    CUfunction kernel_tile = nullptr;  ///< §VR-DUAL-TILES：bgra_to_nv12_tile_v2，第一次設分塊時才取
    uint32_t tile_w = 0;  ///< 0＝不分塊
    uint32_t tile_h = 0;
    uint32_t tile_render_w = 0;
    uint32_t tile_render_h = 0;
    bool tile_packed = false;  ///< §VR-SINGLE-TILES：分塊是整張（兩眼四塊）；false＝§VR-DUAL-TILES 只有一隻眼的兩塊
    std::string ptx;
    CUdeviceptr nv12 = 0;
    size_t pitch = 0;
    void *encoder = nullptr;
    NV_ENC_CREATE_BITSTREAM_BUFFER bitstream {};
    NV_ENC_REGISTER_RESOURCE registered {};
    bool bitstream_live = false;
    bool registered_live = false;

    // §VR-DUAL-PIPE：第二塊 NV12（enable_double_nv12）。nv12／registered 是第 0 塊、nv12_alt／registered_alt 是第 1 塊。
    // front＝encode_copied／fill 用的那塊，back＝convert 寫的那塊；只有一塊時兩者都是 0
    CUdeviceptr nv12_alt = 0;
    NV_ENC_REGISTER_RESOURCE registered_alt {};
    bool registered_alt_live = false;
    bool alt_registered = false;  ///< alt 已向 NVENC 註冊（convert_only 時只有配置、未註冊）
    int front = 0;
    int back = 0;

    ::nvenc::periph_qp_map_t periph_qp;  ///< §VR-FOVEA-QP：空＝不用。open() 之後不變，每張交同一份

    // §VR-COMPAT：亮度取樣的節流與暫存列（只在 convert 那條執行緒用）
    std::chrono::steady_clock::time_point next_luma_time {};
    uint32_t luma_seq = 0;  ///< 第幾次取樣：每次看不同的幾列（vr::compat::luma_row）
    std::vector<uint8_t> luma_row;

    // §VR-DUAL-CONSIST：兩眼一致性縮圖。只在呼叫端帶 consist_seq（同一幀兩眼共用）時取，不再各自計時。
    static constexpr int kThumbRows = 128;  ///< §DUAL-CONSIST-AREA：縮圖讀回的 Y 列數（open 的釘住緩衝與 sample_thumb 共用）
    uint64_t last_thumb_seq = 0;
    size_t max_pitch = 0;                   ///< 裝置的 CU_DEVICE_ATTRIBUTE_MAX_PITCH（0＝查不到，2D 複製退回逐列）
    std::vector<uint8_t> thumb_rows;        ///< pageable 退路（cuMemHostAlloc 不可用時）
    void *thumb_pinned = nullptr;           ///< 釘住的 host 緩衝：D2H 才是真正的非同步
    size_t thumb_pinned_bytes = 0;

    // §VR-DUAL-MV：這一隻眼的位移估計。launch／finish 在編碼執行緒，跟 convert 那條執行緒只共用 context（各自 push／pop）
    struct Motion {
      bool live = false;
      bool inflight = false;
      bool stale = false;  ///< 上一次等到期限還沒做完、放棄了：GPU 還在用這裡的緩衝，做完之前不能再排
      bool timed = false;  ///< 這一張有記到開始的 event
      MotionView view = MotionView::Whole;
      int x = 0;  ///< 這一隻眼在 NV12 裡的左緣（§VR-SINGLE-MV；雙顯卡是 0）
      viple_mv_params_t p {};
      CUstream stream = nullptr;
      bool own_stream = false;  ///< false＝用另一隻眼那一份的 stream
      CUfunction fn[5] {};  ///< luma、down、search、refine、pack
      CUdeviceptr mem = 0;  ///< 下面各塊都在這一整塊裡
      CUdeviceptr l3[2] {};
      CUdeviceptr l4[2] {};
      CUdeviceptr flow4 = 0;
      CUdeviceptr flow3 = 0;
      CUdeviceptr cells = 0;
      size_t cells_bytes = 0;
      void *host = nullptr;  ///< 釘住的 host 緩衝（結果）
      CUevent ev[2] {};
      int cur = 0;  ///< 這一張寫哪一塊亮度；另一塊是上一張
      bool have_ref = false;  ///< 「上一張」那一塊真的寫過（編碼器重開之後第一張還沒有，緩衝是沒初始化的記憶體）
    };

    Motion motion[2];  ///< Whole 與 LeftEye 用 [0]，RightEye 用 [1]

    static int motion_slot(MotionView view) {
      return view == MotionView::RightEye ? 1 : 0;
    }

    // 呼叫時 context 要在目前執行緒上
    void destroy_motion(Motion &m) {
      CudaApi &cu = cuda_api();
      if (m.stream != nullptr && cu.cuStreamSynchronize != nullptr) {
        cu.cuStreamSynchronize(m.stream);
      }
      if (m.stream != nullptr && m.own_stream && cu.cuStreamDestroy != nullptr) {
        cu.cuStreamDestroy(m.stream);
      }
      for (CUevent &ev : m.ev) {
        if (ev != nullptr && cu.cuEventDestroy != nullptr) {
          cu.cuEventDestroy(ev);
        }
      }
      if (m.host != nullptr && cu.cuMemFreeHost != nullptr) {
        cu.cuMemFreeHost(m.host);
      }
      if (m.mem != 0 && cu.cuMemFree != nullptr) {
        cu.cuMemFree(m.mem);
      }
      m = {};
    }

    CUdeviceptr nv12_at(int index) const {
      return index == 0 ? nv12 : nv12_alt;
    }

    // §VR-DUAL-PIPE：有兩塊時 convert（擷取那條執行緒）跟 encode（管線執行緒）可能同時失敗、同時寫 error
    mutable std::mutex error_mu;

    void store_error(const std::string &text) {
      std::lock_guard lock(error_mu);
      error = text;
    }

    // §REVIEW-1204 U002#2：nvEncReconfigureEncoder 要整份初始化參數，open() 成功時留一份（只在 reconfigure 成功時更新）。
    // stored_init.encodeConfig 指向 stored_cfg；Impl 在 heap 上，位址在整個生命期不變。
    NV_ENC_CONFIG stored_cfg {};
    NV_ENC_INITIALIZE_PARAMS stored_init {};
    bool level_pinned = false;
    uint32_t unpinned_level = 0;
    uint32_t unpinned_tier = 0;
    uint64_t reconfigures = 0;  ///< 這個編碼器成功改過幾次碼率（第一次印 info，之後 debug）

    // §VR-CUDA-TUNE
    std::vector<::nvenc::cuda_tune::tune_t> tune_levels {::nvenc::cuda_tune::tune_t {}};  ///< [0]＝使用者要的，越後面越快
    int tune_level = 0;
    int tune_last = 0;  ///< 還退得到的最後一級（驅動不收中途換設定之後＝tune_level）
    std::string tune_key;

    void remember_tune(int level, bool sticky) const {
      if (level > 0 && !tune_key.empty()) {
        TuneMemory &memory = tune_memory();
        std::lock_guard lock(memory.mu);
        memory.levels.remember(tune_key, level, steady_seconds(), sticky);
      }
    }

    // 編碼參數 → NVENC 的整份設定（open() 與 relax_tune() 共用）。ip.encodeConfig 指向呼叫端的 cfg
    bool build_config(const HevcParams &p, NV_ENC_CONFIG &cfg, NV_ENC_INITIALIZE_PARAMS &ip) const {
      NvencApi &nv = nvenc_api();
      NV_ENC_PRESET_CONFIG preset {};
      preset.version = NV_ENC_PRESET_CONFIG_VER;
      preset.presetCfg.version = NV_ENC_CONFIG_VER;
      if (nv.fn.nvEncGetEncodePresetConfigEx(encoder, codec_guid(p.codec), preset_guid(p.tune.preset), NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset) != NV_ENC_SUCCESS) {
        return false;
      }
      cfg = preset.presetCfg;
      ip = {};
      if (p.codec == VideoCodec::Av1) {
        apply_av1(cfg, ip, p);
      } else {
        apply_hevc(cfg, ip, p);
      }
      apply_tune(cfg, ip, p.tune);
      return true;
    }

    // §VR-RFI：作廢參考的範圍規則抽至 nvenc_rfi_range.h 與 nvenc_base 共用
    ::nvenc::rfi_range_t rfi_range;

    struct Slot {
      CUexternalMemory memory = nullptr;
      CUmipmappedArray mip = nullptr;  ///< §REVIEW-1203 #27：要在 cuDestroyExternalMemory 之前釋放
      CUsurfObject surf = 0;
    };

    Slot slots[3] {};

    void set_error(const std::string &text) {
      store_error(text);
      // 成員 error 會蓋掉 logging.h 的全域 logger。
      BOOST_LOG(::error) << "[VIPLE-VR-LINUX] " << text;
    }

    bool push() {
      CudaApi &cu = cuda_api();
      if (cu.cuCtxPushCurrent(ctx) != CUDA_SUCCESS) {
        set_error("cuCtxPushCurrent failed");
        return false;
      }
      return true;
    }

    void pop() {
      CUcontext dumped = nullptr;
      cuda_api().cuCtxPopCurrent(&dumped);
    }

    // 還沒有遊戲畫面時送的畫面：純黑（2026-12-07 起）。以前多一條每幀橫移 8 px 的亮條當「串流還活著」的開發指標，
    // 但使用者在頭盔裡等遊戲開起來時看到一條白條掃過去會以為壞了；串流是否活著改看 log 與 client 的連線狀態。
    bool fill_current(uint64_t phase) {
      (void) phase;
      return fill_buffer(nv12_at(front));
    }

    // §VR-DUAL-PIPE：指定哪一塊（enable_double_nv12 清第二塊也用這個）
    bool fill_buffer(CUdeviceptr target) {
      CudaApi &cu = cuda_api();
      if (cu.cuMemsetD2D8Async == nullptr || target == 0 || stream == nullptr || params.width == 0 || params.height < 2) {
        return false;
      }
      const CUresult y = cu.cuMemsetD2D8Async(target, pitch, params.full_range ? 0 : 16, params.width, params.height, stream);
      const CUresult uv = cu.cuMemsetD2D8Async(target + pitch * params.height, pitch, 128, params.width, params.height / 2, stream);
      const CUresult synced = cu.cuStreamSynchronize(stream);
      return y == CUDA_SUCCESS && uv == CUDA_SUCCESS && synced == CUDA_SUCCESS;
    }

    struct LumaSample {
      int mean = -1;
      int max = -1;
    };

    // §VR-COMPAT：稀疏亮度取樣。約每秒一次，在 convert 剛同步完成、context 還 push 著時呼叫（不用額外同步）。
    // 取 Y 平面 8 條等距的列（各 params.width bytes，約 4–16 KB 的 D2H），每列再每 4 個 byte 取 1 個，回平均與最大值（0–255）。
    // 讀的是這次 convert 剛寫的那塊（呼叫端傳入 y_plane），不經 front／back，所以不會碰到 encode 正在編的那塊。
    // 任何失敗回 {-1, -1}（不影響轉換結果）。
    LumaSample sample_luma(CUdeviceptr y_plane) {
      const auto now = std::chrono::steady_clock::now();
      if (now < next_luma_time) {
        return {};
      }
      next_luma_time = now + std::chrono::seconds(1);
      CudaApi &cu = cuda_api();
      if (cu.cuMemcpyDtoHAsync == nullptr || y_plane == 0 || stream == nullptr || params.width < 16 || params.height < 16) {
        return {};
      }
      constexpr int kRows = 8;
      luma_row.resize(params.width);
      uint64_t sum = 0;
      uint64_t count = 0;
      int max_y = 0;
      for (int i = 0; i < kRows; ++i) {
        const size_t row = static_cast<size_t>(::vr::compat::luma_row(i, kRows, static_cast<int>(params.height), luma_seq));
        if (cu.cuMemcpyDtoHAsync(luma_row.data(), y_plane + pitch * row, params.width, stream) != CUDA_SUCCESS || cu.cuStreamSynchronize(stream) != CUDA_SUCCESS) {
          return {};
        }
        for (size_t x = 0; x < params.width; x += 4) {
          const int v = static_cast<int>(luma_row[x]);
          sum += static_cast<uint64_t>(v);
          max_y = std::max(max_y, v);
          ++count;
        }
      }
      if (count == 0) {
        return {};
      }
      ++luma_seq;
      return {static_cast<int>(sum / count), max_y};
    }

    // 分塊用的 kernel（§VR-DUAL-TILES、§VR-SINGLE-TILES 共用）。舊的 PTX 沒有這個入口時回 false
    bool ensure_tile_kernel(const char *who) {
      if (!kernel_v2) {
        set_error(std::string(who) + ": old PTX (no _v2 entries)");
        return false;
      }
      if (kernel_tile != nullptr) {
        return true;
      }
      if (!push()) {
        return false;
      }
      const CUresult found = cuda_api().cuModuleGetFunction(&kernel_tile, module, "bgra_to_nv12_tile_v2");
      pop();
      if (found != CUDA_SUCCESS) {
        kernel_tile = nullptr;
        set_error("PTX has no bgra_to_nv12_tile_v2");
        return false;
      }
      return true;
    }

    // §DUAL-CONSIST-AREA：抓 kThumbRows（128）條等距 Y 列（2160 時約 270 KB）回 CPU，交給 thumb_from_y_rows() 做面積平均成 64×64。
    // 原本 16 列＋每格 2 點的點取樣混疊嚴重，2026-12-20 錄影重算 128 列整格平均後 grad 最低從 0.15 升到 0.61。
    // 等距列以單次 cuMemcpy2DAsync（來源 pitch＝pitch * step、起點加進 srcDevice、srcY 留 0）搬進釘住緩衝後同步一次；
    // 沒有 cuMemcpy2DAsync、查不到上限或 pitch * step 超過 CU_DEVICE_ATTRIBUTE_MAX_PITCH 時退回逐列 cuMemcpyDtoHAsync。
    // 跟亮度取樣同一個時機（convert 剛同步完、context 還 push 著）；只有呼叫端帶 consist_seq（兩眼同一個序號）時才取，
    // 同一個序號在這隻眼只取一次。任何失敗回 ok=false（不影響轉換結果）。
    struct ThumbSample {
      bool ok = false;
      uint64_t seq = 0;
      double ms = 0;
      vr::compat::thumb_t thumb {};
    };

    ThumbSample sample_thumb(CUdeviceptr y_plane, uint64_t consist_seq) {
      ThumbSample r;
      if (consist_seq == 0 || consist_seq == last_thumb_seq) {
        return r;
      }
      last_thumb_seq = consist_seq;
      const auto t0 = std::chrono::steady_clock::now();
      CudaApi &cu = cuda_api();
      if ((cu.cuMemcpy2DAsync == nullptr && cu.cuMemcpyDtoHAsync == nullptr) || y_plane == 0 || stream == nullptr || params.width < 128 || params.height < static_cast<uint32_t>(kThumbRows) || pitch < params.width) {
        return r;
      }
      const size_t step = static_cast<size_t>(params.height) / static_cast<size_t>(kThumbRows);
      if (step == 0) {
        return r;
      }
      const size_t first_row = (static_cast<size_t>(params.height) - step * static_cast<size_t>(kThumbRows - 1)) / 2u;
      const size_t bytes = static_cast<size_t>(kThumbRows) * params.width;
      uint8_t *dst = nullptr;
      if (thumb_pinned != nullptr && thumb_pinned_bytes >= bytes) {
        dst = static_cast<uint8_t *>(thumb_pinned);
      } else {
        thumb_rows.resize(bytes);
        dst = thumb_rows.data();
      }
      const size_t src_pitch = pitch * step;
      const bool use_2d = cu.cuMemcpy2DAsync != nullptr && max_pitch > 0 && src_pitch <= max_pitch;
      if (use_2d) {
        CUDA_MEMCPY2D copy {};
        copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        copy.srcDevice = y_plane + pitch * first_row;
        copy.srcPitch = src_pitch;
        copy.dstMemoryType = CU_MEMORYTYPE_HOST;
        copy.dstHost = dst;
        copy.dstPitch = params.width;
        copy.WidthInBytes = params.width;
        copy.Height = static_cast<size_t>(kThumbRows);
        if (cu.cuMemcpy2DAsync(&copy, stream) != CUDA_SUCCESS) {
          cu.cuStreamSynchronize(stream);  // 不要讓後續的緩衝重用／釋放碰到還在跑的複製
          return r;
        }
      } else {
        if (cu.cuMemcpyDtoHAsync == nullptr) {
          return r;
        }
        for (int i = 0; i < kThumbRows; ++i) {
          const size_t row = first_row + static_cast<size_t>(i) * step;
          if (cu.cuMemcpyDtoHAsync(dst + static_cast<size_t>(i) * params.width, y_plane + pitch * row, params.width, stream) != CUDA_SUCCESS) {
            cu.cuStreamSynchronize(stream);  // 不要讓後續的緩衝重用／釋放碰到還在跑的複製
            return r;
          }
        }
      }
      if (cu.cuStreamSynchronize(stream) != CUDA_SUCCESS) {
        return r;
      }
      if (!vr::compat::thumb_from_y_rows(dst, params.width, static_cast<int>(params.width), static_cast<int>(params.height), kThumbRows, r.thumb)) {
        return r;
      }
      const auto t1 = std::chrono::steady_clock::now();
      r.ok = true;
      r.seq = consist_seq;
      r.ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
      return r;
    }

    void destroy_slots() {
      CudaApi &cu = cuda_api();
      for (Slot &slot : slots) {
        if (slot.surf != 0 && cu.cuSurfObjectDestroy != nullptr) {
          cu.cuSurfObjectDestroy(slot.surf);
          slot.surf = 0;
        }
        if (slot.mip != nullptr && cu.cuMipmappedArrayDestroy != nullptr) {
          cu.cuMipmappedArrayDestroy(slot.mip);
        }
        slot.mip = nullptr;
        if (slot.memory != nullptr && cu.cuDestroyExternalMemory != nullptr) {
          cu.cuDestroyExternalMemory(slot.memory);
          slot.memory = nullptr;
        }
      }
    }

    // §REVIEW-1204 U002#2（比照 nvenc_base.cpp 的 §SF-PARAMSETS）：level／tier 交給 NVENC 自動選時，中途改碼率會讓它照新碼率
    // 重選，下一張 IDR 的 VPS／SPS 就跟著變；Steam Frame 的硬體解碼器（iris＋v4l2m2m）看到參數集改變會永久卡住。
    // 初始化之後讀回實際寫出的 SPS，把 level／tier 寫死進 reconfigure 用的設定。碼率只在建立值（vr_abr_ceiling_kbps）以下調，
    // 建立時選出的 level／tier 夠用。讀不到就不固定（照舊自動選），只記 warning。呼叫時 CUDA context 要在目前執行緒上。
    void pin_level_for_reconfigure() {
      level_pinned = false;
      if (params.codec == VideoCodec::Av1) {
        pin_av1_level_for_reconfigure();
        return;
      }
      NV_ENC_CONFIG_HEVC &hevc = stored_cfg.encodeCodecConfig.hevcConfig;
      if (hevc.level != NV_ENC_LEVEL_AUTOSELECT) {
        return;  // 已經明確指定，本來就不會變
      }
      NvencApi &nv = nvenc_api();
      if (nv.fn.nvEncGetSequenceParams == nullptr) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] nvEncGetSequenceParams missing; HEVC level not pinned (a bitrate change may change the SPS)";
        return;
      }
      std::vector<uint8_t> header(1024);
      uint32_t header_size = 0;
      NV_ENC_SEQUENCE_PARAM_PAYLOAD payload {};
      payload.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
      payload.inBufferSize = static_cast<uint32_t>(header.size());
      payload.spsppsBuffer = header.data();
      payload.outSPSPPSPayloadSize = &header_size;
      if (nv.fn.nvEncGetSequenceParams(encoder, &payload) != NV_ENC_SUCCESS) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] nvEncGetSequenceParams failed; HEVC level not pinned (a bitrate change may change the SPS)";
        return;
      }
      const HevcLevelTier parsed = parse_hevc_sps_level_tier(header.data(), std::min<size_t>(header_size, header.size()));
      if (!parsed.ok) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] SPS not found in the sequence header (" << header_size << " bytes); HEVC level not pinned";
        return;
      }
      unpinned_level = hevc.level;
      unpinned_tier = hevc.tier;
      hevc.level = parsed.level_idc;
      hevc.tier = parsed.high_tier ? NV_ENC_TIER_HEVC_HIGH : NV_ENC_TIER_HEVC_MAIN;
      level_pinned = true;
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] pinned HEVC level_idc=" << parsed.level_idc << " tier=" << (parsed.high_tier ? "high" : "main")
                      << " for mid-stream bitrate changes";
    }

    // §VR-WIN-AV1：AV1 版（nvenc_base.cpp 的 pin_level_for_reconfigure 的 AV1 分支）：sequence header 的 seq_level_idx／seq_tier
    // 寫回 av1Config.level／tier（NVENC 的列舉值與 seq_level_idx 相同）。sequence params 直接是 OBU，不用找起始碼
    void pin_av1_level_for_reconfigure() {
      NV_ENC_CONFIG_AV1 &av1 = stored_cfg.encodeCodecConfig.av1Config;
      if (av1.level != NV_ENC_LEVEL_AV1_AUTOSELECT) {
        return;
      }
      NvencApi &nv = nvenc_api();
      if (nv.fn.nvEncGetSequenceParams == nullptr) {
        BOOST_LOG(warning) << "[VIPLE-VR-WINRT] nvEncGetSequenceParams missing; AV1 level not pinned (a bitrate change may change the sequence header)";
        return;
      }
      std::vector<uint8_t> header(1024);
      uint32_t header_size = 0;
      NV_ENC_SEQUENCE_PARAM_PAYLOAD payload {};
      payload.version = NV_ENC_SEQUENCE_PARAM_PAYLOAD_VER;
      payload.inBufferSize = static_cast<uint32_t>(header.size());
      payload.spsppsBuffer = header.data();
      payload.outSPSPPSPayloadSize = &header_size;
      if (nv.fn.nvEncGetSequenceParams(encoder, &payload) != NV_ENC_SUCCESS) {
        BOOST_LOG(warning) << "[VIPLE-VR-WINRT] nvEncGetSequenceParams failed; AV1 level not pinned (a bitrate change may change the sequence header)";
        return;
      }
      nvenc_av1::seq_header_info parsed;
      if (!nvenc_av1::parse_sequence_params(header.data(), std::min<size_t>(header_size, header.size()), parsed) || parsed.seq_level_idx == 0) {
        BOOST_LOG(warning) << "[VIPLE-VR-WINRT] AV1 sequence header not found (" << header_size << " bytes); AV1 level not pinned";
        return;
      }
      unpinned_level = av1.level;
      unpinned_tier = av1.tier;
      av1.level = parsed.seq_level_idx;
      av1.tier = parsed.seq_tier ? NV_ENC_TIER_AV1_1 : NV_ENC_TIER_AV1_0;
      level_pinned = true;
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] pinned AV1 seq_level_idx=" << parsed.seq_level_idx << " tier=" << (parsed.seq_tier ? "high" : "main")
                      << " for mid-stream bitrate changes";
    }
  };

  NvencCuda::NvencCuda():
      impl_(new Impl) {
  }

  NvencCuda::~NvencCuda() {
    close();
    delete impl_;
    impl_ = nullptr;
  }

  int NvencCuda::find_device_by_uuid(const uint8_t uuid[16], char *name, size_t name_len, std::string *error) {
    if (name != nullptr && name_len > 0) {
      name[0] = '\0';
    }
    CudaApi &cu = cuda_api();
    if (!cu.ready) {
      if (error != nullptr) {
        *error = cu.error.empty() ? "libcuda.so.1 is not loaded" : cu.error;
      }
      return -1;
    }
    if (cu.cuInit(0) != CUDA_SUCCESS) {
      if (error != nullptr) {
        *error = "cuInit failed";
      }
      return -1;
    }
    int count = 0;
    if (cu.cuDeviceGetCount(&count) != CUDA_SUCCESS) {
      if (error != nullptr) {
        *error = "cuDeviceGetCount failed";
      }
      return -1;
    }
    for (int index = 0; index < count; ++index) {
      CUdevice device = 0;
      if (cu.cuDeviceGet(&device, index) != CUDA_SUCCESS) {
        continue;
      }
      CUuuid got {};
      if (cu.cuDeviceGetUuid(&got, device) != CUDA_SUCCESS) {
        continue;
      }
      if (std::memcmp(got.bytes, uuid, 16) != 0) {
        continue;
      }
      if (name != nullptr && name_len > 0) {
        cu.cuDeviceGetName(name, static_cast<int>(name_len), device);
        name[name_len - 1] = '\0';
      }
      return index;
    }
    if (error != nullptr) {
      *error = "no CUDA device matches the capture UUID";
    }
    return -1;
  }

#if defined(_WIN32)
  int NvencCuda::find_device_by_luid(uint32_t luid_low, int32_t luid_high, std::string *error) {
    CudaApi &cu = cuda_api();
    if (!cu.ready || cu.cuDeviceGetLuid == nullptr) {
      if (error != nullptr) {
        *error = !cu.ready ? (cu.error.empty() ? std::string("nvcuda.dll is not loaded") : cu.error) : std::string("cuDeviceGetLuid not available");
      }
      return -1;
    }
    int count = 0;
    if (cu.cuInit(0) != CUDA_SUCCESS || cu.cuDeviceGetCount(&count) != CUDA_SUCCESS) {
      if (error != nullptr) {
        *error = "cuInit/cuDeviceGetCount failed";
      }
      return -1;
    }
    for (int index = 0; index < count; ++index) {
      CUdevice device = 0;
      if (cu.cuDeviceGet(&device, index) != CUDA_SUCCESS) {
        continue;
      }
      char luid[8] {};
      unsigned int mask = 0;
      if (cu.cuDeviceGetLuid(luid, &mask, device) != CUDA_SUCCESS) {
        continue;
      }
      // LUID 的版面：LowPart（DWORD）在前、HighPart（LONG）在後，跟 DXGI 的 AdapterLuid 相同
      uint32_t low = 0;
      int32_t high = 0;
      std::memcpy(&low, luid, sizeof(low));
      std::memcpy(&high, luid + sizeof(low), sizeof(high));
      if (low == luid_low && high == luid_high) {
        return index;
      }
    }
    if (error != nullptr) {
      *error = "no CUDA device matches the adapter LUID";
    }
    return -1;
  }
#endif

  int NvencCuda::device_count() {
    CudaApi &cu = cuda_api();
    if (!cu.ready || cu.cuInit(0) != CUDA_SUCCESS) {
      return 0;
    }
    int count = 0;
    if (cu.cuDeviceGetCount(&count) != CUDA_SUCCESS || count < 0) {
      return 0;
    }
    return count;
  }

  // §XID-ATTRIB：CUDA 裝置的 PCI 位址（"0000:01:00.0"）。不需要 context。
  bool NvencCuda::device_pci_bus_id(int device, char *out, size_t len) {
    if (out == nullptr || len == 0) {
      return false;
    }
    out[0] = '\0';
    CudaApi &cu = cuda_api();
    if (!cu.ready || !cu.cuDeviceGetPCIBusId || cu.cuInit(0) != CUDA_SUCCESS) {
      return false;
    }
    CUdevice dev = 0;
    if (cu.cuDeviceGet(&dev, device) != CUDA_SUCCESS) {
      return false;
    }
    if (cu.cuDeviceGetPCIBusId(out, static_cast<int>(len), dev) != CUDA_SUCCESS) {
      out[0] = '\0';
      return false;
    }
    return out[0] != '\0';
  }

  int NvencCuda::av1_support(int cuda_device, std::string *why) {
    auto set_why = [&](const std::string &text) {
      if (why != nullptr) {
        *why = text;
      }
    };
    // 結果只在查到（0 或 1）時快取；查不到（-1）下次再試
    static std::mutex cache_mu;
    static std::map<int, int> cache;
    {
      std::lock_guard lock(cache_mu);
      if (const auto it = cache.find(cuda_device); it != cache.end()) {
        return it->second;
      }
    }
    CudaApi &cu = cuda_api();
    NvencApi &nv = nvenc_api();
    if (!cu.ready) {
      set_why(cu.error.empty() ? "CUDA is not loaded" : cu.error);
      return -1;
    }
    if (!nv.ready) {
      set_why(nv.error.empty() ? "NVENC is not loaded" : nv.error);
      return -1;
    }
    int count = 0;
    if (cuda_device < 0 || cu.cuInit(0) != CUDA_SUCCESS || cu.cuDeviceGetCount(&count) != CUDA_SUCCESS || cuda_device >= count) {
      set_why("cuda device " + std::to_string(cuda_device) + " is not present");
      return -1;
    }
    CUdevice device = 0;
    if (cu.cuDeviceGet(&device, cuda_device) != CUDA_SUCCESS) {
      set_why("cuDeviceGet failed");
      return -1;
    }
    CUcontext ctx = nullptr;
    if (cu.cuCtxCreate(&ctx, 0, device) != CUDA_SUCCESS || ctx == nullptr) {
      set_why("cuCtxCreate failed");
      return -1;
    }
    int result = -1;
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session {};
    session.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    session.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    session.device = ctx;
    session.apiVersion = NVENCAPI_VERSION;
    void *encoder = nullptr;
    const NVENCSTATUS opened = nv.open_session_ex(session, &encoder);
    if (opened == NV_ENC_SUCCESS && encoder != nullptr) {
      result = session_has_codec(nv, encoder, NV_ENC_CODEC_AV1_GUID);
      if (result < 0) {
        set_why("nvEncGetEncodeGUIDs failed");
      }
      nv.fn.nvEncDestroyEncoder(encoder);
    } else {
      set_why("nvEncOpenEncodeSessionEx failed (status " + std::to_string(static_cast<int>(opened)) + ")");
    }
    CUcontext dumped = nullptr;
    cu.cuCtxPopCurrent(&dumped);
    cu.cuCtxDestroy(ctx);
    if (result >= 0) {
      std::lock_guard lock(cache_mu);
      cache[cuda_device] = result;
    }
    return result;
  }

  bool NvencCuda::open(const EncoderRequest &request, const std::string &ptx_path) {
    return open_impl(request, ptx_path, false);
  }

  bool NvencCuda::open_convert_only(const EncoderRequest &request, const std::string &ptx_path) {
    return open_impl(request, ptx_path, true);
  }

  bool NvencCuda::open_impl(const EncoderRequest &request, const std::string &ptx_path, bool convert_only) {
    impl_->params = assemble_hevc_params(request);
    if (!impl_->params.ok) {
      impl_->set_error(impl_->params.error != nullptr ? impl_->params.error : "assemble_hevc_params failed");
      return false;
    }
    if (request.pixel != PixelInput::Nv12) {
      impl_->set_error(std::string("P1 encoder only implements NV12 via PTX; ") + pixel_name(request.pixel) + " is assembly-only");
      return false;
    }
    if (impl_->ctx != nullptr || impl_->encoder != nullptr) {
      impl_->set_error("encoder already open");
      return false;
    }

    CudaApi &cu = cuda_api();
    NvencApi &nv = nvenc_api();
    if (!cu.ready) {
      impl_->set_error(cu.error.empty() ? "libcuda.so.1 is not loaded" : cu.error);
      return false;
    }
    if (!convert_only && !nv.ready) {
      impl_->set_error(nv.error.empty() ? "libnvidia-encode.so.1 is not loaded" : nv.error);
      return false;
    }
    if (cu.cuInit(0) != CUDA_SUCCESS) {
      impl_->set_error("cuInit failed");
      return false;
    }
    int count = 0;
    if (cu.cuDeviceGetCount(&count) != CUDA_SUCCESS || request.cuda_device >= count) {
      impl_->set_error("cuda device index is not present");
      return false;
    }
    CUdevice device = 0;
    if (cu.cuDeviceGet(&device, request.cuda_device) != CUDA_SUCCESS) {
      impl_->set_error("cuDeviceGet failed");
      return false;
    }
    impl_->max_pitch = 0;
    if (cu.cuDeviceGetAttribute != nullptr) {
      int max_pitch_val = 0;
      if (cu.cuDeviceGetAttribute(&max_pitch_val, kCuDeviceAttributeMaxPitch, device) == CUDA_SUCCESS && max_pitch_val > 0) {
        impl_->max_pitch = static_cast<size_t>(max_pitch_val);
      }
    }

    std::ifstream ptx_in(ptx_path, std::ios::binary);
    if (!ptx_in) {
      impl_->set_error("cannot read PTX " + ptx_path);
      return false;
    }
    std::ostringstream ptx_buf;
    ptx_buf << ptx_in.rdbuf();
    impl_->ptx = ptx_buf.str();
    if (impl_->ptx.empty()) {
      impl_->set_error("PTX is empty");
      return false;
    }
    if (impl_->ptx.back() != '\0') {
      impl_->ptx.push_back('\0');
    }

    if (cu.cuCtxCreate(&impl_->ctx, 0, device) != CUDA_SUCCESS) {
      impl_->ctx = nullptr;
      impl_->set_error("cuCtxCreate failed");
      return false;
    }
    impl_->device_index = request.cuda_device;
    impl_->source_bgr = request.source_bgr;

    // cuCtxCreate 已經把 context 推上目前執行緒。失敗時先彈掉，close() 才不會多推一層。
    auto fail = [&](const std::string &text) {
      impl_->set_error(text);
      if (impl_->ctx != nullptr) {
        CUcontext dumped = nullptr;
        cu.cuCtxPopCurrent(&dumped);
      }
      close();
      return false;
    };

    if (cu.cuModuleLoadData(&impl_->module, impl_->ptx.data()) != CUDA_SUCCESS) {
      return fail("cuModuleLoadData failed");
    }
    // §VR-COLOR-RANGE：新的 PTX 有 _v2（照 full 參數輸出）。舊的 PTX 只有固定 limited 的入口，
    // 這時範圍退回 limited，VUI 照實寫，畫面不會因為標示跟內容不一致而發灰或過黑。
    if (cu.cuModuleGetFunction(&impl_->kernel, impl_->module, "bgra_to_nv12_v2") == CUDA_SUCCESS) {
      impl_->kernel_v2 = true;
    } else {
      impl_->kernel = nullptr;
      impl_->kernel_v2 = false;
      if (cu.cuModuleGetFunction(&impl_->kernel, impl_->module, "bgra_to_nv12") != CUDA_SUCCESS) {
        return fail("PTX has no bgra_to_nv12");
      }
      if (impl_->params.full_range) {
        BOOST_LOG(warning) << "[VIPLE-VR-COLOR] PTX has no bgra_to_nv12_v2 (old PTX); full range requested but encoding limited";
        impl_->params.full_range = false;
      }
    }
    if (cu.cuStreamCreate(&impl_->stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
      return fail("cuStreamCreate failed");
    }
    if (cu.cuMemAllocPitch(&impl_->nv12, &impl_->pitch, request.width, static_cast<size_t>(request.height) * 3u / 2u, 16) != CUDA_SUCCESS) {
      impl_->nv12 = 0;
      return fail("cuMemAllocPitch failed");
    }
    // §DUAL-CONSIST-AREA：先在 open() 配好釘住的縮圖緩衝（kThumbRows 列），不要等到第一次取樣才配
    // （cuMemHostAlloc 第一次要幾毫秒，會讓第一個 thumb= 爆到 4 ms）。
    if (cu.cuMemHostAlloc != nullptr && cu.cuMemFreeHost != nullptr) {
      void *pinned = nullptr;
      const size_t bytes = static_cast<size_t>(Impl::kThumbRows) * request.width;
      if (cu.cuMemHostAlloc(&pinned, bytes, 0) == CUDA_SUCCESS) {
        impl_->thumb_pinned = pinned;
        impl_->thumb_pinned_bytes = bytes;
      }
    }

    impl_->convert_only = convert_only;
    if (convert_only) {
      if (!impl_->fill_current(0)) {
        return fail("fill_nv12 failed");
      }
      impl_->pop();
      BOOST_LOG(info) << "[VIPLE-VR-OFFLOAD] convert-only ready device=" << request.cuda_device << " " << request.width << 'x' << request.height;
      return true;
    }
    if (!init_nvenc(request, false)) {
      CUcontext dumped = nullptr;
      cu.cuCtxPopCurrent(&dumped);
      close();
      return false;
    }
    impl_->pop();
    return true;
  }

  bool NvencCuda::init_nvenc(const EncoderRequest &request, bool preserve_front) {
    NvencApi &nv = nvenc_api();
    CudaApi &cu = cuda_api();
    char device_name[128] = {};
    CUdevice dev = 0;
    if (cu.cuDeviceGet(&dev, impl_->device_index) == CUDA_SUCCESS) {
      cu.cuDeviceGetName(device_name, sizeof(device_name), dev);
    }
    auto fail_nvenc = [&](const std::string &text) {
      impl_->set_error(text);
      if (impl_->encoder != nullptr && nv.ready) {
        if (impl_->registered_live && nv.fn.nvEncUnregisterResource != nullptr) {
          nv.fn.nvEncUnregisterResource(impl_->encoder, impl_->registered.registeredResource);
        }
        if (impl_->alt_registered && nv.fn.nvEncUnregisterResource != nullptr) {
          nv.fn.nvEncUnregisterResource(impl_->encoder, impl_->registered_alt.registeredResource);
        }
        if (impl_->bitstream_live && nv.fn.nvEncDestroyBitstreamBuffer != nullptr) {
          nv.fn.nvEncDestroyBitstreamBuffer(impl_->encoder, impl_->bitstream.bitstreamBuffer);
        }
        if (nv.fn.nvEncDestroyEncoder != nullptr) {
          nv.fn.nvEncDestroyEncoder(impl_->encoder);
        }
      }
      impl_->registered_live = false;
      impl_->alt_registered = false;
      impl_->registered_alt_live = impl_->nv12_alt != 0;
      impl_->bitstream_live = false;
      impl_->encoder = nullptr;
      impl_->registered = {};
      impl_->registered_alt = {};
      impl_->bitstream = {};
      impl_->stored_cfg = {};
      impl_->stored_init = {};
      impl_->level_pinned = false;
      impl_->reconfigures = 0;
      impl_->periph_qp = {};
      impl_->rfi_range.reset();
      impl_->tune_levels = {::nvenc::cuda_tune::tune_t {}};
      impl_->tune_level = impl_->tune_last = 0;
      impl_->tune_key.clear();
      return false;
    };
    NVENCSTATUS open_status = NV_ENC_SUCCESS;
    auto open_session = [&]() {
      if (impl_->encoder != nullptr) {
        nv.fn.nvEncDestroyEncoder(impl_->encoder);
        impl_->encoder = nullptr;
      }
      NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS session {};
      session.version = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
      session.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
      session.device = impl_->ctx;
      session.apiVersion = NVENCAPI_VERSION;
      open_status = nv.open_session_ex(session, &impl_->encoder);
      return open_status == NV_ENC_SUCCESS;
    };
    // 失敗時把 NVENCSTATUS 帶進錯誤（15＝函式表版本不符、10＝記憶體不足）
    auto open_failed = [&](const char *text) {
      return std::string(text) + " (status " + std::to_string(static_cast<int>(open_status)) + ")";
    };
    if (!open_session()) {
      impl_->encoder = nullptr;
      return fail_nvenc(open_failed("nvEncOpenEncodeSessionEx failed"));
    }

    // §VR-WIN-AV1：這張卡（照擷取環的 UUID 選的那張）的 NVENC 沒有 AV1 就明確失敗，不交給 nvEncInitializeEncoder 回一個籠統的錯
    const GUID encode_guid = codec_guid(impl_->params.codec);
    if (impl_->params.codec == VideoCodec::Av1 && session_has_codec(nv, impl_->encoder, encode_guid) == 0) {
      return fail_nvenc(std::string("NVENC on ") + device_name + " has no AV1 encoder");
    }

    auto cap_value = [&](NV_ENC_CAPS cap) {
      NV_ENC_CAPS_PARAM query {};
      query.version = NV_ENC_CAPS_PARAM_VER;
      query.capsToQuery = cap;
      int value = -1;
      if (nv.fn.nvEncGetEncodeCaps(impl_->encoder, encode_guid, &query, &value) != NV_ENC_SUCCESS) {
        return -1;
      }
      return value;
    };

    HevcParams tuned = impl_->params;
    if (tuned.enable_intra_refresh && cap_value(NV_ENC_CAPS_SUPPORT_INTRA_REFRESH) == 0) {
      BOOST_LOG(warning) << "[VIPLE-VR-LINUX] intra refresh unsupported; LOSS recovery will need IDR";
      disable_intra(tuned);
    } else if (tuned.single_slice_intra_refresh && cap_value(NV_ENC_CAPS_SINGLE_SLICE_INTRA_REFRESH) == 0) {
      tuned.single_slice_intra_refresh = false;
    }

    // §VR-CUDA-TUNE
    const auto one_frame_vbv = [](HevcParams &p) {
      p.tune.vbv_increase_pct = 0;
      if (p.codec != VideoCodec::Av1) {
        p.vbv_buffer_size = ::nvenc::vbv_bits(p.average_bitrate_bps, static_cast<int>(p.fps), 0);
        p.vbv_initial_delay = p.vbv_buffer_size;
      }
    };
    if (tuned.tune.vbv_increase_pct > 0 && cap_value(NV_ENC_CAPS_SUPPORT_CUSTOM_VBV_BUF_SIZE) == 0) {
      BOOST_LOG(warning) << "[VIPLE-VR-ENCCFG] device=" << request.cuda_device << " has no custom VBV size; nvenc_vbv_increase is ignored";
      one_frame_vbv(tuned);
    }
    impl_->tune_levels = ::nvenc::cuda_tune::ladder(tuned.tune);
    impl_->tune_last = static_cast<int>(impl_->tune_levels.size()) - 1;
    impl_->tune_key = std::to_string(request.cuda_device) + ' ' + std::to_string(request.width) + 'x' + std::to_string(request.height) + '@' +
                      std::to_string(request.fps) + ' ' + codec_label(request.codec) + ' ' + ::nvenc::cuda_tune::describe(tuned.tune);
    {
      // 同一張卡、同樣的尺寸與設定剛才退過：從退過的那一級開始
      TuneMemory &memory = tune_memory();
      std::lock_guard lock(memory.mu);
      impl_->tune_level = std::min(memory.levels.recall(impl_->tune_key, steady_seconds()), impl_->tune_last);
    }
    tuned.tune = impl_->tune_levels[static_cast<size_t>(impl_->tune_level)];

    HevcParams attempts[10];  // 使用者的設定最多 2 組＋內建值最多 4 組、有無差分圖各一輪
    int attempt_count = 0;
    if (!tuned.tune.built_in()) {
      // 先試使用者的設定（參考緩衝 7 張、5 張各一次）。驅動不收就整組放棄，從內建值照原本的順序試：
      // 不為了畫質設定犧牲 intra refresh、周邊加粗，也不讓編碼器開不起來（雙顯卡會因此退成一張卡）
      attempts[attempt_count++] = tuned;
      if (tuned.max_num_ref_frames > 5u) {
        attempts[attempt_count] = tuned;
        attempts[attempt_count++].max_num_ref_frames = 5u;
      }
      one_frame_vbv(tuned);
      tuned.tune = {};
    }
    const int first_built_in = attempt_count;
    attempts[attempt_count++] = tuned;
    if (tuned.max_num_ref_frames > 5u) {
      // §VR-RFI：加深的參考緩衝驅動不收（level 上限）就先退回 5 張，其他照舊
      HevcParams shallow = tuned;
      shallow.max_num_ref_frames = 5u;
      attempts[attempt_count++] = shallow;
      tuned = shallow;  // 後面拿掉功能的重試也用 5 張
    }
    if (tuned.single_slice_intra_refresh) {
      HevcParams without_slice = tuned;
      without_slice.single_slice_intra_refresh = false;
      attempts[attempt_count++] = without_slice;
    }
    if (tuned.enable_intra_refresh) {
      HevcParams without_intra = tuned;
      disable_intra(without_intra);
      attempts[attempt_count++] = without_intra;
    }
    // §VR-FOVEA-QP：驅動不收差分圖時不要整場開不起來：上面每一組都不行，再不帶差分圖從頭試一輪（其他功能照舊保留）
    if (attempts[0].periph_qp_delta > 0 && attempts[0].periph_rows > 0) {
      for (int i = first_built_in, with_map = attempt_count; i < with_map; ++i) {
        attempts[attempt_count] = attempts[i];
        attempts[attempt_count++].periph_qp_delta = 0;
      }
    }

    bool initialized = false;
    bool tune_refused = false;  // §VR-CUDA-TUNE：驅動不收使用者的設定，用內建值開的
    for (int attempt = 0; attempt < attempt_count; ++attempt) {
      if (attempt > 0) {
        BOOST_LOG(warning) << "[VIPLE-VR-LINUX] retrying encoder init attempt=" << attempt
                           << " intra=" << (attempts[attempt].enable_intra_refresh ? 1 : 0)
                           << " singleSlice=" << (attempts[attempt].single_slice_intra_refresh ? 1 : 0)
                           << " refs=" << attempts[attempt].max_num_ref_frames
                           << " periphQp=" << attempts[attempt].periph_qp_delta
                           << " cfg=" << ::nvenc::cuda_tune::describe(attempts[attempt].tune);
        if (!open_session()) {
          impl_->encoder = nullptr;
          return fail_nvenc(open_failed("nvEncOpenEncodeSessionEx failed on retry"));
        }
      }
      NV_ENC_CONFIG cfg {};
      NV_ENC_INITIALIZE_PARAMS ip {};
      if (!impl_->build_config(attempts[attempt], cfg, ip)) {
        if (attempt < first_built_in) {
          continue;  // §VR-CUDA-TUNE：使用者選的 preset 拿不到，往下試內建值
        }
        return fail_nvenc("nvEncGetEncodePresetConfigEx failed");
      }
      // §VR-FOVEA-QP。cfg 會抄進 stored_cfg，改碼率時照樣帶著
      ::nvenc::periph_qp_map_t periph = ::nvenc::make_periph_qp_map(attempts[attempt].width, attempts[attempt].height, attempts[attempt].codec == VideoCodec::Av1 ? 2 : 1, attempts[attempt].periph_qp_delta, attempts[attempt].periph_rows);
      if (periph.enabled()) {
        cfg.rcParams.qpMapMode = NV_ENC_QP_MAP_DELTA;
      }
      if (nv.fn.nvEncInitializeEncoder(impl_->encoder, &ip) == NV_ENC_SUCCESS) {
        impl_->params = attempts[attempt];
        impl_->periph_qp = std::move(periph);
        if (first_built_in > 0 && attempt >= first_built_in) {
          BOOST_LOG(warning) << "[VIPLE-VR-ENCCFG] device=" << request.cuda_device << " did not accept the configured NVENC settings ("
                             << ::nvenc::cuda_tune::describe(request.tune) << "); using the built-in ones";
          // 內建值就是最快的：算在最後一級，不是 0。雙顯卡只有一張卡不收時，另一隻眼才會退到差一級以內（pair_levels），
          // 不會一眼是使用者的慢設定、一眼是內建值
          impl_->tune_level = impl_->tune_last;
          impl_->tune_key.clear();
          tune_refused = true;
        }
        // §VR-RFI：要多張參考、而且驅動支援作廢參考才算。§VR-AV1-RFI：AV1 也查同一個能力，
        // 用不用由協商決定（neg.rfi；vr_av1_recovery = rfi_hold 才開）
        impl_->params.ref_pic_invalidation = impl_->params.max_num_ref_frames > 1u &&
                                             cap_value(NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) > 0 && nv.fn.nvEncInvalidateRefFrames != nullptr;
        impl_->rfi_range.reset();
        // §REVIEW-1204 U002#2：cfg／ip 是這一圈的區域變數，reconfigure_bitrate 要用同一份，抄進 Impl
        impl_->stored_cfg = cfg;
        impl_->stored_init = ip;
        impl_->stored_init.encodeConfig = &impl_->stored_cfg;
        initialized = true;
        break;
      }
      const char *detail = nv.fn.nvEncGetLastErrorString != nullptr ? nv.fn.nvEncGetLastErrorString(impl_->encoder) : "";
      BOOST_LOG(warning) << "[VIPLE-VR-LINUX] nvEncInitializeEncoder failed " << (detail != nullptr ? detail : "");
    }
    if (!initialized) {
      return fail_nvenc("nvEncInitializeEncoder failed");
    }
    // §REVIEW-1204 U002#2：中途改碼率不可讓參數集變（見 pin_level_for_reconfigure）。context 這時還在目前執行緒上
    impl_->pin_level_for_reconfigure();

    impl_->bitstream = {};
    impl_->bitstream.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    if (nv.fn.nvEncCreateBitstreamBuffer(impl_->encoder, &impl_->bitstream) != NV_ENC_SUCCESS) {
      return fail_nvenc("nvEncCreateBitstreamBuffer failed");
    }
    impl_->bitstream_live = true;

    impl_->registered = {};
    impl_->registered.version = NV_ENC_REGISTER_RESOURCE_VER;
    impl_->registered.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    impl_->registered.width = request.width;
    impl_->registered.height = request.height;
    impl_->registered.pitch = static_cast<uint32_t>(impl_->pitch);
    impl_->registered.resourceToRegister = reinterpret_cast<void *>(impl_->nv12);
    impl_->registered.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
    impl_->registered.bufferUsage = NV_ENC_INPUT_IMAGE;
    if (nv.fn.nvEncRegisterResource(impl_->encoder, &impl_->registered) != NV_ENC_SUCCESS) {
      return fail_nvenc("nvEncRegisterResource failed");
    }
    impl_->registered_live = true;

    // §VR-ENC-OFFLOAD：convert-only 時期已經配好的第二塊 NV12，就地補註冊（不重新配置，front／back 不變）
    if (impl_->nv12_alt != 0) {
      impl_->registered_alt = {};
      impl_->registered_alt.version = NV_ENC_REGISTER_RESOURCE_VER;
      impl_->registered_alt.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
      impl_->registered_alt.width = request.width;
      impl_->registered_alt.height = request.height;
      impl_->registered_alt.pitch = static_cast<uint32_t>(impl_->pitch);
      impl_->registered_alt.resourceToRegister = reinterpret_cast<void *>(impl_->nv12_alt);
      impl_->registered_alt.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
      impl_->registered_alt.bufferUsage = NV_ENC_INPUT_IMAGE;
      if (nv.fn.nvEncRegisterResource(impl_->encoder, &impl_->registered_alt) != NV_ENC_SUCCESS) {
        impl_->registered_alt = {};
        return fail_nvenc("nvEncRegisterResource (second NV12) failed");
      }
      impl_->alt_registered = true;
      impl_->registered_alt_live = true;
    }
    if (!preserve_front && !impl_->fill_current(0)) {
      return fail_nvenc("fill_nv12 failed");
    }
    if (const auto &p = impl_->periph_qp; p.enabled()) {
      BOOST_LOG(info) << "[VIPLE-VR-ENC] periphery qp delta=+" << p.delta << " rows=" << p.periph_rows << '/' << p.blocks_h
                      << " block=" << p.block << " map=" << p.blocks_w << 'x' << p.blocks_h << " avgShift=" << p.avg_x100 / 100.0
                      << " device=" << request.cuda_device;
    } else if (request.periph_qp_delta > 0 && request.periph_rows > 0) {
      BOOST_LOG(warning) << "[VIPLE-VR-ENC] periphery qp off on device=" << request.cuda_device << ": the encoder only opened without the QP map";
    }
    BOOST_LOG(info) << "[VIPLE-VR-LINUX] nvenc open device=" << request.cuda_device
                    << " name=" << device_name
                    << " " << request.width << "x" << request.height
                    << " fps=" << request.fps
                    << " kbps=" << request.bitrate_kbps
                    << " bgr=" << (request.source_bgr ? 1 : 0)
                    << " intra=" << (impl_->params.enable_intra_refresh ? 1 : 0)
                    << " cnt=" << impl_->params.intra_refresh_cnt
                    << " period=" << impl_->params.intra_refresh_period
                    << " singleSlice=" << (impl_->params.single_slice_intra_refresh ? 1 : 0);
    BOOST_LOG(info) << "[VIPLE-VR-COLOR] device=" << request.cuda_device
                    << " range=" << (impl_->params.full_range ? "full" : "limited")
                    << " requested=" << (request.full_range ? "full" : "limited")
                    << " matrix=bt709 vui=" << (impl_->params.video_signal_type_present ? 1 : 0)
                    << " ptx=" << (impl_->kernel_v2 ? "v2" : "legacy");
    {
      // §VR-CUDA-TUNE：multipass／aq 印實際交給驅動的值（沒寫設定時是 preset 帶的），看得出這張卡原本開了什麼
      const auto &rc = impl_->stored_cfg.rcParams;
      BOOST_LOG(info) << "[VIPLE-VR-ENCCFG] device=" << request.cuda_device << " codec=" << codec_label(impl_->params.codec)
                      << " cfg=" << ::nvenc::cuda_tune::describe(impl_->params.tune)
                      << " level=" << impl_->tune_level << '/' << impl_->tune_last
                      << " (" << (impl_->params.tune.built_in() ? "built-in" : "sunshine.conf")
                      << (tune_refused ? ", configured settings refused" : impl_->tune_level > 0 ? ", stepped down earlier" : "") << ") driver: multipass=" << static_cast<int>(rc.multiPass)
                      << " aq=" << static_cast<int>(rc.enableAQ) << " vbv=" << rc.vbvBufferSize << " bits";
    }
    if (impl_->params.codec == VideoCodec::Av1) {
      // §VR-WIN-AV1：HEVC 的 log 照舊；AV1 另印一行（碼率是 §VR-AV1-CBR 縮放後的 average）
      BOOST_LOG(info) << "[VIPLE-VR-WINRT] nvenc codec=" << codec_label(impl_->params.codec) << " device=" << request.cuda_device
                      << " average=" << impl_->params.average_bitrate_bps / 1000u << " kbps max=" << impl_->params.max_bitrate_bps / 1000u
                      << " kbps vbv=" << impl_->params.vbv_buffer_size << " bits (" << ::nvenc::kVrAv1VbvFrames << " frames, §VR-AV1-IDR-QUALITY) refs="
                      << impl_->params.max_num_ref_frames
                      << " level=" << (impl_->level_pinned ? "pinned" : "auto");
    }
    return true;
  }

  bool NvencCuda::import_ring(os_handle_t fds[3], const uint64_t sizes[3], uint32_t src_width, uint32_t src_height) {
    auto consume_rest = [&](int from) {
      for (int index = from; index < 3; ++index) {
        close_os_handle(fds[index]);
      }
    };
    if (impl_->ctx == nullptr || impl_->params.width == 0) {
      consume_rest(0);
      impl_->set_error("import_ring before open");
      return false;
    }
    if (src_width == 0 || src_height == 0) {
      src_width = impl_->params.width;
      src_height = impl_->params.height;
    }
    if (src_width == 0 || src_height == 0 || src_width > kMaxCaptureEdge || src_height > kMaxCaptureEdge) {
      consume_rest(0);
      impl_->set_error("import_ring source size rejected");
      return false;
    }
    if (!impl_->push()) {
      consume_rest(0);
      return false;
    }
    impl_->destroy_slots();
    CudaApi &cu = cuda_api();
    bool ok = true;
    for (int index = 0; index < 3; ++index) {
#if defined(_WIN32)
      // §VR-WIN-RUNTIME：OPAQUE_WIN32。CUDA 不接手 NT handle 的所有權：匯入完（成功或失敗）都由這裡關（w6 驗過的做法）
      os_handle_t fd = fds[index];
      fds[index] = kNoOsHandle;
      if (!os_handle_valid(fd)) {
        impl_->set_error("import_ring missing handle");
        ok = false;
        consume_rest(index + 1);
        break;
      }
      CUDA_EXTERNAL_MEMORY_HANDLE_DESC handle {};
      handle.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32;
      handle.handle.win32.handle = fd;
      handle.size = sizes[index];
      handle.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
      CUexternalMemory memory = nullptr;
      const CUresult imported = cu.cuImportExternalMemory(&memory, &handle);
      close_os_handle(fd);
      if (imported != CUDA_SUCCESS) {
        impl_->set_error("cuImportExternalMemory(OPAQUE_WIN32) failed: " + std::to_string(static_cast<int>(imported)));
        ok = false;
        consume_rest(index + 1);
        break;
      }
#else
      int fd = fds[index];
      fds[index] = -1;
      if (fd < 0) {
        impl_->set_error("import_ring missing fd");
        ok = false;
        consume_rest(index + 1);
        break;
      }
      CUDA_EXTERNAL_MEMORY_HANDLE_DESC handle {};
      handle.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD;
      handle.handle.fd = fd;
      handle.size = sizes[index];
      handle.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
      CUexternalMemory memory = nullptr;
      if (cu.cuImportExternalMemory(&memory, &handle) != CUDA_SUCCESS) {
        ::close(fd);
        impl_->set_error("cuImportExternalMemory failed");
        ok = false;
        consume_rest(index + 1);
        break;
      }
#endif
      CUDA_EXTERNAL_MEMORY_MIPMAPPED_ARRAY_DESC mapped {};
      mapped.arrayDesc.Width = src_width;
      mapped.arrayDesc.Height = src_height;
      mapped.arrayDesc.Depth = 0;
      mapped.arrayDesc.Format = CU_AD_FORMAT_UNSIGNED_INT8;
      mapped.arrayDesc.NumChannels = 4;
      mapped.arrayDesc.Flags = CUDA_ARRAY3D_SURFACE_LDST;
      mapped.numLevels = 1;
      CUmipmappedArray mip = nullptr;
      if (cu.cuExternalMemoryGetMappedMipmappedArray(&mip, memory, &mapped) != CUDA_SUCCESS) {
        cu.cuDestroyExternalMemory(memory);
        impl_->set_error("cuExternalMemoryGetMappedMipmappedArray failed");
        ok = false;
        consume_rest(index + 1);
        break;
      }
      CUarray array = nullptr;
      if (cu.cuMipmappedArrayGetLevel(&array, mip, 0) != CUDA_SUCCESS) {
        if (cu.cuMipmappedArrayDestroy != nullptr) {
          cu.cuMipmappedArrayDestroy(mip);
        }
        cu.cuDestroyExternalMemory(memory);
        impl_->set_error("cuMipmappedArrayGetLevel failed");
        ok = false;
        consume_rest(index + 1);
        break;
      }
      CUDA_RESOURCE_DESC resource {};
      resource.resType = CU_RESOURCE_TYPE_ARRAY;
      resource.res.array.hArray = array;
      CUsurfObject surf = 0;
      if (cu.cuSurfObjectCreate(&surf, &resource) != CUDA_SUCCESS) {
        if (cu.cuMipmappedArrayDestroy != nullptr) {
          cu.cuMipmappedArrayDestroy(mip);
        }
        cu.cuDestroyExternalMemory(memory);
        impl_->set_error("cuSurfObjectCreate failed");
        ok = false;
        consume_rest(index + 1);
        break;
      }
      impl_->slots[index].memory = memory;
      impl_->slots[index].mip = mip;
      impl_->slots[index].surf = surf;
    }
    impl_->rect_x = 0;
    impl_->rect_w = 0;
    if (!ok) {
      impl_->destroy_slots();
      impl_->src_width = 0;
      impl_->src_height = 0;
    } else {
      impl_->src_width = src_width;
      impl_->src_height = src_height;
    }
    impl_->pop();
    if (ok) {
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] imported 3 capture slots src=" << impl_->src_width << "x" << impl_->src_height
                      << " encode=" << impl_->params.width << "x" << impl_->params.height
                      << " scale=" << (scaling() ? 1 : 0);
    }
    return ok;
  }

  void NvencCuda::release_ring() {
    if (impl_->ctx == nullptr) {
      return;
    }
    if (!impl_->push()) {
      return;
    }
    impl_->destroy_slots();
    impl_->pop();
    impl_->src_width = 0;
    impl_->src_height = 0;
    impl_->rect_x = 0;
    impl_->rect_w = 0;
  }

  void NvencCuda::set_source_bgr(bool bgr) {
    impl_->source_bgr = bgr;
  }

  bool NvencCuda::set_source_rect(uint32_t x, uint32_t w) {
    if (w == 0) {
      impl_->rect_x = 0;
      impl_->rect_w = 0;
      return true;
    }
    if (impl_->ctx == nullptr || impl_->module == nullptr || impl_->src_width == 0) {
      impl_->set_error("set_source_rect before import_ring");
      return false;
    }
    if (x >= impl_->src_width || w > impl_->src_width - x) {
      impl_->set_error("set_source_rect outside the source image");
      return false;
    }
    if (impl_->kernel_rect == nullptr) {
      if (!impl_->push()) {
        return false;
      }
      const CUresult found = cuda_api().cuModuleGetFunction(&impl_->kernel_rect, impl_->module, impl_->kernel_v2 ? "bgra_to_nv12_rect_v2" : "bgra_to_nv12_rect");
      impl_->pop();
      if (found != CUDA_SUCCESS) {
        impl_->kernel_rect = nullptr;
        impl_->set_error("PTX has no bgra_to_nv12_rect");
        return false;
      }
    }
    impl_->rect_x = x;
    impl_->rect_w = w;
    return true;
  }

  bool NvencCuda::scaling() const {
    if (impl_ == nullptr || impl_->src_width == 0 || impl_->src_height == 0) {
      return false;
    }
    const uint32_t used_width = impl_->rect_w > 0 ? impl_->rect_w : impl_->src_width;
    return used_width != impl_->params.width || impl_->src_height != impl_->params.height;
  }

  bool NvencCuda::enable_double_nv12() {
    const bool conv_only = impl_->convert_only;
    if (impl_->nv12 == 0 || (!conv_only && (impl_->encoder == nullptr || !impl_->registered_live))) {
      impl_->set_error("enable_double_nv12 before open");
      return false;
    }
    if (impl_->registered_alt_live) {
      return true;
    }
    if (!impl_->push()) {
      return false;
    }
    CudaApi &cu = cuda_api();
    NvencApi &nv = nvenc_api();
    const uint32_t width = impl_->params.width;
    const uint32_t height = impl_->params.height;
    size_t alt_pitch = 0;
    CUdeviceptr alt = 0;
    std::string failed;
    if (cu.cuMemAllocPitch(&alt, &alt_pitch, width, static_cast<size_t>(height) * 3u / 2u, 16) != CUDA_SUCCESS) {
      alt = 0;
      failed = "cuMemAllocPitch failed";
    } else if (alt_pitch != impl_->pitch) {
      // 兩塊共用同一個 pitch（convert／fill／encode 都只記一個）；同尺寸照理一定相同
      failed = "second NV12 pitch " + std::to_string(alt_pitch) + " differs from " + std::to_string(impl_->pitch);
    } else {
      impl_->nv12_alt = alt;
      if (!impl_->fill_buffer(alt)) {
        failed = "clearing the second NV12 failed";
      } else if (!conv_only) {
        impl_->registered_alt = {};
        impl_->registered_alt.version = NV_ENC_REGISTER_RESOURCE_VER;
        impl_->registered_alt.resourceType = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
        impl_->registered_alt.width = width;
        impl_->registered_alt.height = height;
        impl_->registered_alt.pitch = static_cast<uint32_t>(impl_->pitch);
        impl_->registered_alt.resourceToRegister = reinterpret_cast<void *>(alt);
        impl_->registered_alt.bufferFormat = NV_ENC_BUFFER_FORMAT_NV12;
        impl_->registered_alt.bufferUsage = NV_ENC_INPUT_IMAGE;
        if (nv.fn.nvEncRegisterResource(impl_->encoder, &impl_->registered_alt) != NV_ENC_SUCCESS) {
          impl_->registered_alt = {};
          failed = "nvEncRegisterResource (second NV12) failed";
        } else {
          impl_->alt_registered = true;
        }
      }
    }
    if (!failed.empty()) {
      if (alt != 0) {
        cu.cuMemFree(alt);
      }
      impl_->nv12_alt = 0;
      impl_->alt_registered = false;
      impl_->pop();
      impl_->set_error("enable_double_nv12: " + failed);
      return false;
    }
    impl_->registered_alt_live = true;
    impl_->front = 0;
    impl_->back = 1;
    impl_->pop();
    return true;
  }

  bool NvencCuda::double_nv12() const {
    return impl_ != nullptr && impl_->registered_alt_live;
  }

  void NvencCuda::swap_nv12() {
    if (impl_->registered_alt_live) {
      std::swap(impl_->front, impl_->back);
    }
  }

  bool NvencCuda::fill_nv12(uint64_t phase) {
    if (impl_->ctx == nullptr || impl_->nv12 == 0) {
      impl_->set_error("fill_nv12 before open");
      return false;
    }
    if (!impl_->push()) {
      return false;
    }
    const bool ok = impl_->fill_current(phase);
    impl_->pop();
    if (!ok) {
      impl_->set_error("fill_nv12 failed");
    }
    return ok;
  }

  ConvertResult NvencCuda::convert_slot(int slot, uint64_t consist_seq) {
    ConvertResult result;
    if (slot < 0 || slot >= 3 || impl_->slots[slot].surf == 0 || impl_->kernel == nullptr) {
      result.error = "convert_slot: slot is not imported";
      impl_->store_error(result.error);
      return result;
    }
    if (!impl_->push()) {
      result.error = last_error();
      return result;
    }
    const auto t0 = std::chrono::steady_clock::now();
    CUsurfObject surf = impl_->slots[slot].surf;
    CUdeviceptr y_plane = impl_->nv12_at(impl_->back);  // §VR-DUAL-PIPE：有兩塊時寫後面那塊
    CUdeviceptr uv_plane = y_plane + impl_->pitch * impl_->params.height;
    int pitch = static_cast<int>(impl_->pitch);
    int width = static_cast<int>(impl_->params.width);
    int height = static_cast<int>(impl_->params.height);
    int src_width = static_cast<int>(impl_->src_width > 0 ? impl_->src_width : impl_->params.width);
    int src_height = static_cast<int>(impl_->src_height > 0 ? impl_->src_height : impl_->params.height);
    int bgr = impl_->source_bgr ? 1 : 0;
    // §VR-COLOR-RANGE：_v2 入口多最後一個 full；舊入口只讀它宣告的參數個數，多放的這一格不會被讀到
    int full = impl_->params.full_range ? 1 : 0;
    void *args[] = {&surf, &y_plane, &uv_plane, &pitch, &width, &height, &src_width, &src_height, &bgr, &full};
    // §VR-DUAL-EYE：只取橫向一段時走另一個 kernel（多一個起點參數）；沒設範圍時跟以前同一個 kernel、同一組參數
    int rect_x = static_cast<int>(impl_->rect_x);
    int rect_w = static_cast<int>(impl_->rect_w);
    void *rect_args[] = {&surf, &y_plane, &uv_plane, &pitch, &width, &height, &rect_x, &rect_w, &src_height, &bgr, &full};
    const bool use_rect = impl_->rect_w > 0 && impl_->kernel_rect != nullptr;
    unsigned grid_x = (static_cast<unsigned>(width) / 2u + 15u) / 16u;
    unsigned grid_y = (static_cast<unsigned>(height) / 2u + 15u) / 16u;
    CudaApi &cu = cuda_api();
    CUresult launched = cu.cuLaunchKernel(use_rect ? impl_->kernel_rect : impl_->kernel, grid_x, grid_y, 1, 16, 16, 1, 0, impl_->stream, use_rect ? rect_args : args, nullptr);
    CUresult synced = launched == CUDA_SUCCESS ? cu.cuStreamSynchronize(impl_->stream) : launched;
    result.convert_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (synced == CUDA_SUCCESS) {
      const Impl::LumaSample luma = impl_->sample_luma(y_plane);  // 不計入 convert_ms
      result.luma = luma.mean;
      result.luma_max = luma.max;
      result.luma_full_range = impl_->params.full_range;
      const Impl::ThumbSample thumb = impl_->sample_thumb(y_plane, consist_seq);  // §VR-DUAL-CONSIST：同一個序號兩眼一起取
      if (thumb.ok) {
        result.has_thumb = true;
        result.thumb_seq = thumb.seq;
        result.thumb_ms = thumb.ms;
        result.thumb = thumb.thumb;
      }
    }
    impl_->pop();
    if (synced != CUDA_SUCCESS) {
      result.error = "bgra_to_nv12 launch or sync failed";
      impl_->store_error(result.error);
      return result;
    }
    result.ok = true;
    return result;
  }

  bool NvencCuda::set_tiles(uint32_t tile_w, uint32_t tile_h, uint32_t render_w, uint32_t render_h) {
    if (tile_w == 0) {
      impl_->tile_w = impl_->tile_h = impl_->tile_render_w = impl_->tile_render_h = 0;
      impl_->tile_packed = false;
      return true;
    }
    if (impl_->ctx == nullptr || impl_->module == nullptr) {
      impl_->set_error("set_tiles before open");
      return false;
    }
    if (tile_w != impl_->params.width || tile_h * 2 != impl_->params.height || (tile_h % 2) != 0 || render_w == 0 || render_h == 0) {
      impl_->set_error("set_tiles: the encoder is not tile_w x 2*tile_h");
      return false;
    }
    if (!impl_->ensure_tile_kernel("set_tiles")) {
      return false;
    }
    impl_->tile_w = tile_w;
    impl_->tile_h = tile_h;
    impl_->tile_render_w = render_w;
    impl_->tile_render_h = render_h;
    impl_->tile_packed = false;
    return true;
  }

  bool NvencCuda::set_packed_tiles(uint32_t tile_w, uint32_t tile_h, uint32_t render_w, uint32_t render_h) {
    if (tile_w == 0) {
      return set_tiles(0, 0, 0, 0);
    }
    if (impl_->ctx == nullptr || impl_->module == nullptr) {
      impl_->set_error("set_packed_tiles before open");
      return false;
    }
    if (tile_w * 2 != impl_->params.width || tile_h * 2 != impl_->params.height || (tile_w % 2) != 0 || (tile_h % 2) != 0 || render_w == 0 || render_h == 0) {
      impl_->set_error("set_packed_tiles: the encoder is not 2*tile_w x 2*tile_h with even tiles");
      return false;
    }
    if (!impl_->ensure_tile_kernel("set_packed_tiles")) {
      return false;
    }
    impl_->tile_w = tile_w;
    impl_->tile_h = tile_h;
    impl_->tile_render_w = render_w;
    impl_->tile_render_h = render_h;
    impl_->tile_packed = true;
    return true;
  }

  bool NvencCuda::tiles() const {
    return impl_ != nullptr && impl_->tile_w > 0;
  }

  ConvertResult NvencCuda::convert_slot_tiles(int slot, int org_x, int org_y, TileCrop *crop_out, uint64_t consist_seq) {
    ConvertResult result;
    if (impl_->tile_w == 0 || impl_->kernel_tile == nullptr) {
      return convert_slot(slot, consist_seq);
    }
    if (impl_->tile_packed) {
      // 編碼尺寸是兩眼四塊的整張，這裡只會寫一隻眼的兩塊
      result.error = "convert_slot_tiles: this encoder packs both eyes (use convert_slot_packed_tiles)";
      impl_->store_error(result.error);
      return result;
    }
    if (slot < 0 || slot >= 3 || impl_->slots[slot].surf == 0) {
      result.error = "convert_slot_tiles: slot is not imported";
      impl_->store_error(result.error);
      return result;
    }
    // 來源範圍：有設 rect（一張並排影像的其中一隻眼）就是那一段，否則整張
    const int base_x = static_cast<int>(impl_->rect_w > 0 ? impl_->rect_x : 0);
    const int src_w = static_cast<int>(impl_->rect_w > 0 ? impl_->rect_w : (impl_->src_width > 0 ? impl_->src_width : impl_->params.width));
    const int src_h = static_cast<int>(impl_->src_height > 0 ? impl_->src_height : impl_->params.height);
    const ::vr::dual_tiles::crop_t crop = ::vr::dual_tiles::source_crop(org_x, org_y, static_cast<int>(impl_->tile_w), static_cast<int>(impl_->tile_h), static_cast<int>(impl_->tile_render_w), static_cast<int>(impl_->tile_render_h), src_w, src_h);
    if (crop.w <= 0 || crop.h <= 0) {
      result.error = "convert_slot_tiles: empty source";
      impl_->store_error(result.error);
      return result;
    }
    if (crop_out != nullptr) {
      crop_out->x = crop.x;
      crop_out->y = crop.y;
      crop_out->w = crop.w;
      crop_out->h = crop.h;
      crop_out->src_w = src_w;
      crop_out->src_h = src_h;
    }
    if (!impl_->push()) {
      result.error = last_error();
      return result;
    }
    const auto t0 = std::chrono::steady_clock::now();
    CUsurfObject surf = impl_->slots[slot].surf;
    CUdeviceptr y_plane = impl_->nv12_at(impl_->back);  // §VR-DUAL-PIPE：有兩塊時寫後面那塊
    CUdeviceptr uv_plane = y_plane + impl_->pitch * impl_->params.height;
    int pitch = static_cast<int>(impl_->pitch);
    int width = static_cast<int>(impl_->params.width);
    int bgr = impl_->source_bgr ? 1 : 0;
    int full = impl_->params.full_range ? 1 : 0;
    CudaApi &cu = cuda_api();
    unsigned grid_x = (static_cast<unsigned>(width) / 2u + 15u) / 16u;
    unsigned grid_y = (impl_->tile_h / 2u + 15u) / 16u;
    // 上半：整張來源縮到 tile_w×tile_h（全視野）
    int top_y = 0;
    int dst_h = static_cast<int>(impl_->tile_h);
    int full_x = base_x;
    int full_y = 0;
    int full_w = src_w;
    int full_h = src_h;
    void *top_args[] = {&surf, &y_plane, &uv_plane, &pitch, &width, &top_y, &dst_h, &full_x, &full_y, &full_w, &full_h, &bgr, &full};
    // 下半：注視點那塊（同尺寸時逐像素讀）
    int bottom_y = static_cast<int>(impl_->tile_h);
    int crop_x = base_x + crop.x;
    int crop_y = crop.y;
    int crop_w = crop.w;
    int crop_h = crop.h;
    void *bottom_args[] = {&surf, &y_plane, &uv_plane, &pitch, &width, &bottom_y, &dst_h, &crop_x, &crop_y, &crop_w, &crop_h, &bgr, &full};
    CUresult launched = cu.cuLaunchKernel(impl_->kernel_tile, grid_x, grid_y, 1, 16, 16, 1, 0, impl_->stream, top_args, nullptr);
    if (launched == CUDA_SUCCESS) {
      launched = cu.cuLaunchKernel(impl_->kernel_tile, grid_x, grid_y, 1, 16, 16, 1, 0, impl_->stream, bottom_args, nullptr);
    }
    CUresult synced = launched == CUDA_SUCCESS ? cu.cuStreamSynchronize(impl_->stream) : launched;
    result.convert_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (synced == CUDA_SUCCESS) {
      const Impl::LumaSample luma = impl_->sample_luma(y_plane);  // 不計入 convert_ms
      result.luma = luma.mean;
      result.luma_max = luma.max;
      result.luma_full_range = impl_->params.full_range;
      const Impl::ThumbSample thumb = impl_->sample_thumb(y_plane, consist_seq);  // §VR-DUAL-CONSIST：同一個序號兩眼一起取
      if (thumb.ok) {
        result.has_thumb = true;
        result.thumb_seq = thumb.seq;
        result.thumb_ms = thumb.ms;
        result.thumb = thumb.thumb;
      }
    }
    impl_->pop();
    if (synced != CUDA_SUCCESS) {
      result.error = "bgra_to_nv12_tile_v2 launch or sync failed";
      impl_->store_error(result.error);
      return result;
    }
    result.ok = true;
    return result;
  }

  ConvertResult NvencCuda::convert_slot_packed_tiles(int slot, const ::vr::dual_tiles::eye_spans_t &spans, const int org[2][2], TileCrop crop_out[2]) {
    ConvertResult result;
    auto refuse = [&](const char *why) {
      result.error = std::string("convert_slot_packed_tiles: ") + why;
      impl_->store_error(result.error);
      return result;
    };
    if (!impl_->tile_packed || impl_->tile_w == 0 || impl_->kernel_tile == nullptr) {
      return refuse("set_packed_tiles first");
    }
    if (slot < 0 || slot >= 3 || impl_->slots[slot].surf == 0) {
      return refuse("slot is not imported");
    }
    const int src_w = static_cast<int>(impl_->src_width);
    const int src_h = static_cast<int>(impl_->src_height);
    for (const auto &eye : spans.eye) {
      if (eye.x < 0 || eye.w <= 0 || eye.w > src_w || eye.x > src_w - eye.w) {
        return refuse("eye range outside the source image");
      }
    }
    const ::vr::dual_tiles::packed_blits_t blits = ::vr::dual_tiles::packed_blits(spans, src_h, static_cast<int>(impl_->tile_w), static_cast<int>(impl_->tile_h), static_cast<int>(impl_->tile_render_w), static_cast<int>(impl_->tile_render_h), org);
    if (!blits.ok) {
      return refuse("empty source");
    }
    if (crop_out != nullptr) {
      for (int e = 0; e < 2; ++e) {
        crop_out[e].x = blits.gaze[e].src.x - spans.eye[e].x;
        crop_out[e].y = blits.gaze[e].src.y;
        crop_out[e].w = blits.gaze[e].src.w;
        crop_out[e].h = blits.gaze[e].src.h;
        crop_out[e].src_w = spans.eye[e].w;
        crop_out[e].src_h = src_h;
      }
    }
    if (!impl_->push()) {
      result.error = last_error();
      return result;
    }
    const auto t0 = std::chrono::steady_clock::now();
    CUsurfObject surf = impl_->slots[slot].surf;
    const CUdeviceptr y_base = impl_->nv12_at(impl_->back);  // §VR-DUAL-PIPE：有兩塊時寫後面那塊
    const CUdeviceptr uv_base = y_base + impl_->pitch * impl_->params.height;
    int pitch = static_cast<int>(impl_->pitch);
    int bgr = impl_->source_bgr ? 1 : 0;
    int full = impl_->params.full_range ? 1 : 0;
    CudaApi &cu = cuda_api();
    const ::vr::dual_tiles::blit_t *order[4] = {&blits.full[0], &blits.full[1], &blits.gaze[0], &blits.gaze[1]};
    CUresult launched = CUDA_SUCCESS;
    for (const ::vr::dual_tiles::blit_t *b : order) {
      // 同一個 kernel（一卡一眼那支）：它寫 y_plane[列·pitch＋欄]、uv_plane[(列/2)·pitch＋欄]，欄從 0 到傳進去的寬。
      // 兩個平面的起點各往右移 dst.x 就落在右半欄——NV12 的 UV 兩欄共用一組兩個 byte，dst.x 是偶數時位移的 byte 數跟 Y 一樣——不用改 PTX
      CUdeviceptr y_plane = y_base + static_cast<CUdeviceptr>(b->dst.x);
      CUdeviceptr uv_plane = uv_base + static_cast<CUdeviceptr>(b->dst.x);
      int dst_w = b->dst.w;
      int dst_y0 = b->dst.y;
      int dst_h = b->dst.h;
      int rect_x = b->src.x;
      int rect_y = b->src.y;
      int rect_w = b->src.w;
      int rect_h = b->src.h;
      void *args[] = {&surf, &y_plane, &uv_plane, &pitch, &dst_w, &dst_y0, &dst_h, &rect_x, &rect_y, &rect_w, &rect_h, &bgr, &full};
      const unsigned grid_x = (static_cast<unsigned>(dst_w) / 2u + 15u) / 16u;
      const unsigned grid_y = (static_cast<unsigned>(dst_h) / 2u + 15u) / 16u;
      launched = cu.cuLaunchKernel(impl_->kernel_tile, grid_x, grid_y, 1, 16, 16, 1, 0, impl_->stream, args, nullptr);
      if (launched != CUDA_SUCCESS) {
        break;
      }
    }
    // 中途送不出去也要等：已經送出的那幾塊還在讀這個 slot，返回之後呼叫端就會把它還給遊戲
    const CUresult synced = cu.cuStreamSynchronize(impl_->stream);
    const bool done = launched == CUDA_SUCCESS && synced == CUDA_SUCCESS;
    result.convert_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (done) {
      const Impl::LumaSample luma = impl_->sample_luma(y_base);  // 不計入 convert_ms
      result.luma = luma.mean;
      result.luma_max = luma.max;
      result.luma_full_range = impl_->params.full_range;
    }
    impl_->pop();
    if (!done) {
      return refuse("launch or sync failed");
    }
    result.ok = true;
    return result;
  }

  bool NvencCuda::enable_motion(float cx, float cy, float tan_w, float tan_h, int max_grid_w, int max_grid_h, MotionView view) {
    if (impl_->ctx == nullptr || impl_->module == nullptr || impl_->nv12 == 0) {
      impl_->store_error("enable_motion before open");
      return false;
    }
    Impl::Motion &m = impl_->motion[Impl::motion_slot(view)];
    if (m.live) {
      return m.view == view;
    }
    if (impl_->tile_w > 0 && impl_->tile_packed != (view != MotionView::Whole)) {
      impl_->store_error(impl_->tile_packed ? "enable_motion: this encoder packs both eyes" : "enable_motion: this encoder has one eye only");
      return false;
    }
    CudaApi &cu = cuda_api();
    if (cu.cuMemAlloc == nullptr || cu.cuMemcpyDtoHAsync == nullptr || cu.cuMemHostAlloc == nullptr || cu.cuMemFreeHost == nullptr || cu.cuStreamQuery == nullptr) {
      impl_->store_error("enable_motion: this driver lacks cuMemAlloc_v2, cuMemcpyDtoHAsync_v2, cuMemHostAlloc or cuStreamQuery");
      return false;
    }
    const int side = view == MotionView::Whole ? -1 : Impl::motion_slot(view);
    const ::vr::mv_dual::view_rect_t rect = ::vr::mv_dual::view_rect(static_cast<int>(impl_->params.width), static_cast<int>(impl_->params.height), impl_->tile_w > 0 ? static_cast<int>(impl_->tile_h) : 0, side);
    const ::vr::mv_dual::eye_grid_t g = ::vr::mv_dual::eye_grid(rect.w, rect.h, max_grid_w, max_grid_h);
    if (!rect.ok || !g.ok) {
      impl_->store_error("enable_motion: no motion grid fits " + std::to_string(rect.w) + "x" + std::to_string(rect.h));
      return false;
    }
    if (!impl_->push()) {
      return false;
    }
    m.view = view;
    m.x = rect.x;
    m.p = viple_mv_params_t {g.l3_w, g.l3_h, g.l4_w, g.l4_h, g.out_w, g.out_h, impl_->params.full_range ? 1 : 0, 0, cx, cy, std::max(tan_w, 0.1f), std::max(tan_h, 0.1f), 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    std::string failed;
    static const char *const names[5] = {"mv_luma_v1", "mv_down_v1", "mv_search_v1", "mv_refine_v1", "mv_pack_v1"};
    for (int i = 0; i < 5 && failed.empty(); ++i) {
      if (cu.cuModuleGetFunction(&m.fn[i], impl_->module, names[i]) != CUDA_SUCCESS) {
        failed = std::string("PTX has no ") + names[i];
      }
    }
    const size_t n3 = static_cast<size_t>(g.l3_w) * g.l3_h;
    const size_t n4 = static_cast<size_t>(g.l4_w) * g.l4_h;
    m.cells_bytes = static_cast<size_t>(g.out_w) * g.out_h * sizeof(viple_mv_cell_t);
    if (failed.empty()) {
      const auto pad = [](size_t bytes) {
        return (bytes + 255u) & ~static_cast<size_t>(255u);
      };
      CUdeviceptr *const part[7] = {&m.l3[0], &m.l3[1], &m.l4[0], &m.l4[1], &m.flow4, &m.flow3, &m.cells};
      const size_t size[7] = {pad(n3 * sizeof(float)), pad(n3 * sizeof(float)), pad(n4 * sizeof(float)), pad(n4 * sizeof(float)), pad(n4 * sizeof(viple_mv_flow_t)), pad(n3 * sizeof(viple_mv_flow_t)), pad(m.cells_bytes)};
      size_t total = 0;
      for (const size_t s : size) {
        total += s;
      }
      if (cu.cuMemAlloc(&m.mem, total) != CUDA_SUCCESS) {
        m.mem = 0;
        failed = "cuMemAlloc " + std::to_string(total) + " bytes failed";
      } else {
        CUdeviceptr at = m.mem;
        for (int i = 0; i < 7; ++i) {
          *part[i] = at;
          at += size[i];
        }
      }
    }
    if (failed.empty() && cu.cuMemHostAlloc(&m.host, m.cells_bytes, 0) != CUDA_SUCCESS) {
      m.host = nullptr;
      failed = "cuMemHostAlloc failed";
    }
    if (failed.empty()) {
      if (const Impl::Motion &other = impl_->motion[Impl::motion_slot(view) ^ 1]; other.live) {
        m.stream = other.stream;  // 同一張卡上的另一隻眼：排在同一條，照順序做
      } else if (cu.cuStreamCreate(&m.stream, 0) == CUDA_SUCCESS) {
        m.own_stream = true;
      } else {
        m.stream = nullptr;
        failed = "cuStreamCreate failed";
      }
    }
    if (!failed.empty()) {
      impl_->destroy_motion(m);
      impl_->pop();
      impl_->store_error("enable_motion: " + failed);
      return false;
    }
    if (cu.cuEventCreate != nullptr && cu.cuEventRecord != nullptr && cu.cuEventElapsedTime != nullptr && cu.cuEventDestroy != nullptr) {
      if (cu.cuEventCreate(&m.ev[0], 0) != CUDA_SUCCESS) {
        m.ev[0] = nullptr;
      } else if (cu.cuEventCreate(&m.ev[1], 0) != CUDA_SUCCESS) {
        m.ev[1] = nullptr;  // 量不到時間而已
      }
    }
    m.live = true;
    impl_->pop();
    return true;
  }

  bool NvencCuda::motion_enabled(MotionView view) const {
    if (impl_ == nullptr) {
      return false;
    }
    const Impl::Motion &m = impl_->motion[Impl::motion_slot(view)];
    return m.live && m.view == view;
  }

  bool NvencCuda::motion_launch(bool compare, const float wvec[3], const float move[3], MotionView view) {
    Impl::Motion &m = impl_->motion[Impl::motion_slot(view)];
    if (!m.live || m.inflight || !impl_->push()) {
      return false;
    }
    CudaApi &cu = cuda_api();
    // 同一條 stream 上任一隻眼放棄過就先問：只看自己的話，另一隻眼單獨留著標記時，這裡一排新工作它就又「還沒做完」
    bool stale = false;
    for (const Impl::Motion &each : impl_->motion) {
      stale = stale || (each.live && each.stream == m.stream && each.stale);
    }
    if (stale) {
      if (cu.cuStreamQuery(m.stream) != CUDA_SUCCESS) {
        impl_->pop();
        impl_->store_error("motion_launch: the previous estimate is still running");
        return false;
      }
      // 整條 stream 都做完了：排在同一條上的另一隻眼（§VR-SINGLE-MV）也一起清掉。留著的話，這隻眼的新工作排進去之後
      // 那隻眼一查又是「還沒做完」，逾時一次就每一張都排不進去
      for (Impl::Motion &each : impl_->motion) {
        if (each.live && each.stream == m.stream && !each.inflight) {
          each.stale = false;
        }
      }
    }
    viple_mv_params_t p = m.p;
    p.have_prev = compare ? 1 : 0;
    p.wx = wvec[0];
    p.wy = wvec[1];
    p.wz = wvec[2];
    p.mx = move[0];
    p.my = move[1];
    p.mz = move[2];
    // 右眼（§VR-SINGLE-MV）：Y 的起點往右移就好，kernel 只認 pitch 與自己的格數，不用改 PTX
    CUdeviceptr y_plane = impl_->nv12_at(impl_->front) + static_cast<CUdeviceptr>(m.x);
    int pitch = static_cast<int>(impl_->pitch);
    CUdeviceptr cur3 = m.l3[m.cur], prev3 = m.l3[m.cur ^ 1];
    CUdeviceptr cur4 = m.l4[m.cur], prev4 = m.l4[m.cur ^ 1];
    void *luma_args[] = {&y_plane, &pitch, &cur3, &p};
    void *down_args[] = {&cur3, &cur4, &p};
    void *search_args[] = {&cur4, &prev4, &m.flow4, &p};
    void *refine_args[] = {&cur3, &prev3, &m.flow4, &m.flow3, &p};
    void *pack_args[] = {&m.flow3, &m.flow4, &m.cells, &p};
    struct {
      void **args;
      int w, h;
    } const step[5] = {{luma_args, p.l3_w, p.l3_h}, {down_args, p.l4_w, p.l4_h}, {search_args, p.l4_w, p.l4_h}, {refine_args, p.l3_w, p.l3_h}, {pack_args, p.out_w, p.out_h}};
    m.timed = m.ev[0] != nullptr && m.ev[1] != nullptr && cu.cuEventRecord(m.ev[0], m.stream) == CUDA_SUCCESS;
    CUresult r = CUDA_SUCCESS;
    for (int i = 0; i < 5 && r == CUDA_SUCCESS; ++i) {
      if (!compare && i >= 2) {
        break;  // 沒有上一張可比：留下亮度就好，結果由呼叫端送歸零標記
      }
      r = cu.cuLaunchKernel(m.fn[i], (static_cast<unsigned>(step[i].w) + 15u) / 16u, (static_cast<unsigned>(step[i].h) + 15u) / 16u, 1, 16, 16, 1, 0, m.stream, step[i].args, nullptr);
    }
    if (r == CUDA_SUCCESS && compare) {
      r = cu.cuMemcpyDtoHAsync(m.host, m.cells, m.cells_bytes, m.stream);
    }
    if (r != CUDA_SUCCESS) {
      cu.cuStreamSynchronize(m.stream);  // 已經排進去的先做完，不留工作在這塊 NV12 上
      impl_->pop();
      impl_->store_error("motion_launch failed");
      return false;
    }
    m.timed = m.timed && cu.cuEventRecord(m.ev[1], m.stream) == CUDA_SUCCESS;
    cu.cuStreamQuery(m.stream);  // Windows（WDDM）會把命令攢著不送；查一次就會送出去，才會真的跟編碼重疊
    m.p.have_prev = p.have_prev;
    m.inflight = true;
    impl_->pop();
    return true;
  }

  bool NvencCuda::motion_stale(MotionView view) const {
    return impl_->motion[Impl::motion_slot(view)].stale;
  }

  bool NvencCuda::motion_has_reference(MotionView view) const {
    const Impl::Motion &m = impl_->motion[Impl::motion_slot(view)];
    return m.live && m.have_ref;
  }

  MotionResult NvencCuda::motion_finish(double max_wait_ms, MotionView view) {
    MotionResult out;
    Impl::Motion &m = impl_->motion[Impl::motion_slot(view)];
    if (!m.live || !m.inflight) {
      return out;
    }
    m.inflight = false;
    const auto t0 = std::chrono::steady_clock::now();
    if (!impl_->push()) {
      m.stale = true;  // 不知道做完沒有：下一次 motion_launch 先問過 GPU 才可以再用這些緩衝
      return out;
    }
    CudaApi &cu = cuda_api();
    // 下一張的編碼在等這裡：GPU 被別的工作佔住時最多等這麼久，不可以無上限地同步
    CUresult state = cu.cuStreamQuery(m.stream);
    while (true) {
      out.wait_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
      if (state != CUDA_ERROR_NOT_READY || out.wait_ms >= max_wait_ms) {
        break;
      }
      // 約 50 us 問一次：連續呼叫會一直佔著這個 context 的鎖，轉換下一張的那條執行緒排 kernel 就要排隊。
      // 不用 sleep_for：MinGW 最少睡 15.6 ms
      const auto next = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
      while (std::chrono::steady_clock::now() < next) {
        std::this_thread::yield();
      }
      state = cu.cuStreamQuery(m.stream);
    }
    if (state == CUDA_ERROR_NOT_READY) {
      m.stale = true;
      out.timeout = true;
      impl_->pop();
      impl_->store_error("motion_finish: not done in time");
      return out;
    }
    const bool synced = state == CUDA_SUCCESS;
    float ms = 0.0f;
    if (synced && m.timed && cu.cuEventElapsedTime(&ms, m.ev[0], m.ev[1]) == CUDA_SUCCESS) {
      out.gpu_ms = ms;
    }
    impl_->pop();
    if (!synced) {
      impl_->store_error("motion_finish: the estimate failed on the GPU");
      return out;
    }
    m.cur ^= 1;  // 這一張的亮度變成下一張的「上一張」
    m.have_ref = true;
    out.ok = true;
    out.grid_w = m.p.out_w;
    out.grid_h = m.p.out_h;
    out.cells = m.p.have_prev ? static_cast<const viple_mv_cell_t *>(m.host) : nullptr;
    return out;
  }

  EncodedFrame NvencCuda::encode_copied(uint64_t frame_index, bool force_idr, uint32_t force_intra_refresh_frames, const std::function<void()> &after_submit) {
    EncodedFrame frame;
    if (impl_->encoder == nullptr || !impl_->registered_live) {
      frame.error = "encode_copied: encoder is not open";
      impl_->store_error(frame.error);
      return frame;
    }
    PicParams pic = assemble_pic_params(impl_->params, force_idr, force_intra_refresh_frames);
    if (!pic.ok) {
      frame.error = pic.error != nullptr ? pic.error : "assemble_pic_params failed";
      impl_->store_error(frame.error);
      return frame;
    }
    if (!impl_->push()) {
      frame.error = last_error();
      return frame;
    }
    const auto t0 = std::chrono::steady_clock::now();
    NvencApi &nv = nvenc_api();
    NV_ENC_MAP_INPUT_RESOURCE mapped {};
    mapped.version = NV_ENC_MAP_INPUT_RESOURCE_VER;
    mapped.registeredResource = impl_->front == 0 ? impl_->registered.registeredResource : impl_->registered_alt.registeredResource;  // §VR-DUAL-PIPE
    if (nv.fn.nvEncMapInputResource(impl_->encoder, &mapped) != NV_ENC_SUCCESS) {
      impl_->pop();
      frame.error = "nvEncMapInputResource failed";
      impl_->store_error(frame.error);
      return frame;
    }

    NV_ENC_PIC_PARAMS picture {};
    picture.version = NV_ENC_PIC_PARAMS_VER;
    picture.inputBuffer = mapped.mappedResource;
    picture.bufferFmt = mapped.mappedBufferFmt;
    picture.inputWidth = impl_->params.width;
    picture.inputHeight = impl_->params.height;
    picture.inputPitch = static_cast<uint32_t>(impl_->pitch);
    picture.outputBitstream = impl_->bitstream.bitstreamBuffer;
    picture.pictureStruct = NV_ENC_PIC_STRUCT_FRAME;
    picture.inputTimeStamp = frame_index;
    picture.encodePicFlags = pic.encode_pic_flags;
    if (impl_->periph_qp.enabled()) {  // §VR-FOVEA-QP
      picture.qpDeltaMap = impl_->periph_qp.map.data();
      picture.qpDeltaMapSize = static_cast<uint32_t>(impl_->periph_qp.map.size());
    }
    // codecPicParams 是 union：AV1 要寫 av1PicParams（§VR-WIN-AV1），HEVC 照舊
    if (impl_->params.codec == VideoCodec::Av1) {
      picture.codecPicParams.av1PicParams.forceIntraRefreshWithFrameCnt = pic.force_intra_refresh_with_frame_cnt;
    } else {
      picture.codecPicParams.hevcPicParams.forceIntraRefreshWithFrameCnt = pic.force_intra_refresh_with_frame_cnt;
    }
    NVENCSTATUS encoded = nv.fn.nvEncEncodePicture(impl_->encoder, &picture);

    NV_ENC_LOCK_BITSTREAM locked {};
    bool locked_ok = false;
    if (encoded == NV_ENC_SUCCESS) {
      if (after_submit) {
        after_submit();  // §VR-DUAL-MV
      }
      locked.version = NV_ENC_LOCK_BITSTREAM_VER;
      locked.outputBitstream = impl_->bitstream.bitstreamBuffer;
      locked.doNotWait = 0;
      locked_ok = nv.fn.nvEncLockBitstream(impl_->encoder, &locked) == NV_ENC_SUCCESS;
      if (locked_ok && locked.bitstreamBufferPtr != nullptr && locked.bitstreamSizeInBytes > 0) {
        auto *bytes = static_cast<uint8_t *>(locked.bitstreamBufferPtr);
        frame.bitstream.assign(bytes, bytes + locked.bitstreamSizeInBytes);
        frame.picture_type = static_cast<uint32_t>(locked.pictureType);
        frame.avg_qp = static_cast<int>(locked.frameAvgQP);
        frame.gate_qp = impl_->periph_qp.gate_qp(frame.avg_qp);
        frame.ok = true;
        // §VR-RFI
        impl_->rfi_range.note_encoded(frame_index, pic.force_idr || frame.picture_type == kPicTypeIdr);
      }
      if (locked_ok) {
        nv.fn.nvEncUnlockBitstream(impl_->encoder, impl_->bitstream.bitstreamBuffer);
      }
    }
    nv.fn.nvEncUnmapInputResource(impl_->encoder, mapped.mappedResource);
    frame.process_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    impl_->pop();
    if (!frame.ok) {
      const char *detail = nv.fn.nvEncGetLastErrorString != nullptr ? nv.fn.nvEncGetLastErrorString(impl_->encoder) : "";
      frame.error = std::string("nvEncEncodePicture failed ") + (detail != nullptr ? detail : "");
      impl_->store_error(frame.error);
    }
    return frame;
  }

  EncodedFrame NvencCuda::encode_slot(int slot, uint64_t frame_index, bool force_idr, uint32_t force_intra_refresh_frames) {
    ConvertResult converted = convert_slot(slot);
    if (!converted.ok) {
      EncodedFrame frame;
      frame.error = converted.error;
      frame.process_ms = converted.convert_ms;
      return frame;
    }
    EncodedFrame frame = encode_copied(frame_index, force_idr, force_intra_refresh_frames);
    frame.process_ms += converted.convert_ms;
    return frame;
  }

  // §REVIEW-1204 U002#2：以前沒有這個入口，碼率整場停在 open() 的值（VR 是 vr_abr_ceiling_kbps＝150 Mbps 的 CBR），
  // ABR、client 改碼率、半速換算全都沒進編碼器。做法比照 Windows 的 nvenc_base::reconfigure_bitrate（VR 走平滑過渡）。
  bool NvencCuda::can_invalidate_from(uint64_t first_frame) const {
    if (impl_->encoder == nullptr || !impl_->params.ref_pic_invalidation) {
      return false;
    }
    return impl_->rfi_range.can_cover(first_frame, impl_->params.max_num_ref_frames);
  }

  bool NvencCuda::invalidate_from(uint64_t first_frame) {
    if (!can_invalidate_from(first_frame)) {
      impl_->set_error("invalidate_from: range not coverable");
      return false;
    }
    NvencApi &nv = nvenc_api();
    if (!impl_->push()) {
      return false;
    }
    bool ok = true;
    const uint64_t last_frame = impl_->rfi_range.last_index;
    for (uint64_t i = first_frame; i <= last_frame; ++i) {
      if (nv.fn.nvEncInvalidateRefFrames(impl_->encoder, i) != NV_ENC_SUCCESS) {
        const char *detail = nv.fn.nvEncGetLastErrorString != nullptr ? nv.fn.nvEncGetLastErrorString(impl_->encoder) : "";
        impl_->set_error("nvEncInvalidateRefFrames failed for frame " + std::to_string(i) + " " + (detail != nullptr ? detail : ""));
        ok = false;
        break;
      }
    }
    impl_->pop();
    if (ok) {
      impl_->rfi_range.note_invalidated(first_frame, last_frame);
    }
    return ok;
  }

  bool NvencCuda::reconfigure_bitrate(uint32_t bitrate_kbps) {
    if (impl_->encoder == nullptr || impl_->stored_init.encodeConfig == nullptr) {
      impl_->set_error("reconfigure_bitrate: encoder is not open");
      return false;
    }
    // 範圍與式子跟 assemble_hevc_params 相同：CBR、HEVC 的 average＝max、VBV＝一張加上 nvenc_vbv_increase（AV1 兩張，§VR-AV1-IDR-QUALITY；照編碼器建立時的幀率）
    if (bitrate_kbps == 0 || bitrate_kbps > 800000u) {
      impl_->set_error("reconfigure_bitrate: bitrate_kbps out of range (" + std::to_string(bitrate_kbps) + ")");
      return false;
    }
    NvencApi &nv = nvenc_api();
    if (nv.fn.nvEncReconfigureEncoder == nullptr) {
      impl_->set_error("reconfigure_bitrate: nvEncReconfigureEncoder is missing");
      return false;
    }
    const uint32_t fps = std::max<uint32_t>(1u, impl_->stored_init.frameRateNum);
    // §VR-WIN-AV1：AV1 跟建立時同一條 §VR-AV1-CBR 縮放（average 縮、max 用要求值）；HEVC 照舊。
    // §VR-AV1-IDR-QUALITY：AV1 的 VBV 是縮放後的兩張（跟建立時同一條式子，改碼率不會打回一張）
    const bool av1 = impl_->params.codec == VideoCodec::Av1;
    const uint32_t requested = bitrate_kbps * 1000u;
    const uint32_t average = av1 ? av1_cbr_average_bps(requested) : requested;
    const uint32_t max_bps = av1 ? requested : average;
    const uint32_t vbv = ::nvenc::vbv_bits(average, static_cast<int>(fps), ::nvenc::vbv_percentage_increase_for(av1, impl_->params.tune.vbv_increase_pct));
    NV_ENC_CONFIG cfg = impl_->stored_cfg;
    if (cfg.rcParams.averageBitRate == average && cfg.rcParams.maxBitRate == max_bps && cfg.rcParams.vbvBufferSize == vbv) {
      return true;  // 編碼器已經是這個值（例如半速換算後重送同一個值），不必再叫驅動
    }
    const uint32_t old_kbps = (av1 ? cfg.rcParams.maxBitRate : cfg.rcParams.averageBitRate) / 1000u;
    cfg.rcParams.averageBitRate = average;
    cfg.rcParams.maxBitRate = max_bps;
    cfg.rcParams.vbvBufferSize = vbv;
    cfg.rcParams.vbvInitialDelay = vbv;

    if (!impl_->push()) {
      return false;
    }
    const auto send_reconfigure = [&]() {
      NV_ENC_RECONFIGURE_PARAMS reconfigure {};
      reconfigure.version = NV_ENC_RECONFIGURE_PARAMS_VER;
      reconfigure.reInitEncodeParams = impl_->stored_init;
      reconfigure.reInitEncodeParams.encodeConfig = &cfg;
      // resetEncoder：標頭寫 enablePTD=1（這裡是）時驅動會把這一張強制成 IDR；forceIDR：直接插 IDR。兩個都不開——
      // VR 降碼平滑過渡，恢復交給 intra refresh（Windows video.cpp 的 VR 分支同樣 cut_idr=false）。
      reconfigure.resetEncoder = 0;
      reconfigure.forceIDR = 0;
      return nv.fn.nvEncReconfigureEncoder(impl_->encoder, &reconfigure);
    };
    NVENCSTATUS status = send_reconfigure();
    bool unpinned = false;
    if (status != NV_ENC_SUCCESS && impl_->level_pinned) {
      // §SF-PARAMSETS 同一條退路：固定的 level／tier 被拒時改回自動選擇再送一次，碼率控制不因固定而失效
      BOOST_LOG(warning) << "[VIPLE-VR-LINUX] bitrate reconfigure to " << bitrate_kbps << " kbps rejected with pinned level/tier (status="
                         << static_cast<int>(status) << "), retrying with auto-selected level";
      if (av1) {
        cfg.encodeCodecConfig.av1Config.level = impl_->unpinned_level;
        cfg.encodeCodecConfig.av1Config.tier = impl_->unpinned_tier;
      } else {
        cfg.encodeCodecConfig.hevcConfig.level = impl_->unpinned_level;
        cfg.encodeCodecConfig.hevcConfig.tier = impl_->unpinned_tier;
      }
      status = send_reconfigure();
      unpinned = status == NV_ENC_SUCCESS;
    }
    const char *detail = status != NV_ENC_SUCCESS && nv.fn.nvEncGetLastErrorString != nullptr ? nv.fn.nvEncGetLastErrorString(impl_->encoder) : nullptr;
    impl_->pop();
    if (status != NV_ENC_SUCCESS) {
      // 本機的 stored_cfg／params 沒動：編碼器仍是原本的碼率，呼叫端不可記成已套用
      impl_->set_error("nvEncReconfigureEncoder failed for " + std::to_string(bitrate_kbps) + " kbps (status=" +
                       std::to_string(static_cast<int>(status)) + ") " + (detail != nullptr ? detail : ""));
      return false;
    }
    impl_->stored_cfg = cfg;
    if (unpinned) {
      impl_->level_pinned = false;
    }
    impl_->params.average_bitrate_bps = average;
    impl_->params.max_bitrate_bps = max_bps;
    impl_->params.vbv_buffer_size = vbv;
    impl_->params.vbv_initial_delay = vbv;
    // 平滑過渡在 VR 一秒可能好幾次：第一次印 info（實機驗證看得到這條路有作用），之後 debug（同 Windows）
    if (impl_->reconfigures++ == 0) {
      BOOST_LOG(info) << "[VIPLE-VR-LINUX] bitrate reconfigured " << old_kbps << " -> " << bitrate_kbps << " kbps (vbv=" << vbv
                      << ", smooth, level " << (impl_->level_pinned ? "pinned" : "auto") << "); later changes log at debug";
    } else {
      BOOST_LOG(debug) << "[VIPLE-VR-LINUX] bitrate reconfigured " << old_kbps << " -> " << bitrate_kbps << " kbps (vbv=" << vbv << ", smooth)";
    }
    return true;
  }

  int NvencCuda::tune_level() const {
    return impl_->tune_level;
  }

  int NvencCuda::tune_last_level() const {
    return impl_->tune_last;
  }

  bool NvencCuda::relax_tune(int level) {
    if (impl_->encoder == nullptr || impl_->stored_init.encodeConfig == nullptr) {
      impl_->set_error("relax_tune: encoder is not open");
      return false;
    }
    if (level <= impl_->tune_level || level > impl_->tune_last) {
      impl_->set_error("relax_tune: level out of range");
      return false;
    }
    NvencApi &nv = nvenc_api();
    std::string why;
    if (nv.fn.nvEncReconfigureEncoder == nullptr) {
      why = "nvEncReconfigureEncoder is missing";
    } else if (!impl_->push()) {
      why = "cannot enter the CUDA context";
    } else {
      for (int next = level; next <= impl_->tune_last; ++next) {
        HevcParams params = impl_->params;  // 碼率是現在的（reconfigure_bitrate 更新過），只換設定
        params.tune = impl_->tune_levels[static_cast<size_t>(next)];
        NV_ENC_CONFIG cfg {};
        NV_ENC_INITIALIZE_PARAMS ip {};
        if (!impl_->build_config(params, cfg, ip)) {
          why = "nvEncGetEncodePresetConfigEx failed";
          continue;
        }
        cfg.rcParams.qpMapMode = impl_->stored_cfg.rcParams.qpMapMode;  // §VR-FOVEA-QP：差分圖照舊
        // §REVIEW-1204 U002#2：釘住的 level／tier 照帶，不讓驅動重選
        if (params.codec == VideoCodec::Av1) {
          cfg.encodeCodecConfig.av1Config.level = impl_->stored_cfg.encodeCodecConfig.av1Config.level;
          cfg.encodeCodecConfig.av1Config.tier = impl_->stored_cfg.encodeCodecConfig.av1Config.tier;
        } else {
          cfg.encodeCodecConfig.hevcConfig.level = impl_->stored_cfg.encodeCodecConfig.hevcConfig.level;
          cfg.encodeCodecConfig.hevcConfig.tier = impl_->stored_cfg.encodeCodecConfig.hevcConfig.tier;
        }
        NV_ENC_RECONFIGURE_PARAMS reconfigure {};
        reconfigure.version = NV_ENC_RECONFIGURE_PARAMS_VER;
        reconfigure.reInitEncodeParams = ip;
        reconfigure.resetEncoder = 1;
        reconfigure.forceIDR = 1;
        const NVENCSTATUS status = nv.fn.nvEncReconfigureEncoder(impl_->encoder, &reconfigure);
        if (status == NV_ENC_SUCCESS) {
          impl_->pop();
          impl_->params = params;
          impl_->stored_cfg = cfg;
          impl_->stored_init = ip;
          impl_->stored_init.encodeConfig = &impl_->stored_cfg;
          impl_->tune_level = next;
          impl_->remember_tune(next, false);
          return true;
        }
        const char *detail = nv.fn.nvEncGetLastErrorString != nullptr ? nv.fn.nvEncGetLastErrorString(impl_->encoder) : nullptr;
        why = "nvEncReconfigureEncoder failed (status " + std::to_string(static_cast<int>(status)) + ") " + (detail != nullptr ? detail : "");
      }
      impl_->pop();
    }
    impl_->remember_tune(level, true);
    impl_->tune_last = impl_->tune_level;
    impl_->set_error("relax_tune: " + why);
    return false;
  }

  void NvencCuda::close() {
    if (impl_ == nullptr) {
      return;
    }
    CudaApi &cu = cuda_api();
    NvencApi &nv = nvenc_api();
    bool pushed = false;
    if (impl_->ctx != nullptr && cu.ready && cu.cuCtxPushCurrent != nullptr) {
      pushed = cu.cuCtxPushCurrent(impl_->ctx) == CUDA_SUCCESS;
    }
    // §VR-DUAL-MV：最先收。逾時放棄的那一趟可能還在讀 NV12：先等它做完，才可以放掉 NV12（還有 module、context）
    impl_->destroy_motion(impl_->motion[1]);  // 可能共用 [0] 的 stream：先收
    impl_->destroy_motion(impl_->motion[0]);
    if (impl_->encoder != nullptr && nv.ready) {
      if (impl_->registered_live && nv.fn.nvEncUnregisterResource != nullptr) {
        nv.fn.nvEncUnregisterResource(impl_->encoder, impl_->registered.registeredResource);
      }
      if (impl_->alt_registered && nv.fn.nvEncUnregisterResource != nullptr) {
        nv.fn.nvEncUnregisterResource(impl_->encoder, impl_->registered_alt.registeredResource);
      }
      if (impl_->bitstream_live && nv.fn.nvEncDestroyBitstreamBuffer != nullptr) {
        nv.fn.nvEncDestroyBitstreamBuffer(impl_->encoder, impl_->bitstream.bitstreamBuffer);
      }
      if (nv.fn.nvEncDestroyEncoder != nullptr) {
        nv.fn.nvEncDestroyEncoder(impl_->encoder);
      }
    }
    impl_->registered_live = false;
    impl_->bitstream_live = false;
    impl_->encoder = nullptr;
    impl_->registered = {};
    impl_->bitstream = {};
    // §REVIEW-1204 U002#2：reconfigure 用的那份跟著編碼器一起作廢
    impl_->stored_cfg = {};
    impl_->stored_init = {};
    impl_->level_pinned = false;
    impl_->reconfigures = 0;
    impl_->periph_qp = {};
    impl_->rfi_range.reset();
    // §VR-CUDA-TUNE：保留時間從關掉的這一刻起算
    impl_->remember_tune(impl_->tune_level, false);
    impl_->tune_levels = {::nvenc::cuda_tune::tune_t {}};
    impl_->tune_level = impl_->tune_last = 0;
    impl_->tune_key.clear();
    if (impl_->nv12 != 0 && cu.cuMemFree != nullptr) {
      cu.cuMemFree(impl_->nv12);
      impl_->nv12 = 0;
    }
    // §VR-DUAL-PIPE
    impl_->registered_alt_live = false;
    impl_->alt_registered = false;
    impl_->registered_alt = {};
    if (impl_->nv12_alt != 0 && cu.cuMemFree != nullptr) {
      cu.cuMemFree(impl_->nv12_alt);
    }
    impl_->nv12_alt = 0;
    impl_->front = 0;
    impl_->back = 0;
    impl_->destroy_slots();
    impl_->src_width = 0;
    impl_->src_height = 0;
    if (impl_->module != nullptr && cu.cuModuleUnload != nullptr) {
      cu.cuModuleUnload(impl_->module);
      impl_->module = nullptr;
    }
    impl_->kernel = nullptr;
    impl_->kernel_rect = nullptr;
    impl_->kernel_v2 = false;
    impl_->rect_x = 0;
    impl_->rect_w = 0;
    impl_->kernel_tile = nullptr;
    impl_->tile_w = impl_->tile_h = impl_->tile_render_w = impl_->tile_render_h = 0;
    impl_->tile_packed = false;
    if (impl_->xfer_stream != nullptr && cu.cuStreamDestroy != nullptr) {
      cu.cuStreamDestroy(impl_->xfer_stream);
      impl_->xfer_stream = nullptr;
    }
    if (impl_->stream != nullptr && cu.cuStreamDestroy != nullptr) {
      cu.cuStreamDestroy(impl_->stream);
      impl_->stream = nullptr;
    }
    // §VR-DUAL-CONSIST：stream 銷毀（會等排隊的複製做完）之後才放掉釘住的緩衝。
    if (impl_->thumb_pinned != nullptr && cu.cuMemFreeHost != nullptr) {
      cu.cuMemFreeHost(impl_->thumb_pinned);
    }
    impl_->thumb_pinned = nullptr;
    impl_->thumb_pinned_bytes = 0;
    impl_->max_pitch = 0;
    impl_->thumb_rows.clear();
    impl_->thumb_rows.shrink_to_fit();
    if (pushed) {
      impl_->pop();
    }
    if (impl_->ctx != nullptr && cu.cuCtxDestroy != nullptr) {
      cu.cuCtxDestroy(impl_->ctx);
      impl_->ctx = nullptr;
    }
    impl_->device_index = -1;
    impl_->convert_only = false;
    impl_->ptx.clear();
  }

  bool NvencCuda::is_convert_open() const {
    return impl_ != nullptr && impl_->convert_only && impl_->ctx != nullptr && impl_->module != nullptr && impl_->nv12 != 0;
  }

  bool NvencCuda::convert_only() const {
    return impl_ != nullptr && impl_->convert_only;
  }

  size_t NvencCuda::nv12_pitch() const {
    return impl_ != nullptr ? impl_->pitch : 0;
  }

  bool NvencCuda::promote_to_encoder(const EncoderRequest &request) {
    if (impl_ == nullptr || !impl_->convert_only || impl_->ctx == nullptr || impl_->encoder != nullptr) {
      if (impl_ != nullptr) {
        impl_->set_error("promote_to_encoder: not a convert-only encoder");
      }
      return false;
    }
    if (request.pixel != PixelInput::Nv12) {
      impl_->set_error("promote_to_encoder: only NV12 is supported");
      return false;
    }
    HevcParams params = assemble_hevc_params(request);
    if (!params.ok) {
      impl_->set_error(params.error != nullptr ? params.error : "assemble_hevc_params failed");
      return false;
    }
    if (request.width != impl_->params.width || request.height != impl_->params.height) {
      impl_->set_error("promote_to_encoder: size differs from the converted NV12");
      return false;
    }
    NvencApi &nv = nvenc_api();
    if (!nv.ready) {
      impl_->set_error(nv.error.empty() ? "libnvidia-encode.so.1 is not loaded" : nv.error);
      return false;
    }
    if (!impl_->kernel_v2 && params.full_range) {
      params.full_range = false;
    }
    impl_->params = params;
    if (!impl_->push()) {
      return false;
    }
    const bool ok = init_nvenc(request, true);
    if (ok) {
      impl_->convert_only = false;
    }
    impl_->pop();
    return ok;
  }

  bool NvencCuda::alloc_portable_host(size_t bytes, void **out, std::string *error) {
    if (out == nullptr) {
      return false;
    }
    *out = nullptr;
    if (bytes == 0) {
      if (error) {
        *error = "empty staging size";
      }
      return false;
    }
    CudaApi &cu = cuda_api();
    if (!cu.ready || cu.cuMemHostAlloc == nullptr || cu.cuMemFreeHost == nullptr) {
      if (error) {
        *error = "cuMemHostAlloc is unavailable";
      }
      impl_->store_error("cuMemHostAlloc is unavailable");
      return false;
    }
    if (impl_->ctx == nullptr) {
      if (error) {
        *error = "alloc_portable_host before open";
      }
      impl_->store_error("alloc_portable_host before open");
      return false;
    }
    if (!impl_->push()) {
      if (error) {
        *error = impl_->error;
      }
      return false;
    }
    void *ptr = nullptr;
    const CUresult result = cu.cuMemHostAlloc(&ptr, bytes, CU_MEMHOSTALLOC_PORTABLE);
    impl_->pop();
    if (result != CUDA_SUCCESS || ptr == nullptr) {
      if (error) {
        *error = "cuMemHostAlloc(PORTABLE) failed (" + std::to_string(static_cast<int>(result)) + ")";
      }
      impl_->store_error("cuMemHostAlloc(PORTABLE) failed (" + std::to_string(static_cast<int>(result)) + ")");
      return false;
    }
    *out = ptr;
    return true;
  }

  void NvencCuda::free_portable_host(void *ptr) {
    if (ptr == nullptr) {
      return;
    }
    CudaApi &cu = cuda_api();
    if (cu.cuMemFreeHost == nullptr) {
      return;
    }
    const bool pushed = impl_ != nullptr && impl_->ctx != nullptr && cu.cuCtxPushCurrent != nullptr && cu.cuCtxPushCurrent(impl_->ctx) == CUDA_SUCCESS;
    cu.cuMemFreeHost(ptr);
    if (pushed) {
      CUcontext dumped = nullptr;
      cu.cuCtxPopCurrent(&dumped);
    }
  }

  bool NvencCuda::offload_read_to_host(bool back, void *dst_host, size_t dst_pitch, uint32_t width, uint32_t rows, double *ms, std::string *error) {
    auto fail = [&](const std::string &text) {
      if (ms) {
        *ms = 0.0;
      }
      if (error) {
        *error = text;
      }
      impl_->store_error(text);
      return false;
    };
    if (impl_->ctx == nullptr || impl_->nv12 == 0) {
      return fail("offload_read_to_host before open");
    }
    if (back && !impl_->registered_alt_live) {
      return fail("offload_read_to_host: no second NV12 buffer");
    }
    if (dst_host == nullptr || width == 0 || rows == 0 || dst_pitch < width) {
      return fail("offload_read_to_host: bad layout");
    }
    CudaApi &cu = cuda_api();
    if (cu.cuMemcpy2DAsync == nullptr || cu.cuStreamCreate == nullptr || cu.cuStreamSynchronize == nullptr) {
      return fail("cuMemcpy2DAsync_v2 is unavailable");
    }
    if (!impl_->push()) {
      return fail(impl_->error.empty() ? "cuCtxPushCurrent failed" : impl_->error);
    }
    if (impl_->xfer_stream == nullptr && cu.cuStreamCreate(&impl_->xfer_stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
      impl_->xfer_stream = nullptr;
      impl_->pop();
      return fail("cuStreamCreate failed for the staging copy");
    }
    CUDA_MEMCPY2D copy {};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = impl_->nv12_at(back ? impl_->back : impl_->front);
    copy.srcPitch = impl_->pitch;
    copy.dstMemoryType = CU_MEMORYTYPE_HOST;
    copy.dstHost = dst_host;
    copy.dstPitch = dst_pitch;
    copy.WidthInBytes = width;
    copy.Height = rows;
    const auto t0 = std::chrono::steady_clock::now();
    CUresult result = cu.cuMemcpy2DAsync(&copy, impl_->xfer_stream);
    if (result == CUDA_SUCCESS) {
      result = cu.cuStreamSynchronize(impl_->xfer_stream);
    }
    if (ms) {
      *ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    impl_->pop();
    if (result != CUDA_SUCCESS) {
      return fail("cuMemcpy2DAsync device->host failed (" + std::to_string(static_cast<int>(result)) + ")");
    }
    return true;
  }

  bool NvencCuda::offload_write_from_host(bool back, const void *src_host, size_t src_pitch, uint32_t width, uint32_t rows, double *ms, std::string *error) {
    auto fail = [&](const std::string &text) {
      if (ms) {
        *ms = 0.0;
      }
      if (error) {
        *error = text;
      }
      impl_->store_error(text);
      return false;
    };
    if (impl_->ctx == nullptr || impl_->nv12 == 0) {
      return fail("offload_write_from_host before open");
    }
    if (back && !impl_->registered_alt_live) {
      return fail("offload_write_from_host: no second NV12 buffer");
    }
    if (src_host == nullptr || width == 0 || rows == 0 || src_pitch < width) {
      return fail("offload_write_from_host: bad layout");
    }
    CudaApi &cu = cuda_api();
    if (cu.cuMemcpy2DAsync == nullptr || cu.cuStreamCreate == nullptr || cu.cuStreamSynchronize == nullptr) {
      return fail("cuMemcpy2DAsync_v2 is unavailable");
    }
    if (!impl_->push()) {
      return fail(impl_->error.empty() ? "cuCtxPushCurrent failed" : impl_->error);
    }
    if (impl_->xfer_stream == nullptr && cu.cuStreamCreate(&impl_->xfer_stream, CU_STREAM_NON_BLOCKING) != CUDA_SUCCESS) {
      impl_->xfer_stream = nullptr;
      impl_->pop();
      return fail("cuStreamCreate failed for the upload copy");
    }
    CUDA_MEMCPY2D copy {};
    copy.srcMemoryType = CU_MEMORYTYPE_HOST;
    copy.srcHost = src_host;
    copy.srcPitch = src_pitch;
    copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.dstDevice = impl_->nv12_at(back ? impl_->back : impl_->front);
    copy.dstPitch = impl_->pitch;
    copy.WidthInBytes = width;
    copy.Height = rows;
    const auto t0 = std::chrono::steady_clock::now();
    CUresult result = cu.cuMemcpy2DAsync(&copy, impl_->xfer_stream);
    if (result == CUDA_SUCCESS) {
      result = cu.cuStreamSynchronize(impl_->xfer_stream);
    }
    if (ms) {
      *ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    }
    impl_->pop();
    if (result != CUDA_SUCCESS) {
      return fail("cuMemcpy2DAsync host->device failed (" + std::to_string(static_cast<int>(result)) + ")");
    }
    return true;
  }

  bool NvencCuda::is_open() const {
    return impl_->encoder != nullptr;
  }

  const HevcParams &NvencCuda::params() const {
    return impl_->params;
  }

  std::string NvencCuda::last_error() const {
    std::lock_guard lock(impl_->error_mu);
    return impl_->error;
  }

  int NvencCuda::cuda_device() const {
    return impl_->device_index;
  }

}  // namespace platf::linux_vr




