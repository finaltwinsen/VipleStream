/**
 * @file src/platform/windows/qsv_session.cpp
 * @brief §QSV-OLD-DRIVER（見 qsv_session.h）。
 */
// standard includes
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

// platform includes
#include <d3d11.h>
#include <dxgi.h>

// lib includes
extern "C" {
#include <libavutil/error.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
}

// local includes
#include "qsv_session.h"
#include "src/logging.h"
#include "src/utility.h"

#ifdef VIPLE_HAVE_VPL
  #include <mfx.h>
extern "C" {
  #include <libavutil/hwcontext_qsv.h>
}
#endif

using namespace std::literals;

namespace platf::qsv {
#ifdef VIPLE_HAVE_VPL
  namespace {
    template<class T>
    void release(T *p) {
      p->Release();
    }

    template<class T>
    using com_t = util::safe_ptr<T, release<T>>;

    /// 這個 AVHWDeviceContext 還活著時，D3D11 裝置不可以先走
    struct owned_t {
      AVBufferRef *d3d11;
    };

    void free_device(AVHWDeviceContext *ctx) {
      auto hw = (AVQSVDeviceContext *) ctx->hwctx;
      if (hw->session) {
        MFXClose(hw->session);
      }
      if (hw->loader) {
        MFXUnload((mfxLoader) hw->loader);
      }
      auto owned = (owned_t *) ctx->user_opaque;
      av_buffer_unref(&owned->d3d11);
      delete owned;
    }

    /// 放寬的順序。同一張卡優先：筆電可能同時有內顯與 Intel 獨顯
    struct attempt_t {
      const char *what;
      bool same_adapter;
      bool d3d11;
    };

    constexpr attempt_t attempts[] = {
      {"same adapter", true, true},
      {"any Intel adapter", false, true},
      {"any Intel adapter, any interface", false, false},
    };

    bool set_u32(mfxConfig cfg, const char *name, mfxU32 v) {
      mfxVariant value {};
      value.Type = MFX_VARIANT_TYPE_U32;
      value.Data.U32 = v;
      return MFXSetConfigFilterProperty(cfg, (const mfxU8 *) name, value) == MFX_ERR_NONE;
    }

    mfxLoader make_loader(const attempt_t &a, LUID luid) {
      const auto loader = MFXLoad();
      const auto cfg = loader ? MFXCreateConfig(loader) : nullptr;
      bool ok = cfg && set_u32(cfg, "mfxImplDescription.Impl", MFX_IMPL_TYPE_HARDWARE) && set_u32(cfg, "mfxImplDescription.VendorID", 0x8086);
      if (ok && a.same_adapter) {
        mfxVariant value {};
        value.Type = MFX_VARIANT_TYPE_PTR;
        value.Data.Ptr = &luid;
        ok = MFXSetConfigFilterProperty(cfg, (const mfxU8 *) "mfxExtendedDeviceId.DeviceLUID", value) == MFX_ERR_NONE &&
             set_u32(cfg, "mfxExtendedDeviceId.LUIDDeviceNodeMask", 1);
      }
      if (ok && a.d3d11) {
        ok = set_u32(cfg, "mfxImplDescription.AccelerationMode", MFX_ACCEL_MODE_VIA_D3D11);
      }
      if (!ok && loader) {
        MFXUnload(loader);
        return nullptr;
      }
      return loader;
    }

    /// 給 log：第 index 個執行元件是什麼、跟我們的顯示卡對不對得上
    std::string describe(mfxLoader loader, mfxU32 index, const DXGI_ADAPTER_DESC &adapter) {
      std::string text;
      mfxImplDescription *impl {};
      if (MFXEnumImplementations(loader, index, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, (mfxHDL *) &impl) != MFX_ERR_NONE) {
        return text;
      }
      text = std::string(impl->ImplName) + " api=" + std::to_string(impl->ApiVersion.Major) + '.' + std::to_string(impl->ApiVersion.Minor) +
             " accel=" + std::to_string(impl->AccelerationMode) + " device=" + impl->Dev.DeviceID;
      MFXDispReleaseImplDescription(loader, impl);

      mfxExtendedDeviceId *id {};
      if (MFXEnumImplementations(loader, index, MFX_IMPLCAPS_DEVICE_ID_EXTENDED, (mfxHDL *) &id) == MFX_ERR_NONE) {
        text += std::string(" idMatch=") + (id->DeviceID == adapter.DeviceId ? "1" : "0") +
                " luidMatch=" + (!id->LUIDValid ? "unknown" : std::memcmp(id->DeviceLUID, &adapter.AdapterLuid, sizeof(LUID)) == 0 ? "1" : "0");
        MFXDispReleaseImplDescription(loader, id);
      }
      return text;
    }

    /// 開得成、而且真的接上我們的 D3D11 裝置才算
    mfxSession open_session(mfxLoader loader, ID3D11Device *device, const DXGI_ADAPTER_DESC &adapter, std::string &chosen, std::string &why) {
      for (mfxU32 i = 0; i < 16; ++i) {
        mfxImplDescription *impl {};
        const auto found = MFXEnumImplementations(loader, i, MFX_IMPLCAPS_IMPLDESCSTRUCTURE, (mfxHDL *) &impl);
        if (found == MFX_ERR_NOT_FOUND) {
          break;
        }
        if (found != MFX_ERR_NONE) {
          continue;
        }
        MFXDispReleaseImplDescription(loader, impl);

        mfxSession session {};
        auto status = MFXCreateSession(loader, i, &session);
        if (status == MFX_ERR_NONE) {
          status = MFXVideoCORE_SetHandle(session, MFX_HANDLE_D3D11_DEVICE, device);
          if (status == MFX_ERR_NONE) {
            chosen = describe(loader, i, adapter);
            return session;
          }
          MFXClose(session);
          why += " #" + std::to_string(i) + " set device=" + std::to_string(status);
        } else {
          why += " #" + std::to_string(i) + " create=" + std::to_string(status);
        }
      }
      return nullptr;
    }

    /// 全部失敗時：這台到底有哪些執行元件
    std::string list_implementations(const DXGI_ADAPTER_DESC &adapter) {
      std::string text;
      if (const auto loader = MFXLoad()) {
        for (mfxU32 i = 0; i < 8; ++i) {
          const auto one = describe(loader, i, adapter);
          if (one.empty()) {
            break;
          }
          text += " [" + one + ']';
        }
        MFXUnload(loader);
      }
      return text.empty() ? " none" : text;
    }

    int own_device(AVBufferRef **out, AVBufferRef *d3d11) {
      const auto device = ((AVD3D11VADeviceContext *) ((AVHWDeviceContext *) d3d11->data)->hwctx)->device;
      com_t<IDXGIDevice> dxgi;
      com_t<IDXGIAdapter> dxgi_adapter;
      DXGI_ADAPTER_DESC adapter {};
      if (FAILED(device->QueryInterface(IID_IDXGIDevice, (void **) &dxgi)) || FAILED(dxgi->GetAdapter(&dxgi_adapter)) || FAILED(dxgi_adapter->GetDesc(&adapter)) ||
          adapter.VendorId != 0x8086) {
        return AVERROR(ENODEV);
      }

      std::string why;
      for (const auto &a : attempts) {
        why += std::string(why.empty() ? "" : ";") + ' ' + a.what + ':';
        const auto loader = make_loader(a, adapter.AdapterLuid);
        if (!loader) {
          why += " no loader";
          continue;
        }
        std::string chosen;
        const auto session = open_session(loader, device, adapter, chosen, why);
        if (!session) {
          MFXUnload(loader);
          why += " nothing usable";
          continue;
        }

        AVBufferRef *ref = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_QSV);
        if (!ref) {
          MFXClose(session);
          MFXUnload(loader);
          return AVERROR(ENOMEM);
        }
        const auto ctx = (AVHWDeviceContext *) ref->data;
        const auto hw = (AVQSVDeviceContext *) ctx->hwctx;
        hw->session = session;
        hw->loader = loader;
        ctx->user_opaque = new owned_t {av_buffer_ref(d3d11)};
        ctx->free = free_device;
        if (const int err = av_hwdevice_ctx_init(ref); err < 0) {
          av_buffer_unref(&ref);
          why += " init=" + std::to_string(err);
          continue;
        }

        static std::mutex log_mutex;
        static std::string logged;
        const std::string line = std::string(a.what) + "): " + chosen;
        std::lock_guard lk(log_mutex);
        if (logged != line) {  // 每次探測、每一場都會開好幾次，一樣的只記一次
          logged = line;
          BOOST_LOG(info) << "[VIPLE-QSV] opened Quick Sync without FFmpeg's device check ("sv << line;
        }
        *out = ref;
        return 0;
      }

      static std::atomic_flag reported;
      if (!reported.test_and_set()) {
        BOOST_LOG(warning) << "[VIPLE-QSV] no Quick Sync session on this Intel adapter -"sv << why << ". Runtimes found:"sv << list_implementations(adapter)
                           << ". Updating the Intel graphics driver usually fixes this."sv;
      }
      return AVERROR_UNKNOWN;
    }
  }  // namespace

  int derive_device(AVBufferRef **out, AVBufferRef *d3d11) {
    // 這台要靠自己開才行時就直接自己開：每次探測編碼器都先讓 FFmpeg 失敗一次，log 會多出幾十行錯誤
    static std::atomic_bool own_first {false};
    if (own_first && own_device(out, d3d11) == 0) {
      return 0;
    }
    const int err = av_hwdevice_ctx_create_derived(out, AV_HWDEVICE_TYPE_QSV, d3d11, 0);
    if (err == 0 || own_first) {
      return err;
    }
    if (own_device(out, d3d11) == 0) {
      own_first = true;
      return 0;
    }
    return err;
  }
#else
  int derive_device(AVBufferRef **out, AVBufferRef *d3d11) {
    return av_hwdevice_ctx_create_derived(out, AV_HWDEVICE_TYPE_QSV, d3d11, 0);
  }
#endif
}  // namespace platf::qsv
