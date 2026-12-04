#version 310 es
// VipleStream v18: Multi-quality Warp + Blend (GLES 3.1)
// QUALITY_LEVEL injected at compile time: 0=Quality, 1=Balanced, 2=Performance

#ifndef QUALITY_LEVEL
#define QUALITY_LEVEL 0
#endif

#if QUALITY_LEVEL == 0
  #define ENABLE_ADAPTIVE_BLEND 1
#else
  #define ENABLE_ADAPTIVE_BLEND 0
#endif

precision highp float;
precision highp int;
precision highp image2D;

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

uniform sampler2D prevFrame;
uniform sampler2D currFrame;
uniform highp isampler2D motionField;
layout(rgba8, binding = 0) writeonly uniform highp image2D interpFrame;

uniform uint frameWidth;
uniform uint frameHeight;
uniform uint mvBlockSize;
uniform float blendFactor;

// Threshold (pixels): tightened 3.0 -> 2.0 (D2 iter 3). Now that
// ME is much more accurate, genuine 2-px block-to-block disagreement
// is almost always a real motion boundary, not noise.
#define EDGE_AWARE_MV_THRESHOLD 2.0

// Edge-aware bilinear MV interpolation (Q1 -> pixel units).
// At motion boundaries (fast object next to static bg) a blind
// bilinear blend of the 4 neighbor-block MVs drags static pixels
// along the partial motion -> visible shimmer. When the MVs
// disagree strongly enough, sample the *nearest* block's MV.
vec2 sampleMV(vec2 pixelPos) {
    float blockSizeF = float(mvBlockSize);
    vec2 mvPos = pixelPos / blockSizeF - 0.5;
    ivec2 mv00 = ivec2(floor(mvPos));
    ivec2 mv10 = mv00 + ivec2(1, 0);
    ivec2 mv01 = mv00 + ivec2(0, 1);
    ivec2 mv11 = mv00 + ivec2(1, 1);

    ivec2 mvDims = textureSize(motionField, 0);
    mv00 = clamp(mv00, ivec2(0), mvDims - 1);
    mv10 = clamp(mv10, ivec2(0), mvDims - 1);
    mv01 = clamp(mv01, ivec2(0), mvDims - 1);
    mv11 = clamp(mv11, ivec2(0), mvDims - 1);

    vec2 frac_val = mvPos - floor(mvPos);

    // Unpack r32i Q1 -> pixel units (* 0.5)
    int p00 = texelFetch(motionField, mv00, 0).r;
    int p10 = texelFetch(motionField, mv10, 0).r;
    int p01 = texelFetch(motionField, mv01, 0).r;
    int p11 = texelFetch(motionField, mv11, 0).r;
    // §REVIEW-1204 U074：四塊向量相同（大片平移或全靜止）不用做邊界判斷，抵掉運動估計多搜的時間
    if (p00 == p10 && p00 == p01 && p00 == p11)
        return vec2(float(p00 >> 16), float((p00 << 16) >> 16)) * 0.5;
    vec2 v00 = vec2(float(p00 >> 16), float((p00 << 16) >> 16)) * 0.5;
    vec2 v10 = vec2(float(p10 >> 16), float((p10 << 16) >> 16)) * 0.5;
    vec2 v01 = vec2(float(p01 >> 16), float((p01 << 16) >> 16)) * 0.5;
    vec2 v11 = vec2(float(p11 >> 16), float((p11 << 16) >> 16)) * 0.5;

    // Max pairwise MV delta (squared distances — avoids sqrt).
    vec2 d01 = v00 - v10;
    vec2 d02 = v00 - v01;
    vec2 d13 = v10 - v11;
    vec2 d23 = v01 - v11;
    float maxDiffSq = max(max(dot(d01, d01), dot(d02, d02)),
                          max(dot(d13, d13), dot(d23, d23)));

    // Gradient-magnitude gate: distinguish a real motion boundary
    // (one block moves while neighbour is static) from uniformly-
    // high bulk motion (all 4 blocks moving ~20 px the same way).
    // Bilinear is fine for the latter.
    vec2 avgMv = 0.25 * (v00 + v10 + v01 + v11);
    float avgMagSq = dot(avgMv, avgMv);

    // D3 iter 1: branchless edge-aware blend. Compute both the
    // bilinear result and the nearest-neighbour pick unconditionally,
    // then blend with a smoothstep over the boundary threshold. This
    // makes per-pixel ALU uniform regardless of MV field content —
    // the old branched form caused warp divergence at motion
    // boundaries (the tail of Balanced's p90 distribution).
    vec2 top = mix(v00, v10, frac_val.x);
    vec2 bot = mix(v01, v11, frac_val.x);
    vec2 bilinear = mix(top, bot, frac_val.y);
    vec2 pick = (frac_val.x < 0.5)
        ? ((frac_val.y < 0.5) ? v00 : v01)
        : ((frac_val.y < 0.5) ? v10 : v11);
    float threshSq = EDGE_AWARE_MV_THRESHOLD * EDGE_AWARE_MV_THRESHOLD;
    float isBoundary = step(threshSq, maxDiffSq) * step(avgMagSq * 0.25, maxDiffSq);
    float t = isBoundary * smoothstep(threshSq, threshSq * 2.0, maxDiffSq);
    return mix(bilinear, pick, t);
}

// §REVIEW-1204 U074：同位置的兩張平均，位移後的兩個樣本對不起來時退回這個
vec4 sameAvg(ivec2 p) {
    return mix(texelFetch(prevFrame, p, 0), texelFetch(currFrame, p, 0), 0.5);
}

#if ENABLE_ADAPTIVE_BLEND
float computeAdaptiveWeight(vec2 pixelPos, vec2 mv) {
    vec2 prevPos = pixelPos - mv * 0.5;
    // §REVIEW-1204 U074：main 已經把向量取負，這裡拿到的 sampleMV 還是後向的，也要取負
    vec2 mvAtPrev = -sampleMV(prevPos);
    vec2 backFromPrev = prevPos + mvAtPrev * 0.5;
    float fwdError = length(backFromPrev - pixelPos);

    vec2 currPos = pixelPos + mv * 0.5;
    vec2 mvAtCurr = -sampleMV(currPos);
    vec2 backFromCurr = currPos - mvAtCurr * 0.5;
    float bwdError = length(backFromCurr - pixelPos);

    // Wider confidence falloff 1..10 — smoother transition than
    // 2..8 px, reduces pixel-level "popping" on motion boundaries.
    float prevConf = 1.0 - smoothstep(1.0, 10.0, fwdError);
    float currConf = 1.0 - smoothstep(1.0, 10.0, bwdError);

    float totalConf = prevConf + currConf;
    float w;
    if (totalConf < 0.001) {
        w = 0.5;
    } else {
        w = currConf / totalConf;
    }
    // D2 iter 4: large-MV bias toward symmetric blend. Beyond
    // |mv|^2 = 400 the warp reaches far and occlusion is likely —
    // a half-strength ghost is steadier than a confident wrong pick.
    float mvMag2 = dot(mv, mv);
    float bigMotionBias = smoothstep(100.0, 400.0, mvMag2);
    return mix(w, 0.5, bigMotionBias);
}
#endif

void main() {
    uint px = gl_GlobalInvocationID.x;
    uint py = gl_GlobalInvocationID.y;
    if (px >= frameWidth || py >= frameHeight)
        return;

    // D3 iter 4: hoist pixel pos + frame dims once at top of main —
    // every downstream use now reads these locals instead of
    // rebuilding vec2(float(px), float(py)) four times.
    vec2 pp = vec2(float(px), float(py));
    vec2 dims = vec2(float(frameWidth), float(frameHeight));

    // 同位置的 curr 取樣（原 D3 iter 7 提到這裡）只有靜止像素與越界時用得到；
    // texelFetch 不會被編譯器移進分支，放在最上面等於每個移動像素白取一次，
    // 所以改在下面兩個用到的分支裡各自取。
    vec2 mv = sampleMV(pp);
    // ±48 px clamp matches the ME shader's actual search radius;
    // tighter than ±64 avoids bilinear MV overshoots on motion
    // boundaries pulling stray pixels from far across the frame.
    mv = clamp(mv, vec2(-48.0), vec2(48.0));
    // §REVIEW-1204 U074：運動估計寫的是後向向量，下面的取樣照前向寫；不取負，補出來的物體會往反方向拉
    mv = -mv;

    // §A'-port (2026-05-08): small-MV fast-path now blends prev + curr
    // 50/50 instead of copying curr verbatim. Previous behaviour (just
    // sameCurr) made interp identical to the next real frame whenever
    // ME failed to find motion — the §B-DUMP verify_dump_interp script
    // judged this as "FRUC NOT interpolating" because score → 0. Even
    // when MV is sub-pixel there's still genuine prev≠curr content (cursor
    // blink, fade, scroll) and the blend produces a visible midpoint.
    //
    // PC b0999ae §A' applied the same change to d3d11_warp_compute.hlsl:
    // `lerp(prevAtPP, sameCurr, 0.5)`.
    if (dot(mv, mv) < 1.0) {
        vec4 prevAtPP = texelFetch(prevFrame, ivec2(px, py), 0);
        vec4 sameCurr = texelFetch(currFrame, ivec2(px, py), 0);
        imageStore(interpFrame, ivec2(px, py), mix(prevAtPP, sameCurr, 0.5));
        return;
    }

    vec2 prevUV = (pp - mv * 0.5 + 0.5) / dims;
    vec2 currUV = (pp + mv * 0.5 + 0.5) / dims;
    // GL CLAMP_TO_EDGE on the samplers does this for free — drop
    // two ALU ops per pixel.

    vec4 prevSample = texture(prevFrame, prevUV);
    vec4 currSample = texture(currFrame, currUV);

    vec2 prevPos = pp - mv * 0.5;
    vec2 currPos = pp + mv * 0.5;
    // D2 iter 9: half-pixel inset so bilinear 2x2 footprint never
    // straddles the edge and pulls in border colour.
    vec2 lo = vec2(0.5);
    vec2 hi = dims - 0.5;
    bool prevValid = all(greaterThanEqual(prevPos, lo)) && all(lessThan(prevPos, hi));
    bool currValid = all(greaterThanEqual(currPos, lo)) && all(lessThan(currPos, hi));

    vec4 result;
    if (prevValid && currValid) {
#if ENABLE_ADAPTIVE_BLEND
        // Short-circuit adaptive weight when MV is small.
        float weight = (dot(mv, mv) < 4.0)
            ? 0.5
            : computeAdaptiveWeight(pp, mv);
        result = mix(prevSample, currSample, weight);
        // D2 iter 8: apply luma-gap catastrophic check on top of
        // adaptive blend — catches occlusion ghosts that slip past
        // the forward-backward consistency check.
        // §REVIEW-1204 U074：對不起來時退回同位置平均。原本偏向 currSample，向量一錯就是明顯的錯位殘影。
        {
            const vec3 YC = vec3(0.299, 0.587, 0.114);
            float lg = abs(dot(prevSample.rgb, YC) - dot(currSample.rgb, YC));
            float b = smoothstep(0.05, 0.25, lg);
            if (b > 0.0)
                result = mix(result, sameAvg(ivec2(px, py)), b);
        }
#else
        // D2 iters 6+7: luma-weighted catastrophic-disagreement
        // fallback with smoothstep response curve. More perceptually
        // sensitive than RGB Euclidean, smoother ramp than linear.
        // §REVIEW-1204 U074：同上，對不起來時退回同位置平均。
        const vec3 YC = vec3(0.299, 0.587, 0.114);
        float prevY = dot(prevSample.rgb, YC);
        float currY = dot(currSample.rgb, YC);
        float lumaDiff = abs(prevY - currY);
        float bias = smoothstep(0.05, 0.25, lumaDiff);
        result = mix(prevSample, currSample, 0.5);
        if (bias > 0.0)
            result = mix(result, sameAvg(ivec2(px, py)), bias);
#endif
    } else {
        // D3 iter 5: branchless single-valid fallback. The old 3-way
        // else-if chain divergeed threads on frame borders; a pair of
        // selects produces uniform ALU.
        // 只有畫面邊緣的像素會走到這裡，取樣放這裡不影響內部像素；select 維持不變。
        vec4 sameCurr = texelFetch(currFrame, ivec2(px, py), 0);
        result = prevValid ? prevSample
               : (currValid ? currSample : sameCurr);
    }

    imageStore(interpFrame, ivec2(px, py), result);
}
