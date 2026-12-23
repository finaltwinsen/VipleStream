// 把一段文字分成閘道收得下的幾則。只有規則，不碰瀏覽器，tests/test_browser_logic.mjs 直接測。

/** 閘道一則最多這麼多個字元（照 Unicode 字元算，不是 UTF-16） */
const PART_CHARS = 1000;
/** 閘道會照主機消化的速度一行一行打，但是打完之前按鍵都要排在後面，太長就像當掉 */
export const MAX_CHARS = 5000;
export const MAX_LINES = 200;

/** §REVIEW-1223 R4 M7：傳回依序要送的幾則；null＝太長 */
export function splitText(text) {
  // 換行先統一，行數才算得對；落單的半個字元送不過去（不是合法的 UTF-8）
  const all = [...text.replace(/\r\n?/g, '\n').replace(/\p{Surrogate}/gu, '\ufffd')];
  if (all.length > MAX_CHARS || all.filter((c) => c === '\n').length > MAX_LINES) return null;
  const parts = [];
  for (let i = 0; i < all.length; i += PART_CHARS) parts.push(all.slice(i, i + PART_CHARS).join(''));
  return parts;
}
