// 什麼時候鎖住滑鼠、什麼時候自動放開。只有規則，不碰瀏覽器，tests/test_pointer_policy.mjs 直接測。

/** 游標出現這麼久才放開：讀取畫面、切選單時會閃一下 */
export const SHOWN_MS = 400;
/** 該放開時還按著滑鼠鍵：每隔這麼久再看一次，不要把拖曳切斷 */
export const HELD_MS = 100;
/** 使用者按 Esc 放開後，瀏覽器約 1.25 秒內不給鎖；這時點的那一下過了再試一次（手勢的效力有 5 秒） */
export const RETRY_MS = 1300;

/**
 * 現在點畫面要不要鎖，以及為什麼。
 * 'always'＝遊戲項目或全螢幕，一直都這樣；'cursor'＝桌面視窗裡，主機說游標被程式藏起來了；''＝不鎖。
 * 主機不支援或看不出來時 cursor 是 'unknown'，結果跟沒有這個訊號一樣。
 */
export function lockReason({ enabled, live, desktop, full, cursor }) {
  if (!enabled || !live) return '';
  if (!desktop || full) return 'always';
  return cursor === 'hidden' ? 'cursor' : '';
}

/**
 * 使用者自己按快速鍵放開之後，再點畫面要不要鎖回去。一直都鎖的那種維持原本的做法：要再按一次快速鍵。
 * 桌面裡的遊戲則是再點一下就算。
 */
export const clickLocks = (reason, freed) => reason === 'cursor' || (reason === 'always' && !freed);

/** 因為游標藏起來才鎖的，游標重新出現一陣子就放開。使用者自己鎖的、一直都鎖的不管 */
export class ReleaseTimer {
  constructor() {
    this.shownAt = -1;
  }

  cursor(state, now) {
    if (state !== 'shown') this.shownAt = -1;
    else if (this.shownAt < 0) this.shownAt = now;
  }

  /** 還要等幾毫秒再看一次；0＝現在就放開；-1＝不用放開 */
  wait({ reason, full, held }, now) {
    if (this.shownAt < 0 || reason !== 'cursor' || full) return -1;
    const left = SHOWN_MS - (now - this.shownAt);
    return left > 0 ? left : held ? HELD_MS : 0;
  }
}
