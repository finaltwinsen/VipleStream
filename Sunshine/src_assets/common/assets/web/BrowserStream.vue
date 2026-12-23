<script setup>
// §BROWSER：PIN 頁的「瀏覽器串流」卡片（docs/specs/browser_streaming.md 第 3 節）。
// 開關、配對碼與撤銷都立刻生效，不必按設定頁的儲存與套用。
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import { Globe, KeyRound, Trash2 } from 'lucide-vue-next'
import BrowserOtp from './BrowserOtp.vue'
import { apiFetch } from './fetch_utils'

const info = ref(null)       // GET ./api/browser 的內容；null＝還沒拿到，或這個 server 沒有這項功能
const busy = ref(false)
const failed = ref(false)
const code = ref(null)       // { text, until }：until 用這台電腦的單調時鐘，不受兩邊時間不同影響
const now = ref(performance.now())
let pollTimer = null
let tickTimer = null
let pending = false

const secondsLeft = computed(() => code.value ? Math.max(0, Math.ceil((code.value.until - now.value) / 1000)) : 0)
const codeText = computed(() => code.value ? `${code.value.text.slice(0, 4)} ${code.value.text.slice(4)}` : '')
const timeLeft = computed(() => `${Math.floor(secondsLeft.value / 60)}:${String(secondsLeft.value % 60).padStart(2, '0')}`)

// 在主機自己的瀏覽器開這一頁時，網址列是 localhost，拿給別的裝置沒有用
const address = computed(() => {
  if (!info.value) {
    return null
  }
  const host = window.location.hostname
  return ['localhost', '127.0.0.1', '[::1]'].includes(host) ? null : `https://${host}:${info.value.port}/`
})

const stateKey = computed(() => {
  const known = ['starting', 'running', 'restarting', 'config_error', 'missing', 'bind_address', 'unsupported']
  return known.includes(info.value?.state) ? `browser.state_${info.value.state}` : 'browser.state_starting'
})
const stateClass = computed(() => ({
  running: 'text-success',
  starting: 'text-muted',
}[info.value?.state] ?? 'text-danger'))

async function refresh() {
  if (pending || document.hidden) {
    return
  }
  pending = true
  try {
    const r = await fetch('./api/browser')
    const body = r.ok ? await r.json() : null
    const next = body?.status ? body : null
    const known = new Set(info.value?.devices.map((d) => d.id))
    if (code.value && next?.devices.some((d) => !known.has(d.id))) {
      code.value = null  // 多了一個瀏覽器＝這組配對碼用掉了
    }
    info.value = next
  } catch {
    // server 正在重啟：留著上一次的內容，下一輪再問
  } finally {
    pending = false
  }
}

async function post(path, body) {
  busy.value = true
  failed.value = false
  try {
    const r = await apiFetch(path, {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
    })
    const result = await r.json()
    failed.value = result.status !== true
    return failed.value ? null : result
  } catch {
    failed.value = true
    return null
  } finally {
    busy.value = false
  }
}

async function toggle(event) {
  const enabled = event.target.checked
  code.value = null
  if (!await post('./api/browser/enable', { enabled })) {
    event.target.checked = !enabled
  }
  await refresh()
}

async function createCode() {
  const r = await post('./api/browser/code', {})
  now.value = performance.now()
  code.value = r ? { text: r.code, until: now.value + r.ttl * 1000 } : null
}

async function revoke(device) {
  await post('./api/browser/revoke', { id: device.id })
  await refresh()
}

function when(seconds) {
  return seconds > 0 ? new Date(seconds * 1000).toLocaleString() : '—'
}

onMounted(() => {
  refresh()
  pollTimer = setInterval(refresh, 5000)
  tickTimer = setInterval(() => {
    now.value = performance.now()
    if (code.value && secondsLeft.value === 0) {
      code.value = null
    }
  }, 1000)
})
onBeforeUnmount(() => {
  clearInterval(pollTimer)
  clearInterval(tickTimer)
})
</script>

<template>
  <div class="card p-4 my-4" id="browser-stream" v-if="info">
    <div class="d-flex justify-content-between align-items-center">
      <h2 class="h4 mb-0">
        <globe :size="20" class="icon"></globe>
        {{ $t('browser.title') }}
      </h2>
      <div class="form-check form-switch mb-0">
        <input class="form-check-input" type="checkbox" role="switch" id="browser-stream-enabled"
               :aria-label="$t('browser.title')"
               :checked="info.enabled" :disabled="busy || info.state === 'unsupported'" @change="toggle" />
      </div>
    </div>
    <p class="mt-3 mb-2">{{ $t('browser.intro') }}</p>
    <div class="alert alert-danger mb-2" role="alert" v-if="failed">{{ $t('browser.failed') }}</div>

    <template v-if="info.enabled || info.state === 'unsupported'">
      <p class="mb-2" :class="stateClass" id="browser-stream-state">{{ $t(stateKey) }}</p>
      <div class="mb-3" v-if="info.enabled">
        <div v-if="info.public_url"><a :href="info.public_url" target="_blank" rel="noopener noreferrer">{{ info.public_url }}</a></div>
        <div v-if="address"><a :href="address" target="_blank" rel="noopener noreferrer">{{ address }}</a></div>
        <div v-else>{{ $t('browser.address_local', { port: info.port }) }}</div>
        <div class="form-text">{{ $t('browser.cert_note') }}</div>
        <div class="form-text text-danger" v-if="info.public_url_invalid">{{ $t('browser.public_url_invalid') }}</div>
      </div>
    </template>

    <template v-if="info.enabled">
      <div class="mb-3">
        <button type="button" class="btn btn-primary" :disabled="busy" @click="createCode">
          <key-round :size="18" class="icon"></key-round>
          {{ $t('browser.create_code') }}
        </button>
        <div class="mt-3" v-if="code" aria-live="polite">
          <div class="display-5 font-monospace" id="browser-stream-code">{{ codeText }}</div>
          <div class="form-text">{{ $t('browser.code_note', { time: timeLeft }) }}</div>
        </div>
      </div>
      <browser-otp v-model:state="info.otp"></browser-otp>
    </template>

    <template v-if="info.enabled || info.devices.length > 0">
      <h3 class="h6">{{ $t('browser.devices') }}</h3>
      <p class="text-muted mb-0" v-if="info.devices.length === 0">{{ $t('browser.no_devices') }}</p>
      <ul class="list-group" v-else>
        <li class="list-group-item d-flex justify-content-between align-items-center" v-for="device in info.devices" :key="device.id">
          <div>
            <div>{{ device.name || $t('browser.unnamed') }}</div>
            <div class="form-text mt-0">{{ $t('browser.last_seen', { time: when(device.last_seen) }) }}</div>
          </div>
          <button type="button" class="btn btn-outline-danger btn-sm" :disabled="busy" @click="revoke(device)">
            <trash2 :size="16" class="icon"></trash2>
            {{ $t('browser.revoke') }}
          </button>
        </li>
      </ul>
    </template>
  </div>
</template>
