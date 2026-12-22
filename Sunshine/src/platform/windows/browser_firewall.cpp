/**
 * @file src/platform/windows/browser_firewall.cpp
 * @brief §BROWSER：替瀏覽器串流的閘道補上防火牆規則。用系統的防火牆介面，不解析 netsh 的輸出（內容隨語系改變）。
 */
#include "browser_firewall.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>
#include <Windows.h>

#include <netfw.h>
#include <oleauto.h>

namespace browser_stream {
  namespace {
    // 和 add-firewall-rule.bat、安裝檔用同一個名稱，解除安裝時才會一起刪掉
    constexpr const wchar_t *rule_name = L"VipleStream-Server";

    constexpr long any_protocol = 256;  ///< NET_FW_IP_PROTOCOL_ANY；MinGW 的標頭沒有這個值

    // MinGW 的 netfw.h 有宣告這些識別碼，但不是每個版本的匯入庫都有定義
    constexpr CLSID clsid_policy {0xE2B3C97F, 0x6AE1, 0x41AC, {0x81, 0x7A, 0xF6, 0xF9, 0x21, 0x66, 0xD7, 0xDD}};
    constexpr CLSID clsid_rule {0x2C5BC43E, 0x3369, 0x4C33, {0xAB, 0x0C, 0xBE, 0x94, 0x69, 0x67, 0x7A, 0xF4}};
    constexpr IID iid_policy {0x98325047, 0xC671, 0x4174, {0x8D, 0x81, 0xDE, 0xFC, 0xD3, 0xF0, 0x31, 0x86}};
    constexpr IID iid_rule {0xAF230D27, 0xBABA, 0x4E42, {0xAC, 0xED, 0xF5, 0x24, 0xF2, 0x2C, 0xFC, 0xE2}};
    constexpr IID iid_rule3 {0xB21563FF, 0xD696, 0x4222, {0xAB, 0x46, 0x4E, 0x89, 0xB7, 0x3A, 0xB3, 0x4A}};
    constexpr IID iid_enum {0x00020404, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

    struct release_t {
      void operator()(IUnknown *p) const {
        if (p) {
          p->Release();
        }
      }
    };

    template<class T>
    using com_t = std::unique_ptr<T, release_t>;

    struct bstr_t {
      BSTR value {};

      bstr_t() = default;

      explicit bstr_t(const wchar_t *s):
          value {SysAllocString(s)} {
      }

      bstr_t(const bstr_t &) = delete;
      bstr_t &operator=(const bstr_t &) = delete;

      ~bstr_t() {
        SysFreeString(value);
      }
    };

    struct apartment_t {
      HRESULT hr {CoInitializeEx(nullptr, COINIT_MULTITHREADED)};

      ~apartment_t() {
        if (SUCCEEDED(hr)) {
          CoUninitialize();
        }
      }
    };

    /// 規則裡的路徑可能帶環境變數（例如 %ProgramFiles%）
    bool same_program(const wchar_t *rule_path, const std::wstring &exe) {
      std::array<wchar_t, 4096> full {};
      const DWORD n = ExpandEnvironmentStringsW(rule_path, full.data(), static_cast<DWORD>(full.size()));
      return n > 0 && n <= full.size() && _wcsicmp(full.data(), exe.c_str()) == 0;
    }

    std::string failure(const char *what, HRESULT hr) {
      std::array<char, 96> text {};
      std::snprintf(text.data(), text.size(), "could not %s (0x%08lx); add an inbound rule for viplestream-browser.exe yourself", what, static_cast<unsigned long>(hr));
      return text.data();
    }

    using rule_t = com_t<INetFwRule>;

    /// 對象是這支程式的「連進來」規則；不管啟用與否、放行還是封鎖
    bool inbound_for(INetFwRule *rule, const std::wstring &exe) {
      NET_FW_RULE_DIRECTION dir {};
      bstr_t app;
      return SUCCEEDED(rule->get_Direction(&dir)) && dir == NET_FW_RULE_DIR_IN &&
             SUCCEEDED(rule->get_ApplicationName(&app.value)) && app.value && same_program(app.value, exe);
    }

    bool covers(long rule_protocol, long protocol) {
      return rule_protocol == protocol || rule_protocol == any_protocol;
    }

    /**
     * 有些條件複製不了，或複製後意思會變：要求 IPsec 驗證、只給某些使用者或某個封裝應用程式。
     * 放行規則帶這些條件時不拿來當範本——照抄其他欄位會變成「誰都可以連」。讀不出來也算有。
     */
    bool has_extra_conditions(INetFwRule *rule) {
      INetFwRule3 *raw {};
      if (FAILED(rule->QueryInterface(iid_rule3, reinterpret_cast<void **>(&raw)))) {
        return true;
      }
      const com_t<INetFwRule3> rule3 {raw};
      long secure {};
      bstr_t users;
      bstr_t package;
      return FAILED(rule3->get_SecureFlags(&secure)) || secure != 0 ||
             FAILED(rule3->get_LocalUserAuthorizedList(&users.value)) || SysStringLen(users.value) != 0 ||
             FAILED(rule3->get_LocalAppPackageId(&package.value)) || SysStringLen(package.value) != 0;
    }

    /// 把一個字串欄位原樣搬過去；空的＝沒有限制，不用設
    HRESULT copy_text(INetFwRule *from, INetFwRule *to, HRESULT (STDMETHODCALLTYPE INetFwRule::*get)(BSTR *), HRESULT (STDMETHODCALLTYPE INetFwRule::*put)(BSTR)) {
      bstr_t text;
      const HRESULT hr = (from->*get)(&text.value);
      return FAILED(hr) || SysStringLen(text.value) == 0 ? hr : (to->*put)(text.value);
    }

    /**
     * 照 server 的一條規則替閘道做一條：動作、設定檔（網域／私人／公用）、兩端位址、介面都一樣，只換程式與協定。
     * 任何一個欄位搬不過去就整條不要，不可以少了條件還加進去。
     *
     * 本機埠：封鎖規則照抄（server 的 47990 被擋，不代表閘道的埠也要擋）；放行規則不抄，
     * 使用者列的是 server 的埠，抄過來閘道的埠一定不在裡面，等於沒加。
     */
    rule_t make_like(INetFwRule *server_rule, const std::wstring &exe, long protocol, NET_FW_ACTION action, HRESULT &hr) {
      INetFwRule *raw {};
      hr = CoCreateInstance(clsid_rule, nullptr, CLSCTX_INPROC_SERVER, iid_rule, reinterpret_cast<void **>(&raw));
      if (FAILED(hr)) {
        return {};
      }
      rule_t rule {raw};
      const bstr_t name {rule_name};
      const bstr_t app {exe.c_str()};
      long rule_protocol {};
      long profiles {};
      VARIANT interfaces;
      VariantInit(&interfaces);
      const auto ok = [&hr](HRESULT step) {
        hr = step;
        return SUCCEEDED(step);
      };
      const bool done =
        ok(rule->put_Name(name.value)) &&
        ok(rule->put_ApplicationName(app.value)) &&
        ok(rule->put_Protocol(protocol)) &&  // 要在埠之前設，協定是「全部」時不能指定埠
        ok(rule->put_Direction(NET_FW_RULE_DIR_IN)) &&
        ok(rule->put_Action(action)) &&
        ok(server_rule->get_Profiles(&profiles)) && ok(rule->put_Profiles(profiles)) &&
        ok(copy_text(server_rule, rule.get(), &INetFwRule::get_LocalAddresses, &INetFwRule::put_LocalAddresses)) &&
        ok(copy_text(server_rule, rule.get(), &INetFwRule::get_RemoteAddresses, &INetFwRule::put_RemoteAddresses)) &&
        ok(copy_text(server_rule, rule.get(), &INetFwRule::get_InterfaceTypes, &INetFwRule::put_InterfaceTypes)) &&
        ok(server_rule->get_Interfaces(&interfaces)) && (interfaces.vt == VT_EMPTY || ok(rule->put_Interfaces(interfaces))) &&
        ok(server_rule->get_Protocol(&rule_protocol)) &&
        (rule_protocol == any_protocol ||
         (ok(copy_text(server_rule, rule.get(), &INetFwRule::get_RemotePorts, &INetFwRule::put_RemotePorts)) &&
          (action == NET_FW_ACTION_ALLOW || ok(copy_text(server_rule, rule.get(), &INetFwRule::get_LocalPorts, &INetFwRule::put_LocalPorts))))) &&
        ok(rule->put_Enabled(VARIANT_TRUE));
      VariantClear(&interfaces);
      return done ? std::move(rule) : rule_t {};
    }

    struct plan_t {
      std::vector<rule_t> add;  ///< 封鎖的排前面：先加放行的話，中間有一小段時間範圍比 server 寬
      bool tcp = false;  ///< add 裡有這個協定的放行規則
      bool udp = false;
      bool nothing_to_do = false;
      HRESULT hr = S_OK;
    };

    /// 只讀規則、決定要加什麼，不改系統設定
    plan_t make_plan(const std::vector<rule_t> &rules, const std::wstring &server, const std::wstring &browser) {
      plan_t plan;
      bool present[2] {};
      constexpr long protocols[2] {NET_FW_IP_PROTOCOL_TCP, NET_FW_IP_PROTOCOL_UDP};
      for (const auto &rule : rules) {
        long protocol {};
        // 停用或封鎖的也算有：那是使用者（或安裝檔）決定過的，每次啟動又加一條放行規則等於不讓他關
        if (inbound_for(rule.get(), browser) && SUCCEEDED(rule->get_Protocol(&protocol))) {
          for (int i = 0; i < 2; ++i) {
            present[i] |= covers(protocol, protocols[i]);
          }
        }
      }
      plan.nothing_to_do = present[0] && present[1];
      std::vector<rule_t> block;
      std::vector<rule_t> allow;
      for (const auto action : {NET_FW_ACTION_ALLOW, NET_FW_ACTION_BLOCK}) {
        for (const auto &rule : rules) {
          NET_FW_ACTION rule_action {};
          VARIANT_BOOL enabled {};
          long protocol {};
          if (!inbound_for(rule.get(), server) || FAILED(rule->get_Action(&rule_action)) || rule_action != action ||
              FAILED(rule->get_Enabled(&enabled)) || enabled == VARIANT_FALSE || FAILED(rule->get_Protocol(&protocol))) {
            continue;
          }
          // 封鎖規則帶額外條件時照抄其他欄位只會擋得更多，留著
          if (action == NET_FW_ACTION_ALLOW && has_extra_conditions(rule.get())) {
            continue;
          }
          for (int i = 0; i < 2; ++i) {
            bool &allowed = i == 0 ? plan.tcp : plan.udp;
            // 沒有放行的協定預設就是擋著，不用再抄封鎖規則
            if (present[i] || !covers(protocol, protocols[i]) || (action == NET_FW_ACTION_BLOCK && !allowed)) {
              continue;
            }
            auto copy = make_like(rule.get(), browser, protocols[i], action, plan.hr);
            if (!copy) {
              return plan;
            }
            if (action == NET_FW_ACTION_ALLOW) {
              allowed = true;
              allow.push_back(std::move(copy));
            } else {
              block.push_back(std::move(copy));
            }
          }
        }
      }
      plan.add = std::move(block);
      std::move(allow.begin(), allow.end(), std::back_inserter(plan.add));
      return plan;
    }
  }  // namespace

  std::string ensure_firewall_rules(const std::filesystem::path &gateway) {
    std::array<wchar_t, 32768> self {};
    const DWORD n = GetModuleFileNameW(nullptr, self.data(), static_cast<DWORD>(self.size()));
    if (n == 0 || n >= self.size()) {
      return {};
    }
    const std::wstring server {self.data(), n};
    const std::wstring browser = gateway.wstring();

    const apartment_t apartment;
    INetFwPolicy2 *raw_policy {};
    HRESULT hr = CoCreateInstance(clsid_policy, nullptr, CLSCTX_INPROC_SERVER, iid_policy, reinterpret_cast<void **>(&raw_policy));
    if (FAILED(hr)) {
      return failure("open the Windows firewall settings", hr);
    }
    const com_t<INetFwPolicy2> policy {raw_policy};
    INetFwRules *raw_rules {};
    if (hr = policy->get_Rules(&raw_rules); FAILED(hr)) {
      return failure("read the Windows firewall rules", hr);
    }
    const com_t<INetFwRules> rules {raw_rules};
    IUnknown *raw_unknown {};
    if (hr = rules->get__NewEnum(&raw_unknown); FAILED(hr)) {
      return failure("list the Windows firewall rules", hr);
    }
    const com_t<IUnknown> unknown {raw_unknown};
    IEnumVARIANT *raw_enum {};
    if (hr = unknown->QueryInterface(iid_enum, reinterpret_cast<void **>(&raw_enum)); FAILED(hr)) {
      return failure("list the Windows firewall rules", hr);
    }
    const com_t<IEnumVARIANT> list {raw_enum};

    std::vector<rule_t> all;
    for (;;) {
      VARIANT item;
      VariantInit(&item);
      if (list->Next(1, &item, nullptr) != S_OK) {
        break;
      }
      INetFwRule *raw_rule {};
      if (item.vt == VT_DISPATCH && item.pdispVal) {
        item.pdispVal->QueryInterface(iid_rule, reinterpret_cast<void **>(&raw_rule));
      }
      VariantClear(&item);
      if (rule_t rule {raw_rule}; rule && (inbound_for(rule.get(), server) || inbound_for(rule.get(), browser))) {
        all.push_back(std::move(rule));
      }
    }

    const auto plan = make_plan(all, server, browser);
    if (plan.nothing_to_do) {
      return {};
    }
    if (FAILED(plan.hr)) {
      return failure("copy the server's Windows firewall rule for the gateway", plan.hr);
    }
    if (plan.add.empty()) {
      return "Windows firewall: no inbound rule of the server could be used for the gateway, so none was added; browsers on other devices may not be able to connect";
    }
    for (const auto &rule : plan.add) {
      if (hr = rules->Add(rule.get()); FAILED(hr)) {
        return failure("add the Windows firewall rule for the gateway", hr);
      }
    }
    return std::string {"Windows firewall: added inbound rules for the gateway with the same profiles and addresses as the server's own rules ("} +
           (plan.tcp ? "TCP" : "") + (plan.tcp && plan.udp ? "+" : "") + (plan.udp ? "UDP" : "") + ", " + std::to_string(plan.add.size()) + " rules)";
  }
}  // namespace browser_stream
