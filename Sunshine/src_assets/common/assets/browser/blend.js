// 主機協力補幀的繪圖：照主機給的向量把前後兩張位移再混合，畫出中間那一張。沒有任何比對搜尋，弱的顯示卡也做得動。
// 演算法同 moonlight-android 的 fruc_srv_warp.comp（compute 改成 fragment shader，權重多一個下限）。

const VERT = `#version 300 es
void main() { gl_Position = vec4(gl_VertexID == 1 ? 3.0 : -1.0, gl_VertexID == 2 ? 3.0 : -1.0, 0.0, 1.0); }`;

// 貼圖的第一列是畫面最上面，gl_FragCoord 從最下面算起
const HEAD = `#version 300 es
precision highp float;
uniform sampler2D prevFrame, currFrame;
uniform highp sampler2D motion;
uniform vec2 size;
out vec4 color;
vec2 here() { return vec2(gl_FragCoord.x, size.y - gl_FragCoord.y); }
`;

const COPY = HEAD + `void main() { color = vec4(texelFetch(currFrame, ivec2(here()), 0).rgb, 1.0); }`;

// 處理器解出來的 I420／NV12 先在這裡轉成 RGB 寫進原本那張 RGBA 紋理，後面的 WARP／COPY 不用改；
// mode 0＝NV12（UV 交錯在 uvPlane），1＝I420（U、V 分別在 uvPlane、vPlane）。係數由 yuvCoeffs() 給
const CONVERT = `#version 300 es
precision highp float;
uniform sampler2D yPlane, uvPlane, vPlane;
uniform vec3 rowR, rowG, rowB, add;
uniform int mode;
out vec4 color;
void main() {
  // 目標是紋理：第 0 列就是畫面最上面那一列，跟 texImage2D(frame) 一樣，不必上下翻（COPY／WARP 畫到畫布時才翻）
  float y = texelFetch(yPlane, ivec2(gl_FragCoord.xy), 0).r;
  vec2 at = gl_FragCoord.xy * 0.5 / vec2(textureSize(uvPlane, 0));
  float u = texture(uvPlane, at).r;
  float v = mode == 1 ? texture(vPlane, at).r : texture(uvPlane, at).g;
  vec3 s = vec3(y, u, v);
  color = vec4(vec3(dot(rowR, s), dot(rowG, s), dot(rowB, s)) + add, 1.0);
}`;

/**
 * I420／NV12 在緩衝裡的版面（copyTo 的 planar 版面與 texSubImage2D 的上傳共用同一份計算）：
 * Y 平面在前，色度平面寬高各是畫面的一半（奇數時無條件進位），I420 的 U、V 各一平面、NV12 的 UV 交錯一平面。
 * 其他格式回 null
 */
export function yuvLayout(format, w, h) {
  if ((format !== 'I420' && format !== 'NV12') || !(w > 0) || !(h > 0)) return null;
  const cw = Math.ceil(w / 2);
  const ch = Math.ceil(h / 2);
  const ySize = w * h;
  const cSize = cw * ch;
  const planes = format === 'I420'
    ? [
      { w, h, stride: w, offset: 0, size: ySize },
      { w: cw, h: ch, stride: cw, offset: ySize, size: cSize },
      { w: cw, h: ch, stride: cw, offset: ySize + cSize, size: cSize },
    ]
    : [
      { w, h, stride: w, offset: 0, size: ySize },
      { w: cw, h: ch, stride: cw * 2, offset: ySize, size: cSize * 2 },
    ];
  return { format, w, h, cw, ch, planes, total: ySize + cSize * 2 };
}

/**
 * YUV→RGB 的係數（純邏輯）：回 rows 三列與 add 偏移，對 [Y, U, V]（0～1）套用就得到 RGB。
 * colorSpace 是 WebCodecs 的 VideoColorSpace：matrix 是 'bt709'、'smpte170m'、'bt470bg'…，fullRange 是布林。
 * limited range 要先把 16～235、16～240 拉回 0～1。沒寫的照 709 limited（主機送的就是這種）。
 */
export function yuvCoeffs(colorSpace) {
  const cs = colorSpace || {};
  const base = cs.matrix === 'smpte170m' || cs.matrix === 'bt470bg'
    ? [[1, 0, 1.402], [1, -0.344136, -0.714136], [1, 1.772, 0]]
    : [[1, 0, 1.5748], [1, -0.1873, -0.4681], [1, 1.8556, 0]];
  if (cs.fullRange === true) {
    return { rows: base, add: base.map((r) => -0.5 * (r[1] + r[2])) };
  }
  const rows = base.map((r) => [r[0] * (255 / 219), r[1] * (255 / 224), r[2] * (255 / 224)]);
  return { rows, add: rows.map((r) => -(r[0] * (16 / 255) + (r[1] + r[2]) * (128 / 255))) };
}

// §REVIEW-1224 P10-4：前後兩張差很多的地方，每一種取法的權重都接近 0，除下來會變成一塊黑。所以權重有下限；
// 附近都沒有動的格子只有一種取法，直接平均，也少讀幾次貼圖
// one() 每次從 prev、curr 各取樣一點，共 2 次。同一組向量只算一次：向量位元完全相同時取樣位置與權重也相同，
// 但加總的順序不變，所以輸出跟每個都重算完全一樣。原本 12 次的 branch 最多可減到 4 次（少 8 次）、4 次的 branch 在 vb=0 時少 2 次
const WARP = HEAD + `
uniform vec2 cell, scale;
const float T = 0.5, SIGMA = 0.05;
float lum(vec3 c) { return dot(c, vec3(0.2126, 0.7152, 0.0722)); }
vec2 at(ivec2 c) { return texelFetch(motion, clamp(c, ivec2(0), textureSize(motion, 0) - 1), 0).rg * scale; }
bool same(vec2 a, vec2 b) { return all(equal(floatBitsToUint(a), floatBitsToUint(b))); }
vec4 one(vec2 p, vec2 v) {
  vec3 a = textureLod(prevFrame, (p + T * v) / size, 0.0).rgb;
  vec3 b = textureLod(currFrame, (p - (1.0 - T) * v) / size, 0.0).rgb;
  float w = exp(-abs(lum(a) - lum(b)) / SIGMA) + 1e-4;
  return vec4(mix(a, b, T) * w, w);
}
void main() {
  vec2 p = here(), g = p / cell - 0.5;
  ivec2 g0 = ivec2(floor(g));
  vec2 f = g - vec2(g0), v00 = at(g0), v10 = at(g0 + ivec2(1, 0)), v01 = at(g0 + ivec2(0, 1)), v11 = at(g0 + ivec2(1, 1));
  vec2 vb = mix(mix(v00, v10, f.x), mix(v01, v11, f.x), f.y);
  vec2 d1 = v00 - v10, d2 = v00 - v01, d3 = v00 - v11;
  float apart = max(max(dot(d1, d1), dot(d2, d2)), dot(d3, d3));
  if (apart == 0.0 && dot(v00, v00) == 0.0) {
    ivec2 q = ivec2(p);
    color = vec4(mix(texelFetch(prevFrame, q, 0).rgb, texelFetch(currFrame, q, 0).rgb, T), 1.0);
    return;
  }
  vec4 s = one(p, vec2(0.0));
  if (apart < 0.25) {
    vec4 avb = s;
    if (!same(vb, vec2(0.0))) avb = one(p, vb);
    s += 5.0 * avb;
  } else {
    vec4 avb = s;
    if (!same(vb, vec2(0.0))) avb = one(p, vb);
    vec4 a00;
    if (same(v00, vec2(0.0))) a00 = s;
    else if (same(v00, vb)) a00 = avb;
    else a00 = one(p, v00);
    vec4 a10;
    if (same(v10, vec2(0.0))) a10 = s;
    else if (same(v10, vb)) a10 = avb;
    else if (same(v10, v00)) a10 = a00;
    else a10 = one(p, v10);
    vec4 a01;
    if (same(v01, vec2(0.0))) a01 = s;
    else if (same(v01, vb)) a01 = avb;
    else if (same(v01, v00)) a01 = a00;
    else if (same(v01, v10)) a01 = a10;
    else a01 = one(p, v01);
    vec4 a11;
    if (same(v11, vec2(0.0))) a11 = s;
    else if (same(v11, vb)) a11 = avb;
    else if (same(v11, v00)) a11 = a00;
    else if (same(v11, v10)) a11 = a10;
    else if (same(v11, v01)) a11 = a01;
    else a11 = one(p, v11);
    s += avb + a00 + a10 + a01 + a11;
  }
  color = vec4(s.rgb / max(s.a, 1e-6), 1.0);
}`;

export class Blender {
  /** 瀏覽器不給 WebGL2 就回 null，呼叫端改用 2D 畫布 */
  static on(canvas) {
    const gl = canvas.getContext('webgl2', {
      alpha: false, antialias: false, depth: false, stencil: false, desynchronized: true, powerPreference: 'high-performance',
    });
    if (!gl) return null;
    try {
      return new Blender(canvas, gl);
    } catch {
      return null;
    }
  }

  constructor(canvas, gl) {
    this.canvas = canvas;
    this.gl = gl;
    this.copy = this.#program(COPY);
    this.warp = this.#program(WARP);
    gl.bindVertexArray(gl.createVertexArray());
    this.frames = [this.#texture(gl.LINEAR), this.#texture(gl.LINEAR)];
    this.next = this.#texture(gl.LINEAR); // 下一張先傳到這裡，輪到它才換上來
    this.staged = null;
    this.motion = this.#texture(gl.NEAREST);
    this.convertProg = null; // 第一次要轉 YUV 時才編譯（硬體解碼的畫面用不到）
    this.fbo = null; // 把轉好的 RGB 畫進 frame 紋理用的
    this.planeSize = 0; // 平面紋理現在配的大小（w * 65536 + h）
    this.sizes = new Map(); // 兩張 frame 紋理各自現在的大小，同上編碼
    this.planar = 0; // 走平面上傳的張數，寫進 log 看這台走哪條路
    this.pool = []; // 拷貝用的緩衝重複使用，留太多只是佔記憶體
    this.prepared = new WeakMap(); // 畫面 → {buf, layout, ready, dead}，解碼輸出時就先啟動 copyTo
    this.have = 0; // 有幾張連續的畫面可以用
    this.fences = []; // 送出去、還沒畫完的
    this.lost = false;
    canvas.addEventListener?.('webglcontextlost', () => {
      this.lost = true;
    });
  }

  #program(frag) {
    const { gl } = this;
    const p = gl.createProgram();
    for (const [type, src] of [[gl.VERTEX_SHADER, VERT], [gl.FRAGMENT_SHADER, frag]]) {
      const s = gl.createShader(type);
      gl.shaderSource(s, src);
      gl.compileShader(s);
      gl.attachShader(p, s);
    }
    gl.linkProgram(p);
    if (!gl.getProgramParameter(p, gl.LINK_STATUS)) throw new Error('shader');
    gl.useProgram(p);
    const u = (n) => gl.getUniformLocation(p, n);
    gl.uniform1i(u('prevFrame'), 0);
    gl.uniform1i(u('currFrame'), 1);
    gl.uniform1i(u('motion'), 2);
    return {
      p, size: u('size'), cell: u('cell'), scale: u('scale'),
      yPlane: u('yPlane'), uvPlane: u('uvPlane'), vPlane: u('vPlane'), mode: u('mode'),
      rowR: u('rowR'), rowG: u('rowG'), rowB: u('rowB'), add: u('add'),
    };
  }

  #texture(filter) {
    const { gl } = this;
    const x = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, x);
    for (const k of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.texParameteri(gl.TEXTURE_2D, k, filter);
    for (const k of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T]) gl.texParameteri(gl.TEXTURE_2D, k, gl.CLAMP_TO_EDGE);
    return x;
  }

  /**
   * 解碼一出來就先啟動拷貝（copyTo 非同步，原本拿著畫面等畫的時候再拷會多等一整段）；畫的時候已經拷好就走平面上傳，
   * 還沒拷好或拷不到就退回 texImage2D。緩衝從池子拿，同一時間拷好幾張也不會互相覆蓋
   */
  prepare(frame) {
    if (!frame || this.prepared.has(frame)) return;
    if (typeof frame.copyTo !== 'function') return;
    // copyTo 拷的是 visibleRect；跟顯示大小不同的（像素不是正方形）留給 texImage2D
    const r = frame.visibleRect;
    if (r && (r.width !== frame.displayWidth || r.height !== frame.displayHeight)) return;
    const layout = yuvLayout(frame.format, frame.displayWidth, frame.displayHeight);
    if (!layout) return;
    const buf = this.#takeBuf(layout.total);
    const state = { buf, layout, ready: false, dead: false };
    this.prepared.set(frame, state);
    let copying;
    try {
      copying = frame.copyTo(buf, { layout: layout.planes.map((p) => ({ offset: p.offset, stride: p.stride })) });
    } catch {
      this.#giveBuf(buf);
      this.prepared.delete(frame);
      return;
    }
    Promise.resolve(copying).then(
      () => {
        if (state.dead) this.#giveBuf(buf); // 畫面已經被丟掉或退回 texImage2D：緩衝還給池子
        else state.ready = true;
      },
      () => {
        this.#giveBuf(buf); // 拷不到就由 push 退回原本的路徑
        if (this.prepared.get(frame) === state) this.prepared.delete(frame);
      },
    );
  }

  /** 這張還沒畫就不要了（被丟掉、關閉）：拷好的緩衝還給池子，還在拷的拷完就還，不會用到已關閉的畫面 */
  release(frame) {
    const state = frame && this.prepared.get(frame);
    if (!state) return;
    this.prepared.delete(frame);
    if (state.ready) this.#giveBuf(state.buf);
    else state.dead = true;
  }

  #takeBuf(size) {
    const i = this.pool.findIndex((b) => b.byteLength === size);
    return i >= 0 ? this.pool.splice(i, 1)[0] : new ArrayBuffer(size);
  }

  #giveBuf(buf) {
    if (this.pool.length < 4) this.pool.push(buf);
  }

  /** 新的一張成為「這一張」，原本的變成「上一張」 */
  push(frame) {
    const w = frame.displayWidth;
    const h = frame.displayHeight;
    if (this.w !== w || this.h !== h) {
      this.canvas.width = this.w = w;
      this.canvas.height = this.h = h;
      this.have = 0;
    }
    if (this.staged !== frame) this.#upload(frame);
    this.staged = null;
    const old = this.frames.shift();
    this.frames.push(this.next);
    this.next = old;
    this.have = Math.min(2, this.have + 1);
  }

  /** 還沒輪到就先傳：傳得慢的裝置，畫的時候才傳會讓中間那張跟真的那張擠在一起 */
  stage(frame) {
    const state = this.prepared.get(frame);
    if (this.staged === frame || (state && !state.ready)) return;
    this.#upload(frame);
    this.staged = frame;
    this.gl.flush(); // 不送出去的話要等到下次畫才真的開始傳
  }

  #upload(frame) {
    const { gl, next: target } = this;
    const state = this.prepared.get(frame);
    if (state?.ready && this.#pushYuv(frame, target, state)) {
      this.planar++;
      this.prepared.delete(frame);
      this.#giveBuf(state.buf);
    } else {
      if (state) {
        if (state.ready) this.#giveBuf(state.buf);
        else state.dead = true; // 還在拷：拷完由 prepare 的回呼還給池子，這張先走 texImage2D
        this.prepared.delete(frame);
      }
      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, target);
      gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, frame.copy || frame);
      this.sizes.set(target, frame.displayWidth * 65536 + frame.displayHeight);
    }
  }

  /** 用拷好的平面上傳並轉成 RGB 寫進這一張的紋理；做不到回 false 由 texImage2D 接手 */
  #pushYuv(frame, target, state) {
    const { gl } = this;
    const { layout } = state;
    try {
      this.#scratch();
      this.#planes(layout);
      this.#frameStorage(target, layout.w, layout.h);
      gl.bindFramebuffer(gl.FRAMEBUFFER, this.fbo);
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0, gl.TEXTURE_2D, target, 0);
      if (gl.checkFramebufferStatus(gl.FRAMEBUFFER) !== gl.FRAMEBUFFER_COMPLETE) throw new Error('fbo');
      // 平面是緊密排好的，寬高奇數時每列不是 4 的倍數，所以上傳期間 UNPACK_ALIGNMENT 要設 1
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 1);
      const planes = layout.planes;
      const view = (p) => new Uint8Array(state.buf, p.offset, p.size);
      gl.activeTexture(gl.TEXTURE3);
      gl.bindTexture(gl.TEXTURE_2D, this.yTex);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, planes[0].w, planes[0].h, gl.RED, gl.UNSIGNED_BYTE, view(planes[0]));
      gl.activeTexture(gl.TEXTURE4);
      gl.bindTexture(gl.TEXTURE_2D, layout.format === 'I420' ? this.uTex : this.uvTex);
      gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, planes[1].w, planes[1].h, layout.format === 'I420' ? gl.RED : gl.RG, gl.UNSIGNED_BYTE, view(planes[1]));
      if (layout.format === 'I420') {
        gl.activeTexture(gl.TEXTURE5);
        gl.bindTexture(gl.TEXTURE_2D, this.vTex);
        gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, planes[2].w, planes[2].h, gl.RED, gl.UNSIGNED_BYTE, view(planes[2]));
      }
      const prog = this.convertProg;
      const { rows, add } = yuvCoeffs(frame.colorSpace);
      gl.useProgram(prog.p);
      gl.uniform1i(prog.yPlane, 3);
      gl.uniform1i(prog.uvPlane, 4);
      gl.uniform1i(prog.vPlane, 5);
      gl.uniform1i(prog.mode, layout.format === 'I420' ? 1 : 0);
      gl.uniform3f(prog.rowR, ...rows[0]);
      gl.uniform3f(prog.rowG, ...rows[1]);
      gl.uniform3f(prog.rowB, ...rows[2]);
      gl.uniform3f(prog.add, ...add);
      gl.viewport(0, 0, layout.w, layout.h);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      return true;
    } catch {
      return false;
    } finally {
      gl.pixelStorei(gl.UNPACK_ALIGNMENT, 4);
      gl.bindFramebuffer(gl.FRAMEBUFFER, null);
      gl.activeTexture(gl.TEXTURE1);
      gl.bindTexture(gl.TEXTURE_2D, target);
    }
  }

  /** 轉 YUV 的程式與紋理延到第一次真的要轉才建：第一次的編譯時間由量測排除那一次處理 */
  #scratch() {
    const { gl } = this;
    if (!this.convertProg) this.convertProg = this.#program(CONVERT);
    this.fbo ||= gl.createFramebuffer();
    this.yTex ||= this.#texture(gl.NEAREST);
    this.uTex ||= this.#texture(gl.LINEAR);
    this.vTex ||= this.#texture(gl.LINEAR);
    this.uvTex ||= this.#texture(gl.LINEAR);
  }

  /** 平面紋理配到這次的大小（尺寸沒變就沿用，不重複配置） */
  #planes(layout) {
    const key = layout.w * 65536 + layout.h;
    if (this.planeSize === key) return;
    const { gl } = this;
    const put = (unit, tex, w, h, internal, format) => {
      gl.activeTexture(unit);
      gl.bindTexture(gl.TEXTURE_2D, tex);
      gl.texImage2D(gl.TEXTURE_2D, 0, internal, w, h, 0, format, gl.UNSIGNED_BYTE, null);
    };
    put(gl.TEXTURE3, this.yTex, layout.w, layout.h, gl.R8, gl.RED);
    put(gl.TEXTURE4, this.uTex, layout.cw, layout.ch, gl.R8, gl.RED);
    put(gl.TEXTURE5, this.vTex, layout.cw, layout.ch, gl.R8, gl.RED);
    put(gl.TEXTURE4, this.uvTex, layout.cw, layout.ch, gl.RG8, gl.RG);
    this.planeSize = key;
  }

  /** 這一張的紋理配到畫面大小，讓轉換可以直接畫進去。只動這一張：另一張放著上一張畫面，重配就變黑 */
  #frameStorage(tex, w, h) {
    const key = w * 65536 + h;
    if (this.sizes.get(tex) === key) return;
    const { gl } = this;
    gl.activeTexture(gl.TEXTURE1);
    gl.bindTexture(gl.TEXTURE_2D, tex);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, w, h, 0, gl.RGBA, gl.UNSIGNED_BYTE, null);
    this.sizes.set(tex, key);
  }

  /** 中間那一張。回 false＝這一張不適合補（沒有上一張、主機沒把握） */
  between(m) {
    if (this.have < 2 || !m || m.reset || m.unsure || m.off) return false;
    const { gl } = this;
    gl.activeTexture(gl.TEXTURE2);
    gl.bindTexture(gl.TEXTURE_2D, this.motion);
    if (m.field) gl.texImage2D(gl.TEXTURE_2D, 0, gl.RG32F, m.w, m.h, 0, gl.RG, gl.FLOAT, m.field);
    else gl.texImage2D(gl.TEXTURE_2D, 0, gl.RG32F, 1, 1, 0, gl.RG, gl.FLOAT, new Float32Array(2));
    const sx = this.w / m.sw;
    const sy = this.h / m.sh;
    this.#draw(this.warp, [m.cell * sx, m.cell * sy], [sx, sy]);
    return true;
  }

  current() {
    this.#draw(this.copy);
  }

  #draw(prog, cell, scale) {
    const { gl } = this;
    gl.viewport(0, 0, this.w, this.h);
    gl.useProgram(prog.p);
    gl.uniform2f(prog.size, this.w, this.h);
    if (cell) {
      gl.uniform2f(prog.cell, ...cell);
      gl.uniform2f(prog.scale, ...scale);
    }
    for (const [i, x] of this.frames.entries()) {
      gl.activeTexture(gl.TEXTURE0 + i);
      gl.bindTexture(gl.TEXTURE_2D, x);
    }
    gl.drawArrays(gl.TRIANGLES, 0, 3);
  }

  /** 到這裡為止送出去的記一筆，配合 pending() */
  mark() {
    const { gl } = this;
    const f = gl.fenceSync(gl.SYNC_GPU_COMMANDS_COMPLETE, 0);
    if (f) this.fences.push(f);
    gl.flush();
  }

  /** 還有幾筆沒畫完。瀏覽器不擋我們一直送，但堆滿之後會讓整個執行緒停住半秒 */
  pending() {
    const { gl, fences } = this;
    while (fences.length && gl.getSyncParameter(fences[0], gl.SYNC_STATUS) === gl.SIGNALED) gl.deleteSync(fences.shift());
    return fences.length;
  }

  /** 等顯示卡真的畫完；只在量測時用 */
  finish() {
    this.gl.readPixels(0, 0, 1, 1, this.gl.RGBA, this.gl.UNSIGNED_BYTE, new Uint8Array(4));
  }

  dispose() {
    this.gl.getExtension('WEBGL_lose_context')?.loseContext();
  }
}
