// 螢幕一秒更新幾次。頁面與 worker 各量各的：兩邊可能不同。

const HZ_MIN_SAMPLES = 20;
const HZ_SAMPLES = 40;

/** 樣本不夠回 0。取較快的那一群：慢的電視偶爾畫不及，間隔會變成兩三倍，不可以當成更新率低 */
export function screenHz(gaps) {
  if (gaps.length < HZ_MIN_SAMPLES) return 0;
  const d = gaps.slice().sort((a, b) => a - b);
  return Math.round(1000 / Math.max(1, d[Math.floor(d.length / 5)]));
}

/** 量一次就停。背景分頁量不到，done 就不會被叫 */
export function sampleHz(done) {
  const at = [];
  const step = (t) => {
    at.push(t);
    if (at.length < HZ_SAMPLES) {
      requestAnimationFrame(step);
      return;
    }
    // 時間戳記可能只準到 1 毫秒：180 Hz 的間隔會在 5 與 6 之間跳，看整段的平均比挑一格準；中途卡過才用快的那一群
    const gaps = at.slice(1).map((v, i) => v - at[i]);
    const fast = screenHz(gaps);
    const mean = Math.round((1000 * gaps.length) / Math.max(1, at.at(-1) - at[0]));
    const hz = fast && mean > 0.8 * fast ? mean : fast;
    if (hz) done(hz);
  };
  requestAnimationFrame(step);
}

/** worker 畫的次數比螢幕少很多，要由頁面送節拍 */
export const needsPacing = (page, worker) => page > 0 && worker > 0 && page > 1.25 * worker;
