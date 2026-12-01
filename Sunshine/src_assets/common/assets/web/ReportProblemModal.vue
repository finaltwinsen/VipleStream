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

export function sanitizeReportText(input) {
  if (!input) return ''
  let s = String(input)
  // 遮罩 IPv4（保留 127.x / 0.0.0.0）、MAC、IPv6、Email、含帳號路徑、UUID 與敏感欄位
  s = s.replace(/\b(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b/g, '<mac>')
  s = s.replace(/\b(\d{1,3})\.(\d{1,3})\.(\d{1,3})\.(\d{1,3})\b/g, (m, a, b, c, d) => {
    const o = [Number(a), Number(b), Number(c), Number(d)]
    if (o.some((x) => x > 255)) return m
    if (o[0] === 127 || (o[0] === 0 && o[1] === 0 && o[2] === 0 && o[3] === 0)) return m
    if (o[0] === 10 || (o[0] === 172 && o[1] >= 16 && o[1] <= 31) || (o[0] === 192 && o[1] === 168) || (o[0] === 100 && o[1] >= 64 && o[1] <= 127) || (o[0] === 169 && o[1] === 254)) {
      return `${a}.${b}.x.x`
    }
    return '<ip>'
  })
  s = s.replace(/\b(?:[0-9a-fA-F]{1,4}:){2,7}[0-9a-fA-F]{1,4}\b/g, '<ipv6>')
  s = s.replace(/[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(?:\.[A-Za-z0-9-]+)*\.[A-Za-z]{2,}/g, '<email>')
  s = s.replace(/[A-Za-z]:\\Users\\[^\\\s]+(?:\\[^\s]*)?/gi, '<path>')
  s = s.replace(/(^|\s)(?:\/home\/|\/Users\/)[^/\s]+(?:\/[^\s]*)?/g, '$1<path>')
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

function buildRawIssueUrl(title, body) {
  let url = `${ISSUE_BASE_URL}?labels=bug`
  if (title) url += `&title=${encodeURIComponent(title)}`
  if (body) url += `&body=${encodeURIComponent(body)}`
  return url
}

export function encodeGithubIssueUrl(title, body, maxLen = BROWSER_MAX_URL_LENGTH) {
  let t = (title || '').trim()
  const b = body || ''
  let url = buildRawIssueUrl(t, b)
  if (url.length <= maxLen) return url
  if (t.length > 80) {
    t = `${clipUtf16Safe(t, 77)}...`
    url = buildRawIssueUrl(t, b)
    if (url.length <= maxLen) return url
  }
  const suffix = '\n...(truncated)'
  let lo = 0
  let hi = b.length
  let best = buildRawIssueUrl(t, '')
  while (lo <= hi) {
    const mid = (lo + hi) >> 1
    const candidateBody = mid === 0 ? '' : `${clipUtf16Safe(b, mid)}${suffix}`
    const candidate = buildRawIssueUrl(t, candidateBody)
    if (candidate.length <= maxLen) {
      best = candidate
      lo = mid + 1
    } else {
      hi = mid - 1
    }
  }
  return best.length <= maxLen ? best : buildRawIssueUrl('', '')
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
    issueUrl() {
      return encodeGithubIssueUrl(this.previewTitle, this.previewBody, BROWSER_MAX_URL_LENGTH)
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
    async submitReport() {
      if (this.uploading) return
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
      console.info(`[VIPLE-REPORT] open browser urlLen=${url.length}`)
      window.open(url, '_blank', 'noopener')
      this.close()
    },
  },
}
</script>
