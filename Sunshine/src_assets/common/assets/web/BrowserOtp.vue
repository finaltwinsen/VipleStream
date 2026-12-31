<script setup>
// §BROWSER：「瀏覽器串流」卡片裡的驗證器 App 設定（docs/specs/browser_streaming.md 第 3 節）。
// 密鑰只在設定的那一刻從 server 拿到一次，QR code 在這個頁面自己畫，不送到任何地方。
import { computed, ref } from 'vue'
import { ShieldCheck } from 'lucide-vue-next'
import { apiFetch } from './fetch_utils'
import { qrMatrix } from './qr'

// off｜on｜locked。父元件每幾秒從 server 更新；自己做了動作就用那個回應的，不等下一輪
const state = defineModel('state', { type: String, default: 'off' })

const setup = ref(null)  // { secret, uri }：等使用者用 App 的碼確認
const code = ref('')
const busy = ref(false)
const error = ref('')  // 字串代號

const secretText = computed(() => setup.value.secret.match(/.{1,4}/g).join(' '))
const digits = computed(() => code.value.replace(/\D/g, ''))
const qr = computed(() => {
  const rows = qrMatrix(setup.value.uri)
  const path = rows.map((row, y) => row.map((dark, x) => dark ? `M${x} ${y}h1v1h-1z` : '').join('')).join('')
  return { path, box: `-4 -4 ${rows.length + 8} ${rows.length + 8}` }
})

async function post(action, body = {}) {
  busy.value = true
  error.value = ''
  try {
    const r = await apiFetch(`./api/browser/otp/${action}`, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    })
    const result = await r.json()
    state.value = result.otp ?? state.value
    if (result.status === true) {
      return result
    }
    error.value = { wrong_code: 'browser.otp_wrong', expired: 'browser.otp_expired' }[result.error] ?? 'browser.failed'
  } catch {
    error.value = 'browser.failed'
  } finally {
    busy.value = false
  }
  return null
}

async function begin() {
  code.value = ''
  const r = await post('setup')
  setup.value = r ? { secret: r.secret, uri: r.uri } : null
}

function renew(question) {
  if (window.confirm(question)) {
    begin()
  }
}

async function confirmCode() {
  if (digits.value.length !== 6) {
    return
  }
  const done = await post('confirm', { code: digits.value })
  code.value = ''
  if (done || error.value === 'browser.otp_expired') {
    setup.value = null
  }
}

async function cancelSetup() {
  if (await post('cancel')) {
    setup.value = null
  }
}

async function disable() {
  if (await post('disable')) {
    setup.value = null
  }
}
</script>

<template>
  <div class="mb-3" id="browser-otp">
    <h3 class="h6">
      <shield-check :size="18" class="icon"></shield-check>
      {{ $t('browser.otp_title') }}
    </h3>
    <p class="mb-2">{{ $t('browser.otp_intro') }}</p>
    <div class="alert alert-danger mb-2" role="alert" v-if="error">{{ $t(error) }}</div>

    <template v-if="setup">
      <p class="mb-2">{{ $t('browser.otp_scan') }}</p>
      <svg class="d-block mb-2" width="220" height="220" :viewBox="qr.box" shape-rendering="crispEdges" role="img" aria-label="QR code">
        <rect x="-4" y="-4" width="100%" height="100%" fill="#fff"></rect>
        <path :d="qr.path" fill="#000"></path>
      </svg>
      <div class="mb-3">{{ $t('browser.otp_key') }}: <code class="user-select-all">{{ secretText }}</code></div>
      <form class="d-flex flex-wrap gap-2 align-items-end" @submit.prevent="confirmCode">
        <div>
          <label class="form-label" for="browser-otp-code">{{ $t('browser.otp_code') }}</label>
          <input class="form-control font-monospace" type="text" id="browser-otp-code" v-model="code"
                 inputmode="numeric" autocomplete="one-time-code" maxlength="7" />
        </div>
        <button type="submit" class="btn btn-primary" :disabled="busy || digits.length !== 6">{{ $t('browser.otp_confirm') }}</button>
        <button type="button" class="btn btn-outline-secondary" :disabled="busy" @click="cancelSetup">{{ $t('_common.cancel') }}</button>
      </form>
    </template>

    <button type="button" class="btn btn-outline-primary" v-else-if="state === 'off'" :disabled="busy" @click="begin">
      {{ $t('browser.otp_setup') }}
    </button>

    <template v-else>
      <p class="mb-2" :class="state === 'locked' ? 'text-danger' : 'text-success'" id="browser-otp-state">
        {{ $t(state === 'locked' ? 'browser.otp_locked' : 'browser.otp_on') }}
      </p>
      <div class="d-flex flex-wrap gap-2">
        <button type="button" class="btn btn-primary btn-sm" v-if="state === 'locked'" :disabled="busy" @click="post('reopen')">
          {{ $t('browser.otp_reopen') }}
        </button>
        <button type="button" class="btn btn-outline-secondary btn-sm" :disabled="busy" @click="renew($t('browser.otp_renew_ask'))">
          {{ $t('browser.otp_renew') }}
        </button>
        <button type="button" class="btn btn-outline-danger btn-sm" :disabled="busy" @click="disable">{{ $t('browser.otp_disable') }}</button>
      </div>
    </template>
  </div>
</template>
