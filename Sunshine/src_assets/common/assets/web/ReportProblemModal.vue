<template>
  <div v-if="isOpen">
    <div class="modal-backdrop fade show"></div>
    <div
      class="modal fade show d-block"
      tabindex="-1"
      role="dialog"
      aria-modal="true"
      aria-labelledby="vipleReportModalLabel"
      @click.self="close"
    >
      <div class="modal-dialog modal-lg modal-dialog-scrollable">
        <div class="modal-content">
          <div class="modal-header">
            <h5 class="modal-title" id="vipleReportModalLabel">
              <Bug :size="18" class="icon me-1"></Bug>
              {{ $t('report_problem.title') }}
            </h5>
            <button type="button" class="btn-close" :disabled="uploading" @click="close" :aria-label="$t('_common.close')"></button>
          </div>
          <div class="modal-body">
            <div class="mb-3">
              <label for="vipleReportTitle" class="form-label">{{ $t('report_problem.summary_label') }}</label>
              <input
                id="vipleReportTitle"
                type="text"
                class="form-control"
                v-model="userTitle"
                :disabled="uploading"
                :placeholder="$t('report_problem.summary_placeholder')"
              />
            </div>
            <div class="mb-3">
              <label for="vipleReportDesc" class="form-label">{{ $t('report_problem.desc_label') }}</label>
              <textarea
                id="vipleReportDesc"
                class="form-control"
                rows="3"
                v-model="userDescription"
                :disabled="uploading"
                :placeholder="$t('report_problem.desc_placeholder')"
              ></textarea>
            </div>
            <p class="form-text mb-2">{{ $t('report_problem.privacy_note') }}</p>
            <pre class="p-2 rounded border small mb-3" style="max-height: 180px; overflow: auto; white-space: pre-wrap;">{{ previewBody }}</pre>
            <div class="form-check mb-2">
              <input
                id="vipleReportAttachLog"
                class="form-check-input"
                type="checkbox"
                v-model="attachLog"
                :disabled="uploading || !info.logdrop_configured"
              />
              <label class="form-check-label" for="vipleReportAttachLog">
                {{ $t('report_problem.attach_log') }}
              </label>
            </div>
            <div v-if="statusMessage" :class="['alert', 'mt-2', 'mb-0', uploadFailed ? 'alert-warning' : 'alert-info']">
              {{ statusMessage }}
            </div>
          </div>
          <div class="modal-footer">
            <button type="button" class="btn btn-outline-secondary" :disabled="uploading" @click="copyUrl">
              {{ copied ? $t('report_problem.copied') : $t('report_problem.copy_url') }}
            </button>
            <button type="button" class="btn btn-secondary" :disabled="uploading" @click="close">
              {{ $t('_common.close') }}
            </button>
            <button type="button" class="btn btn-primary" :disabled="uploading" @click="submitReport">
              <span v-if="uploading" class="spinner-border spinner-border-sm me-1" role="status" aria-hidden="true"></span>
              {{ uploading ? $t('report_problem.uploading') : (attachLog && !uploadAttempted ? $t('report_problem.upload_and_open') : $t('report_problem.open_github')) }}
            </button>
          </div>
        </div>
      </div>
    </div>
  </div>
</template>

<script>
import { Bug } from 'lucide-vue-next'
import { apiFetch } from './fetch_utils'

const ISSUE_BASE_URL = 'https://github.com/finaltwinsen/VipleStream/issues/new'
const BROWSER_MAX_URL_LENGTH = 2000
// §VIPLE-REPORT-ABUSE：改用 Issue Form 預填；欄位 id 必須與 bug_report.yml 一致。
const ISSUE_TEMPLATE = 'bug_report.yml'
const ISSUE_LABELS = 'bug,from-app'
const OPEN_COOLDOWN_SECONDS = 60
const UPLOAD_COOLDOWN_SECONDS = 600
const UPLOAD_DAILY_LIMIT = 5
const THROTTLE_PREFIX = 'viple_report_'

export function sanitizeReportText(input) {
  if (!input) return ''
  let s = String(input)
  // 遮罩 IPv4（保留 127.x / 0.0.0.0）、MAC、IPv6、Email、含帳號路徑、UUID 與敏感欄位
  s = s.replace(/\b(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b/g, '<mac>')
  // §REVIEW-1213 U059#2：IPv6 要涵蓋 ::（fe80::1、::1、2001:db8::）、尾端 IPv4（::ffff:10.1.2.3）與 %zone。
  // 沒有 :: 的完整寫法必須 8 段，避免吃到 12:34:56 這類時間。fe80:: 後面常是由 MAC 推出的介面識別元。
  s = s.replace(/(?<![\w:.])(?:[0-9A-Fa-f]{0,4}:){2,7}(?:\d{1,3}(?:\.\d{1,3}){3}|[0-9A-Fa-f]{0,4})(?:%[\w.-]+)?(?![\w:])/g, (m) => {
    const core = m.split('%')[0]
    const hasIpv4 = /\d\.\d/.test(core)
    const groups = core.split(':')
    if (core.includes('::')) {
      if (core.indexOf('::') !== core.lastIndexOf('::')) return m
      return /[0-9A-Fa-f]/.test(core) || core === '::' ? '<ipv6>' : m
    }
    return groups.length === (hasIpv4 ? 7 : 8) && groups.every((g, i) => g.length > 0 || (hasIpv4 && i === groups.length - 1)) ? '<ipv6>' : m
  })
  // §REVIEW-1213 U059#2：前後還接著「.數字」的是五段以上的版本號，不當 IP
  s = s.replace(/(?<!\d)(?<!\d\.)(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})(?!\d)(?!\.\d)/g, (m, a, b, c, d) => {
    const o = [Number(a), Number(b), Number(c), Number(d)]
    if (o.some((x) => x > 255)) return m
    if (o[0] === 127 || (o[0] === 0 && o[1] === 0 && o[2] === 0 && o[3] === 0)) return m
    if (o[0] === 10 || (o[0] === 172 && o[1] >= 16 && o[1] <= 31) || (o[0] === 192 && o[1] === 168) || (o[0] === 100 && o[1] >= 64 && o[1] <= 127) || (o[0] === 169 && o[1] === 254)) {
      return `${a}.${b}.x.x`
    }
    return '<ip>'
  })
  s = s.replace(/[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}/g, '<email>')
  // §REVIEW-1213 U059#2：路徑可以有空白（C:\Users\John Doe\...），Windows 也認 /；結束在引號、<>|、括號或換行。
  // Unix 的前綴不只認行首／空白，也認 = : ( , 與引號之後（path=/home/alice、(/home/alice)）。
  s = s.replace(/[A-Za-z]:[\\/]Users[\\/][^\r\n"'<>|()]*/gi, '<path>')
  s = s.replace(/(^|[\s=:(,"'])(?:\/home\/|\/Users\/)[^\r\n"'<>|()]*/g, '$1<path>')
  s = s.replace(/\b[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}\b/g, '<uuid>')
  s = s.replace(/\b(?:uniqueid|cert|steam_?id|serial)\s*[:=]\s*\S+/gi, '<redacted>')
  s = s.replace(/\b(?:ghp|gho|ghu|ghs|ghr|github_pat)_[A-Za-z0-9_]{10,}\b/g, '<token>')
  return s
}

function clipUtf16Safe(value, maxChars) {
  if (value.length <= maxChars) return value
  let end = Math.max(0, maxChars)
  if (end > 0) {
    const code = value.charCodeAt(end - 1)
    if (code >= 0xD800 && code <= 0xDBFF) {
      end -= 1
    }
  }
  return value.slice(0, end)
}

function buildRawIssueUrl(title, fields) {
  let url = `${ISSUE_BASE_URL}?template=${encodeURIComponent(ISSUE_TEMPLATE)}&labels=${encodeURIComponent(ISSUE_LABELS)}`
  if (title) url += `&title=${encodeURIComponent(title)}`
  const order = ['platform', 'versions', 'environment', 'logdrop_code', 'description', 'steps']
  for (const key of order) {
    const value = fields[key]
    if (value) url += `&${key}=${encodeURIComponent(value)}`
  }
  return url
}

export function encodeGithubIssueUrl(title, fields, maxLen = BROWSER_MAX_URL_LENGTH) {
  let t = (title || '').trim()
  let f = { ...(fields || {}) }
  let url = buildRawIssueUrl(t, f)
  if (url.length <= maxLen) return url
  if (t.length > 80) {
    t = `${clipUtf16Safe(t, 77)}...`
    url = buildRawIssueUrl(t, f)
    if (url.length <= maxLen) return url
  }
  const suffix = '\n...(truncated)'
  for (const key of ['description', 'environment', 'steps']) {
    const original = f[key]
    if (!original) continue
    let lo = 0
    let hi = original.length
    let best = null
    while (lo <= hi) {
      const mid = (lo + hi) >> 1
      const candidate = { ...f }
      if (mid === 0) delete candidate[key]
      else candidate[key] = `${clipUtf16Safe(original, mid)}${suffix}`
      if (buildRawIssueUrl(t, candidate).length <= maxLen) {
        best = candidate
        lo = mid + 1
      } else {
        hi = mid - 1
      }
    }
    if (best) f = best
    else delete f[key]
    if (buildRawIssueUrl(t, f).length <= maxLen) return buildRawIssueUrl(t, f)
  }
  delete f.environment
  url = buildRawIssueUrl(t, f)
  if (url.length <= maxLen) return url
  return buildRawIssueUrl('', {})
}

export default {
  components: { Bug },
  data() {
    return {
      isOpen: false,
      userTitle: '',
      userDescription: '',
      attachLog: false,
      uploading: false,
      uploadAttempted: false,
      uploadCode: '',
      uploadError: '',
      uploadFailed: false,
      statusMessage: '',
      copied: false,
      // §REVIEW-1203 #37：上一次按下時瀏覽器擋了新分頁；再按一次不再扣回報次數
      popupRetry: false,
      info: {
        platform: 'Server Web UI',
        server_version: 'unknown',
        os: 'unknown',
        gpu: 'unknown',
        locale: 'en',
        stream_summary: 'unknown',
        logdrop_configured: true,
      },
    }
  },
  computed: {
    previewTitle() {
      const clean = sanitizeReportText(this.userTitle.trim())
      if (!clean) return '[Bug]: '
      return clean.startsWith('[') ? clean : `[Bug]: ${clean}`
    },
    previewBody() {
      let logLine = 'LogDrop: not attached'
      if (this.uploadCode) {
        logLine = `LogDrop code: ${sanitizeReportText(this.uploadCode)}`
      } else if (this.uploadAttempted) {
        logLine = `LogDrop upload failed (${sanitizeReportText(this.uploadError || 'error')})`
      }
      const desc = sanitizeReportText(this.userDescription.trim()) || '_Please describe what happened and steps to reproduce._'
      return [
        '### Environment',
        `- Platform: Server Web UI (${sanitizeReportText(this.info.platform)})`,
        `- Client / Server: - / ${sanitizeReportText(this.info.server_version)}`,
        `- OS: ${sanitizeReportText(this.info.os)}`,
        `- GPU: ${sanitizeReportText(this.info.gpu)}`,
        `- Stream: ${sanitizeReportText(this.info.stream_summary)}`,
        `- Locale: ${sanitizeReportText(this.info.locale)}`,
        `- ${logLine}`,
        '',
        '### Description',
        desc,
      ].join('\n')
    },
    issueFields() {
      const rawPlatform = String(this.info.platform || '').toLowerCase()
      let platform = 'Server Web UI'
      if (rawPlatform.includes('win')) platform = 'Server (Windows)'
      else if (rawPlatform.includes('linux')) platform = 'Server (Linux)'
      let logdropCode = ''
      if (this.uploadCode) logdropCode = sanitizeReportText(this.uploadCode)
      return {
        platform,
        versions: `client - / server ${sanitizeReportText(this.info.server_version)}`,
        environment: `OS: ${sanitizeReportText(this.info.os)}\nGPU: ${sanitizeReportText(this.info.gpu)}`
          + `\nStream: ${sanitizeReportText(this.info.stream_summary)}\nLocale: ${sanitizeReportText(this.info.locale)}`,
        logdrop_code: logdropCode,
        description: sanitizeReportText(this.userDescription.trim()),
      }
    },
    issueUrl() {
      return encodeGithubIssueUrl(this.previewTitle, this.issueFields, BROWSER_MAX_URL_LENGTH)
    },
  },
  mounted() {
    this._onKeyDown = (e) => {
      if (e.key === 'Escape' && this.isOpen && !this.uploading) {
        this.close()
      }
    }
    window.addEventListener('keydown', this._onKeyDown)
  },
  beforeUnmount() {
    if (this._onKeyDown) {
      window.removeEventListener('keydown', this._onKeyDown)
    }
  },
  methods: {
    async open() {
      this.userTitle = ''
      this.userDescription = ''
      // 預設絕對不勾選
      this.attachLog = false
      this.uploading = false
      this.uploadAttempted = false
      this.uploadCode = ''
      this.uploadError = ''
      this.uploadFailed = false
      this.statusMessage = ''
      this.copied = false
      this.popupRetry = false
      this.isOpen = true
      console.info('[VIPLE-REPORT] web dialog opened')
      try {
        const res = await fetch('./api/report-info')
        if (res.ok) {
          const data = await res.json()
          if (data && data.status === true) {
            this.info = {
              platform: data.platform || 'unknown',
              server_version: data.server_version || 'unknown',
              os: data.os || 'unknown',
              gpu: data.gpu || 'unknown',
              locale: data.locale || 'en',
              stream_summary: data.stream_summary || 'unknown',
              logdrop_configured: data.logdrop_configured !== false,
            }
            return
          }
        }
      } catch (e) {
      }
      // fallback to /api/config if /api/report-info is unavailable
      try {
        const cfgRes = await fetch('./api/config')
        if (cfgRes.ok) {
          const cfg = await cfgRes.json()
          this.info.platform = cfg.platform || this.info.platform
          this.info.server_version = cfg.version || this.info.server_version
          this.info.locale = cfg.locale || this.info.locale
        }
      } catch (e) {
      }
    },
    close() {
      if (this.uploading) return
      this.isOpen = false
    },
    copyUrl() {
      const url = this.issueUrl
      if (navigator.clipboard && navigator.clipboard.writeText) {
        navigator.clipboard.writeText(url).then(() => {
          this.copied = true
          console.info(`[VIPLE-REPORT] copied url len=${url.length}`)
          setTimeout(() => { this.copied = false }, 2000)
        }).catch(() => {})
      }
    },
    dayKey() {
      const d = new Date()
      return `${d.getFullYear()}-${String(d.getMonth() + 1).padStart(2, '0')}-${String(d.getDate()).padStart(2, '0')}`
    },
    consumeRateLimit(kind) {
      const upload = kind === 'upload'
      const now = Date.now()
      const cooldownMs = (upload ? UPLOAD_COOLDOWN_SECONDS : OPEN_COOLDOWN_SECONDS) * 1000
      const last = Number(localStorage.getItem(`${THROTTLE_PREFIX}${upload ? 'last_upload' : 'last_open'}`) || 0)
      const today = this.dayKey()
      const savedDay = localStorage.getItem(`${THROTTLE_PREFIX}day`) || ''
      const dayCount = savedDay === today
        ? Number(localStorage.getItem(`${THROTTLE_PREFIX}day_count`) || 0) : 0
      let allowed = true
      let reason = ''
      let retrySeconds = 0
      if (last > 0 && now - last < cooldownMs) {
        allowed = false
        reason = 'cooldown'
        retrySeconds = Math.ceil((cooldownMs - (now - last)) / 1000)
      }
      if (upload && allowed && dayCount >= UPLOAD_DAILY_LIMIT) {
        allowed = false
        reason = 'daily'
        const midnight = new Date()
        midnight.setHours(24, 0, 0, 0)
        retrySeconds = Math.max(1, Math.ceil((midnight.getTime() - now) / 1000))
      }
      if (allowed) {
        if (upload) {
          localStorage.setItem(`${THROTTLE_PREFIX}last_upload`, String(now))
          localStorage.setItem(`${THROTTLE_PREFIX}day`, today)
          localStorage.setItem(`${THROTTLE_PREFIX}day_count`, String(dayCount + 1))
        } else {
          localStorage.setItem(`${THROTTLE_PREFIX}last_open`, String(now))
        }
      }
      console.info(`[VIPLE-REPORT] rate kind=${kind} allowed=${allowed ? 1 : 0} reason=${reason} retry=${retrySeconds} dayCount=${dayCount}`)
      return { allowed, reason, retrySeconds, dailyRemaining: Math.max(0, UPLOAD_DAILY_LIMIT - dayCount) }
    },
    async submitReport() {
      if (this.uploading) return
      // §VIPLE-REPORT-ABUSE：描述太短先擋下（issue form 也要求必填）。
      if (this.userDescription.trim().length < 10) {
        this.statusMessage = this.$t('report_problem.desc_too_short')
        this.uploadFailed = true
        console.info('[VIPLE-REPORT] blocked short description')
        return
      }
      const needsUpload = this.attachLog && !this.uploadCode && !this.uploadAttempted
      if (!this.popupRetry || needsUpload) {
        const gate = this.consumeRateLimit(needsUpload ? 'upload' : 'open')
        if (!gate.allowed) {
          this.statusMessage = this.$t('report_problem.rate_limited', { seconds: gate.retrySeconds })
          this.uploadFailed = true
          console.info(`[VIPLE-REPORT] blocked rate limit kind=${needsUpload ? 'upload' : 'open'}`)
          return
        }
      }
      this.popupRetry = false
      // §REVIEW-1203 #37：新分頁要在點擊的同步路徑上先開（上傳可能超過瀏覽器的使用者手勢時限，之後才開會被擋）。
      // 先開 about:blank（不帶 noopener 才拿得到視窗、知道有沒有被擋），上傳完再切斷 opener、導向 GitHub。
      let win = null
      try {
        win = window.open('about:blank', '_blank')
      } catch (e) {
        win = null
      }
      if (this.attachLog && !this.uploadCode && !this.uploadAttempted) {
        this.uploading = true
        this.uploadAttempted = true
        this.uploadFailed = false
        this.uploadError = ''
        this.statusMessage = this.$t('report_problem.uploading')
        console.info('[VIPLE-REPORT] upload requested')
        try {
          const r = await apiFetch('./api/logs/upload', {
            method: 'POST',
            headers: { 'Content-Type': 'application/json' },
            body: JSON.stringify({ note: '' }),
          })
          const text = await r.text()
          let body = null
          try {
            body = text ? JSON.parse(text) : null
          } catch (e) {
            body = null
          }
          if (body && body.status === true && body.code) {
            this.uploadCode = String(body.code)
            this.statusMessage = this.$t('report_problem.upload_ok', { code: this.uploadCode })
            console.info(`[VIPLE-REPORT] upload ok code=${this.uploadCode}`)
          } else {
            this.uploadFailed = true
            this.uploadError = (body && body.error) ? String(body.error) : (r.ok ? 'bad_response' : `http_${r.status}`)
            this.statusMessage = this.$t('report_problem.upload_failed', { error: this.uploadError })
            console.warn(`[VIPLE-REPORT] upload failed error=${this.uploadError}`)
          }
        } catch (e) {
          this.uploadFailed = true
          this.uploadError = 'network'
          this.statusMessage = this.$t('report_problem.upload_failed', { error: 'network' })
          console.warn('[VIPLE-REPORT] upload failed error=network')
        } finally {
          this.uploading = false
        }
      }

      const url = this.issueUrl
      if (!win || win.closed) {
        // 被擋：不要關掉對話框（輸入與上傳代碼都留著），請使用者再按一次（那一次有新的手勢）
        this.popupRetry = true
        this.uploadFailed = true
        this.statusMessage = this.$t('report_problem.popup_blocked')
        console.warn(`[VIPLE-REPORT] popup blocked urlLen=${url.length}`)
        return
      }
      console.info(`[VIPLE-REPORT] open browser urlLen=${url.length}`)
      try {
        win.opener = null
      } catch (e) {
      }
      win.location.href = url
      this.close()
    },
  },
}
</script>
