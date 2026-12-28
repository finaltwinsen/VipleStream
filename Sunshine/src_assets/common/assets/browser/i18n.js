// 介面文字。繁體中文與英文在這裡，其他語言在 lang/；缺的字串用英文補。

const ZH = {
  appTitle: 'VipleStream',
  pairTitle: '配對這個瀏覽器',
  pairLead: '在主機上打開 VipleStream 的「PIN」頁，按「產生配對碼」，把 8 位數字輸入到這裡。',
  pairOtp: '已經在主機設定驗證器 App 的話，也可以輸入它顯示的 6 位數字。',
  pairOnce: '配對一次就好，之後打開這個網址會直接進來。',
  pairName: '這個裝置的名稱',
  pairGo: '配對',
  pairWorking: '配對中',
  pairBad: '配對碼不對或已經過期。請在主機上重新產生一組。',
  pairBadOtp: '驗證碼不對或已經用過。請等 App 換下一組，或改用主機產生的配對碼。',
  pairLimited: '嘗試太多次了，請等一分鐘再試。',
  pairClear: '清除',
  pairBack: '刪除一位',
  pairSlots: '配對碼',
  netError: '連不到主機。請確認主機開著、網路正常。',
  retry: '重試',
  loading: '載入中',
  apps: '選擇要玩的',
  noApps: '主機上沒有應用程式。請先在主機的網頁介面加入。',
  busyBanner: '主機正在被「{owner}」使用',
  busyBannerAnon: '主機正在使用中',
  settings: '設定',
  remote: '當遙控器',
  logout: '取消配對',
  logoutAsk: '取消這個瀏覽器的配對？之後要用時得重新輸入配對碼。',
  cancel: '取消',
  close: '關閉',
  ok: '好',
  noticeTitle: '請在停車時使用',
  noticeBody: '駕駛人在車輛行進中不要操作或觀看這個畫面。行進中能不能使用，依車輛與當地法規而定。',
  noticeDont: '不再顯示',
  noticeGo: '我知道了，開始',
  stLaunching: '主機正在啟動',
  stConnecting: '正在連線',
  stStreaming: '等待第一個畫面',
  reconnecting: '連線中斷，正在重新連線',
  reconnectTry: '第 {n} 次',
  retryNow: '立即重試',
  leave: '離開',
  leaveTitle: '離開串流？',
  leaveBody: '遊戲可以繼續在主機上執行，之後再接回來。',
  leaveKeep: '離開，程式繼續執行',
  leaveQuit: '離開並結束程式',
  tapSound: '點一下開啟聲音',
  tapStart: '點一下開始',
  tbOpen: '開啟工具列',
  tbClose: '收起',
  tbLeave: '離開',
  tbKeys: '按鍵',
  tbText: '打字',
  tbTouch: '觸控',
  tbPad: '觸控板',
  tbMouse: '鎖定滑鼠',
  tbFull: '全螢幕',
  tbFullExit: '離開全螢幕',
  tbStats: '狀態',
  tbSettings: '設定',
  toastPad: '觸控板模式：滑動移動游標，點一下左鍵，兩指點右鍵，兩指滑動捲動',
  toastTouch: '直接觸控模式：手指點哪裡就是哪裡',
  textHint: '在這裡打字，按「送出」傳到主機',
  textSend: '送出',
  textEnter: '送出後按 Enter',
  sRes: '解析度',
  sScreen: '跟螢幕一樣',
  sFps: '每秒張數',
  sKbps: '碼率上限',
  sAuto: '自動調整碼率',
  sAutoHint: '依網路狀況自己決定，不用設定。關掉可以自己訂上限。',
  sBlend: '補幀',
  sBlendHint: '主機只送一半的畫面，另一半由這台裝置補出來。網路慢時比較清楚，延遲多約 0.02 秒。',
  sTouch: '觸控方式',
  sTouchDirect: '直接觸控',
  sTouchPad: '觸控板',
  sFill: '填滿畫面',
  sFillHint: '比例不同時拉伸畫面，不留黑邊。',
  sLock: '遊戲中鎖定滑鼠',
  sLockHint: '在遊戲或全螢幕時點一下畫面，滑鼠就不會跑出去。按 Ctrl+Alt+Shift+Z 放開或鎖回。全螢幕時 Esc 會直接傳給遊戲。',
  hkFree: '放開滑鼠',
  hkQuit: '結束串流',
  hkStats: '顯示或隱藏狀態',
  hkFull: '切換全螢幕',
  hkPaste: '把剪貼簿的文字打到主機',
  tip: '小提示',
  tipTools: '點左邊的選單鈕開啟工具列，可以打字、換觸控方式或離開',
  sHint: '顯示快捷鍵提示',
  sHintHint: '在左下角淡淡地顯示怎麼放開滑鼠、怎麼結束串流。',
  sSwap: '手把 A／B、X／Y 對調',
  sLang: '語言',
  sApply: '套用並重新連線',
  sKbpsHint: '超過 6 Mbps 時，部分車機的瀏覽器會卡住。',
  endHost: '主機結束了串流。',
  endError: '串流無法繼續。',
  err_host_unreachable: '閘道連不到主機上的串流服務。請確認 VipleStream-Server 正在執行。',
  err_no_common_codec: '主機與這個瀏覽器沒有共同支援的影片格式。',
  err_connection_failed: '主機啟動了，但串流沒有接通。請再試一次。',
  err_connection_lost: '主機那邊的串流中斷了。請再試一次。',
  err_no_video: '主機沒有送出畫面。請確認主機沒有鎖定、螢幕沒有關閉。',
  err_protected_content: '主機上正在播放受保護的內容，無法擷取。請關掉它再試。',
  err_timeout: '主機太久沒有回應。',
  err_too_many: '同時連上的遙控器太多了。',
  endReplaced: '另一個裝置接手了這個串流。',
  endRevoked: '這個瀏覽器的配對已被取消，請重新配對。',
  endBusyTitle: '主機正在使用中',
  endBusy: '目前由「{owner}」使用。接手會中斷對方的串流。',
  endBusyAnon: '目前有其他裝置在使用。接手會中斷對方的串流。',
  takeover: '接手',
  noDecoder: '這個瀏覽器不支援影片解碼（WebCodecs），無法串流。請改用新版的 Chrome 或 Edge。',
  compatNoDecoder: '這個瀏覽器不能播放串流影片，請更新系統或換一個瀏覽器。',
  compatNote: '這個瀏覽器比較舊，目前使用相容模式：可以看畫面、聽聲音和操作，但延遲較高，也沒有補幀。',
  noAudio: '這個瀏覽器無法播放串流的聲音。',
  codecFail: '{codec} 解碼失敗，改用其他格式重新連線。',
  codecSmall: '解碼失敗，改用 720p 重新連線。',
  decodeFail: '這個瀏覽器解不出畫面，換過格式與較低的解析度也一樣。可以再試一次，或改用新版的 Chrome 或 Edge。',
  blendOff: '補幀已停用，改收完整的張數。',
  blendNo: '已停用',
  blendSlow: '正在看畫面的這台裝置的瀏覽器來不及補幀。',
  blendGl: '這個瀏覽器不能用 WebGL 2。',
  blendData: '主機沒有送出補幀需要的資料。',
  pasteLong: '文字太長，沒有送出。一次最多 {n} 個字、{m} 行。',
  quitMissed: '線路中斷，結束程式的要求沒有送到，它可能還在主機上執行。',
  stVideo: '畫面',
  stRate: '碼率',
  stRtt: '來回時間',
  stPath: '路徑',
  stDecode: '解碼',
  stAudio: '聲音緩衝',
  stDrop: '丟棄',
  pathWs: '經入口（TCP）',
  pathRtc: '直連（UDP）',
  perSec: '張/秒',
  rTitle: '遙控器',
  rPad: '觸控板',
  rKeys: '鍵盤',
  rGame: '手把',
  rLeft: '左鍵',
  rMid: '中鍵',
  rRight: '右鍵',
  rPadHint: '滑動移動游標，點一下左鍵，兩指右鍵或捲動',
  rConnecting: '連線中',
  rOnline: '已連上',
  rNone: '目前沒有進行中的串流。先在另一台裝置開始，再回來這裡。',
  rBack: '回到應用程式',
  rRotate: '把手機橫過來，手把會比較好按',
  rKeysFull: '手機接了鍵盤時，按右上角的全螢幕，Esc、Alt+Tab、Win 才會送到主機。長按 Esc 離開全螢幕。',
};

const EN = {
  appTitle: 'VipleStream',
  pairTitle: 'Pair this browser',
  pairLead: 'On the host, open the PIN page of VipleStream, press “Create pairing code”, and enter the 8 digits here.',
  pairOtp: 'If you set up an authenticator app on the host, you can enter its 6-digit code instead.',
  pairOnce: 'You only do this once. Next time this address opens straight away.',
  pairName: 'Name of this device',
  pairGo: 'Pair',
  pairWorking: 'Pairing',
  pairBad: 'That code is wrong or has expired. Create a new one on the host.',
  pairBadOtp: 'That code is wrong or was already used. Wait for the next one in the app, or use a pairing code from the host.',
  pairLimited: 'Too many attempts. Wait a minute, then try again.',
  pairClear: 'Clear',
  pairBack: 'Delete one digit',
  pairSlots: 'Pairing code',
  netError: 'Can’t reach the host. Check that it is on and that you are online.',
  retry: 'Try again',
  loading: 'Loading',
  apps: 'Choose what to play',
  noApps: 'The host has no applications yet. Add one in its web interface.',
  busyBanner: 'The host is in use by “{owner}”',
  busyBannerAnon: 'The host is in use',
  settings: 'Settings',
  remote: 'Use as remote',
  logout: 'Unpair',
  logoutAsk: 'Unpair this browser? You will need a new pairing code to use it again.',
  cancel: 'Cancel',
  close: 'Close',
  ok: 'OK',
  noticeTitle: 'Use this while parked',
  noticeBody: 'The driver must not operate or watch this screen while the car is moving. Whether it may be used on the move depends on the car and local law.',
  noticeDont: 'Don’t show this again',
  noticeGo: 'Got it, start',
  stLaunching: 'Starting on the host',
  stConnecting: 'Connecting',
  stStreaming: 'Waiting for the first picture',
  reconnecting: 'Connection lost. Reconnecting',
  reconnectTry: 'Attempt {n}',
  retryNow: 'Try now',
  leave: 'Leave',
  leaveTitle: 'Leave the stream?',
  leaveBody: 'The game can keep running on the host so you can pick it up later.',
  leaveKeep: 'Leave, keep it running',
  leaveQuit: 'Leave and quit the app',
  tapSound: 'Tap to turn on sound',
  tapStart: 'Tap to start',
  tbOpen: 'Open toolbar',
  tbClose: 'Hide',
  tbLeave: 'Leave',
  tbKeys: 'Keys',
  tbText: 'Type',
  tbTouch: 'Touch',
  tbPad: 'Trackpad',
  tbMouse: 'Lock mouse',
  tbFull: 'Full screen',
  tbFullExit: 'Exit full screen',
  tbStats: 'Status',
  tbSettings: 'Settings',
  toastPad: 'Trackpad: slide to move, tap to click, two-finger tap for right click, two-finger slide to scroll',
  toastTouch: 'Direct touch: what you tap is what you get',
  textHint: 'Type here, then press Send',
  textSend: 'Send',
  textEnter: 'Press Enter after sending',
  sRes: 'Resolution',
  sScreen: 'Match screen',
  sFps: 'Frames per second',
  sKbps: 'Bitrate limit',
  sAuto: 'Adjust bitrate automatically',
  sAutoHint: 'Chosen from the state of the network; nothing to set. Turn it off to set your own limit.',
  sBlend: 'Frame generation',
  sBlendHint: 'The host sends half of the frames and this device fills in the rest. Clearer on slow networks, about 0.02 s more delay.',
  sTouch: 'Touch input',
  sTouchDirect: 'Direct touch',
  sTouchPad: 'Trackpad',
  sFill: 'Fill the screen',
  sFillHint: 'Stretches the picture instead of leaving black bars.',
  sLock: 'Lock mouse in games',
  sLockHint: 'In a game or in full screen, click the picture to keep the mouse inside it. Ctrl+Alt+Shift+Z releases or locks it. In full screen, Esc goes to the game.',
  hkFree: 'Release mouse',
  hkQuit: 'End stream',
  hkStats: 'Show or hide the status',
  hkFull: 'Toggle full screen',
  hkPaste: 'Type the clipboard text on the host',
  tip: 'Tip',
  tipTools: 'Tap the handle on the left for the toolbar: typing, touch mode and leaving',
  sHint: 'Show shortcut hints',
  sHintHint: 'Faintly shows in the lower left how to release the mouse and end the stream.',
  sSwap: 'Swap gamepad A/B and X/Y',
  sLang: 'Language',
  sApply: 'Apply and reconnect',
  sKbpsHint: 'Above 6 Mbps, some in-car browsers freeze.',
  endHost: 'The host ended the stream.',
  endError: 'The stream can’t continue.',
  err_host_unreachable: 'The gateway can’t reach the streaming service on the host. Check that VipleStream-Server is running.',
  err_no_common_codec: 'The host and this browser have no video format in common.',
  err_connection_failed: 'The host started, but the stream didn’t connect. Try again.',
  err_connection_lost: 'The stream broke off on the host. Try again.',
  err_no_video: 'The host sent no picture. Check that it isn’t locked and its display isn’t off.',
  err_protected_content: 'Protected content is playing on the host and can’t be captured. Close it, then try again.',
  err_timeout: 'The host took too long to respond.',
  err_too_many: 'Too many remotes are connected.',
  endReplaced: 'Another device took over this stream.',
  endRevoked: 'This browser was unpaired. Pair it again to continue.',
  endBusyTitle: 'The host is in use',
  endBusy: '“{owner}” is using it. Taking over will end their stream.',
  endBusyAnon: 'Another device is using it. Taking over will end its stream.',
  takeover: 'Take over',
  noDecoder: 'This browser can’t decode video (WebCodecs is missing), so it can’t stream. Use a current Chrome or Edge.',
  compatNoDecoder: 'This browser can’t play streaming video. Update your system or use another browser.',
  compatNote: 'This browser is older, so you’re in compatibility mode: picture, sound and controls work, but the delay is higher and there is no frame interpolation.',
  noAudio: 'This browser can’t play the stream’s sound.',
  codecFail: 'Decoding {codec} failed. Reconnecting with another format.',
  codecSmall: 'Decoding failed. Reconnecting at 720p.',
  decodeFail: 'This browser can’t decode the picture, even with other formats and a lower resolution. Try again, or use a current Chrome or Edge.',
  blendOff: 'Frame generation is off. Receiving every frame instead.',
  blendNo: 'Off',
  blendSlow: 'The browser on the device you’re watching on is too slow to fill in frames.',
  blendGl: 'WebGL 2 isn’t available in this browser.',
  blendData: 'The host isn’t sending the data it needs.',
  pasteLong: 'That text is too long and wasn’t sent. The limit is {n} characters and {m} lines.',
  quitMissed: 'The connection was down, so the request to quit the app didn’t arrive. It may still be running on the host.',
  stVideo: 'Picture',
  stRate: 'Bitrate',
  stRtt: 'Round trip',
  stPath: 'Path',
  stDecode: 'Decoding',
  stAudio: 'Sound buffer',
  stDrop: 'Dropped',
  pathWs: 'Via entry point (TCP)',
  pathRtc: 'Direct (UDP)',
  perSec: 'fps',
  rTitle: 'Remote',
  rPad: 'Trackpad',
  rKeys: 'Keyboard',
  rGame: 'Gamepad',
  rLeft: 'Left',
  rMid: 'Middle',
  rRight: 'Right',
  rPadHint: 'Slide to move, tap to click, two fingers for right click or scroll',
  rConnecting: 'Connecting',
  rOnline: 'Connected',
  rNone: 'Nothing is streaming right now. Start on the other device, then come back here.',
  rBack: 'Back to apps',
  rRotate: 'Turn the phone sideways for a roomier gamepad',
  rKeysFull: 'Using a keyboard with this phone? Tap full screen at the top right so Esc, Alt+Tab and Win go to the host. Hold Esc to leave full screen.',
};

// 其他語言一種一個檔（lang/<id>.js），用到才載入；名稱寫在這裡，語言選單才不必全部載一遍。
const NAMES = {
  'zh-TW': '繁體中文', 'zh-CN': '简体中文', en: 'English', bg: 'Български', cs: 'Čeština', da: 'Dansk', de: 'Deutsch',
  es: 'Español', fr: 'Français', hu: 'Magyar', it: 'Italiano', ja: '日本語', ko: '한국어', nb: 'Norsk', nl: 'Nederlands',
  pl: 'Polski', pt: 'Português', 'pt-BR': 'Português (Brasil)', ru: 'Русский', sv: 'Svenska', tr: 'Türkçe',
  uk: 'Українська', vi: 'Tiếng Việt',
};
const TABLE = { 'zh-TW': ZH, en: EN };
const KEY = 'viple.lang';

/** 瀏覽器回報的語言 → 我們有的語言；沒有就是 undefined */
function match(tag) {
  const l = String(tag).toLowerCase();
  if (/^zh/.test(l)) return /hans|-(cn|sg)\b/.test(l) ? 'zh-CN' : 'zh-TW';
  if (/^(no|nn)\b/.test(l)) return 'nb';
  const ids = Object.keys(NAMES);
  return ids.find((id) => id.toLowerCase() === l) || ids.find((id) => id === l.split('-')[0]);
}

function detect() {
  try {
    const v = localStorage.getItem(KEY);
    if (NAMES[v]) return v;
  } catch {
    // 讀不到就照瀏覽器語言
  }
  for (const l of navigator.languages || [navigator.language || 'en']) {
    const id = match(l);
    if (id) return id;
  }
  return 'en';
}

async function load(id) {
  try {
    TABLE[id] ??= (await import(`./lang/${id}.js`)).default;
    return true;
  } catch {
    return false; // 載不到（連線斷了）
  }
}

export let lang = detect();
if (!(await load(lang))) lang = 'en';
document.documentElement.lang = lang;

export const LANGS = Object.entries(NAMES).map(([id, name]) => ({ id, name }));

export function t(key, vars) {
  let s = TABLE[lang][key] ?? EN[key] ?? key;
  if (vars) for (const [k, v] of Object.entries(vars)) s = s.replace(`{${k}}`, () => String(v));
  return s;
}

/** 閘道的錯誤代碼 → 說明；不認得的原樣傳回 */
export const errText = (code) => (EN['err_' + code] ? t('err_' + code) : code || '');

/** @returns {Promise<boolean>} 有沒有換成 */
export async function setLang(id) {
  if (!NAMES[id] || !(await load(id))) return false;
  lang = id;
  document.documentElement.lang = id;
  try {
    localStorage.setItem(KEY, id);
  } catch {
    // 存不了就只在這次有效
  }
  return true;
}
