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
    this.motion = this.#texture(gl.NEAREST);
    this.have = 0; // 有幾張連續的畫面可以用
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
    return { p, size: u('size'), cell: u('cell'), scale: u('scale') };
  }

  #texture(filter) {
    const { gl } = this;
    const x = gl.createTexture();
    gl.bindTexture(gl.TEXTURE_2D, x);
    for (const k of [gl.TEXTURE_MIN_FILTER, gl.TEXTURE_MAG_FILTER]) gl.texParameteri(gl.TEXTURE_2D, k, filter);
    for (const k of [gl.TEXTURE_WRAP_S, gl.TEXTURE_WRAP_T]) gl.texParameteri(gl.TEXTURE_2D, k, gl.CLAMP_TO_EDGE);
    return x;
  }

  /** 新的一張成為「這一張」，原本的變成「上一張」 */
  push(frame) {
    const { gl } = this;
    const w = frame.displayWidth;
    const h = frame.displayHeight;
    if (this.w !== w || this.h !== h) {
      this.canvas.width = this.w = w;
      this.canvas.height = this.h = h;
      this.have = 0;
    }
    this.frames.reverse();
    gl.activeTexture(gl.TEXTURE1);
    gl.bindTexture(gl.TEXTURE_2D, this.frames[1]);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA8, gl.RGBA, gl.UNSIGNED_BYTE, frame.copy || frame);
    this.have = Math.min(2, this.have + 1);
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

  /** 等顯示卡真的畫完；只在量測時用 */
  finish() {
    this.gl.readPixels(0, 0, 1, 1, this.gl.RGBA, this.gl.UNSIGNED_BYTE, new Uint8Array(4));
  }

  dispose() {
    this.gl.getExtension('WEBGL_lose_context')?.loseContext();
  }
}
