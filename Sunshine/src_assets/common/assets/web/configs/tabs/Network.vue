<script setup>
import { computed, ref } from 'vue'
import {
  Info,
  TriangleAlert,
} from 'lucide-vue-next'
import Checkbox from "../../Checkbox.vue";

const props = defineProps([
  'platform',
  'config'
])

const defaultMoonlightPort = 47989

const config = ref(props.config)
const effectivePort = computed(() => +config.value?.port ?? defaultMoonlightPort)

// §ML-LINUX：多連線。頁面只提供 auto／disabled；conf 裡手寫的進階值（all／always／primary）照原值顯示、不改寫
const multilinkAdvanced = computed(() => {
  const v = config.value?.vr_multilink
  return v && v !== 'auto' && v !== 'disabled' ? v : null
})
const netIfaces = ref(null)
const flatMlPlatform = ref(true)
fetch('./api/net-interfaces')
  .then((r) => r.json())
  .then((r) => {
    if (r && r.status) {
      netIfaces.value = r.interfaces || []
      flatMlPlatform.value = r.flat_ml_platform !== false
    }
  })
  .catch(() => { netIfaces.value = null })
</script>

<template>
  <div id="network" class="config-page">
    <!-- UPnP -->
    <Checkbox class="mb-3"
              id="upnp"
              locale-prefix="config"
              v-model="config.upnp"
              default="false"
    ></Checkbox>

    <!-- Address family -->
    <div class="mb-3">
      <label for="address_family" class="form-label">{{ $t('config.address_family') }}</label>
      <select id="address_family" class="form-select" v-model="config.address_family">
        <option value="ipv4">{{ $t('config.address_family_ipv4') }}</option>
        <option value="both">{{ $t('config.address_family_both') }}</option>
      </select>
      <div class="form-text">{{ $t('config.address_family_desc') }}</div>
    </div>

    <!-- Bind address -->
    <div class="mb-3">
      <label for="bind_address" class="form-label">{{ $t('config.bind_address') }}</label>
      <input type="text" class="form-control" id="bind_address" v-model="config.bind_address" />
      <div class="form-text">{{ $t('config.bind_address_desc') }}</div>
    </div>

    <!-- §BROWSER：瀏覽器串流。即時開關、配對碼與裝置清單在 PIN 頁（BrowserStream.vue） -->
    <Checkbox class="mb-3"
              id="browser_stream"
              locale-prefix="config"
              v-model="config.browser_stream"
              default="false"
    ></Checkbox>
    <template v-if="config.browser_stream === 'enabled'">
      <div class="mb-3">
        <label for="browser_cert" class="form-label">{{ $t('config.browser_cert') }}</label>
        <input type="text" class="form-control" id="browser_cert" v-model="config.browser_cert" />
        <div class="form-text">{{ $t('config.browser_cert_desc') }}</div>
      </div>
      <div class="mb-3">
        <label for="browser_pkey" class="form-label">{{ $t('config.browser_pkey') }}</label>
        <input type="text" class="form-control" id="browser_pkey" v-model="config.browser_pkey" />
        <div class="form-text">{{ $t('config.browser_pkey_desc') }}</div>
      </div>
      <div class="mb-3">
        <label for="browser_public_url" class="form-label">{{ $t('config.browser_public_url') }}</label>
        <input type="text" class="form-control" id="browser_public_url" placeholder="https://stream.example.com/" v-model="config.browser_public_url" />
        <div class="form-text">{{ $t('config.browser_public_url_desc') }}</div>
      </div>
    </template>

    <!-- Port family -->
    <div class="mb-3">
      <label for="port" class="form-label">{{ $t('config.port') }}</label>
      <input type="number" min="1029" max="65514" class="form-control" id="port" :placeholder="defaultMoonlightPort"
             v-model="config.port" />
      <div class="form-text">{{ $t('config.port_desc') }}</div>
      <!-- Add warning if any port is less than 1024 -->
      <div class="alert alert-danger" v-if="(+effectivePort - 5) < 1024">
        <TriangleAlert :size="20" /> {{ $t('config.port_alert_1') }}
      </div>
      <!-- Add warning if any port is above 65535 -->
      <div class="alert alert-danger" v-if="(+effectivePort + 21) > 65535">
        <TriangleAlert :size="20" /> {{ $t('config.port_alert_2') }}
      </div>
      <!-- Create a port table for the various ports needed by Sunshine -->
      <table class="table">
        <thead>
        <tr>
          <th scope="col">{{ $t('config.port_protocol') }}</th>
          <th scope="col">{{ $t('config.port_port') }}</th>
          <th scope="col">{{ $t('config.port_note') }}</th>
        </tr>
        </thead>
        <tbody>
        <tr>
          <!-- HTTPS -->
          <td>{{ $t('config.port_tcp') }}</td>
          <td>{{+effectivePort - 5}}</td>
          <td></td>
        </tr>
        <tr>
          <!-- HTTP -->
          <td>{{ $t('config.port_tcp') }}</td>
          <td>{{+effectivePort}}</td>
          <td>
            <div class="alert alert-primary" role="alert" v-if="+effectivePort !== defaultMoonlightPort">
              <Info :size="20" /> {{ $t('config.port_http_port_note') }}
            </div>
          </td>
        </tr>
        <tr>
          <!-- Web UI -->
          <td>{{ $t('config.port_tcp') }}</td>
          <td>{{+effectivePort + 1}}</td>
          <td>{{ $t('config.port_web_ui') }}</td>
        </tr>
        <tr>
          <!-- RTSP -->
          <td>{{ $t('config.port_tcp') }}</td>
          <td>{{+effectivePort + 21}}</td>
          <td></td>
        </tr>
        <tr>
          <!-- Video, Control, Audio -->
          <td>{{ $t('config.port_udp') }}</td>
          <td>{{+effectivePort + 9}} - {{+effectivePort + 11}}</td>
          <td></td>
        </tr>
        <!--            <tr>-->
        <!--              &lt;!&ndash; Mic &ndash;&gt;-->
        <!--              <td>UDP</td>-->
        <!--              <td>{{+effectivePort + 13}}</td>-->
        <!--              <td></td>-->
        <!--            </tr>-->
        </tbody>
      </table>
      <!-- add warning about exposing web ui to the internet -->
      <div class="alert alert-warning" v-if="config.origin_web_ui_allowed === 'wan'">
        <TriangleAlert :size="20" /> {{ $t('config.port_warning') }}
      </div>
    </div>

    <!-- Origin Web UI Allowed -->
    <div class="mb-3">
      <label for="origin_web_ui_allowed" class="form-label">{{ $t('config.origin_web_ui_allowed') }}</label>
      <select id="origin_web_ui_allowed" class="form-select" v-model="config.origin_web_ui_allowed">
        <option value="pc">{{ $t('config.origin_web_ui_allowed_pc') }}</option>
        <option value="lan">{{ $t('config.origin_web_ui_allowed_lan') }}</option>
        <option value="wan">{{ $t('config.origin_web_ui_allowed_wan') }}</option>
      </select>
      <div class="form-text">{{ $t('config.origin_web_ui_allowed_desc') }}</div>
    </div>

    <!-- §STEAM-SWITCH-ACL：誰可以切換 host 的 Steam 帳號 -->
    <div class="mb-3" v-if="platform === 'windows'">
      <label for="steam_switch" class="form-label">{{ $t('config.steam_switch') }}</label>
      <select id="steam_switch" class="form-select" v-model="config.steam_switch">
        <option value="paired">{{ $t('config.steam_switch_paired') }}</option>
        <option value="admin">{{ $t('config.steam_switch_admin') }}</option>
        <option value="disabled">{{ $t('config.steam_switch_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.steam_switch_desc') }}</div>
    </div>

    <!-- CSRF Allowed Origins -->
    <div class="mb-3">
      <label for="csrf_allowed_origins" class="form-label">{{ $t('config.csrf_allowed_origins') }}</label>
      <input type="text"
             class="form-control"
             id="csrf_allowed_origins"
             v-model="config.csrf_allowed_origins" />
      <div class="form-text">{{ $t('config.csrf_allowed_origins_desc') }}</div>
    </div>

    <!-- External IP -->
    <div class="mb-3">
      <label for="external_ip" class="form-label">{{ $t('config.external_ip') }}</label>
      <input type="text" class="form-control" id="external_ip" placeholder="123.456.789.12" v-model="config.external_ip" />
      <div class="form-text">{{ $t('config.external_ip_desc') }}</div>
    </div>

    <!-- LAN Encryption Mode -->
    <div class="mb-3">
      <label for="lan_encryption_mode" class="form-label">{{ $t('config.lan_encryption_mode') }}</label>
      <select id="lan_encryption_mode" class="form-select" v-model="config.lan_encryption_mode">
        <option value="0">{{ $t('_common.disabled_def') }}</option>
        <option value="1">{{ $t('config.lan_encryption_mode_1') }}</option>
        <option value="2">{{ $t('config.lan_encryption_mode_2') }}</option>
      </select>
      <div class="form-text">{{ $t('config.lan_encryption_mode_desc') }}</div>
    </div>

    <!-- WAN Encryption Mode -->
    <div class="mb-3">
      <label for="wan_encryption_mode" class="form-label">{{ $t('config.wan_encryption_mode') }}</label>
      <select id="wan_encryption_mode" class="form-select" v-model="config.wan_encryption_mode">
        <option value="0">{{ $t('_common.disabled') }}</option>
        <option value="1">{{ $t('config.wan_encryption_mode_1') }}</option>
        <option value="2">{{ $t('config.wan_encryption_mode_2') }}</option>
      </select>
      <div class="form-text">{{ $t('config.wan_encryption_mode_desc') }}</div>
    </div>

    <!-- Ping Timeout -->
    <div class="mb-3">
      <label for="ping_timeout" class="form-label">{{ $t('config.ping_timeout') }}</label>
      <input type="text" class="form-control" id="ping_timeout" placeholder="10000" v-model="config.ping_timeout" />
      <div class="form-text">{{ $t('config.ping_timeout_desc') }}</div>
    </div>

    <!-- VipleStream: NAT Traversal Section -->
    <hr />
    <h4 class="mb-3">NAT Traversal (VipleStream)</h4>

    <!-- STUN Server -->
    <div class="mb-3">
      <label for="stun_server" class="form-label">STUN Server</label>
      <input type="text" class="form-control" id="stun_server"
             placeholder="stun.l.google.com"
             v-model="config.stun_server" />
      <div class="form-text">
        STUN server for discovering public IP and NAT type. Default: stun.l.google.com
      </div>
    </div>

    <!-- Relay URL -->
    <div class="mb-3">
      <label for="relay_url" class="form-label">Signaling Relay URL</label>
      <input type="text" class="form-control" id="relay_url"
             placeholder="wss://relay.example.com"
             v-model="config.relay_url" />
      <div class="form-text">
        WebSocket URL of the signaling relay server. Use wss://; ws:// only works for localhost or an IP address in a private LAN or Tailscale (host names need wss://).
        Leave empty to disable relay. Run viplestream-relay on a server with a public IP.
      </div>
    </div>

    <!-- Relay PSK -->
    <div class="mb-3">
      <label for="relay_psk" class="form-label">Relay Pre-Shared Key</label>
      <input type="password" class="form-control" id="relay_psk"
             placeholder="(optional)"
             v-model="config.relay_psk" />
      <div class="form-text">
        Authentication key for the relay server. Must match the --psk value used when starting the relay.
      </div>
    </div>

    <!-- FEC Percentage -->
    <div class="mb-3">
      <label for="fec_percentage" class="form-label">FEC Percentage</label>
      <input type="number" min="1" max="255" class="form-control" id="fec_percentage"
             placeholder="20"
             v-model="config.fec_percentage" />
      <div class="form-text">
        Forward Error Correction percentage (1-255). Higher values improve reliability on lossy networks
        but increase bandwidth usage. Default: 20. Recommended for VPN/WiFi: 30-50.
      </div>
    </div>

    <!-- §ML-LINUX：多連線（平面與 VR 共用 vr_multilink） -->
    <div class="mb-3">
      <label for="vr_multilink" class="form-label">{{ $t('config.vr_multilink') }}</label>
      <select id="vr_multilink" class="form-select" v-model="config.vr_multilink">
        <option value="auto">{{ $t('config.vr_multilink_auto') }}</option>
        <option value="disabled">{{ $t('config.vr_multilink_disabled') }}</option>
        <option v-if="multilinkAdvanced" :value="multilinkAdvanced">{{ $t('config.vr_multilink_custom', { value: multilinkAdvanced }) }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_multilink_desc') }}</div>
      <div class="form-text" v-if="!flatMlPlatform">{{ $t('config.vr_multilink_no_flat') }}</div>
      <div class="form-text" v-if="netIfaces !== null">
        {{ $t('config.vr_multilink_ifaces') }}
        <span v-if="netIfaces.length === 0">{{ $t('config.vr_multilink_ifaces_none') }}</span>
        <ul class="mb-0" v-else>
          <li v-for="i in netIfaces" :key="i.name + i.address"><code>{{ i.name }}</code> ({{ i.type }}) {{ i.address }}</li>
        </ul>
      </div>
    </div>

    <!-- MP-QUIC：用戶端自己勾了才會用 -->
    <div class="mb-3">
      <label for="mpquic_enabled" class="form-label">{{ $t('config.mpquic_enabled') }}</label>
      <select id="mpquic_enabled" class="form-select" v-model="config.mpquic_enabled">
        <option value="enabled">{{ $t('config.mpquic_enabled_on') }}</option>
        <option value="disabled">{{ $t('config.mpquic_enabled_off') }}</option>
      </select>
      <div class="form-text">{{ $t('config.mpquic_desc') }}</div>
    </div>

    <!-- §HOTSPOT-BORROW：Linux 借用已連線的無線網卡加入頭盔熱點（docs/linux_hotspot.md） -->
    <div class="mb-3" v-if="platform === 'linux'">
      <label for="vr_hotspot_borrow_wifi" class="form-label">{{ $t('config.vr_hotspot_borrow_wifi') }}</label>
      <select id="vr_hotspot_borrow_wifi" class="form-select" v-model="config.vr_hotspot_borrow_wifi">
        <option value="enabled">{{ $t('config.vr_hotspot_borrow_wifi_enabled') }}</option>
        <option value="disabled">{{ $t('config.vr_hotspot_borrow_wifi_disabled') }}</option>
      </select>
      <div class="form-text">{{ $t('config.vr_hotspot_borrow_wifi_desc') }}</div>
    </div>

    <!-- VipleStream §F7: Smooth pacing (bitrate-shaped video send pacing) -->
    <Checkbox class="mb-3"
              id="smooth_pacing"
              locale-prefix="config"
              v-model="config.smooth_pacing"
              default="false"
    ></Checkbox>

  </div>
</template>

<style scoped>

</style>
