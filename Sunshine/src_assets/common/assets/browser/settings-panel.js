// 設定視窗；清單頁與串流中共用。

import { t } from './i18n.js';
import { languageButton } from './lang-picker.js';
import { KBPS_MAX, KBPS_MIN, SCREEN_FPS, allowBlend, fpsChoices, save, settings } from './settings.js';
import { dialog, h, icon, segmented, toggle } from './ui.js';

const RECONNECT = ['res', 'fps', 'kbps', 'auto', 'blend'];

/**
 * 影響編碼的設定要重新連線才生效，其他的立即生效。
 * @param {{streaming: boolean, onLive?: () => void, onLang?: () => void}} o
 * @returns {Promise<boolean>} 串流中且需要重新連線時為 true
 */
export async function openSettings(o) {
  const before = Object.fromEntries(RECONNECT.map((k) => [k, settings[k]]));
  const draft = { ...before };
  const set = (k) => (v) => {
    draft[k] = v;
    if (!o.streaming) save({ [k]: v });
  };
  const live = (k) => (v) => {
    save({ [k]: v });
    o.onLive?.();
  };

  const out = h('output.val');
  const warn = h('small.warn', null, t('sKbpsHint'));
  const range = h('input', {
    type: 'range', min: String(KBPS_MIN), max: String(KBPS_MAX), step: '500', 'aria-label': t('sKbps'),
    oninput: () => showKbps(Number(range.value)),
  });
  range.value = String(draft.kbps);
  const showKbps = (v) => {
    out.textContent = `${v / 1000} Mbps`;
    warn.classList.toggle('on', v > 6000);
    set('kbps')(v);
  };
  const bump = (d) => () => {
    range.value = String(Number(range.value) + d);
    showKbps(Number(range.value));
  };
  showKbps(draft.kbps);

  const rateRow = h('div.row', { hidden: draft.auto }, h('div.label', null, h('b', null, t('sKbps')), out), h('div.slider', null,
    h('button.step', { type: 'button', 'aria-label': '−', onclick: bump(-500) }, icon('minus')),
    range,
    h('button.step', { type: 'button', 'aria-label': '+', onclick: bump(500) }, icon('plus'))));
  warn.hidden = draft.auto;
  const onAuto = (v) => {
    set('auto')(v);
    rateRow.hidden = warn.hidden = v;
  };

  const row = (label, ctl, extra) => h('div.row', null, h('div.label', null, h('b', null, label), extra), ctl);
  let relang = false;
  let reblend = false;
  const body = h('div.form', null,
    h('div.col', null,
      row(t('sRes'), segmented([
        { value: '720', label: '720p' }, { value: '900', label: '900p' }, { value: '1080', label: '1080p' },
        { value: '2160', label: '4K' }, { value: 'screen', label: t('sScreen') },
      ], draft.res, set('res'), t('sRes'))),
      row(t('sFps'), segmented(fpsChoices().map((value) => ({ value, label: value === SCREEN_FPS ? t('sScreen') : String(value) })), draft.fps, set('fps'), t('sFps'))),
      toggle(t('sBlend'), t('sBlendHint'), draft.blend, (v) => {
        // 之前因為補不動而停用的，重新打開就是要再試一次；值沒有變也要重新連線
        if (v) {
          allowBlend();
          reblend = true;
        }
        set('blend')(v);
      }),
      toggle(t('sAuto'), t('sAutoHint'), draft.auto, onAuto),
      rateRow,
      warn),
    h('div.col', null,
      row(t('sTouch'), segmented([
        { value: 'direct', label: t('sTouchDirect') }, { value: 'pad', label: t('sTouchPad') },
      ], settings.touch, live('touch'), t('sTouch'))),
      toggle(t('sFill'), t('sFillHint'), settings.fill, live('fill')),
      matchMedia('(any-pointer: fine)').matches ? toggle(t('sLock'), t('sLockHint'), settings.lock, live('lock')) : null,
      matchMedia('(any-pointer: fine)').matches ? toggle(t('sHint'), t('sHintHint'), settings.hint, live('hint')) : null,
      toggle(t('sSwap'), null, settings.padSwap, live('padSwap')),
      toggle(t('sDesktopMode'), t('sDesktopModeHint'), settings.desktopMode, live('desktopMode')),
      row(t('sLang'), languageButton(() => {
        relang = true;
      }))));

  const actions = o.streaming
    ? [{ label: t('close'), value: null }, { label: t('sApply'), value: 'apply', kind: 'primary' }]
    : [{ label: t('close'), value: null, kind: 'primary' }];
  const r = await dialog({ title: t('settings'), body, actions, wide: true });
  if (relang) o.onLang?.();
  if (!o.streaming || r !== 'apply') return false;
  save(draft);
  return (reblend && draft.blend) || RECONNECT.some((k) => draft[k] !== before[k]);
}
