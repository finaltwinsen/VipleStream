// 語言選單：開啟的鈕上寫目前的語言，點了列出全部，各用自己的文字。

import { LANGS, lang, setLang, t } from './i18n.js';
import { dialog, h, icon, toast } from './ui.js';

/** @param {() => void} onChange 真的換了才呼叫 */
export function languageButton(onChange) {
  const name = h('span', null, LANGS.find((l) => l.id === lang).name);
  return h('button.btn.ghost', {
    type: 'button', 'aria-label': `${t('sLang')}: ${name.textContent}`,
    onclick: async () => {
      if (!(await pick())) return;
      name.textContent = LANGS.find((l) => l.id === lang).name;
      onChange();
    },
  }, icon('globe'), name);
}

async function pick() {
  const box = h('div.langs', { role: 'radiogroup', 'aria-label': t('sLang') });
  const closed = dialog({ title: t('sLang'), body: box, actions: [{ label: t('close'), value: null }], wide: true });
  const chosen = new Promise((resolve) => {
    for (const l of LANGS) {
      box.append(h('button', {
        type: 'button', role: 'radio', lang: l.id, 'aria-checked': String(l.id === lang),
        onclick: () => resolve(l.id),
      }, l.name));
    }
  });
  box.querySelector('[aria-checked="true"]').scrollIntoView({ block: 'nearest' });
  const id = await Promise.race([closed, chosen]);
  if (!id) return false;
  box.closest('dialog').dispatchEvent(new Event('cancel', { cancelable: true }));
  if (id === lang) return false;
  if (await setLang(id)) return true;
  toast(t('netError'));
  return false;
}
