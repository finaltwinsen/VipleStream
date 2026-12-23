// 輸入什麼時候能送。只有規則，不碰瀏覽器，tests/test_browser_logic.mjs 直接測。

/**
 * §REVIEW-1223 R4 M1：關起來之後，使用者放開的那一下送不出去，主機上的鍵就一直按著。所以關之前先送「全部放開」
 * （走可靠的通道，線路恢復時一定會到），打開之後再送一次才收新的輸入。中間還按著的不補按，要重按一次。
 */
export class InputGate {
  /** @param {{send: (b: ArrayBuffer, move?: boolean) => void, release: () => void}} o release：清掉按住的狀態，並經由這裡的 send 送出全部放開 */
  constructor(o) {
    this.o = o;
    this.open = false;
  }

  set(on) {
    if (on === this.open) return;
    if (on) this.open = true;
    this.o.release();
    this.open = on;
  }

  send(b, move) {
    if (this.open) this.o.send(b, move);
  }
}
