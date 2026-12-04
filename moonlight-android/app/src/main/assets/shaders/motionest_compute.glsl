#version 310 es
// VipleStream v18: Multi-quality Motion Estimation (GLES 3.1)
// QUALITY_LEVEL injected at compile time: 0=Quality, 1=Balanced, 2=Performance
//
// Port of the desktop HLSL's Round-2 ME optimization pass:
//   I1  static-block exit threshold raised to SAMPLE_COUNT^2 * 0.5
//   I2  temporal-success shortcut (skip diamond if temporal already good)
//   I3  sub-pixel confidence gate
//   I4  bitCount() intrinsic for Hamming distance
//   I5  per-block cache of curr-frame census descriptors
//   I6  (removed) breaking out when a step didn't improve lost small motion — see U074
//   I7  partial-SAD early termination via abortAbove param
//   I8  Balanced: SAMPLE_COUNT 4 -> 3
//   I9  cardinal-first search pattern (enables I7 sooner)
//   I10 sub-pixel pattern limited to 4 cardinal offsets

#ifndef QUALITY_LEVEL
#define QUALITY_LEVEL 0
#endif

#if QUALITY_LEVEL == 2
  #define SEARCH_NEIGHBORS 4
  #define SAMPLE_COUNT 3
  #define ENABLE_SUBPIXEL 0
  // §REVIEW-1204 U074：效能等級也要時間預測，沒有它位移超過 12 px 就只剩兩張平均
  #define ENABLE_TEMPORAL 1
#elif QUALITY_LEVEL == 1
  #define SEARCH_NEIGHBORS 8
  // 3x3 sample (9 points) on Balanced — was 4x4. Stride=4 preserves
  // spatial coverage. Quality preset keeps 4x4 for best-match case.
  #define SAMPLE_COUNT 3
  #define ENABLE_SUBPIXEL 0
  #define ENABLE_TEMPORAL 1
#else
  #define SEARCH_NEIGHBORS 8
  #define SAMPLE_COUNT 4
  #define ENABLE_SUBPIXEL 1
  #define ENABLE_TEMPORAL 1
#endif

#define SAMPLE_STRIDE 4
#define CENSUS_RADIUS 1
#define SAMPLE_COUNT_SQ (SAMPLE_COUNT * SAMPLE_COUNT)

precision highp float;
precision highp int;
precision highp image2D;

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

uniform sampler2D prevFrame;
uniform sampler2D currFrame;
#if ENABLE_TEMPORAL
uniform highp isampler2D prevMotionField;
#endif
layout(r32i, binding = 0) writeonly uniform highp iimage2D motionField;

uniform uint frameWidth;
uniform uint frameHeight;
uniform uint blockSize;

// Per-invocation cache of curr-frame census descriptors (I5). The
// block's curr-frame samples don't change during search, so compute
// them once and reuse across all candidate MVs — halves census-
// related texture reads.
uint currCensusCache[SAMPLE_COUNT_SQ];

// §A'-port (2026-05-08): luma-weighted census instead of raw R channel.
// On low-saturation desktop / text content the R channel alone has weak
// gradient against grey backgrounds — every candidate MV ends up with
// near-identical Hamming cost so the static-skip path wins and writes
// MV=0. Rec.709 luma uses all three channels and recovers the gradient.
const vec3 LUMA_RGB = vec3(0.299, 0.587, 0.114);

uint censusDesc(sampler2D tex, ivec2 pos) {
    ivec2 lo = ivec2(0);
    ivec2 hi = ivec2(int(frameWidth)-1, int(frameHeight)-1);
    float center = dot(texelFetch(tex, clamp(pos, lo, hi), 0).rgb, LUMA_RGB);
    uint bits = 0u;
    int bit = 0;
    for (int dy = -CENSUS_RADIUS; dy <= CENSUS_RADIUS; dy++) {
        for (int dx = -CENSUS_RADIUS; dx <= CENSUS_RADIUS; dx++) {
            if (dx == 0 && dy == 0) continue;
            float nb = dot(texelFetch(tex, clamp(pos + ivec2(dx,dy), lo, hi), 0).rgb, LUMA_RGB);
            if (nb < center) bits |= (1u << uint(bit));
            bit++;
        }
    }
    return bits;
}

float lumaAt(sampler2D tex, ivec2 pos) {
    return dot(texelFetch(tex, clamp(pos, ivec2(0), ivec2(int(frameWidth)-1, int(frameHeight)-1)), 0).rgb, LUMA_RGB);
}

// I4: GLSL 4.0+'s bitCount() intrinsic maps to popcnt on hw that has
// it, fallback LUT otherwise. Cheaper than manual parallel bit-count.
uint hammingDist(uint a, uint b) {
    return uint(bitCount(a ^ b));
}

void buildCurrCensusCache(ivec2 curCenter) {
    int half_size = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_size, y * SAMPLE_STRIDE - half_size);
            ivec2 cp = clamp(curCenter + offset, ivec2(0), ivec2(int(frameWidth)-1, int(frameHeight)-1));
            currCensusCache[y * SAMPLE_COUNT + x] = censusDesc(currFrame, cp);
        }
    }
}

// I7: Partial-SAD early termination. Caller passes the current
// bestCost — if our running sum exceeds it, this candidate can't
// win, return early. Passing a +inf sentinel preserves the old
// semantics for the MV=0 baseline.
float computeCensusCost(ivec2 refCenter, ivec2 curCenter, float abortAbove) {
    float cost = 0.0;
    int half_size = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    for (int y = 0; y < SAMPLE_COUNT; y++) {
        for (int x = 0; x < SAMPLE_COUNT; x++) {
            ivec2 offset = ivec2(x * SAMPLE_STRIDE - half_size, y * SAMPLE_STRIDE - half_size);
            ivec2 rp = clamp(refCenter + offset, ivec2(0), ivec2(int(frameWidth)-1, int(frameHeight)-1));
            cost += float(hammingDist(censusDesc(prevFrame, rp),
                                      currCensusCache[y * SAMPLE_COUNT + x]));
        }
        if (cost >= abortAbove) return cost;
    }
    return cost;
}

// I9: Cardinal neighbours first, diagonals last. Lets partial-SAD
// abort earlier when the best match is axis-aligned (most motion).
#if SEARCH_NEIGHBORS == 8
const ivec2 searchPattern[8] = ivec2[8](
    ivec2(0,-1), ivec2(0,1), ivec2(-1,0), ivec2(1,0),
    ivec2(-1,-1), ivec2(1,-1), ivec2(-1,1), ivec2(1,1)
);
#else
const ivec2 searchPattern[4] = ivec2[4](
    ivec2(0,-1), ivec2(0,1), ivec2(-1,0), ivec2(1,0)
);
#endif

void main() {
    uint blockX = gl_GlobalInvocationID.x;
    uint blockY = gl_GlobalInvocationID.y;

    ivec2 mvDims = imageSize(motionField);
    if (blockX >= uint(mvDims.x) || blockY >= uint(mvDims.y))
        return;

    int halfSample = (SAMPLE_COUNT * SAMPLE_STRIDE) / 2;
    ivec2 blockCenter = ivec2(int(blockX * blockSize + blockSize / 2u),
                              int(blockY * blockSize + blockSize / 2u));
    blockCenter = clamp(blockCenter, ivec2(halfSample), ivec2(int(frameWidth) - halfSample - 1, int(frameHeight) - halfSample - 1));

    // I5: build per-block curr-frame census cache once.
    buildCurrCensusCache(blockCenter);

    ivec2 bestMV = ivec2(0, 0);
    float bestCost = computeCensusCost(blockCenter, blockCenter, 1e9);
    float zeroCost = bestCost;

    // I1: raised static early-exit threshold. Catches the large
    // majority of background blocks, skips their whole search.
    // §A'-port (2026-05-08): tightened 0.5 → 0.3. Baseline showed 87%
    // of blocks falling through this gate even when real motion existed
    // (cursor moving through low-contrast desktop region). The 0.5 ratio
    // misclassified faintly-textured motion as static; 0.3 reserves the
    // skip for genuinely low-detail blocks where census descriptors are
    // ambiguous regardless.
    if (bestCost < float(SAMPLE_COUNT_SQ) * 0.3) {
        imageStore(motionField, ivec2(blockX, blockY), ivec4(0));
        return;
    }

    // §REVIEW-1204 U074：塊裡疊著固定介面（彈藥數字、準心）就不位移，否則會跟著背景被拉走、缺筆畫。看 8×8 個點，
    // 至少 2 個是「有對比、前後兩張沒變的邊」就算；畫面除不盡 64 的最後一條沿用邊緣那塊的向量，所以一起看。
    ivec2 org = ivec2(blockX, blockY) * int(blockSize);
    ivec2 area = ivec2(int(blockX) + 1 == mvDims.x ? int(frameWidth) - org.x : int(blockSize),
                       int(blockY) + 1 == mvDims.y ? int(frameHeight) - org.y : int(blockSize));
    int fixedEdges = 0;
    bool moving = false;
    for (int i = 0; i < 64 && fixedEdges < 2; i++) {
        ivec2 fp = org + ivec2(i & 7, i >> 3) * area / 8 + area / 16;
        float p0 = lumaAt(prevFrame, fp);
        if (abs(p0 - lumaAt(currFrame, fp)) > 3.5 / 255.0) {
            moving = true;
            continue;
        }
        for (int s = -2; s <= 2; s += 4) {
            float p1 = lumaAt(prevFrame, fp + ivec2(s, 2));
            if (abs(p0 - p1) > 12.0 / 255.0 && abs(p1 - lumaAt(currFrame, fp + ivec2(s, 2))) < 3.5 / 255.0) {
                fixedEdges++;
                break;
            }
        }
    }
    if (fixedEdges >= 2) {
        imageStore(motionField, ivec2(blockX, blockY), ivec4(0));
        return;
    }

#if ENABLE_TEMPORAL
    int prevPacked = texelFetch(prevMotionField, ivec2(blockX, blockY), 0).r;
    ivec2 prevMV_Q1 = ivec2(prevPacked >> 16, (prevPacked << 16) >> 16);
    // D2 iter 10: sanity-clamp the temporal predictor so a corrupt
    // prev field can't propagate wild MVs forward.
    prevMV_Q1 = clamp(prevMV_Q1, ivec2(-96), ivec2(96));
    ivec2 temporalMV = ivec2(
        (prevMV_Q1.x >= 0 ? prevMV_Q1.x + 1 : prevMV_Q1.x - 1) / 2,
        (prevMV_Q1.y >= 0 ? prevMV_Q1.y + 1 : prevMV_Q1.y - 1) / 2
    );
    {
        ivec2 refCenterTmp = blockCenter + temporalMV;
        if (all(greaterThanEqual(refCenterTmp, ivec2(halfSample))) &&
            all(lessThan(refCenterTmp, ivec2(int(frameWidth) - halfSample, int(frameHeight) - halfSample)))) {
            float tmpCost = computeCensusCost(refCenterTmp, blockCenter, bestCost);
            if (tmpCost < bestCost) { bestCost = tmpCost; bestMV = temporalMV; }
        }
    }
    // §REVIEW-1204 U074：再試上一張鄰塊的向量，找對的才會往外擴散；只看同一塊，每塊都要自己碰巧找到大位移
    for (int n = 0; n < SEARCH_NEIGHBORS; n++) {
        int nbPacked = texelFetch(prevMotionField,
                                  clamp(ivec2(blockX, blockY) + searchPattern[n], ivec2(0), mvDims - 1), 0).r;
        ivec2 nbQ1 = clamp(ivec2(nbPacked >> 16, (nbPacked << 16) >> 16), ivec2(-96), ivec2(96));
        ivec2 nbMV = (nbQ1 + sign(nbQ1)) / 2;
        ivec2 refCenterNb = blockCenter + nbMV;
        if (nbMV == bestMV ||
            any(lessThan(refCenterNb, ivec2(halfSample))) ||
            any(greaterThanEqual(refCenterNb, ivec2(int(frameWidth) - halfSample, int(frameHeight) - halfSample))))
            continue;
        float nbCost = computeCensusCost(refCenterNb, blockCenter, bestCost);
        if (nbCost < bestCost) { bestCost = nbCost; bestMV = nbMV; }
    }
    // I2: skip diamond if temporal predictor already found a good match.
    bool temporalConverged = (bestCost < float(SAMPLE_COUNT_SQ));
#else
    bool temporalConverged = false;
#endif

    if (!temporalConverged) {
        // D3 iter 2: hard workload cap — prevents worst-case blocks
        // (texture-less / ambiguous) from consuming the full search.
        // §A'-port (2026-05-08): hierarchical pyramid search ports
        // PC commit b0999ae's range expansion. Old (3,1) covered ±3 px
        // which missed any motion above 1.5 px / frame — the dump
        // baseline confirmed mean MV magnitude was 0.05 px, way below
        // real motion of 14 luma diff. Every stage of the coarse-to-fine
        // schedule runs; the temporal predictor skips most blocks.
        const int MAX_CANDIDATES = 48;
        int candidateCount = 0;
#if QUALITY_LEVEL == 1
        // Balanced: ±31 px range, 5 stages.
        // §A'-port: hierarchical pyramid restored to full [16,8,4,2,1].
        // Earlier perf-tune to [8,4,1] was based on a misconfigured test
        // (90 fps server on a 90Hz Pixel 5 display, leaving 11ms cycle
        // budget — too tight for any meaningful ME work). At the proper
        // 45 fps server / 90Hz display config the cycle budget is 22ms
        // and Adreno 620 handles 5-stage hierarchical comfortably.
        const int DIAMOND_STEPS[5] = int[5](16, 8, 4, 2, 1);
        const int DIAMOND_STEP_COUNT = 5;
#elif QUALITY_LEVEL == 2
        // Performance: same 5 stages as Balanced, 4 directions instead of 8
        // §REVIEW-1204 U074：原本 (8,4,1) 只到 ±13 px
        const int DIAMOND_STEPS[5] = int[5](16, 8, 4, 2, 1);
        const int DIAMOND_STEP_COUNT = 5;
#else
        // Quality: ±63 px range, 6 stages (matches PC §A')
        const int DIAMOND_STEPS[6] = int[6](32, 16, 8, 4, 2, 1);
        const int DIAMOND_STEP_COUNT = 6;
#endif
        for (int ds = 0; ds < DIAMOND_STEP_COUNT; ds++) {
            int step = DIAMOND_STEPS[ds];
            ivec2 prevBestMV = bestMV;
            for (int i = 0; i < SEARCH_NEIGHBORS; i++) {
                if (candidateCount >= MAX_CANDIDATES) break;
                ivec2 candidate = prevBestMV + searchPattern[i] * step;
                ivec2 refCenter = blockCenter + candidate;
                if (any(lessThan(refCenter, ivec2(halfSample))) ||
                    any(greaterThanEqual(refCenter, ivec2(int(frameWidth) - halfSample, int(frameHeight) - halfSample))))
                    continue;
                float cost = computeCensusCost(refCenter, blockCenter, bestCost);
                candidateCount++;
                if (cost < bestCost) { bestCost = cost; bestMV = candidate; }
            }
            if (candidateCount >= MAX_CANDIDATES) break;
            // §REVIEW-1204 U074：這一階沒改善也要往更小的步長走，在這裡跳出等於小位移幾乎都找不到
        }
    }

#if ENABLE_SUBPIXEL
    ivec2 bestMV_Q1 = bestMV * 2;
    // I3 + D3 iter 3: skip sub-pixel on marginal matches. Refine only
    // when the integer match is confident (< 1 hamming/sample) — a
    // half-pixel correction on a noisy integer match doesn't improve
    // visually, just burns 4 cost evaluations.
    if (bestCost >= float(SAMPLE_COUNT_SQ) * 0.5 &&
        bestCost < float(SAMPLE_COUNT_SQ) &&
        (bestMV.x != 0 || bestMV.y != 0)) {
        float bestSubCost = bestCost;
        // I10: sub-pixel limited to 4 cardinal half-pixel offsets
        // (diagonals rarely help and cost 4 more evaluations each).
        for (int si = 0; si < 4; si++) {
            ivec2 candidate_Q1 = bestMV_Q1 + searchPattern[si];
            ivec2 candidatePixel = ivec2(
                (candidate_Q1.x >= 0 ? candidate_Q1.x + 1 : candidate_Q1.x - 1) / 2,
                (candidate_Q1.y >= 0 ? candidate_Q1.y + 1 : candidate_Q1.y - 1) / 2
            );
            ivec2 refCenter = blockCenter + candidatePixel;
            if (any(lessThan(refCenter, ivec2(halfSample))) ||
                any(greaterThanEqual(refCenter, ivec2(int(frameWidth) - halfSample, int(frameHeight) - halfSample))))
                continue;
            float cost = computeCensusCost(refCenter, blockCenter, bestSubCost);
            if (cost < bestSubCost) { bestSubCost = cost; bestMV_Q1 = candidate_Q1; }
        }
    }
#else
    ivec2 bestMV_Q1 = bestMV * 2;
#endif

    // D2 iter 1: reject high-cost matches. Write MV=0 instead of
    // propagating a random direction into warp.
    // §REVIEW-1204 U074：要明顯比「不動」好才採用（0.7 倍；8×8 個點都沒看到變化的塊要 0.3 倍）：幾十個候選裡
    // 總有一個碰巧低一點，會把火花、暗部雜訊拉出空心的輪廓。
    if (bestCost > float(SAMPLE_COUNT_SQ) * 3.0 || bestCost > zeroCost * (moving ? 0.7 : 0.3)) {
        imageStore(motionField, ivec2(blockX, blockY), ivec4(0));
        return;
    }

#if ENABLE_TEMPORAL
    // D3 iter 9: zero/zero fast-path. When both inputs are zero the
    // 60/40 blend is pure waste — majority of static blocks stay at
    // MV=0 every frame.
    ivec2 smoothedMV_Q1;
    if (bestMV_Q1.x == 0 && bestMV_Q1.y == 0 && prevMV_Q1.x == 0 && prevMV_Q1.y == 0) {
        smoothedMV_Q1 = ivec2(0);
    } else if (any(greaterThan(abs(bestMV_Q1 - prevMV_Q1), ivec2(4)))) {
        // §REVIEW-1204 U074：跟上一張差超過 2 px 就直接用新值；平滑會把剛找到的向量打成六成，下一張就從錯的位置找
        smoothedMV_Q1 = clamp(bestMV_Q1, ivec2(-96), ivec2(96));
    } else {
        // D2 iter 2: 60/40 current/prev (was 70/30) — heavier prev
        // weighting reduces per-block MV flicker on small motion.
        // §REVIEW-1204 U074：整數除法向零截斷，負數會少 1 px（往右、往下的移動偏掉），先取絕對值再四捨五入
        ivec2 weightedQ1 = bestMV_Q1 * 6 + prevMV_Q1 * 4;
        smoothedMV_Q1 = sign(weightedQ1) * ((abs(weightedQ1) + 5) / 10);
        smoothedMV_Q1 = clamp(smoothedMV_Q1, ivec2(-96), ivec2(96));
    }
    // §REVIEW-1204 U074：不可以叫 packed（NVIDIA／Intel 的 ES 編譯器當保留字，整個補幀會初始化失敗）
    int packedMv = (smoothedMV_Q1.x << 16) | (smoothedMV_Q1.y & 0xFFFF);
#else
    bestMV_Q1 = clamp(bestMV_Q1, ivec2(-96), ivec2(96));
    int packedMv = (bestMV_Q1.x << 16) | (bestMV_Q1.y & 0xFFFF);
#endif
    imageStore(motionField, ivec2(blockX, blockY), ivec4(packedMv, 0, 0, 0));
}
