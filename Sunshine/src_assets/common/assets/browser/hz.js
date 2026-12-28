// 螢幕一秒更新幾次。頁面與 worker 各量各的：兩邊可能不同。

const HZ_MIN_SAMPLES = 20;
const HZ_SAMPLES = 40;

/** 樣本不夠回 0。取較快的那一群：慢的電視偶爾畫不及，間隔會變成兩三倍，不可以當成更新率低 */
export function screenHz(gaps) {
  if (gaps.length < HZ_MIN_SAMPLES) return 0;
  const d = gaps.slice().sort((a, b) => a - b);
  return Math.round(1000 / Math.max(1, d[Math.floor(d.length / 5)]));
}

/**
 * 整段時間實際過了幾格。時間戳記可能只準到 1 毫秒（180 Hz 的間隔在 5 與 6 之間跳），挑一格不準，要看整段；
 * 開頁時忙，常漏掉兩三格：漏的那幾格也要算進去，不然 90 Hz 會量成 84。停很久的那一格不可靠，不看
 */
export function refreshHz(gaps) {
  if (!screenHz(gaps)) return 0;
  const d = gaps.slice().sort((a, b) => a - b);
  const fast = Math.max(1, d[Math.floor(d.length / 5)]);
  const mid = d[Math.floor(d.length / 2)];
  const one = mid < 1.5 * fast ? mid : fast; // 慢的電視多半都漏一格：中間那一格不能當一格
  let ticks = 0;
  let ms = 0;
  for (const g of gaps) {
    const k = Math.round(g / one);
    if (k > 4) continue;
    ticks += k;
    ms += g;
  }
  return Math.round((1000 * ticks) / Math.max(1, ms));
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
    const hz = refreshHz(at.slice(1).map((v, i) => v - at[i]));
    if (hz) done(hz);
  };
  requestAnimationFrame(step);
}

/** worker 畫的次數比螢幕少很多，要由頁面送節拍 */
export const needsPacing = (page, worker) => page > 0 && worker > 0 && page > 1.25 * worker;
