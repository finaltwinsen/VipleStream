// VipleStream §FLAT-FRUC-SRV（2026-12-01）：server 協力補幀的 client 端——只做「照向量位移＋混合」。
//
// 向量是 server 在編碼前用原始畫面算好、隨影像幀送來的（每格 gridCell.x×gridCell.y 像素，單位：全解析度像素，
// 方向＝上一張的位置 − 這一張的位置）。這裡不做任何比對搜尋，任何 D3D11 GPU（Intel／AMD 內顯）都跑得動。
//
// mode 0（內插，t=0.5）：每個像素取 6 個候選位移（雙線性內插的向量、最近 4 格各自的向量、零），各自從上一張與這一張
//   取樣，以亮度差作誤差並用 exp(−err/sigma) 加權平均。靜止格（全零）與一致運動格（4 鄰格同向）先合併等價候選，
//   大幅減少 Intel／AMD 內顯的記憶體頻寬與取樣次數（同時省去 GenerateMips）。對照：scripts/benchmark/srvfruc_proto.py。
// mode 1（外推，k=0.5）：只用這一張往前推半個串流週期：out(p) = cur(p + k·v(p))。不必等下一張＝不加延遲，遮蔽邊緣較差。

cbuffer SrvFrucCB : register(b0) {
  uint2 size;       // 輸出（＝補幀貼圖）尺寸
  uint2 gridSize;   // 向量網格尺寸
  float t;          // 內插位置（0.5）／外推距離（0.5）
  float sigma;      // 權重的溫度（亮度 0..1）
  float2 gridCell;  // 每格在補幀貼圖上的像素數（x、y 分開：§REVIEW-1203 #4，貼圖與 server 擷取的長寬比可能不同）
  uint mode;        // 0＝內插、1＝外推、2＝重複上一張、3＝重複這一張（srvwarp_layout.h 的 kMode*）
  // §FRUC-VIDEO-RECT：視窗比例跟串流不同時，影片等比置中畫在補幀貼圖裡，上下或左右是黑邊。
  float2 gridOrigin;   // 向量網格的左上角在補幀貼圖上的位置（＝影片的左上角）
  uint hasBars;        // 0＝沒有黑邊：取樣交給 sampler 的 CLAMP，內顯不必多做夾範圍的運算
  float4 videoBounds;  // 影片蓋到的第一個（xy）與最後一個（zw）像素的中心；沒有黑邊時就是整張貼圖
};

Texture2D<float4> prevTex : register(t0);  // 上一張
Texture2D<float4> curTex : register(t1);   // 這一張
Texture2D<float2> fieldTex : register(t2); // 向量（R32G32_FLOAT，全解析度像素）
RWTexture2D<unorm float4> outTex : register(u0);
SamplerState linSamp : register(s0);

float lum(float3 c) {
  return dot(c, float3(0.2126, 0.7152, 0.0722));
}

// §REVIEW-1224 P10-4：前後兩張差很多的地方，每個候選的權重都接近 0，除下來會變成一塊黑，所以權重有下限。
// 四端同一個公式：d3d11_srvfruc_warp.hlsl、vkfruc/srv_warp.comp、fruc_srv_warp.comp、瀏覽器的 blend.js。
float weight(float3 a, float3 b) {
  return exp(-abs(lum(a) - lum(b)) / sigma) + 1e-4;
}

float2 cellVec(int2 c) {
  return fieldTex.Load(int3(clamp(c, int2(0, 0), int2(gridSize) - 1), 0));
}

// 補幀貼圖上的位置（像素）→ 取樣座標。bars：夾在影片範圍內，位移到影片外時重複邊緣的像素，不把黑邊混進畫面
// （沒有黑邊時跟 sampler 的 CLAMP 結果相同，不必夾）。
float2 videoUv(float2 pos, bool bars) {
  return (bars ? clamp(pos, videoBounds.xy, videoBounds.zw) : pos) * (1.0 / float2(size));
}

// 6 個候選位移各自從上一張與這一張取樣，依亮度差加權平均
float3 blendCandidates(float2 p, float2 cands[6], bool bars) {
  float3 acc = 0;
  float wsum = 0;
  [unroll] for (int i = 0; i < 6; ++i) {
    float2 m = cands[i];
    float3 a = prevTex.SampleLevel(linSamp, videoUv(p + t * m, bars), 0).rgb;
    float3 b = curTex.SampleLevel(linSamp, videoUv(p - (1.0 - t) * m, bars), 0).rgb;
    float w = weight(a, b);
    acc += w * lerp(a, b, t);
    wsum += w;
  }
  return acc / max(wsum, 1e-6);
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
  if (id.x >= size.x || id.y >= size.y) {
    return;
  }
  float2 invSize = 1.0 / float2(size);
  float2 p = float2(id.xy) + 0.5;           // 像素中心
  // 黑邊：沒有影片也沒有向量，照抄這一張
  [branch] if (hasBars != 0) {
    if (any(p < videoBounds.xy) || any(p > videoBounds.zw)) {
      outTex[id.xy] = float4(curTex.Load(int3(id.xy, 0)).rgb, 1.0);
      return;
    }
  }
  float2 g = (p - gridOrigin) / gridCell - 0.5;  // 網格座標（格中心在整數；從影片左上角起算，兩軸各自換算）
  int2 g0 = int2(floor(g));
  float2 f = g - float2(g0);
  float2 v00 = cellVec(g0);
  float2 v10 = cellVec(g0 + int2(1, 0));
  float2 v01 = cellVec(g0 + int2(0, 1));
  float2 v11 = cellVec(g0 + int2(1, 1));
  float2 vb = lerp(lerp(v00, v10, f.x), lerp(v01, v11, f.x), f.y);

  // §FLAT-FRUC-SRV-AUTO：信心不足時重複（2＝重複上一張、3＝重複這一張），不做位移。
  if (mode == 2 || mode == 3) {
    float2 uv = p * invSize;
    float3 rep = (mode == 2) ? prevTex.SampleLevel(linSamp, uv, 0).rgb
                             : curTex.SampleLevel(linSamp, uv, 0).rgb;
    outTex[id.xy] = float4(rep, 1.0);
    return;
  }

  if (mode == 1) {
    float2 uv = videoUv(p + t * vb, true);
    outTex[id.xy] = float4(curTex.SampleLevel(linSamp, uv, 0).rgb, 1.0);
    return;
  }

  float2 d01 = v00 - v10;
  float2 d02 = v00 - v01;
  float2 d03 = v00 - v11;
  float maxDiffSq = max(max(dot(d01, d01), dot(d02, d02)), dot(d03, d03));

  // 靜止區（4 鄰格全為 0）：6 候選皆為 0，直接平均，省下 22 次取樣
  if (maxDiffSq == 0.0 && dot(v00, v00) == 0.0) {
    float2 u = p * invSize;
    float3 a = prevTex.SampleLevel(linSamp, u, 0).rgb;
    float3 b = curTex.SampleLevel(linSamp, u, 0).rgb;
    outTex[id.xy] = float4(lerp(a, b, t), 1.0);
    return;
  }

  // 一致運動區（4 鄰格差異極小）：5 個位移候選等價，合併成 vb×5 與 (0,0)×1
  if (maxDiffSq < 0.25) {
    float2 u1a = videoUv(p + t * vb, true);
    float2 u1b = videoUv(p - (1.0 - t) * vb, true);
    float3 a1 = prevTex.SampleLevel(linSamp, u1a, 0).rgb;
    float3 b1 = curTex.SampleLevel(linSamp, u1b, 0).rgb;
    float w1 = 5.0 * weight(a1, b1);

    float2 u0 = p * invSize;
    float3 a0 = prevTex.SampleLevel(linSamp, u0, 0).rgb;
    float3 b0 = curTex.SampleLevel(linSamp, u0, 0).rgb;
    float w0 = weight(a0, b0);

    outTex[id.xy] = float4((w1 * lerp(a1, b1, t) + w0 * lerp(a0, b0, t)) / max(w1 + w0, 1e-6), 1.0);
    return;
  }

  float2 cands[6] = { vb, v00, v10, v01, v11, float2(0, 0) };
  float3 col;
  [branch] if (hasBars != 0) {
    col = blendCandidates(p, cands, true);
  }
  else {
    col = blendCandidates(p, cands, false);
  }
  outTex[id.xy] = float4(col, 1.0);
}
