// 閘道的 HTTP 介面。

export class ApiError extends Error {
  constructor(status) {
    super('http ' + status);
    this.status = status; // 0＝連不到
  }
}

async function call(path, opt = {}) {
  let r;
  const ctl = new AbortController();
  const { timeout = 10000, ...init } = opt;
  const timer = setTimeout(() => ctl.abort(), timeout);
  try {
    r = await fetch(path, { credentials: 'same-origin', cache: 'no-store', signal: ctl.signal, ...init });
  } catch {
    throw new ApiError(0);
  } finally {
    clearTimeout(timer);
  }
  if (!r.ok) throw new ApiError(r.status);
  return r;
}

/**
 * 主機要驗證碼時（me.login），新開的分頁也要自己輸入一次：同一個瀏覽器的登入 cookie 是各分頁共用的，
 * 關掉分頁馬上再開就不會被閘道擋下來。重新載入與換到遙控器頁不算新開。瀏覽器不給存就只靠閘道。
 */
const TAB = 'viple.login';
let tabWorks = true;
export const signedHere = () => {
  try {
    sessionStorage.setItem(TAB, '1');
  } catch {
    tabWorks = false;
  }
};
const freshTab = () => {
  try {
    sessionStorage.setItem(TAB + '.t', '1');
    return tabWorks && sessionStorage.getItem(TAB) !== '1';
  } catch {
    return false;
  }
};

/** 401＝沒有配對；403＝要輸入驗證碼 */
export const me = async (timeout) => {
  const m = await (await call('api/me', { timeout })).json();
  if (m.login && freshTab()) throw new ApiError(403);
  return m;
};
export const login = async (code) => {
  await call('api/login', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ code }),
  });
  signedHere();
};
export const apps = async () => (await call('api/apps')).json();
export const artUrl = (id) => `api/apps/${encodeURIComponent(id)}/art`;
export const logout = () => call('api/logout', { method: 'POST' });
export const pair = (code, name) => call('api/pair', {
  method: 'POST',
  headers: { 'Content-Type': 'application/json' },
  body: JSON.stringify({ code, name }),
});

/** 給配對頁當預設名稱，使用者可以改 */
export function guessName() {
  const ua = navigator.userAgent;
  if (/tesla|qtcarbrowser/i.test(ua)) return 'Tesla';
  const os = /android/i.test(ua) ? 'Android' : /iphone|ipad/i.test(ua) ? 'iPhone'
    : /windows/i.test(ua) ? 'Windows' : /mac os/i.test(ua) ? 'Mac' : /linux/i.test(ua) ? 'Linux' : '';
  const br = /edg\//i.test(ua) ? 'Edge' : /chrome\//i.test(ua) ? 'Chrome' : /firefox\//i.test(ua) ? 'Firefox'
    : /safari\//i.test(ua) ? 'Safari' : 'Browser';
  return os ? `${br} · ${os}` : br;
}
