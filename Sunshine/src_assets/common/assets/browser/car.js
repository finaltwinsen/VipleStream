// 車機瀏覽器的特殊處理。它的識別字串就是一般的 Linux 版 Chrome，只能從觸控與視窗大小認。

export const linuxTouch = ({ ua, touch }) => /X11; Linux/.test(ua) && touch > 0;

/**
 * 視窗佔滿螢幕寬度、上方卻被網址列佔掉一截，而且不是一般的全螢幕能藏掉的那種（車機的 requestFullscreen 藏不掉網址列）。
 * @param {{ua: string, touch: number, iw: number, ih: number, sw: number, sh: number}} v
 */
export function barVisible({ ua, touch, iw, ih, sw, sh }) {
  if (!linuxTouch({ ua, touch })) return false;
  return Math.abs(sw - iw) <= sw * 0.02 && sh - ih > 30 && sh - ih < sh * 0.25;
}

export const metrics = () => ({
  ua: navigator.userAgent, touch: navigator.maxTouchPoints || 0, iw: innerWidth, ih: innerHeight, sw: screen.width, sh: screen.height,
});

/**
 * 從 YouTube 的轉址頁開啟的網站，車機會把網址列藏起來。只帶網址本身：查詢字串與 # 後面的東西不可以交給別人。
 * 會重新載入頁面，所以只在開始串流之前用，而且只能由使用者按，自動轉的話會一直繞圈。
 */
export const fullPageUrl = (loc) => 'https://www.youtube.com/redirect?q=' + encodeURIComponent(loc.origin + loc.pathname);
