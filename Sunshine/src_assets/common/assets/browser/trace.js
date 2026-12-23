// 頁面還活著的痕跡：每秒記一次目前狀態。正常離開串流時清掉；下一次打開時還在，就是上一頁當掉、被關掉或車機重開，
// 把最後的狀態送回主機的 log。車機瀏覽器當掉時沒有別的地方看得到原因。

const KEY = 'viple.trace';
const UNSENT = 'viple.unsent';
const TICK_MS = 1000;
const STALL_MS = 1500;

export class Trace {
  /**
   * @param {(e: string) => void} note 送到主機 log 的一行
   * @param {() => object} state 目前狀態，值只放數字與固定字串
   */
  constructor(note, state) {
    this.note = note;
    this.state = state;
    this.timer = 0;
    this.step = 'none';
    this.gone = () => this.#save(true);
  }

  begin() {
    this.#reportPrevious();
    this.#sendUnsent();
    this.began = Date.now();
    this.last = performance.now();
    this.hidden = document.hidden;
    this.timer = setInterval(() => this.#tick(), TICK_MS);
    addEventListener('pagehide', this.gone);
  }

  end() {
    clearInterval(this.timer);
    this.timer = 0; // 之後的 mark() 不可以再寫回去
    removeEventListener('pagehide', this.gone);
    try {
      localStorage.removeItem(KEY);
    } catch {
      // 無痕模式之類的不給存，就只是沒有這份紀錄
    }
  }

  /**
   * 記下正要做的事，馬上寫進去。主執行緒卡死時不會再有下一次紀錄，留下的就是卡在哪一步。
   * @param {string} step 固定字串
   */
  mark(step) {
    this.step = step;
    if (this.timer) this.#save(false);
  }

  #tick() {
    const now = performance.now();
    const gap = now - this.last;
    // 分頁在背景時計時器本來就會被拉長
    if (gap > STALL_MS && !document.hidden && !this.hidden) this.note(`page stalled ${Math.round(gap)} ms`);
    this.last = now;
    this.hidden = document.hidden;
    this.#save(false);
  }

  #save(closed) {
    const heap = performance.memory ? Math.round(performance.memory.usedJSHeapSize / 1048576) : 0;
    try {
      localStorage.setItem(KEY, JSON.stringify({ at: Date.now(), up: Date.now() - this.began, closed, heap, hidden: document.hidden, step: this.step, ...this.state() }));
    } catch {
      // 同上
    }
  }

  /** 還沒送到主機的紀錄；空的＝都送到了 */
  keep(list) {
    try {
      if (list.length) localStorage.setItem(UNSENT, JSON.stringify(list));
      else localStorage.removeItem(UNSENT);
    } catch {
      // 同上
    }
  }

  #sendUnsent() {
    let list;
    try {
      list = JSON.parse(localStorage.getItem(UNSENT));
      localStorage.removeItem(UNSENT);
    } catch {
      return;
    }
    if (!Array.isArray(list)) return;
    // 上次也沒送成的不要一層包一層；留一半的額度給這一次
    for (const { e, at } of list.slice(-20)) {
      this.note(String(e).startsWith('earlier ') ? String(e) : `earlier ${Math.round((Date.now() - at) / 1000)} s ago: ${e}`);
    }
  }

  #reportPrevious() {
    let p;
    try {
      p = JSON.parse(localStorage.getItem(KEY));
      localStorage.removeItem(KEY);
    } catch {
      return;
    }
    if (!p || typeof p !== 'object') return;
    const { at, up, closed, ...rest } = p;
    const s = (ms) => Math.round(ms / 1000);
    this.note(`previous page ${closed ? 'was closed while streaming' : 'disappeared while streaming'}: ${s(Date.now() - at)} s ago, ran ${s(up)} s, `
      + Object.entries(rest).map(([k, v]) => `${k}=${v}`).join(' '));
  }
}
