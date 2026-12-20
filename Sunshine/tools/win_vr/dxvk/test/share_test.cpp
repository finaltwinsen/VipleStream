// SPDX-License-Identifier: GPL-3.0-only
// §VR-DXVK-SHARE 的驗證小程式（docs/third_party/patches/dxvk.patch）：同一個行程兩個 D3D11 裝置，A 畫並分享、B 開啟後讀回
// 逐像素比對。不開視窗。d3d11.dll／dxgi.dll 從 exe 旁邊載入，沒有就是系統的（拿來當對照）；只用 NVIDIA 卡。
// 用法：share_test <模式> [幀數=200] [GPU 負載=0]，回傳 0＝全部通過。一般用 run_share_test.sh 跑整套。
//   kmt|nt[/wait|/flush]、ntmutex、kmtmutex：同一條執行緒輪流，每張都帶序號（/flush：A 只 Flush，不等 GPU）
//   rev-<種類>：反方向，開啟端寫、匯出端讀
//   first-<種類>：每輪新建一張，開啟端馬上寫一次就不再寫，匯出端讀（建立時的清零不可以晚到、把它蓋掉；多半在行程的第一張出現）
//   race-<種類>：兩條執行緒各跑各的，數撕裂與倒退；有 mutex 時兩邊輪流，每次讀到的一定是下一張
//   life：壽命、重用 handle、各種格式
//   cost-<種類>：A 的 Flush 只在別的裝置真的開著貼圖時才等 GPU，關掉就恢復（官方 DXVK 開不了，一定失敗）
//   reopen-<種類>：B 每張都重新開啟、讀完就關，A 只 Flush
//   sem：keyed mutex 的逾時與錯誤碼                    cross：另一張顯示卡不可以開成功（要有 Intel 內顯）
//   dual-<種類>：疊雙顯卡 layer 的單卡模擬時，右半只有第二個 VkDevice 畫
//   render：一般繪圖，印影像雜湊與每幀時間，用來比較不同的 DLL
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <d3d11_4.h>
#include <d3dcompiler.h>
#include <dxgi1_2.h>
#include <psapi.h>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

typedef HRESULT(WINAPI *PFN_FAC)(REFIID, void **);
static PFN_D3D11_CREATE_DEVICE pCreate;
static PFN_FAC pFac;
static pD3DCompile pComp;

static double now() {
  LARGE_INTEGER a, f;
  QueryPerformanceCounter(&a);
  QueryPerformanceFrequency(&f);
  return 1000.0 * a.QuadPart / f.QuadPart;
}

#define HR(x) \
  do { \
    HRESULT h_ = (x); \
    if (FAILED(h_)) { \
      printf("FAIL %s hr=%08lx line %d\n", #x, (unsigned long) h_, __LINE__); \
      exit(2); \
    } \
  } while (0)
static int W = 1920, H = 1080, HEAVY = 0;

static IDXGIAdapter1 *adapter(UINT vendor) {
  IDXGIFactory1 *f;
  HR(pFac(__uuidof(IDXGIFactory1), (void **) &f));
  IDXGIAdapter1 *a;
  for (UINT i = 0; f->EnumAdapters1(i, &a) == S_OK; i++) {
    DXGI_ADAPTER_DESC1 d;
    a->GetDesc1(&d);
    if (d.VendorId == vendor) {
      static int once = 0;
      if (!once++) {
        printf("adapter: %ls\n", d.Description);
      }
      return a;
    }
    a->Release();
  }
  return nullptr;
}

static const char *HLSL = R"(
cbuffer C:register(b0){uint f;uint heavy;uint2 pad;};
Texture2D<float4> T:register(t0);
float4 VS(uint i:SV_VertexID):SV_Position{return float4(i==2?3:-1,i==1?3:-1,0,1);}
float4 PS(float4 p:SV_Position):SV_Target{uint x=(uint)p.x,y=(uint)p.y;float w=0;[loop]for(uint k=0;k<heavy;k++)w+=sin(w+k+x);
 uint e=(w>1e30)?1:0;return float4((x*3+f*7+e)&255,(y*5+f*11)&255,(x^y^f)&255,f&255)/255.0;}
float4 R2(float4 p:SV_Position):SV_Target{return T.Load(int3(((int)p.x%256)*4+1,(int)p.y*4+2,0));}
float4 RD(float4 p:SV_Position):SV_Target{return T.Load(int3((int2)p.xy,0));}
)";

struct Dev {
  ID3D11Device *d = 0;
  ID3D11Device1 *d1 = 0;
  ID3D11DeviceContext *c = 0;
  ID3D11VertexShader *vs;
  ID3D11PixelShader *ps, *rd, *r2;
  ID3D11Buffer *cb;
  ID3D11Query *q;
  ID3D11Texture2D *rt = 0, *st = 0;
  ID3D11RenderTargetView *rv = 0;

  bool make(UINT vendor = 0x10de) {
    auto a = adapter(vendor);
    if (!a) {
      return false;
    }
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1, g;
    HR(pCreate(a, D3D_DRIVER_TYPE_UNKNOWN, 0, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1, D3D11_SDK_VERSION, &d, &g, &c));
    a->Release();
    HR(d->QueryInterface(__uuidof(ID3D11Device1), (void **) &d1));
    ID3D10Multithread *m;
    HR(c->QueryInterface(__uuidof(ID3D10Multithread), (void **) &m));
    m->SetMultithreadProtected(TRUE);
    m->Release();
    auto sh = [&](const char *e, const char *t) {
      ID3DBlob *b, *er = 0;
      if (FAILED(pComp(HLSL, strlen(HLSL), 0, 0, 0, e, t, 0, 0, &b, &er))) {
        printf("%s\n", (char *) er->GetBufferPointer());
        exit(2);
      }
      return b;
    };
    ID3DBlob *b = sh("VS", "vs_5_0");
    HR(d->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), 0, &vs));
    b->Release();
    b = sh("PS", "ps_5_0");
    HR(d->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), 0, &ps));
    b->Release();
    b = sh("RD", "ps_5_0");
    HR(d->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), 0, &rd));
    b->Release();
    b = sh("R2", "ps_5_0");
    HR(d->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), 0, &r2));
    b->Release();
    D3D11_BUFFER_DESC bd {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    HR(d->CreateBuffer(&bd, 0, &cb));
    D3D11_QUERY_DESC qd {D3D11_QUERY_EVENT, 0};
    HR(d->CreateQuery(&qd, &q));
    return true;
  }

  void state(int w, int h) {
    D3D11_VIEWPORT v {0, 0, (float) w, (float) h, 0, 1};
    c->RSSetViewports(1, &v);
    c->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c->VSSetShader(vs, 0, 0);
  }

  void paint(ID3D11RenderTargetView *r, uint32_t f, int w, int h) {
    uint32_t u[4] = {f, (uint32_t) HEAVY, 0, 0};
    c->UpdateSubresource(cb, 0, 0, u, 0, 0);
    state(w, h);
    c->OMSetRenderTargets(1, &r, 0);
    c->PSSetConstantBuffers(0, 1, &cb);
    c->PSSetShader(ps, 0, 0);
    c->Draw(3, 0);
    ID3D11RenderTargetView *n = 0;
    c->OMSetRenderTargets(1, &n, 0);
  }

  void wait() {
    c->End(q);
    BOOL b;
    while (c->GetData(q, &b, 4, 0) != S_OK) {
      Sleep(0);
    }
  }

  void own(int w, int h) {
    if (rt) {
      rt->Release();
      st->Release();
      rv->Release();
    }
    D3D11_TEXTURE2D_DESC t {(UINT) w, (UINT) h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    HR(d->CreateTexture2D(&t, 0, &rt));
    HR(d->CreateRenderTargetView(rt, 0, &rv));
    t.BindFlags = 0;
    t.Usage = D3D11_USAGE_STAGING;
    t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    HR(d->CreateTexture2D(&t, 0, &st));
  }

  void sample(ID3D11ShaderResourceView *s, int w, int h) {
    state(w, h);
    c->OMSetRenderTargets(1, &rv, 0);
    c->PSSetShader(rd, 0, 0);
    c->PSSetShaderResources(0, 1, &s);
    c->Draw(3, 0);
    ID3D11ShaderResourceView *n = 0;
    c->PSSetShaderResources(0, 1, &n);
    ID3D11RenderTargetView *nr = 0;
    c->OMSetRenderTargets(1, &nr, 0);
    c->CopyResource(st, rt);
  }

  // 回傳：0＝整張是第 f 幀；1＝整張是別的幀（舊內容，*got）；2＝混到兩幀以上（撕裂）或內容不對
  int check(uint32_t f, uint32_t *got = nullptr) {
    D3D11_MAPPED_SUBRESOURCE m;
    HR(c->Map(st, 0, D3D11_MAP_READ, 0, &m));
    D3D11_TEXTURE2D_DESC t;
    st->GetDesc(&t);
    int r = 0;
    uint32_t a = ((uint8_t *) m.pData)[3];
    if (got) {
      *got = a;
    }
    uint32_t g = f & 255;
    if (a != g) {
      r = 1;
      g = a;
    }
    for (UINT y = 0; y < t.Height && r < 2; y++) {
      auto p = (uint32_t *) ((uint8_t *) m.pData + y * m.RowPitch);
      for (UINT x = 0; x < t.Width; x++) {
        uint32_t e = ((x * 3 + g * 7) & 255) | ((y * 5 + g * 11) & 255) << 8 | ((x ^ y ^ g) & 255) << 16 | g << 24;
        if (p[x] != e) {
          r = 2;
          break;
        }
      }
    }
    c->Unmap(st, 0);
    return r;
  }
};

struct Shared {
  ID3D11Texture2D *a = 0, *b = 0;
  ID3D11RenderTargetView *rv = 0;
  ID3D11ShaderResourceView *sv = 0;
  IDXGIKeyedMutex *ma = 0, *mb = 0;
  HANDLE h = 0;
  bool nt = false;

  HRESULT exp(Dev &A, UINT misc, int w, int h_, DXGI_FORMAT fmt = DXGI_FORMAT_R8G8B8A8_UNORM) {
    D3D11_TEXTURE2D_DESC t {(UINT) w, (UINT) h_, 1, 1, fmt, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, misc};
    HRESULT r = A.d->CreateTexture2D(&t, 0, &a);
    if (FAILED(r)) {
      return r;
    }
    HR(A.d->CreateRenderTargetView(a, 0, &rv));
    nt = misc & D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    if (nt) {
      IDXGIResource1 *x;
      HR(a->QueryInterface(__uuidof(IDXGIResource1), (void **) &x));
      r = x->CreateSharedHandle(0, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, 0, &h);
      x->Release();
    } else {
      IDXGIResource *x;
      HR(a->QueryInterface(__uuidof(IDXGIResource), (void **) &x));
      r = x->GetSharedHandle(&h);
      x->Release();
    }
    if (misc & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
      HR(a->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **) &ma));
    }
    return r;
  }

  HRESULT open(Dev &B) {
    HRESULT r = nt ? B.d1->OpenSharedResource1(h, __uuidof(ID3D11Texture2D), (void **) &b) : B.d->OpenSharedResource(h, __uuidof(ID3D11Texture2D), (void **) &b);
    if (FAILED(r) || !b) {
      return FAILED(r) ? r : E_FAIL;
    }
    HR(B.d->CreateShaderResourceView(b, 0, &sv));
    if (ma) {
      HR(b->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **) &mb));
    }
    return S_OK;
  }

  void relA() {
    if (ma) {
      ma->Release();
    }
    if (rv) {
      rv->Release();
    }
    if (a) {
      a->Release();
    }
    ma = 0;
    rv = 0;
    a = 0;
  }

  void relB() {
    if (mb) {
      mb->Release();
    }
    if (sv) {
      sv->Release();
    }
    if (b) {
      b->Release();
    }
    mb = 0;
    sv = 0;
    b = 0;
  }

  void close() {
    relA();
    relB();
    if (nt && h) {
      CloseHandle(h);
    }
    h = 0;
  }
};

static int fails = 0;

static void expect(const char *n, bool ok) {
  printf("  %-46s %s\n", n, ok ? "ok" : "BAD");
  if (!ok) {
    fails++;
  }
}

static UINT miscOf(const std::string &m) {
  return m == "kmt" ? D3D11_RESOURCE_MISC_SHARED : m == "nt"     ? D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED :
                                                 m == "kmtmutex" ? D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX :
                                                                   D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
}

static size_t priv() {
  PROCESS_MEMORY_COUNTERS_EX p {};
  p.cb = sizeof p;
  GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *) &p, sizeof p);
  return p.PrivateUsage >> 20;
}

// 同一條執行緒輪流：A 畫 → 同步（flush＝只 Flush；wait＝等查詢；mutex）→ B 讀。每張都帶序號
static int seq(Dev &A, Dev &B, const std::string &kind, const std::string &sync, int n) {
  Shared s;
  HRESULT r = s.exp(A, miscOf(kind), W, H);
  if (FAILED(r)) {
    printf("%s: export failed hr=%08lx\n", kind.c_str(), (unsigned long) r);
    return 1;
  }
  r = s.open(B);
  if (FAILED(r)) {
    printf("%s: OPEN FAILED hr=%08lx\n", kind.c_str(), (unsigned long) r);
    s.close();
    return 1;
  }
  B.own(W, H);
  int bad[3] {};
  double t0 = now(), tp = 0;
  for (int f = 1; f <= n; f++) {
    if (s.ma) {
      HRESULT q = s.ma->AcquireSync(0, 5000);
      if (q != S_OK) {
        printf("A acquire %08lx\n", (unsigned long) q);
        exit(2);
      }
    };
    double a = now();
    A.paint(s.rv, f, W, H);
    if (s.ma) {
      HR(s.ma->ReleaseSync(1));
    } else if (sync == "wait") {
      A.wait();
    } else {
      A.c->Flush();
    }
    tp += now() - a;
    if (s.mb) {
      HRESULT q = s.mb->AcquireSync(1, 5000);
      if (q != S_OK) {
        printf("B acquire %08lx\n", (unsigned long) q);
        exit(2);
      }
    };
    B.sample(s.sv, W, H);
    if (s.mb) {
      HR(s.mb->ReleaseSync(0));
    }
    bad[B.check(f)]++;
  }
  printf("%s/%s heavy=%d: frames=%d ok=%d stale=%d torn=%d  (A paint+sync %.3f ms, frame %.3f ms)\n", kind.c_str(), sync.c_str(), HEAVY, n, bad[0], bad[1], bad[2], tp / n, (now() - t0) / n);
  s.close();
  return bad[1] || bad[2];
}

// 兩條執行緒同時跑：A 一直更新、只 Flush；B 一直讀。數撕裂與序號倒退（沒有 mutex 時供比較用）。
// 有 mutex 時兩邊嚴格輪流，所以每次要剛好讀到下一張：互斥失效或寫的一方卡住不動都會算進 skipped
static int race(Dev &A, Dev &B, const std::string &kind, int n) {
  Shared s;
  if (FAILED(s.exp(A, miscOf(kind), W, H)) || FAILED(s.open(B))) {
    printf("race: open failed\n");
    return 1;
  }
  B.own(W, H);
  std::atomic<bool> stop {false};
  std::atomic<uint32_t> pub {0};
  std::thread ta([&] {
    for (uint32_t f = 1; !stop; f++) {
      if (s.ma) {
        if (s.ma->AcquireSync(0, 1000) != S_OK) {
          f--;  // 這張沒有畫，序號不可以跳
          continue;
        }
      }
      A.paint(s.rv, f, W, H);
      if (s.ma) {
        s.ma->ReleaseSync(1);
      } else {
        A.c->Flush();
      }
      pub = f;
      if (!s.ma) {
        Sleep(4);
      }
    }
  });
  const bool mutex = s.ma != nullptr;  // close() 會把 ma 清掉
  int torn = 0, back = 0, old = 0, skipped = 0;
  uint32_t last = 0;
  for (int i = 0; i < n; i++) {
    if (s.mb) {
      if (s.mb->AcquireSync(1, 1000) != S_OK) {
        torn++;
        continue;
      }
    }
    uint32_t lo = pub;
    B.sample(s.sv, W, H);
    if (s.mb) {
      s.mb->ReleaseSync(0);
    }
    uint32_t g;
    int r = B.check(0, &g);
    if (r == 2) {
      torn++;
    } else {
      if (i && (uint8_t) (g - last) > 128) {
        back++;
      }
      if ((uint8_t) (g - (uint8_t) lo) > 128) {
        old++;
      }
      if (mutex && g != ((last + 1) & 255)) {
        skipped++;
      }
      last = g;
    }
  }
  stop = true;
  ta.join();
  printf("race %s heavy=%d: reads=%d torn=%d backwards=%d older-than-flushed=%d skipped=%d (A frames %u)\n", kind.c_str(), HEAVY, n, torn, back, old, skipped, (unsigned) pub);
  s.close();
  return mutex ? torn || back || old || skipped : 0;
}

// A 連續「畫＋Flush」200 次的 CPU 時間，取三輪最短的，避免別的程式搶 CPU 造成誤判
static double flushCost(Dev &A, Shared &s) {
  double best = 1e9;
  for (int r = 0; r < 4; r++) {
    A.wait();
    double t = now();
    for (int i = 0; i < 200; i++) {
      A.paint(s.rv, i, W, H);
      A.c->Flush();
    }
    t = now() - t;
    A.wait();
    if (r && t < best) {  // 第一輪是暖機
      best = t;
    }
  }
  return best;
}

static void cost(Dev &A, Dev &B, const std::string &kind) {
  if (!HEAVY) {
    HEAVY = 300;  // GPU 要有事做，等不等才分得出來
  }
  Shared s;
  HR(s.exp(A, miscOf(kind), W, H));
  if (s.ma) {
    s.ma->AcquireSync(0, 1000);  // 畫的時候要持有；有 mutex 的貼圖靠 ReleaseSync，Flush 從頭到尾都不等
  }
  auto closeB = [&] {
    s.relB();
    B.c->ClearState();
    B.c->Flush();
    B.wait();
  };
  double never = flushCost(A, s), open1 = 0, two = 0, one = 0, shut = 0, again = 0;
  bool ok = SUCCEEDED(s.open(B));
  open1 = flushCost(A, s);
  // 同一張開兩次、只關一次：還有人開著，要照樣等
  Shared s2;
  s2.h = s.h;
  s2.nt = s.nt;
  ok &= SUCCEEDED(s2.open(B));
  two = flushCost(A, s);
  s2.relB();
  one = flushCost(A, s);
  closeB();
  shut = flushCost(A, s);
  ok &= SUCCEEDED(s.open(B));
  again = flushCost(A, s);
  closeB();
  double shut2 = flushCost(A, s);
  printf("cost %s heavy=%d: 200 paint+Flush CPU ms: never opened %.2f, open %.2f, twice %.2f, one left %.2f, closed %.2f, reopened %.2f, closed %.2f\n", kind.c_str(), HEAVY, never, open1, two, one, shut, again, shut2);
  expect("opens", ok);
  const double idle = std::max(never * 4, 4.0), busy = never * 10;
  if (s.ma) {
    expect("never waits with a mutex", std::max({open1, two, one, shut, again, shut2}) < idle);
    s.ma->ReleaseSync(0);
  } else {
    expect("waits while open", std::min({open1, two, again}) > std::max(busy, idle));
    expect("still waits while one of two is open", one > std::max(busy, idle));
    expect("no wait once closed", shut < idle && shut2 < idle);
  }
  s.close();
}

// B 每張都重新開啟、讀完就關：A 在 Flush 時沒有人開著所以不等，要靠開啟時等 GPU 才不會讀到上一張
static int reopen(Dev &A, Dev &B, const std::string &kind, int n) {
  Shared s;
  HR(s.exp(A, miscOf(kind), W, H));
  B.own(W, H);
  int bad[3] {}, failed = 0;
  for (int f = 1; f <= n; f++) {
    A.paint(s.rv, f, W, H);
    A.c->Flush();
    if (FAILED(s.open(B))) {
      failed++;
      continue;
    }
    B.sample(s.sv, W, H);
    s.relB();
    bad[B.check(f)]++;
  }
  printf("reopen %s heavy=%d: frames=%d ok=%d stale=%d torn=%d open failed=%d\n", kind.c_str(), HEAVY, n, bad[0], bad[1], bad[2], failed);
  s.close();
  return bad[1] || bad[2] || failed;
}

// 反方向：開啟端（B）寫、匯出端（A）讀。沒有 mutex 時 B 要等 GPU 做完，DXVK 的 Flush 等待只涵蓋匯出端寫的方向
static int rev(Dev &A, Dev &B, const std::string &kind, int n) {
  Shared s;
  if (FAILED(s.exp(A, miscOf(kind), W, H)) || FAILED(s.open(B))) {
    printf("rev: open failed\n");
    return 1;
  }
  ID3D11RenderTargetView *bv;
  ID3D11ShaderResourceView *as;
  HR(B.d->CreateRenderTargetView(s.b, 0, &bv));
  HR(A.d->CreateShaderResourceView(s.a, 0, &as));
  A.own(W, H);
  int bad = 0;
  for (int f = 1; f <= n; f++) {
    if (s.mb && s.mb->AcquireSync(0, 5000) != S_OK) {
      bad++;
    }
    B.paint(bv, f, W, H);
    if (s.mb) {
      s.mb->ReleaseSync(1);
    } else {
      B.wait();
    }
    if (s.ma && s.ma->AcquireSync(1, 5000) != S_OK) {
      bad++;
    }
    A.sample(as, W, H);
    if (s.ma) {
      s.ma->ReleaseSync(0);
    }
    bad += A.check(f) != 0;
  }
  bv->Release();
  as->Release();
  printf("rev %s: frames=%d bad=%d\n", kind.c_str(), n, bad);
  s.close();
  return bad;
}

// 建立之後開啟端馬上寫一次：匯出端建立時的清零如果還沒做完，寫進去的內容會被蓋成全黑，而且之後沒有人再寫
static int firstWrite(Dev &A, Dev &B, const std::string &kind, int n) {
  int bad = 0;
  A.own(W, H);
  for (int f = 1; f <= n; f++) {
    Shared s;
    if (FAILED(s.exp(A, miscOf(kind), W, H)) || FAILED(s.open(B))) {
      printf("first: open failed\n");
      return 1;
    }
    ID3D11RenderTargetView *bv;
    ID3D11ShaderResourceView *as;
    HR(B.d->CreateRenderTargetView(s.b, 0, &bv));
    HR(A.d->CreateShaderResourceView(s.a, 0, &as));
    if (s.mb && s.mb->AcquireSync(0, 5000) != S_OK) {
      bad++;
    }
    B.paint(bv, f, W, H);
    if (s.mb) {
      s.mb->ReleaseSync(1);
    } else {
      B.wait();
    }
    if (s.ma && s.ma->AcquireSync(1, 5000) != S_OK) {
      bad++;
    }
    A.sample(as, W, H);
    if (s.ma) {
      s.ma->ReleaseSync(0);
    }
    if (A.check(f)) {
      if (!bad) {
        printf("first %s: FAILED at texture %d\n", kind.c_str(), f);
      }
      bad++;
    }
    bv->Release();
    as->Release();
    s.close();
  }
  printf("first %s: textures=%d bad=%d\n", kind.c_str(), n, bad);
  return bad;
}

// 疊雙顯卡 layer 的單卡模擬用：512x256 並排的「眼睛」畫面，左右半各取樣一次共用貼圖；右半只有第二個 VkDevice 畫
static int dual(Dev &A, Dev &B, const std::string &kind, int n) {
  Shared s;
  if (FAILED(s.exp(A, miscOf(kind), W, H)) || FAILED(s.open(B))) {
    printf("dual: open failed\n");
    return 1;
  }
  B.own(512, 256);
  int bl = 0, br = 0, blk = 0;
  for (int f = 1; f <= n; f++) {
    if (s.ma) {
      s.ma->AcquireSync(0, 5000);
    }
    A.paint(s.rv, f, W, H);
    if (s.ma) {
      s.ma->ReleaseSync(1);
    } else {
      A.wait();
    }
    if (s.mb) {
      s.mb->AcquireSync(1, 5000);
    }
    B.state(512, 256);
    float cl[4] = {1, 0, 0, 1};
    B.c->ClearRenderTargetView(B.rv, cl);
    B.c->OMSetRenderTargets(1, &B.rv, 0);
    B.c->PSSetShader(B.r2, 0, 0);
    B.c->PSSetShaderResources(0, 1, &s.sv);
    for (int e = 0; e < 2; e++) {
      D3D11_VIEWPORT v {e * 256.f, 0, 256, 256, 0, 1};
      D3D11_RECT r {e * 256, 0, e * 256 + 256, 256};
      B.c->RSSetViewports(1, &v);
      B.c->RSSetScissorRects(1, &r);
      B.c->Draw(3, 0);
    }
    ID3D11ShaderResourceView *z = 0;
    B.c->PSSetShaderResources(0, 1, &z);
    ID3D11RenderTargetView *nr = 0;
    B.c->OMSetRenderTargets(1, &nr, 0);
    B.c->CopyResource(B.st, B.rt);
    D3D11_MAPPED_SUBRESOURCE m;
    HR(B.c->Map(B.st, 0, D3D11_MAP_READ, 0, &m));
    if (s.mb) {
      s.mb->ReleaseSync(0);
    }
    int d[2] = {};
    uint32_t sample = 0;
    for (uint32_t y = 0; y < 256; y++) {
      for (uint32_t x = 0; x < 512; x++) {
        uint32_t p = ((uint32_t *) ((uint8_t *) m.pData + y * m.RowPitch))[x], sx = (x % 256) * 4 + 1, sy = y * 4 + 2, g = f & 255, e = ((sx * 3 + g * 7) & 255) | ((sy * 5 + g * 11) & 255) << 8 | ((sx ^ sy ^ g) & 255) << 16 | g << 24;
        if (p != e) {
          d[x / 256]++;
          if (x >= 256) {
            sample = p;
          }
        }
      }
    }
    B.c->Unmap(B.st, 0);
    if (d[0]) {
      bl++;
    }
    if (d[1]) {
      br++;
      if (!sample) {
        blk++;
      }
    }
    Sleep(3);
  }
  printf("dual %s: frames=%d left bad=%d right bad=%d (black %d)\n", kind.c_str(), n, bl, br, blk);
  s.close();
  return bl || br;
}

static void life(Dev &A, Dev &B) {
  printf("life:\n");
  for (auto k : {"kmt", "nt"}) {
    Shared s;
    HR(s.exp(A, miscOf(k), 640, 360));
    HRESULT r = s.open(B);
    expect((std::string(k) + ": open").c_str(), SUCCEEDED(r));
    if (FAILED(r)) {
      s.close();
      continue;
    }
    ID3D11Texture2D *b2 = 0;
    r = s.nt ? B.d1->OpenSharedResource1(s.h, __uuidof(ID3D11Texture2D), (void **) &b2) : B.d->OpenSharedResource(s.h, __uuidof(ID3D11Texture2D), (void **) &b2);
    expect("second open of the same handle", SUCCEEDED(r) && b2);
    if (b2) {
      b2->Release();
    }
    ID3D11Texture2D *as = 0;
    r = s.nt ? A.d1->OpenSharedResource1(s.h, __uuidof(ID3D11Texture2D), (void **) &as) : A.d->OpenSharedResource(s.h, __uuidof(ID3D11Texture2D), (void **) &as);
    expect("open on the exporting device", SUCCEEDED(r) && as);
    if (as) {
      as->Release();
    }
    D3D11_TEXTURE2D_DESC da, db;
    s.a->GetDesc(&da);
    s.b->GetDesc(&db);
    expect("description matches", !memcmp(&da, &db, sizeof da));
    A.paint(s.rv, 77, 640, 360);
    A.wait();
    s.relA();
    A.c->Flush();
    Sleep(20);
    B.own(640, 360);
    B.sample(s.sv, 640, 360);
    expect("exporter released, content still there", B.check(77) == 0);
    if (!s.nt) {
      IDXGIResource *x;
      HR(s.b->QueryInterface(__uuidof(IDXGIResource), (void **) &x));
      HANDLE h2 = 0;
      r = x->GetSharedHandle(&h2);
      x->Release();
      expect("opened texture reports the same handle", SUCCEEDED(r) && h2 == s.h);
      ID3D11Texture2D *a2 = 0;
      r = A.d->OpenSharedResource(s.h, __uuidof(ID3D11Texture2D), (void **) &a2);
      expect("handle still valid while opened elsewhere", SUCCEEDED(r) && a2);
      if (a2) {
        a2->Release();
      }
      HANDLE old = s.h;
      s.relB();
      B.c->ClearState();
      B.c->Flush();
      B.wait();
      A.c->ClearState();
      A.c->Flush();
      A.wait();
      Sleep(50);
      ID3D11Texture2D *z = 0;
      r = B.d->OpenSharedResource(old, __uuidof(ID3D11Texture2D), (void **) &z);
      expect("all released: handle refused", FAILED(r) && !z);
      if (z) {
        z->Release();
      }
    }
    s.close();
  }
  {
    ID3D11Texture2D *z = 0;
    HRESULT r = B.d->OpenSharedResource((HANDLE) (uintptr_t) 0xc0001234, __uuidof(ID3D11Texture2D), (void **) &z);
    expect("unknown kmt handle refused", FAILED(r) && !z);
    HANDLE ev = CreateEventA(0, 0, 0, 0);
    r = B.d1->OpenSharedResource1(ev, __uuidof(ID3D11Texture2D), (void **) &z);
    expect("unrelated nt handle refused", FAILED(r) && !z);
    CloseHandle(ev);
  }
  int bad = 0;
  size_t m0 = 0, m1 = 0;
  for (int i = 0; i < 400; i++) {
    if (i == 100) {
      m0 = priv();
    }
    Shared s;
    int w = 64 + (i * 37) % 500, h = 64 + (i * 53) % 300;
    const char *ks[] = {"kmt", "nt", "ntmutex", "kmtmutex"};
    if (FAILED(s.exp(A, miscOf(ks[i % 4]), w, h)) || FAILED(s.open(B))) {
      bad++;
      s.close();
      continue;
    }
    B.own(w, h);
    if (s.ma) {
      s.ma->AcquireSync(0, 1000);
    }
    A.paint(s.rv, i, w, h);
    if (s.ma) {
      s.ma->ReleaseSync(5);
    } else {
      A.wait();
    }
    if (s.mb) {
      s.mb->AcquireSync(5, 1000);
    }
    B.sample(s.sv, w, h);
    if (s.mb) {
      s.mb->ReleaseSync(0);
    }
    if (B.check(i)) {
      bad++;
    }
    s.close();
  }
  m1 = priv();
  printf("  churn 400: bad=%d private %zu -> %zu MB\n", bad, m0, m1);
  if (bad) {
    fails++;
  }
  if (m1 > m0 + 64) {
    printf("  LEAK?\n");
    fails++;
  }

  // 各種格式、mip 與陣列：A 用 UpdateSubresource 寫亂數，B 複製出來逐位元組比對
  struct F {
    DXGI_FORMAT f;
    UINT bpp, mips, arr, bind;
    const char *n;
  };

  const UINT RS = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  for (F q : {F {DXGI_FORMAT_B8G8R8A8_UNORM, 4, 1, 1, RS, "bgra8"}, F {DXGI_FORMAT_R8G8B8A8_TYPELESS, 4, 1, 1, RS, "rgba8 typeless"}, F {DXGI_FORMAT_R16G16B16A16_FLOAT, 8, 1, 1, RS, "rgba16f"}, F {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, 1, 1, RS, "rgba8 srgb"}, F {DXGI_FORMAT_R10G10B10A2_UNORM, 4, 1, 1, RS, "rgb10a2"}, F {DXGI_FORMAT_R8_UNORM, 1, 1, 1, RS, "r8"}, F {DXGI_FORMAT_NV12, 1, 1, 1, RS, "nv12"}, F {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 1, 1, RS | D3D11_BIND_UNORDERED_ACCESS, "rgba8 uav"}, F {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, RS, "rgba8 4 mips"}, F {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 3, 5, RS, "rgba8 3 mips x 5"}}) {
    for (UINT misc : {(UINT) D3D11_RESOURCE_MISC_SHARED, miscOf("nt"), miscOf("ntmutex")}) {
      D3D11_TEXTURE2D_DESC t {320, 192, q.mips, q.arr, q.f, {1, 0}, D3D11_USAGE_DEFAULT, q.bind, 0, misc};
      char nm[96];
      sprintf(nm, "%s misc=%x", q.n, misc);
      Shared s;
      HRESULT r = A.d->CreateTexture2D(&t, 0, &s.a);
      if (FAILED(r)) {
        printf("  %-46s not creatable (%08lx)\n", nm, (unsigned long) r);
        continue;
      }
      s.nt = misc & D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
      IDXGIResource1 *x;
      HR(s.a->QueryInterface(__uuidof(IDXGIResource1), (void **) &x));
      r = s.nt ? x->CreateSharedHandle(0, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, 0, &s.h) : x->GetSharedHandle(&s.h);
      x->Release();
      if (misc & D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX) {
        HR(s.a->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **) &s.ma));
      }
      if (SUCCEEDED(r)) {
        r = s.nt ? B.d1->OpenSharedResource1(s.h, __uuidof(ID3D11Texture2D), (void **) &s.b) : B.d->OpenSharedResource(s.h, __uuidof(ID3D11Texture2D), (void **) &s.b);
      }
      if (FAILED(r) || !s.b) {
        expect(nm, false);
        s.close();
        continue;
      }
      if (s.ma) {
        HR(s.b->QueryInterface(__uuidof(IDXGIKeyedMutex), (void **) &s.mb));
      }
      if (s.ma) {
        s.ma->AcquireSync(0, 1000);
      }
      std::vector<uint8_t> dat(320 * 192 * q.bpp * 2);
      for (auto &v : dat) {
        v = (uint8_t) (rand() >> 4) & 0x3f;
      }
      for (UINT l = 0; l < q.arr; l++) {
        for (UINT m = 0; m < q.mips; m++) {
          A.c->UpdateSubresource(s.a, m + l * q.mips, 0, dat.data() + l * 7 + m, (320 >> m) * q.bpp, 0);
        }
      }
      if (s.ma) {
        s.ma->ReleaseSync(1);
      } else {
        A.c->Flush();
      }
      if (s.mb) {
        s.mb->AcquireSync(1, 1000);
      }
      t.BindFlags = 0;
      t.MiscFlags = 0;
      t.Usage = D3D11_USAGE_STAGING;
      t.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      ID3D11Texture2D *st;
      HR(B.d->CreateTexture2D(&t, 0, &st));
      B.c->CopyResource(st, s.b);
      bool ok = true;
      for (UINT l = 0; l < q.arr; l++) {
        for (UINT m = 0; m < q.mips; m++) {
          D3D11_MAPPED_SUBRESOURCE mp;
          HR(B.c->Map(st, m + l * q.mips, D3D11_MAP_READ, 0, &mp));
          UINT rows = (192 >> m) * (q.f == DXGI_FORMAT_NV12 ? 3 : 2) / 2, rb = (320 >> m) * q.bpp;
          for (UINT y = 0; y < rows; y++) {
            ok &= !memcmp((uint8_t *) mp.pData + y * mp.RowPitch, dat.data() + l * 7 + m + y * rb, rb);
          }
          B.c->Unmap(st, m + l * q.mips);
        }
      }
      st->Release();
      if (s.mb) {
        s.mb->ReleaseSync(0);
      }
      expect(nm, ok);
      s.close();
    }
  }
  {
    Shared s;
    HR(s.exp(A, miscOf("nt"), 64, 64));
    IDXGIResource1 *x;
    HR(s.a->QueryInterface(__uuidof(IDXGIResource1), (void **) &x));
    HANDLE h = 0;
    wchar_t nm[64];
    swprintf(nm, 64, L"viple_share_test_%lu", GetCurrentProcessId());
    HRESULT r = x->CreateSharedHandle(0, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nm, &h);
    x->Release();
    printf("  named handle -> %08lx\n", (unsigned long) r);
    if (SUCCEEDED(r)) {
      ID3D11Texture2D *b = 0;
      r = B.d1->OpenSharedResource1(h, __uuidof(ID3D11Texture2D), (void **) &b);
      expect("named handle opens", SUCCEEDED(r) && b);
      if (b) {
        b->Release();
      }
      HANDLE d = 0;
      DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &d, 0, 0, DUPLICATE_SAME_ACCESS);
      CloseHandle(h);
      b = 0;
      r = B.d1->OpenSharedResource1(d, __uuidof(ID3D11Texture2D), (void **) &b);
      expect("duplicated handle opens", SUCCEEDED(r) && b);
      if (b) {
        b->Release();
      }
      CloseHandle(d);
    }
    s.close();
  }
}

static void mutexsem(Dev &A, Dev &B) {
  printf("mutex semantics:\n");
  for (auto k : {"ntmutex", "kmtmutex"}) {
    printf(" %s\n", k);
    Shared s;
    HR(s.exp(A, miscOf(k), 64, 64));
    if (FAILED(s.open(B))) {
      expect("open", false);
      s.close();
      continue;
    }
    HRESULT r;
    expect("A acquire(0)", s.ma->AcquireSync(0, 0) == S_OK);
    r = s.ma->AcquireSync(0, 0);
    printf("    A acquire again -> %08lx\n", (unsigned long) r);
    double t = now();
    r = s.mb->AcquireSync(0, 50);
    double el = now() - t;
    printf("    B acquire while held -> %08lx after %.0f ms\n", (unsigned long) r, el);
    expect("B timeout", r == (HRESULT) WAIT_TIMEOUT && el > 40 && el < 200);
    r = s.mb->ReleaseSync(0);
    printf("    B release not owned -> %08lx\n", (unsigned long) r);
    expect("B release not owned fails", FAILED(r));
    expect("A release(7)", s.ma->ReleaseSync(7) == S_OK);
    expect("B wrong key times out", s.mb->AcquireSync(3, 0) == (HRESULT) WAIT_TIMEOUT);
    std::thread th([&] {
      Sleep(60);
      s.ma->AcquireSync(7, INFINITE);
      s.ma->ReleaseSync(9);
    });
    t = now();
    r = s.mb->AcquireSync(9, INFINITE);
    el = now() - t;
    th.join();
    expect("B infinite wait is woken", r == S_OK && el > 40 && el < 1000);
    s.mb->ReleaseSync(0);
    s.ma->AcquireSync(0, 0);
    s.relA();
    A.c->ClearState();
    A.c->Flush();
    A.wait();
    Sleep(50);
    r = s.mb->AcquireSync(0, 20);
    printf("    owner destroyed while holding -> %08lx\n", (unsigned long) r);
    expect("not silently acquired", r != S_OK);
    s.close();
  }
}

static uint64_t fnv(const void *p, size_t n, uint64_t h = 1469598103934665603ull) {
  for (size_t i = 0; i < n; i++) {
    h = (h ^ ((const uint8_t *) p)[i]) * 1099511628211ull;
  }
  return h;
}

static void render(Dev &A, int n) {
  A.own(W, H);
  uint64_t h = 0;
  double t0 = now();
  for (int f = 0; f < n; f++) {
    for (int k = 0; k < 40; k++) {
      A.c->OMSetRenderTargets(1, &A.rv, 0);
      A.paint(A.rv, f * 40 + k, W, H);
      D3D11_VIEWPORT v {(float) (k * 13 % W), (float) (k * 7 % H), 333, 222, 0, 1};
      A.c->RSSetViewports(1, &v);
      A.c->OMSetRenderTargets(1, &A.rv, 0);
      A.c->Draw(3, 0);
    }
    A.c->CopyResource(A.st, A.rt);
    D3D11_MAPPED_SUBRESOURCE m;
    HR(A.c->Map(A.st, 0, D3D11_MAP_READ, 0, &m));
    if (f % 20 == 0) {
      for (int y = 0; y < H; y++) {
        h = fnv((uint8_t *) m.pData + y * m.RowPitch, W * 4, h + 1);
      }
    }
    A.c->Unmap(A.st, 0);
  }
  printf("render: %d frames hash=%016llx  %.3f ms/frame\n", n, (unsigned long long) h, (now() - t0) / n);
}

int main(int c, char **v) {
  setvbuf(stdout, 0, _IONBF, 0);
  std::string mode = c > 1 ? v[1] : "all";
  int n = c > 2 ? atoi(v[2]) : 200;
  HEAVY = c > 3 ? atoi(v[3]) : 0;
  HMODULE g = LoadLibraryA("dxgi.dll"), d = LoadLibraryA("d3d11.dll"), k = LoadLibraryA("d3dcompiler_47.dll");
  char p[MAX_PATH];
  GetModuleFileNameA(d, p, MAX_PATH);
  printf("d3d11: %s\n", (strstr(p, "ystem32") || strstr(p, "YSTEM32")) ? "SYSTEM" : "local (DXVK)");
  pCreate = (PFN_D3D11_CREATE_DEVICE) GetProcAddress(d, "D3D11CreateDevice");
  pFac = (PFN_FAC) GetProcAddress(g, "CreateDXGIFactory1");
  pComp = (pD3DCompile) GetProcAddress(k, "D3DCompile");
  Dev A, B;
  if (!A.make() || !B.make()) {
    printf("no nvidia adapter\n");
    return 3;
  }
  if (mode == "render") {
    render(A, n);
    return 0;
  }
  if (mode == "life") {
    life(A, B);
  } else if (mode == "sem") {
    mutexsem(A, B);
  } else if (mode == "cross") {
    Dev I;
    if (!I.make(0x8086)) {
      printf("no intel adapter\n");
      return 3;
    }
    for (auto kk : {"kmt", "nt"}) {
      Shared s;
      HR(s.exp(A, miscOf(kk), 256, 256));
      HRESULT r = s.open(I);
      printf("cross adapter %s open -> %08lx\n", kk, (unsigned long) r);
      expect("refused", FAILED(r));
      s.close();
    }
  } else if (mode.rfind("dual-", 0) == 0) {
    fails += dual(A, B, mode.substr(5), n);
  } else if (mode.rfind("rev-", 0) == 0) {
    fails += rev(A, B, mode.substr(4), n);
  } else if (mode.rfind("first-", 0) == 0) {
    fails += firstWrite(A, B, mode.substr(6), n);
  } else if (mode.rfind("race-", 0) == 0) {
    fails += race(A, B, mode.substr(5), n);
  } else if (mode.rfind("cost-", 0) == 0) {
    cost(A, B, mode.substr(5));
  } else if (mode.rfind("reopen-", 0) == 0) {
    fails += reopen(A, B, mode.substr(7), n);
  } else {
    size_t q = mode.find('/');
    std::string kind = mode.substr(0, q), sy = q == std::string::npos ? "wait" : mode.substr(q + 1);
    fails += seq(A, B, kind, sy, n);
  }
  printf("RESULT %s %s\n", mode.c_str(), fails ? "FAIL" : "PASS");
  return fails ? 1 : 0;
}
