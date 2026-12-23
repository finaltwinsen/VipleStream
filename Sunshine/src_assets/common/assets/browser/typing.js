// 把一段文字分成主機收得下的幾則。只有規則，不碰瀏覽器，tests/test_browser_logic.mjs 直接測。

/** 閘道一則最多 1000 個字元（照 Unicode 字元算，不是 UTF-16） */
const PART_CHARS = 999;
/** 每一行在主機端各是一次輸入（文字＋Enter），那邊的佇列只有 150 格，滿了就丟掉 */
const PART_LINES = 20;
/** 主機每一行至少等 50 毫秒才打，這段時間按鍵與滑鼠鍵都要排在後面，太長就像當掉 */
export const MAX_CHARS = 5000;
export const MAX_LINES = 200;

/** 主機打完這一則大約要多久 */
export const typingMs = (s) => 60 * s.split('\n').length + s.length / 10;

/** §REVIEW-1223 R4 M7：傳回依序要送的幾則；null＝太長 */
export function splitText(text) {
  // 換行先統一，不然剛好切在 \r 與 \n 中間會變成兩次 Enter；落單的半個字元送不過去（不是合法的 UTF-8）
  const all = [...text.replace(/\r\n?/g, '\n').replace(/\p{Surrogate}/gu, '\ufffd')];
  if (all.length > MAX_CHARS || all.filter((c) => c === '\n').length > MAX_LINES) return null;
  const parts = [];
  let from = 0;
  let lines = 0;
  for (let i = 0; i < all.length; i++) {
    if (all[i] === '\n') lines++;
    if (i - from + 1 < PART_CHARS && lines < PART_LINES && i < all.length - 1) continue;
    parts.push(all.slice(from, i + 1).join(''));
    from = i + 1;
    lines = 0;
  }
  return parts;
}
