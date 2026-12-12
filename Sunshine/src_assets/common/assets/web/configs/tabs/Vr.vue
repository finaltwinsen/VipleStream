<script setup>
import { ref } from 'vue'
import { apiFetch } from '../../fetch_utils.js'

const props = defineProps({
  platform: String,
  config: Object
})
const config = ref(props.config)

// §VR-DUALGPU：一卡一眼的狀態（顯示卡、條件、白名單、失敗紀錄）
const dualGpu = ref(null)
const clearing = ref(false)
function loadDualGpu() {
  fetch('./api/vr-dualgpu')
    .then((r) => r.json())
    .then((r) => { if (r && r.status) dualGpu.value = r })
    .catch(() => { dualGpu.value = null })
}
loadDualGpu()

// §VR-DUALGPU B5：清除失敗紀錄（appid＝0 全部），下一場重新照條件判斷
function clearFailure(appid) {
  clearing.value = true
  apiFetch('./api/vr-dualgpu/clear', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ appid: appid })
  })
    .then((r) => r.json())
    .finally(() => {
      clearing.value = false
      loadDualGpu()
    })
}

function failureTime(t) {
  return t ? new Date(t * 1000).toLocaleString() : ''
}
</script>

<template>
  <div id="vr" class="config-page" :data-platform="platform">
    <!-- 單行：sunshine.conf 一行一個設定，參數裡的換行會把後面吃掉 -->
    <div class="mb-3">
      <label for="vr_shortcuts" class="form-label">{{ $t('config.vr_shortcuts') }}</label>
      <input type="text" class="form-control" id="vr_shortcuts" placeholder="593600,vr -pixarkvr"
             v-model="config.vr_shortcuts" />
      <div class="form-text">{{ $t('config.vr_shortcuts_desc') }}</div>
    </div>
    <!-- 同樣單行：項目用 ;; 分隔，不要在欄位裡換行 -->
    <div class="mb-3">
      <label for="vr_launch_hooks" class="form-label">{{ $t('config.vr_launch_hooks') }}</label>
      <input type="text" class="form-control" id="vr_launch_hooks"
             placeholder="1623730|exe:Palworld-Win64-Shipping.exe+8|schtasks /run /tn MyUevrInject"
             v-model="config.vr_launch_hooks" />
      <div class="form-text">{{ $t('config.vr_launch_hooks_desc') }}</div>
    </div>
    <!-- §VR-RSCALE-AUTO：依量到的幀時間自動調整每款遊戲的建議算圖比例 -->
    <div class="mb-3">
      <label for="vr_render_scale_auto" class="form-label">{{ $t('config.vr_render_scale_auto') }}</label>
      <select id="vr_render_scale_auto" class="form-select" v-model="config.vr_render_scale_auto">
        <option value="enabled">{{ $t('config.vr_render_scale_auto_enabled') }}</option>
        <option value="disabled">{{ $t('config.vr_render_scale_auto_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_render_scale_auto_desc') }}</div>
    </div>
    <div class="mb-3">
      <label for="vr_render_scale_pct" class="form-label">{{ $t('config.vr_render_scale_pct') }}</label>
      <input type="number" min="50" max="250" step="5" class="form-control" id="vr_render_scale_pct"
             v-model="config.vr_render_scale_pct" />
      <div class="form-text">{{ $t('config.vr_render_scale_pct_desc') }}</div>
    </div>
    <!-- §VR-FRUC-SRV：VR 的主機協力向量（client 要求時才做事） -->
    <div class="mb-3">
      <label for="vr_fruc_srv" class="form-label">{{ $t('config.vr_fruc_srv') }}</label>
      <select id="vr_fruc_srv" class="form-select" v-model="config.vr_fruc_srv">
        <option value="enabled">{{ $t('config.vr_fruc_srv_enabled') }}</option>
        <option value="disabled">{{ $t('config.vr_fruc_srv_disabled') }}</option>
        <option value="force_image">{{ $t('config.vr_fruc_srv_force_image') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_fruc_srv_desc') }}</div>
    </div>
    <!-- §VR-WIN-RUNTIME（Windows）：是否改走 VipleStream OpenXR runtime＋CUDA 編碼（不經 SteamVR） -->
    <div class="mb-3" v-if="platform === 'windows'">
      <label for="vr_windows_runtime_path" class="form-label">{{ $t('config.vr_windows_runtime_path') }}</label>
      <select id="vr_windows_runtime_path" class="form-select" v-model="config.vr_windows_runtime_path">
        <option value="auto">{{ $t('config.vr_windows_runtime_path_auto') }}</option>
        <option value="enabled">{{ $t('config.vr_windows_runtime_path_enabled') }}</option>
        <option value="disabled">{{ $t('config.vr_windows_runtime_path_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_windows_runtime_path_desc') }}</div>
    </div>
    <!-- §VR-DUALGPU：一卡一眼（Linux／Windows 雙 NVIDIA） -->
    <div class="mb-3" v-if="dualGpu && dualGpu.platform_supported">
      <label for="vr_dual_gpu" class="form-label">{{ $t('config.vr_dual_gpu') }}</label>
      <select id="vr_dual_gpu" class="form-select" v-model="config.vr_dual_gpu">
        <option value="auto">{{ $t('config.vr_dual_gpu_auto') }}</option>
        <option value="disabled">{{ $t('config.vr_dual_gpu_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_dual_gpu_desc') }}</div>
      <div class="form-text">
        <span v-if="dualGpu.gpus_ok">{{ $t('config.vr_dual_gpu_ready', { reason: dualGpu.reason }) }}</span>
        <span v-else>{{ $t('config.vr_dual_gpu_not_ready', { reason: dualGpu.reason }) }}</span>
      </div>
      <div class="form-text" v-if="dualGpu.gpus && dualGpu.gpus.length">
        {{ $t('config.vr_dual_gpu_pcie_links') }}
        <ul class="mb-0">
          <li v-for="(gpu, idx) in dualGpu.gpus" :key="idx">
            {{ gpu.name }} —
            <template v-if="gpu.pcie_narrowest_gen > 0 && gpu.pcie_narrowest_width > 0">
              {{ $t('config.vr_dual_gpu_pcie_detail', {
                cur_gen: gpu.pcie_cur_gen,
                cur_width: gpu.pcie_cur_width,
                max_gen: gpu.pcie_max_gen,
                max_width: gpu.pcie_max_width,
                narrow_gen: gpu.pcie_narrowest_gen,
                narrow_width: gpu.pcie_narrowest_width,
                bw: Number(gpu.pcie_bw_gbps || 0).toFixed(2),
                chipset: $t('config.vr_dual_gpu_pcie_chipset_' + (gpu.pcie_chipset || 'unknown'))
              }) }}
              —
              <span :class="gpu.pcie_ok ? 'text-success' : 'text-danger'">
                {{ gpu.pcie_ok ? $t('config.vr_dual_gpu_pcie_ok') : $t('config.vr_dual_gpu_pcie_narrow', { min_bw: Number(dualGpu.pcie_min_bw_gbps || 5).toFixed(1) }) }}
              </span>
            </template>
            <template v-else>
              {{ $t('config.vr_dual_gpu_pcie_unknown') }}
            </template>
          </li>
        </ul>
      </div>
      <div class="form-text" v-if="dualGpu.games && dualGpu.games.length">
        {{ $t('config.vr_dual_gpu_games') }}
        <ul class="mb-0">
          <li v-for="g in dualGpu.games" :key="g.appid">{{ g.name }} ({{ g.appid }})</li>
        </ul>
      </div>
      <!-- §VR-DUALGPU B5 的失敗清單併進下面的相容性紀錄（§VR-COMPAT） -->
    </div>
    <div class="mb-3" v-if="dualGpu && dualGpu.platform_supported">
      <label for="vr_dual_gpu_try_unlisted" class="form-label">{{ $t('config.vr_dual_gpu_try_unlisted') }}</label>
      <select id="vr_dual_gpu_try_unlisted" class="form-select" v-model="config.vr_dual_gpu_try_unlisted">
        <option value="disabled">{{ $t('config.vr_dual_gpu_try_unlisted_disabled') }}</option>
        <option value="enabled">{{ $t('config.vr_dual_gpu_try_unlisted_enabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_dual_gpu_try_unlisted_desc') }}</div>
    </div>
    <!-- §VR-COMPAT：是否從單卡場次紀錄基準幀率供雙卡比較 -->
    <div class="mb-3">
      <label for="vr_compat_record_baseline" class="form-label">{{ $t('config.vr_compat_record_baseline') }}</label>
      <select id="vr_compat_record_baseline" class="form-select" v-model="config.vr_compat_record_baseline">
        <option value="enabled">{{ $t('config.vr_compat_record_baseline_enabled') }}</option>
        <option value="disabled">{{ $t('config.vr_compat_record_baseline_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_compat_record_baseline_desc') }}</div>
    </div>
    <!-- §VR-COMPAT：雙顯卡效能不足或沒分眼時是否自動退回單卡（auto＝依頭盔模式，enabled／disabled＝強制） -->
    <div class="mb-3">
      <label for="vr_compat_perf_fallback" class="form-label">{{ $t('config.vr_compat_perf_fallback') }}</label>
      <select id="vr_compat_perf_fallback" class="form-select" v-model="config.vr_compat_perf_fallback">
        <option value="auto">{{ $t('config.vr_compat_perf_fallback_auto') }}</option>
        <option value="enabled">{{ $t('config.vr_compat_perf_fallback_enabled') }}</option>
        <option value="disabled">{{ $t('config.vr_compat_perf_fallback_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_compat_perf_fallback_desc') }}</div>
    </div>
    <!-- §VR-COMPAT：相容性紀錄（每款遊戲、每個 build：哪一種方式失敗過、哪一種可用），單筆或全部清除。單卡主機也顯示 -->
    <div class="mb-3" v-if="dualGpu && dualGpu.compat && dualGpu.compat.length">
      <label class="form-label">{{ $t('config.vr_compat_records') }}</label>
      <div class="form-text">{{ $t('config.vr_compat_records_desc') }}</div>
      <ul class="form-text mb-1">
        <li v-for="g in dualGpu.compat" :key="g.appid">
          {{ g.name || g.appid }} ({{ g.appid }}<span v-if="g.buildid">, build {{ g.buildid }}</span>)
          <span v-if="g.last_ok"> — {{ $t('config.vr_compat_works', { step: $t('config.vr_compat_step_' + g.last_ok) }) }}</span>
          <span v-if="g.new_build"> — {{ $t('config.vr_compat_new_build', { build: g.current_buildid }) }}</span>
          <button type="button" class="btn btn-sm btn-outline-secondary ms-2" :disabled="clearing" @click="clearFailure(g.appid)">
            {{ $t('config.vr_dual_gpu_failure_clear') }}
          </button>
          <ul class="mb-0">
            <li v-for="f in g.failed" :key="f.step">
              {{ $t('config.vr_compat_failed', { step: $t('config.vr_compat_step_' + f.step), reason: f.reason, version: f.server_version, time: failureTime(f.time), count: f.count }) }}
            </li>
            <li v-if="g.scan_verdict === 'unsupported'">{{ $t('config.vr_compat_scan_unsupported', { detail: g.scan_detail }) }}</li>
          </ul>
        </li>
      </ul>
      <button type="button" class="btn btn-sm btn-outline-danger" :disabled="clearing" @click="clearFailure(0)">
        {{ $t('config.vr_dual_gpu_failure_clear_all') }}
      </button>
    </div>
  </div>
</template>
