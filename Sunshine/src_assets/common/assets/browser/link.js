// WebSocket 連線：自動重連、心跳、來回時間。worker（串流）與遙控頁（主執行緒）共用。

const BACKOFF_MS = [500, 1000, 2000, 4000];
const PING_MS = 2000;
// 行動網路換基地台時 TCP 常會卡好幾秒才恢復，太早放棄反而更慢；
// 但完全不設的話，斷掉的 TCP 要好幾分鐘才會被系統發現。
const DEAD_MS = 8000;
// 從背景回來時那條連線多半已經沒了（手機把整個頁面停住、插座收走），不必再等滿 8 秒
const WAKE_QUIET_MS = 2500;
const WAKE_DEAD_MS = 3000;
const CONNECT_MS = 10000;
const STABLE_MS = 5000;
const RETRY_GAP_MS = 1000;
const LOST_STEP_MS = CONNECT_MS + BACKOFF_MS.at(-1) + 1000;

/**
 * 斷線多久了，用來決定要不要放棄。頁面在背景時整個被停住，那段時間沒有試過重連，不能算：
 * 不然切出去五分鐘、一回來就直接離開串流。所以兩次狀態之間最多只算一次連線嘗試的長度。
 */
export class LostTime {
  constructor() {
    this.reset();
  }

  reset() {
    this.total = 0;
    this.at = null;
  }

  /** @param {number} now 每次連線狀態改變時呼叫。傳回算到現在的毫秒數 */
  step(now) {
    if (this.at !== null) this.total += Math.min(now - this.at, LOST_STEP_MS);
    this.at = now;
    return this.total;
  }
}

export class Link {
  /**
   * @param {string} url
   * @param {{hello: () => object, onJson: (m: object) => void, onBinary: (b: ArrayBuffer) => void,
   *          onState: (s: {state: string, attempt: number, why?: string}) => void}} cb
   */
  constructor(url, cb) {
    this.url = url;
    this.cb = cb;
    this.ws = null;
    this.attempt = 0;
    this.rtt = 0;
    this.stopped = true;
    this.retryTimer = 0;
    this.tickTimer = 0;
    this.pingId = 0;
    this.pingAt = 0;
    this.deadMs = DEAD_MS;
    this.lastRx = 0;
    this.openedAt = 0;
    this.bytes = 0;
  }

  start() {
    this.stopped = false;
    this.attempt = 0;
    this.#connect();
  }

  get open() {
    return !!this.ws && this.ws.readyState === 1;
  }

  get buffered() {
    return this.ws ? this.ws.bufferedAmount : 0;
  }

  json(m) {
    if (this.open) this.ws.send(JSON.stringify(m));
  }

  binary(b) {
    if (this.open) this.ws.send(b);
  }

  /** 正常結束：不再重連 */
  stop(last) {
    this.stopped = true;
    clearTimeout(this.retryTimer);
    if (last) this.json(last);
    this.#drop(1000);
  }

  /** 使用者點「立即重試」，或分頁回到前景 */
  retryNow() {
    if (this.stopped) return;
    if (this.open) {
      this.#probe();
      return;
    }
    if (this.ws) {
      // 沒有訊號時一次連線要等 10 秒才放棄。使用者按了就丟掉那一次重來，不然看起來像按鈕壞了
      if (this.ws.readyState !== 0 || performance.now() - this.lastRx < RETRY_GAP_MS) return;
      this.#drop();
    }
    clearTimeout(this.retryTimer);
    this.#connect();
  }

  /** 看起來還連著，但很久沒有東西：馬上問一次，等得比平常短 */
  #probe() {
    const now = performance.now();
    if (now - this.lastRx < WAKE_QUIET_MS) return;
    this.deadMs = WAKE_DEAD_MS;
    this.#ping(this.ws, now);
  }

  #ping(ws, now) {
    this.pingId = (this.pingId + 1) & 0x7fffffff;
    this.pingAt = this.lastPing = now;
    ws.send(JSON.stringify({ t: 'ping', id: this.pingId }));
  }

  #connect() {
    clearTimeout(this.retryTimer);
    let ws;
    try {
      ws = new WebSocket(this.url);
    } catch {
      this.#lost('refused');
      return;
    }
    this.ws = ws;
    ws.binaryType = 'arraybuffer';
    const began = performance.now();
    this.openedAt = 0;
    this.lastRx = began;
    this.pingAt = 0;
    this.deadMs = DEAD_MS;
    this.rtt = 0;
    this.cb.onState({ state: 'connecting', attempt: this.attempt });

    clearInterval(this.tickTimer);
    this.tickTimer = setInterval(() => this.#tick(ws, began), 500);

    ws.onopen = () => {
      if (ws !== this.ws) return;
      this.openedAt = this.lastRx = performance.now();
      ws.send(JSON.stringify(this.cb.hello()));
      this.cb.onState({ state: 'open', attempt: this.attempt });
    };
    ws.onmessage = (e) => {
      if (ws !== this.ws) return;
      this.lastRx = performance.now();
      this.deadMs = DEAD_MS;
      if (typeof e.data !== 'string') {
        this.bytes += e.data.byteLength;
        this.cb.onBinary(e.data);
        return;
      }
      let m;
      try {
        m = JSON.parse(e.data);
      } catch {
        return;
      }
      if (m.t === 'pong') {
        if (m.id === this.pingId && this.pingAt) {
          this.rtt = this.lastRx - this.pingAt;
          this.pingAt = 0;
        } else if (m.id < 0) {
          // 負的編號不是心跳，是 session.js 用來確認「前面送的都處理完了」
          this.cb.onJson(m);
        }
        return;
      }
      // end 之後對方會自己關，這時不可以再重連
      if (m.t === 'end') this.stopped = true;
      this.cb.onJson(m);
    };
    ws.onclose = (e) => {
      if (ws !== this.ws) return;
      this.#drop();
      this.#lost('closed-' + e.code);
    };
  }

  #tick(ws, began) {
    if (ws !== this.ws) return;
    const now = performance.now();
    if (ws.readyState === 0) {
      if (now - began > CONNECT_MS) {
        this.#drop();
        this.#lost('connect-timeout');
      }
      return;
    }
    if (ws.readyState !== 1) return;
    if (this.openedAt && now - this.openedAt > STABLE_MS) this.attempt = 0;
    if (this.pingAt) {
      // 只看「ping 送出之後有沒有收到任何東西」：分頁在背景時計時器會被拉長，
      // 用單純的閒置時間會把好好的連線誤判成斷線。
      if (this.lastRx < this.pingAt && now - this.pingAt > this.deadMs) {
        this.#drop();
        this.#lost('silent');
        return;
      }
      if (now - this.pingAt < DEAD_MS) return;
    } else if (now - (this.lastPing || 0) < PING_MS) {
      return;
    }
    this.#ping(ws, now);
  }

  #drop(code) {
    clearInterval(this.tickTimer);
    const ws = this.ws;
    this.ws = null;
    if (!ws) return;
    ws.onopen = ws.onmessage = ws.onclose = null;
    try {
      ws.close(code || 1000);
    } catch {
      // 已經關了
    }
  }

  /** @param {string} why 為什麼斷的，只給紀錄用 */
  #lost(why) {
    if (this.stopped) {
      this.cb.onState({ state: 'closed', attempt: this.attempt });
      return;
    }
    const wait = BACKOFF_MS[Math.min(this.attempt, BACKOFF_MS.length - 1)];
    this.attempt++;
    this.cb.onState({ state: 'waiting', attempt: this.attempt, why });
    this.retryTimer = setTimeout(() => this.#connect(), wait);
  }
}

export function wsUrl() {
  const u = new URL('api/ws', self.location.href);
  u.protocol = u.protocol === 'https:' ? 'wss:' : 'ws:';
  u.search = '';
  u.hash = '';
  return u.href;
}
