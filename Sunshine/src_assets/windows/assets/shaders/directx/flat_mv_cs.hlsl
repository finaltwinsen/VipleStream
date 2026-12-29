// VipleStream §FLAT-FRUC-SRV（2026-12-01）：平面串流 server 協力補幀——編碼前在 host GPU 上算動態向量。
//
// 輸入是擷取到的原始畫面（還沒壓縮），輸出是每 8x8 像素一格（1/8 網格）的位移，方向跟 VR 的 m_Flow 一樣：
//   v = 上一張的位置 − 這一張的位置（全解析度像素）。
// 演算法（原型：scripts/benchmark/srvfruc_proto.py 的 srvbm；原型的 L3 窮舉在 host 上太慢，這裡改成先在 L4 窮舉）：
//   cs_luma  ：擷取畫面 → 1/2 解析度亮度（L1）
//   cs_down  ：L1 → L2（1/4）→ L3（1/8）→ L4（1/16），2x2 平均
//   cs_search：L4 窮舉，垂直 ±R3（L4 像素，±8＝全解析度 ±128 px）、水平 ±flags（獨顯 ±32＝±512 px），3x3 視窗平均絕對差＋lam×|v|；一格＝16 px
//   （§FLAT-MV-DARK）搜尋與細化的位移懲罰依 cur 視窗亮度標準差縮放，暗畫面不再被固定 lam 拉回原地；純平維持原懲罰。
//   （§FLAT-MV-DARK）cs_final 再要求非零向量的視窗代價比零向量低過 13% 才採用，避免雜訊小位移贏過原地。
//   cs_refine：L3（5x5 視窗）、L2（6x6）帶鄰格候選；L1（8x8）只在自己附近 ±1。輸出 1/8 網格
//   cs_final ：L1 拋物線次像素；允許時再加周圍八個半格候選（雙線性取樣、偏好整格的門檻）
//   cs_pack  ：3x3 中位數、併成 cell 大小的格、鄰格重評分、量化
// 每個 entry 都是 8x8 執行緒一組。
//
// 不依賴任何廠商 API：任何 D3D11（feature level 11.0）GPU 都跑得動（server 沒有 NVIDIA 也一樣）。

cbuffer FlatMvCB : register(b0) {
  uint2 srcSize;    // 擷取畫面尺寸
  uint2 dstSize;    // 這一趟輸出貼圖尺寸（cs_luma／cs_down 用）
  uint2 gridSize;   // 向量網格尺寸（ceil(src/8)）
  int R3;           // L3 搜尋半徑（L3 像素）
  int level;        // cs_refine：2＝L2（scale 4、視窗 6）、1＝L1（scale 2、視窗 8）
  float lam;        // 位移懲罰（每 L3 像素；其他層按比例）
  float step;       // 量化步距（估計器像素；1 原始像素或半格）
  uint linearIn;    // 1＝擷取畫面是線性 fp16（HDR／scRGB）：先 gamma 壓回感知空間
  uint flags;       // cs_refine：b0＝帶 8 個鄰格的候選、b1＝上一層是一半大小的網格（L4→L3）；cs_final：b2＝半格候選
};

// ---------------------------------------------------------------- cs_luma
Texture2D<float4> capTex : register(t0);
RWTexture2D<float> lumaOut : register(u0);

float toLuma(float3 c) {
  float y = dot(c, float3(0.2126, 0.7152, 0.0722));
  if (linearIn != 0) {
    y = pow(saturate(y), 1.0 / 2.2);
  }
  return saturate(y);
}

[numthreads(8, 8, 1)]
void cs_luma(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstSize.x || id.y >= dstSize.y) {
    return;
  }
  int2 s = int2(id.xy) * 2;
  int2 m = int2(srcSize) - 1;
  float a = toLuma(capTex.Load(int3(min(s, m), 0)).rgb);
  float b = toLuma(capTex.Load(int3(min(s + int2(1, 0), m), 0)).rgb);
  float c = toLuma(capTex.Load(int3(min(s + int2(0, 1), m), 0)).rgb);
  float d = toLuma(capTex.Load(int3(min(s + int2(1, 1), m), 0)).rgb);
  lumaOut[id.xy] = (a + b + c + d) * 0.25;
}

// ---------------------------------------------------------------- cs_down
Texture2D<float> downIn : register(t0);

[numthreads(8, 8, 1)]
void cs_down(uint3 id : SV_DispatchThreadID) {
  if (id.x >= dstSize.x || id.y >= dstSize.y) {
    return;
  }
  uint w, h;
  downIn.GetDimensions(w, h);
  int2 s = int2(id.xy) * 2;
  int2 m = int2(w, h) - 1;
  float a = downIn.Load(int3(min(s, m), 0));
  float b = downIn.Load(int3(min(s + int2(1, 0), m), 0));
  float c = downIn.Load(int3(min(s + int2(0, 1), m), 0));
  float d = downIn.Load(int3(min(s + int2(1, 1), m), 0));
  lumaOut[id.xy] = (a + b + c + d) * 0.25;
}

// ---------------------------------------------------------------- 比對共用
Texture2D<float> curL : register(t0);
Texture2D<float> prevL : register(t1);
Texture2D<float2> coarseIn : register(t2);  // cs_refine：上一層的結果（全解析度像素）
SamplerState clampSamp : register(s0);
RWTexture2D<float2> vecOut : register(u0);
RWTexture2D<float> costOut : register(u1);

float lv(Texture2D<float> t, int2 p, int2 m) {
  return t.Load(int3(clamp(p, int2(0, 0), m), 0));
}

// §FLAT-MV-GATHER（移植自 Linux flat_mv_{final,pack}.comp）：視窗代價改用 GatherRed 一次取 2x2
// （k＝8 時取樣指令從 128 次降到 32 次）。取樣器為 CLAMP，四個 texel 各自夾在邊上，值與 clamp(p, 0, m) 再 Load 相同；
// 加總順序維持「先列、再由左到右」，結果逐位元不變。座標取共用角 (p+1)/尺寸，離取錯格還有半個 texel。
// D3D11 GatherRed 分量順序與 GLSL textureGather 相同：w＝(x0,y0)、z＝(x1,y0)、x＝(x0,y1)、y＝(x1,y1)。
float4 gather2(Texture2D<float> t, int2 p, float2 dimF) {
  return t.GatherRed(clampSamp, float2(p + 1) / dimF);
}

// §FLAT-MV-HALFPEL：在 L1 texel 索引座標 q（整數＝texel 中心）做雙線性取樣。
// 用既有的 gather2 一次取 floor(q) 起的 2x2（點取樣＋CLAMP，不依賴線性濾波支援），
// 再照 w＝(0,0)、z＝(1,0)、x＝(0,1)、y＝(1,1) 混合；邊界與 clamp(q, 0, dim-1) 相同。
float bilinPrev(float2 q, float2 dimF) {
  float2 qc = clamp(q, float2(0.0, 0.0), dimF - 1.0);
  float2 pf = min(floor(qc), dimF - 2.0);
  int2 p = int2(pf);
  float2 f = qc - pf;
  float4 g = gather2(prevL, p, dimF);
  return lerp(lerp(g.w, g.z, f.x), lerp(g.x, g.y, f.x), f.y);
}

// 視窗 [lo, lo+k)（該層像素）的平均絕對差，候選位移 d（該層整數像素）
float winCost(int2 lo, int k, int2 d, int2 m) {
  // 不用陣列、全部攤開（避免被放到 indexable temp）。目前呼叫點皆為 k＝8，迴圈上限用常數 8。
  float2 dimF = float2(m + 1);
  float s = 0.0;
  [unroll] for (int y = 0; y < 8; y += 2) {
    if (y < k) {
      int2 p = lo + int2(0, y);
      float4 c0 = gather2(curL, p, dimF);
      float4 q0 = gather2(prevL, p + d, dimF);
      float4 c1 = gather2(curL, p + int2(2, 0), dimF);
      float4 q1 = gather2(prevL, p + d + int2(2, 0), dimF);
      float4 c2 = float4(0.0, 0.0, 0.0, 0.0);
      float4 q2 = float4(0.0, 0.0, 0.0, 0.0);
      float4 c3 = float4(0.0, 0.0, 0.0, 0.0);
      float4 q3 = float4(0.0, 0.0, 0.0, 0.0);
      if (k > 4) {
        c2 = gather2(curL, p + int2(4, 0), dimF);
        q2 = gather2(prevL, p + d + int2(4, 0), dimF);
      }
      if (k > 6) {
        c3 = gather2(curL, p + int2(6, 0), dimF);
        q3 = gather2(prevL, p + d + int2(6, 0), dimF);
      }
      // 第 y 列（2x2 的上排：w、z）
      s += abs(c0.w - q0.w);
      if (k > 1) s += abs(c0.z - q0.z);
      if (k > 2) s += abs(c1.w - q1.w);
      if (k > 3) s += abs(c1.z - q1.z);
      if (k > 4) s += abs(c2.w - q2.w);
      if (k > 5) s += abs(c2.z - q2.z);
      if (k > 6) s += abs(c3.w - q3.w);
      if (k > 7) s += abs(c3.z - q3.z);
      // 第 y＋1 列（下排：x、y）
      if (y + 1 < k) {
        s += abs(c0.x - q0.x);
        if (k > 1) s += abs(c0.y - q0.y);
        if (k > 2) s += abs(c1.x - q1.x);
        if (k > 3) s += abs(c1.y - q1.y);
        if (k > 4) s += abs(c2.x - q2.x);
        if (k > 5) s += abs(c2.y - q2.y);
        if (k > 6) s += abs(c3.x - q3.x);
        if (k > 7) s += abs(c3.y - q3.y);
      }
    }
  }
  return s / (float)(k * k);
}

// §FLAT-MV-BOX（移植自 Linux flat_mv_refine.comp）：一個中心 c 的 3x3 候選位移一次算完。
// 九個候選的 prev 視窗是同一塊 (k+2)×(k+2) 錯開一格，改成逐列讀一次、三列輪替。
// 每個候選的累加順序仍是「先列、再由左到右」，跟原本的 winCost 一樣，結果逐位元相同。
// FXC 只要局部陣列跨 [loop] 存活就會配成 indexableTemp（x#），因此改用 float4／float3 暫存器。
void loadPrevRow(int2 p, int k, int2 m, out float4 ra, out float4 rb, out float2 rc) {
  ra = float4(lv(prevL, p, m), lv(prevL, p + int2(1, 0), m), lv(prevL, p + int2(2, 0), m), lv(prevL, p + int2(3, 0), m));
  rb = float4(lv(prevL, p + int2(4, 0), m), lv(prevL, p + int2(5, 0), m), lv(prevL, p + int2(6, 0), m), 0.0);
  rc = float2(0.0, 0.0);
  if (k > 5) rb.w = lv(prevL, p + int2(7, 0), m);
  if (k > 6) rc.x = lv(prevL, p + int2(8, 0), m);
  if (k > 7) rc.y = lv(prevL, p + int2(9, 0), m);
}

void accRowSad3(inout float3 sb, float4 cra, float4 crb, float4 ra, float4 rb, float2 rc, int k) {
  sb += abs(cra.x - float3(ra.x, ra.y, ra.z));
  sb += abs(cra.y - float3(ra.y, ra.z, ra.w));
  sb += abs(cra.z - float3(ra.z, ra.w, rb.x));
  sb += abs(cra.w - float3(ra.w, rb.x, rb.y));
  sb += abs(crb.x - float3(rb.x, rb.y, rb.z));
  if (k > 5) sb += abs(crb.y - float3(rb.y, rb.z, rb.w));
  if (k > 6) sb += abs(crb.z - float3(rb.z, rb.w, rc.x));
  if (k > 7) sb += abs(crb.w - float3(rb.w, rc.x, rc.y));
}

void boxCost(int2 lo, int k, int2 c, int2 m, bool wantStats, out float3 sb0, out float3 sb1, out float3 sb2, out float2 stats) {
  sb0 = float3(0.0, 0.0, 0.0);
  sb1 = float3(0.0, 0.0, 0.0);
  sb2 = float3(0.0, 0.0, 0.0);
  stats = float2(0.0, 0.0);
  int2 pb = lo + c - 1;
  float4 r0a, r0b, r1a, r1b;
  float2 r0c, r1c;
  loadPrevRow(pb, k, m, r0a, r0b, r0c);
  loadPrevRow(pb + int2(0, 1), k, m, r1a, r1b, r1c);
  [loop] for (int y = 0; y < 8; ++y) {
    if (y >= k) {
      break;
    }
    float4 r2a, r2b;
    float2 r2c;
    loadPrevRow(pb + int2(0, y + 2), k, m, r2a, r2b, r2c);
    int2 cp = lo + int2(0, y);
    float4 cra = float4(lv(curL, cp, m), lv(curL, cp + int2(1, 0), m), lv(curL, cp + int2(2, 0), m), lv(curL, cp + int2(3, 0), m));
    float4 crb = float4(lv(curL, cp + int2(4, 0), m), 0.0, 0.0, 0.0);
    if (k > 5) crb.y = lv(curL, cp + int2(5, 0), m);
    if (k > 6) crb.z = lv(curL, cp + int2(6, 0), m);
    if (k > 7) crb.w = lv(curL, cp + int2(7, 0), m);
    if (wantStats) {
      stats.x += cra.x; stats.y += cra.x * cra.x;
      stats.x += cra.y; stats.y += cra.y * cra.y;
      stats.x += cra.z; stats.y += cra.z * cra.z;
      stats.x += cra.w; stats.y += cra.w * cra.w;
      if (k > 4) { stats.x += crb.x; stats.y += crb.x * crb.x; }
      if (k > 5) { stats.x += crb.y; stats.y += crb.y * crb.y; }
      if (k > 6) { stats.x += crb.z; stats.y += crb.z * crb.z; }
      if (k > 7) { stats.x += crb.w; stats.y += crb.w * crb.w; }
    }
    accRowSad3(sb0, cra, crb, r0a, r0b, r0c, k);
    accRowSad3(sb1, cra, crb, r1a, r1b, r1c, k);
    accRowSad3(sb2, cra, crb, r2a, r2b, r2c, k);
    r0a = r1a;
    r0b = r1b;
    r0c = r1c;
    r1a = r2a;
    r1b = r2b;
    r1c = r2c;
  }
}

// 位移懲罰（lam 的倍數，每 8 像素算 1）：偏好小位移，同樣像的時候才不會亂跳。128 像素以內跟原本一樣；
// 超過之後只再加十分之一，否則快速轉視角時正確的大位移會輸給原地不動。
float movePenalty(float eighths) {
  return min(eighths, 16.0) + 0.1 * max(eighths - 16.0, 0.0);
}

// §FLAT-MV-DARK：位移懲罰依局部亮度對比縮放。SAD 與影像對比成正比，但原本的懲罰是固定絕對值；
// 暗而對比低的畫面 SAD 差距比懲罰小，正確的大位移會被拉回原地。用 cur 視窗的亮度標準差當對比，
// 純平（標準差趨近 0）維持原本懲罰，確保天空、黑邊仍選零向量而不亂跳。
float contrastPenaltyScale(float sum, float sum2, float area) {
  float mean = sum / area;
  float sd = sqrt(max(sum2 / area - mean * mean, 0.0));
  if (sd < 0.0015) {
    return 1.0;
  }
  return clamp(sd * 12.0, 0.02, 1.0);
}

void evalRow3(int2 c, int oy, float3 sb, float area, float lamL, float lamEff, inout float best, inout int2 bv) {
  // lamL＝這一層一個像素是幾個 8 像素；lamEff＝這一格的 lam 乘上局部對比縮放
  int2 d0 = c + int2(-1, oy);
  float s0 = sb.x / area + lamEff * movePenalty((abs(d0.x) + abs(d0.y)) * lamL);
  if (s0 < best) {
    best = s0;
    bv = d0;
  }
  int2 d1 = c + int2(0, oy);
  float s1 = sb.y / area + lamEff * movePenalty((abs(d1.x) + abs(d1.y)) * lamL);
  if (s1 < best) {
    best = s1;
    bv = d1;
  }
  int2 d2 = c + int2(1, oy);
  float s2 = sb.z / area + lamEff * movePenalty((abs(d2.x) + abs(d2.y)) * lamL);
  if (s2 < best) {
    best = s2;
    bv = d2;
  }
}

// ---------------------------------------------------------------- cs_search（L3 窮舉；groupshared 磚）
#define SR_MAX 8
#define TILE_C (8 + 2)              // 8 格＋視窗邊 1+1
#define SRX_MAX 32
#define TILE_PX (8 + 2 + 2 * SRX_MAX) // 再加搜尋範圍
#define TILE_PY (8 + 2 + 2 * SR_MAX)
groupshared float gsCur[TILE_C * TILE_C];
groupshared float gsPrev[TILE_PX * TILE_PY];

[numthreads(8, 8, 1)]
void cs_search(uint3 gid : SV_GroupID, uint3 tid : SV_GroupThreadID, uint3 id : SV_DispatchThreadID) {
  uint w, h;
  curL.GetDimensions(w, h);
  int2 m = int2(w, h) - 1;
  int R = min(R3, SR_MAX);
  int Rx = clamp((int) flags, R, SRX_MAX);  // 水平另外給：轉視角幾乎都是水平的
  int2 base = int2(gid.xy) * 8;  // 這一組第一格的 L4 像素（L4 一個像素＝一格）
  uint t = tid.y * 8 + tid.x;
  for (uint i = t; i < TILE_C * TILE_C; i += 64) {
    int2 p = base - 1 + int2(i % TILE_C, i / TILE_C);
    gsCur[i] = lv(curL, p, m);
  }
  for (uint j = t; j < TILE_PX * TILE_PY; j += 64) {
    int2 p = base - 1 - int2(SRX_MAX, SR_MAX) + int2(j % TILE_PX, j / TILE_PX);
    gsPrev[j] = lv(prevL, p, m);
  }
  GroupMemoryBarrierWithGroupSync();
  if (id.x >= gridSize.x || id.y >= gridSize.y) {
    return;
  }
  float cuS = 0.0, cuQ = 0.0;
  [unroll] for (int y = 0; y < 3; ++y) {
    [unroll] for (int x = 0; x < 3; ++x) {
      float v = gsCur[(tid.y + y) * TILE_C + tid.x + x];
      cuS += v;
      cuQ += v * v;
    }
  }
  float lamS = lam * contrastPenaltyScale(cuS, cuQ, 9.0);
  float best = 1e9;
  int2 bv = int2(0, 0);
  // 迴圈順序與原型的 argmin 一樣（dy 外層、dx 內層、由負到正、嚴格小於＝取第一個最小值）
  for (int dy = -R; dy <= R; ++dy) {
    for (int dx = -Rx; dx <= Rx; ++dx) {
      float s = 0;
      [unroll] for (int y = 0; y < 3; ++y) {
        [unroll] for (int x = 0; x < 3; ++x) {
          int2 c = int2(tid.xy) + int2(x, y);            // gsCur 座標（視窗左上＝格 −1）
          int2 p = c + int2(dx, dy) + int2(SRX_MAX, SR_MAX);  // gsPrev 座標
          s += abs(gsCur[c.y * TILE_C + c.x] - gsPrev[p.y * TILE_PX + p.x]);
        }
      }
      s = s / 9.0 + lamS * movePenalty(2.0 * (abs(dx) + abs(dy)));
      if (s < best) {
        best = s;
        bv = int2(dx, dy);
      }
    }
  }
  vecOut[id.xy] = float2(bv) * 16.0;
}

// ---------------------------------------------------------------- cs_refine
[numthreads(8, 8, 1)]
void cs_refine(uint3 id : SV_DispatchThreadID) {
  if (id.x >= gridSize.x || id.y >= gridSize.y) {
    return;
  }
  uint w, h;
  curL.GetDimensions(w, h);
  int2 m = int2(w, h) - 1;
  int scale = level == 3 ? 8 : (level == 2 ? 4 : 2);
  int k = level == 3 ? 5 : (level == 2 ? 6 : 8);
  // 格中心在該層＝(8j+4)/scale；視窗左上＝中心 − k/2（整數除法：奇數視窗以中心像素為中、偶數視窗以中心邊界為中）
  int2 lo = (int2(id.xy) * 8 + 4) / scale - k / 2;
  float lamL = scale / 8.0;
  const bool half = (flags & 2u) != 0;
  int2 cg = half ? int2((gridSize + 1) / 2) - 1 : int2(gridSize) - 1;
  int2 self = half ? int2(id.xy) / 2 : int2(id.xy);
  int nbCount = (flags & 1u) != 0 ? 9 : 1;
  float best = 1e9;
  int2 bv = int2(0, 0);
  // §FLAT-MV-DEDUP（移植自 Linux flat_mv_refine.comp）：中心跟前面某個鄰格相同時，九個候選的代價
  // 與之前完全一樣，比較是嚴格 <，跳過結果逐位元不變。用純量變數取代陣列，避免 FXC 配成 indexableTemp。
  int2 s0 = int2(0, 0), s1 = int2(0, 0), s2 = int2(0, 0), s3 = int2(0, 0);
  int2 s4 = int2(0, 0), s5 = int2(0, 0), s6 = int2(0, 0), s7 = int2(0, 0);
  int nSeen = 0;
  float area = (float)(k * k);
  float lamR = lam;
  // 候選順序跟原型一樣：自己、再 8 個鄰格（dy、dx 由 −1 到 1，跳過 0,0）；原型用 roll（邊界繞回），這裡夾在邊界
  [loop] for (int n = 0; n < nbCount; ++n) {
    int2 nb;
    if (n == 0) {
      nb = int2(0, 0);
    } else {
      int q = n - 1;
      q += (q >= 4) ? 1 : 0;   // 跳過中心
      nb = int2(q % 3 - 1, q / 3 - 1);
    }
    // roll(shifts=(dy,dx)) 之後 (i,j) 的值＝原本 (i−dy, j−dx)
    float2 cv = coarseIn.Load(int3(clamp(self - nb, int2(0, 0), cg), 0));
    int2 c = int2(round(cv / scale));
    bool sameCenter = (nSeen > 0 && all(s0 == c)) ||
                      (nSeen > 1 && all(s1 == c)) ||
                      (nSeen > 2 && all(s2 == c)) ||
                      (nSeen > 3 && all(s3 == c)) ||
                      (nSeen > 4 && all(s4 == c)) ||
                      (nSeen > 5 && all(s5 == c)) ||
                      (nSeen > 6 && all(s6 == c)) ||
                      (nSeen > 7 && all(s7 == c));
    if (sameCenter) {
      continue;
    }
    if (nSeen == 0) s0 = c;
    else if (nSeen == 1) s1 = c;
    else if (nSeen == 2) s2 = c;
    else if (nSeen == 3) s3 = c;
    else if (nSeen == 4) s4 = c;
    else if (nSeen == 5) s5 = c;
    else if (nSeen == 6) s6 = c;
    else if (nSeen == 7) s7 = c;
    ++nSeen;
    float3 sb0, sb1, sb2;
    float2 stats;
    boxCost(lo, k, c, m, nSeen == 1, sb0, sb1, sb2, stats);
    if (nSeen == 1) {
      lamR = lam * contrastPenaltyScale(stats.x, stats.y, area);
    }
    evalRow3(c, -1, sb0, area, lamL, lamR, best, bv);
    evalRow3(c,  0, sb1, area, lamL, lamR, best, bv);
    evalRow3(c,  1, sb2, area, lamL, lamR, best, bv);
  }
  vecOut[id.xy] = float2(bv) * scale;
  costOut[id.xy] = best;
}

// ---------------------------------------------------------------- cs_final（L1 次像素）

float para(float cm, float c0, float cp) {
  float den = cm - 2 * c0 + cp;
  return den > 1e-6 ? clamp(0.5 * (cm - cp) / den, -0.5, 0.5) : 0.0;
}

// §FLAT-MV-HALFPEL：一個整數原始像素中心（向量座標是估計器像素，L1 座標＝中心×0.5）的 8x8 視窗代價，
// 以及周圍八個半格候選（原始像素 ±0.5 px；L1 座標偏移＝step×0.5）。只有比整數中心好過 kHalfMargin 才採用，
// 平坦／靜止區中心代價已低於門檻時直接跳過其餘八個（數學上不可能贏過門檻）。
static const float kHalfMargin = 0.0015;

float winCostBilinear(int2 lo, int2 m, float2 d, float2 dimF) {
  float s = 0.0;
  [loop] for (int y = 0; y < 8; ++y) {
    [loop] for (int x = 0; x < 8; ++x) {
      int2 p = lo + int2(x, y);
      float c = curL.Load(int3(clamp(p, int2(0, 0), m), 0));
      s += abs(c - bilinPrev(float2(p) + d, dimF));
    }
  }
  return s / 64.0;
}

// 八個鄰居共用同一份 cur 窗：(＋off,0)、(-off,0)、(0,＋off)、(0,-off)、四對角。
// off＝step/2（L1 座標；step 是半個原始像素在估計器像素的長度，原尺寸 0.5、縮一半 0.25）。
void halfNeighborCosts(int2 lo, int2 m, float2 d, float2 dimF, float off, out float4 ca, out float4 cb) {
  float4 sa = float4(0.0, 0.0, 0.0, 0.0);
  float4 sb = float4(0.0, 0.0, 0.0, 0.0);
  [loop] for (int y = 0; y < 8; ++y) {
    [loop] for (int x = 0; x < 8; ++x) {
      int2 p = lo + int2(x, y);
      float c = curL.Load(int3(clamp(p, int2(0, 0), m), 0));
      float2 q = float2(p) + d;
      float4 pa = float4(
        bilinPrev(q + float2(off, 0.0), dimF),
        bilinPrev(q + float2(-off, 0.0), dimF),
        bilinPrev(q + float2(0.0, off), dimF),
        bilinPrev(q + float2(0.0, -off), dimF));
      float4 pb = float4(
        bilinPrev(q + float2(off, off), dimF),
        bilinPrev(q + float2(-off, off), dimF),
        bilinPrev(q + float2(off, -off), dimF),
        bilinPrev(q + float2(-off, -off), dimF));
      sa += abs(float4(c, c, c, c) - pa);
      sb += abs(float4(c, c, c, c) - pb);
    }
  }
  ca = sa / 64.0;
  cb = sb / 64.0;
}

void tryHalf(float c, float2 off, float2 ci, float baseC, inout float bestC, inout float2 bestV) {
  if (c + kHalfMargin < baseC && c < bestC) {
    bestC = c;
    bestV = ci + off;
  }
}

// §FLAT-MV-DARK：真的有移動時最佳向量的 SAD 會比零向量低一截；雜訊造成的隨機小位移只會略低，
// 甚至偶爾矇過絕對懲罰。非零整數位移還要贏過零向量 13% 才採用，否則回到零向量。
// cMin 重用拋物線已算過的中心與四鄰代價；零向量代價只在 d 非零時多算一次。
float2 zeroGate(int2 lo, int2 m, int2 d, float cMin, float2 v) {
  if (any(d != int2(0, 0))) {
    float zeroC = winCost(lo, 8, int2(0, 0), m);
    if (cMin > zeroC * (1.0 - 0.13)) {
      return float2(0.0, 0.0);
    }
  }
  return v;
}

[numthreads(8, 8, 1)]
void cs_final(uint3 id : SV_DispatchThreadID) {
  if (id.x >= gridSize.x || id.y >= gridSize.y) {
    return;
  }
  uint w, h;
  curL.GetDimensions(w, h);
  int2 m = int2(w, h) - 1;
  int2 lo = (int2(id.xy) * 8 + 4) / 2 - 4;
  float2 v = coarseIn.Load(int3(id.xy, 0));
  int2 d = int2(round(v / 2));
  float c0 = winCost(lo, 8, d, m);
  float cmx = winCost(lo, 8, d + int2(-1, 0), m);
  float cpx = winCost(lo, 8, d + int2(1, 0), m);
  float cmy = winCost(lo, 8, d + int2(0, -1), m);
  float cpy = winCost(lo, 8, d + int2(0, 1), m);
  float cMin = min(c0, min(min(cmx, cpx), min(cmy, cpy)));
  float fx = v.x + 2 * para(cmx, c0, cpx);
  float fy = v.y + 2 * para(cmy, c0, cpy);
  if ((flags & 4u) == 0u) {
    vecOut[id.xy] = zeroGate(lo, m, d, cMin, float2(fx, fy));
    return;
  }
  // §FLAT-MV-HALFPEL：以目前整數原始像素結果為中心，試周圍八個半格候選。
  // step＝半個原始像素在估計器像素的長度（全尺寸 0.5、縮一半 0.25）；整數原始像素＝step×2。
  float qstep = step;
  float origStep = step * 2.0;
  float2 ciF = round(float2(fx, fy) / origStep) * origStep;
  float2 dimF = float2(m + 1);
  float2 centerL1 = ciF * 0.5;
  float baseC = winCostBilinear(lo, m, centerL1, dimF);
  float2 bestV = ciF;
  if (baseC > kHalfMargin) {
    float4 ca, cb;
    halfNeighborCosts(lo, m, centerL1, dimF, qstep * 0.5, ca, cb);
    float bestC = baseC;
    tryHalf(ca.x, float2(qstep, 0.0), ciF, baseC, bestC, bestV);
    tryHalf(ca.y, float2(-qstep, 0.0), ciF, baseC, bestC, bestV);
    tryHalf(ca.z, float2(0.0, qstep), ciF, baseC, bestC, bestV);
    tryHalf(ca.w, float2(0.0, -qstep), ciF, baseC, bestC, bestV);
    tryHalf(cb.x, float2(qstep, qstep), ciF, baseC, bestC, bestV);
    tryHalf(cb.y, float2(-qstep, qstep), ciF, baseC, bestC, bestV);
    tryHalf(cb.z, float2(qstep, -qstep), ciF, baseC, bestC, bestV);
    tryHalf(cb.w, float2(-qstep, -qstep), ciF, baseC, bestC, bestV);
  }
  vecOut[id.xy] = zeroGate(lo, m, d, cMin, bestV);
}

// ---------------------------------------------------------------- cs_pack（3x3 中位數＋併成 cell 大小的格＋鄰格重評分＋量化）
// 輸出每格＝packK×packK 個 1/8 格，各自先取 3x3 鄰域的中位數（分量各自），再平均；量化成 step 為單位的整數。
// 離線研究（scripts/benchmark/srvfruc_wire.py、temp/fruc_srv/wire3.py）：中位數去掉單格雜訊後補幀 PSNR 不降反升、
// 位元流小很多；16 px 一格跟 8 px 幾乎一樣好，32 px 在慢速平移少 0.3 dB。
RWTexture2D<int2> qOut : register(u0);

float med9(float v[9]) {
  // 9 個數的中位數（部分排序：做 5 輪選最小）
  [unroll] for (int i = 0; i < 5; ++i) {
    [unroll] for (int j = i + 1; j < 9; ++j) {
      float a = v[i];
      float b = v[j];
      v[i] = min(a, b);
      v[j] = max(a, b);
    }
  }
  return v[4];
}

float2 nb1Load(int2 c, int2 gm) {
  return coarseIn.Load(int3(clamp(c, int2(0, 0), gm), 0));
}

// 既有的 3x3 分量中位數＋packK 平均，不含量化。
float2 nb1Packed(int2 id, int K, int2 gm) {
  float2 acc = 0;
  int n = 0;
  for (int cy = 0; cy < K; ++cy) {
    for (int cx = 0; cx < K; ++cx) {
      int2 c = id * K + int2(cx, cy);
      if (c.x > gm.x || c.y > gm.y) {
        continue;
      }
      float vx[9];
      float vy[9];
      [unroll] for (int k = 0; k < 9; ++k) {
        float2 s = nb1Load(c + int2(k % 3 - 1, k / 3 - 1), gm);
        vx[k] = s.x;
        vy[k] = s.y;
      }
      acc += float2(med9(vx), med9(vy));
      ++n;
    }
  }
  return n > 0 ? acc / n : float2(0, 0);
}

// NB1（2026-12-02 採用）：中位數之後，把鄰輸出格的向量套到本格的 L1 視窗。
// 代價是整數 winCost（k＝8、沒有 lam）。先嚴格 argmin，再只跟自己比，好超過 0.002 才換。
// K＝2 時格中心是 id*16+8，視窗左上 lo＝id*8。邊界一圈不換；越界鄰格跳過。
float2 nb1Post(int2 id, int2 gOut, int K, int2 gm, int2 whm) {
  float2 own = nb1Packed(id, K, gm);
  if (id.x <= 0 || id.y <= 0 || id.x >= gOut.x || id.y >= gOut.y) {
    return own;
  }
  int cell = K * 8;
  int2 center = id * cell + cell / 2;
  int2 lo = center / 2 - 4;
  // §FLAT-MV-DEDUP（移植自 Linux flat_mv_pack.comp）：候選換算成整數位移後與自己或較早的鄰格相同時，
  // 代價必然相同且比較是嚴格 <，跳過結果逐位元不變。用純量變數取代陣列，避免 FXC 配成 indexableTemp。
  int2 ownD = int2(round(own / 2.0));
  int2 t0 = ownD, t1 = int2(0, 0), t2 = int2(0, 0), t3 = int2(0, 0);
  int2 t4 = int2(0, 0), t5 = int2(0, 0), t6 = int2(0, 0), t7 = int2(0, 0);
  int nTried = 1;
  float ownC = winCost(lo, 8, ownD, whm);
  float bestC = ownC;
  float2 bestV = own;
  [loop] for (int n = 0; n < 8; ++n) {
    int q = n + ((n >= 4) ? 1 : 0);
    int2 nb = int2(q % 3 - 1, q / 3 - 1);
    int2 nid = id + nb;
    if (nid.x < 0 || nid.y < 0 || nid.x > gOut.x || nid.y > gOut.y) {
      continue;
    }
    float2 candV = nb1Packed(nid, K, gm);
    int2 candD = int2(round(candV / 2.0));
    bool again = all(t0 == candD) ||
                 (nTried > 1 && all(t1 == candD)) ||
                 (nTried > 2 && all(t2 == candD)) ||
                 (nTried > 3 && all(t3 == candD)) ||
                 (nTried > 4 && all(t4 == candD)) ||
                 (nTried > 5 && all(t5 == candD)) ||
                 (nTried > 6 && all(t6 == candD)) ||
                 (nTried > 7 && all(t7 == candD));
    if (again) {
      continue;
    }
    if (nTried == 1) t1 = candD;
    else if (nTried == 2) t2 = candD;
    else if (nTried == 3) t3 = candD;
    else if (nTried == 4) t4 = candD;
    else if (nTried == 5) t5 = candD;
    else if (nTried == 6) t6 = candD;
    else if (nTried == 7) t7 = candD;
    ++nTried;
    float candC = winCost(lo, 8, candD, whm);
    if (candC < bestC) {
      bestC = candC;
      bestV = candV;
    }
  }
  return (bestC + 0.002 < ownC) ? bestV : own;
}

[numthreads(8, 8, 1)]
void cs_pack(uint3 id : SV_DispatchThreadID) {
  // gridSize＝輸出格數；dstSize＝1/8 格數；level＝packK
  if (id.x >= gridSize.x || id.y >= gridSize.y) {
    return;
  }
  int K = max(level, 1);
  int2 gm = int2(dstSize) - 1;
  uint lw, lh;
  curL.GetDimensions(lw, lh);
  int2 whm = int2((int)lw, (int)lh) - 1;
  float2 v = nb1Post(int2(id.xy), int2(gridSize) - 1, K, gm, whm);
  qOut[id.xy] = int2(round(v / step));
}
