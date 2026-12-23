/**
 * @file entry_handler.cpp
 * @brief Definitions for entry handling functions.
 */
// standard includes
#include <csignal>
#include <format>
#include <iostream>
#include <thread>

// local includes
#include "browser_stream.h"
#include "config.h"
#include "confighttp.h"
#include "entry_handler.h"
#include "globals.h"
#include "httpcommon.h"
#include "logging.h"
#include "network.h"
#include "platform/common.h"

extern "C" {
#ifdef _WIN32
  #include <iphlpapi.h>
#endif
}

using namespace std::literals;

void launch_ui(const std::optional<std::string> &path) {
  std::string url = std::format("https://{}:{}", net::get_bind_address_url_host(), static_cast<int>(net::map_port(confighttp::PORT_HTTPS)));
  if (path) {
    url += *path;
  }
  platf::open_url(url);
}

namespace args {
  int creds(const char *name, int argc, char *argv[]) {
    if (argc < 2 || argv[0] == "help"sv || argv[1] == "help"sv) {
      // §REVIEW-1103：help() 會返回，沒 return 會接著越界讀 argv
      return help(name);
    }

    // §REVIEW-1215 R002：憑證檔寫入失敗時要讓 CLI 以失敗結束，不可回報成功。
    if (http::save_user_creds(config::sunshine.credentials_file, argv[0], argv[1]) != 0) {
      BOOST_LOG(error) << "Failed to save credentials"sv;
      return 1;
    }

    return 0;
  }

  int help(const char *name) {
    logging::print_help(name);
    std::cout << "    Browser streaming:"sv << std::endl
              << "        --browser-code        | create a one-time code to pair a web browser with this computer"sv << std::endl
              << std::endl;
    return 0;
  }

  int version() {
    // version was already logged at startup
    return 0;
  }

  int browser_code() {
    std::string reason;
    const auto code = browser_stream::create_pair_code(reason);
    if (!code) {
      BOOST_LOG(error) << "Could not create a pairing code: "sv << reason;
#ifdef _WIN32
      BOOST_LOG(error) << "Run this command as administrator"sv;
#endif
      return 1;
    }
    const auto st = browser_stream::status();
    // 配對碼只印到主控台。BOOST_LOG 會同時寫進 sunshine-cli.log，那個檔可能被整份附進問題回報
    std::cout << std::endl
              << "Browser pairing code: "sv << code->code.substr(0, 4) << ' ' << code->code.substr(4) << std::endl
              << "Valid for "sv << code->ttl_s / 60 << " minutes, one use."sv << std::endl;
    if (!st.public_url.empty()) {
      std::cout << "Open "sv << st.public_url << " in the browser and enter the code."sv << std::endl;
    } else {
      std::cout << "Open https://<address of this computer>:"sv << st.port << "/ in the browser and enter the code."sv << std::endl;
    }
    if (!st.enabled) {
      std::cout << "Browser streaming is turned off. Turn it on in the web UI (PIN page), or set browser_stream = enabled and restart the server."sv << std::endl;
    }
    std::cout << std::endl;
    return 0;
  }

#ifdef _WIN32
  int restore_nvprefs_undo() {
    if (nvprefs_instance.load()) {
      nvprefs_instance.restore_from_and_delete_undo_file_if_exists();
      nvprefs_instance.unload();
    }
    return 0;
  }
#endif
}  // namespace args

namespace lifetime {
  char **argv;
  std::atomic_int desired_exit_code;

  void exit_sunshine(int exit_code, bool async) {
    // Store the exit code of the first exit_sunshine() call
    int zero = 0;
    desired_exit_code.compare_exchange_strong(zero, exit_code);

    // Raise SIGINT to start termination
    std::raise(SIGINT);

    // Termination will happen asynchronously, but the caller may
    // have wanted synchronous behavior.
    while (!async) {
      std::this_thread::sleep_for(1s);
    }
  }

  void debug_trap() {
#ifdef _WIN32
    DebugBreak();
#else
    std::raise(SIGTRAP);
#endif
  }

  char **get_argv() {
    return argv;
  }
}  // namespace lifetime

void log_publisher_data() {
  BOOST_LOG(info) << "Package Publisher: "sv << SUNSHINE_PUBLISHER_NAME;
  BOOST_LOG(info) << "Publisher Website: "sv << SUNSHINE_PUBLISHER_WEBSITE;
  BOOST_LOG(info) << "Get support: "sv << SUNSHINE_PUBLISHER_ISSUE_URL;
}

#ifdef _WIN32
bool is_gamestream_enabled() {
  DWORD enabled;
  DWORD size = sizeof(enabled);
  return RegGetValueW(
           HKEY_LOCAL_MACHINE,
           L"SOFTWARE\\NVIDIA Corporation\\NvStream",
           L"EnableStreaming",
           RRF_RT_REG_DWORD,
           nullptr,
           &enabled,
           &size
         ) == ERROR_SUCCESS &&
         enabled != 0;
}

namespace service_ctrl {
  class service_controller {
  public:
    /**
     * @brief Constructor for service_controller class.
     * @param service_desired_access SERVICE_* desired access flags.
     */
    service_controller(DWORD service_desired_access) {
      scm_handle = OpenSCManagerA(nullptr, nullptr, SC_MANAGER_CONNECT);
      if (!scm_handle) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "OpenSCManager() failed: "sv << winerr;
        return;
      }

      // VipleStream rebrand v1.2.93: service renamed
      // SunshineService -> VipleStreamServer.  Try the new name first;
      // if not found (i.e. running against a legacy install whose
      // service name wasn't migrated yet), fall back to the old name
      // so the in-process control still works during migration.
      service_handle = OpenServiceA(scm_handle, "VipleStreamServer", service_desired_access);
      if (!service_handle && GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {
        service_handle = OpenServiceA(scm_handle, "SunshineService", service_desired_access);
      }
      if (!service_handle) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "OpenService() failed: "sv << winerr;
        return;
      }
    }

    ~service_controller() {
      if (service_handle) {
        CloseServiceHandle(service_handle);
      }

      if (scm_handle) {
        CloseServiceHandle(scm_handle);
      }
    }

    /**
     * @brief Asynchronously starts the VipleStream-Server service.
     *        New installs register the service as "VipleStreamServer";
     *        legacy installs may still use "SunshineService" until
     *        re-installed (handled in the constructor's fallback).
     */
    bool start_service() {
      if (!service_handle) {
        return false;
      }

      if (!StartServiceA(service_handle, 0, nullptr)) {
        auto winerr = GetLastError();
        if (winerr != ERROR_SERVICE_ALREADY_RUNNING) {
          BOOST_LOG(error) << "StartService() failed: "sv << winerr;
          return false;
        }
      }

      return true;
    }

    /**
     * @brief Query the service status.
     * @param status The SERVICE_STATUS struct to populate.
     */
    bool query_service_status(SERVICE_STATUS &status) {
      if (!service_handle) {
        return false;
      }

      if (!QueryServiceStatus(service_handle, &status)) {
        auto winerr = GetLastError();
        BOOST_LOG(error) << "QueryServiceStatus() failed: "sv << winerr;
        return false;
      }

      return true;
    }

  private:
    SC_HANDLE scm_handle = nullptr;
    SC_HANDLE service_handle = nullptr;
  };

  bool is_service_running() {
    service_controller sc {SERVICE_QUERY_STATUS};

    SERVICE_STATUS status;
    if (!sc.query_service_status(status)) {
      return false;
    }

    return status.dwCurrentState == SERVICE_RUNNING;
  }

  bool start_service() {
    service_controller sc {SERVICE_QUERY_STATUS | SERVICE_START};

    std::cout << "Starting VipleStream-Server..."sv;

    // This operation is asynchronous, so we must wait for it to complete
    if (!sc.start_service()) {
      return false;
    }

    // §REVIEW-1213 U086#2：查詢失敗時 status 不會被寫入，以前迴圈結束後照讀未初始化的值（垃圾值剛好是
    // SERVICE_RUNNING 就誤判成功）。現在先清零，查詢失敗直接回失敗。
    SERVICE_STATUS status {};
    bool queried = false;
    do {
      Sleep(1000);
      std::cout << '.';
      queried = sc.query_service_status(status);
    } while (queried && status.dwCurrentState == SERVICE_START_PENDING);

    if (!queried) {
      BOOST_LOG(error) << std::format("{} status query failed while starting"sv, platf::SERVICE_NAME);
      return false;
    }

    if (status.dwCurrentState != SERVICE_RUNNING) {
      BOOST_LOG(error) << std::format("{} failed to start: {}"sv, platf::SERVICE_NAME, status.dwWin32ExitCode);
      return false;
    }

    std::cout << std::endl;
    return true;
  }

  bool wait_for_ui_ready() {
    std::cout << "Waiting for Web UI to be ready...";

    // Wait up to 30 seconds for the web UI to start
    for (int i = 0; i < 30; i++) {
      PMIB_TCPTABLE tcp_table = nullptr;
      ULONG table_size = 0;
      ULONG err;

      auto fg = util::fail_guard([&tcp_table]() {
        free(tcp_table);
      });

      do {
        // Query all open TCP sockets to look for our web UI port
        err = GetTcpTable(tcp_table, &table_size, false);
        if (err == ERROR_INSUFFICIENT_BUFFER) {
          free(tcp_table);
          tcp_table = (PMIB_TCPTABLE) malloc(table_size);
        }
      } while (err == ERROR_INSUFFICIENT_BUFFER);

      if (err != NO_ERROR) {
        BOOST_LOG(error) << "Failed to query TCP table: "sv << err;
        return false;
      }

      uint16_t port_nbo = htons(net::map_port(confighttp::PORT_HTTPS));
      for (DWORD i = 0; i < tcp_table->dwNumEntries; i++) {
        auto &entry = tcp_table->table[i];

        // Look for our port in the listening state
        if (entry.dwLocalPort == port_nbo && entry.dwState == MIB_TCP_STATE_LISTEN) {
          std::cout << std::endl;
          return true;
        }
      }

      Sleep(1000);
      std::cout << '.';
    }

    std::cout << "timed out"sv << std::endl;
    return false;
  }
}  // namespace service_ctrl
#endif
