/**
 * @file src/platform/linux/fs_picker.cpp
 * @brief Linux native file picker — zenity --file-selection subprocess.
 *
 * Spawns `zenity --file-selection` as a child process and reads the selected
 * path from its stdout.  zenity is the de-facto GTK file dialog binary on
 * mainstream Linux desktops; available in apt/dnf/pacman repos as `zenity`.
 *
 * Called from the tray callback thread.  On Linux Sunshine is launched per-
 * user (systemd --user service), so the spawning process inherits DISPLAY /
 * WAYLAND_DISPLAY / DBUS_SESSION_BUS_ADDRESS / XDG_RUNTIME_DIR correctly
 * from the user session — no extra wrangling needed (cf. the Windows path
 * where sunshinesvc.exe runs as LocalSystem and has to CreateProcessAsUserW
 * the dialog into the active console user's session manually).
 *
 * If zenity isn't installed (rare on desktop distros, common on headless
 * server installs), we return std::nullopt with a clear log line pointing
 * the user at apt/dnf/pacman; the tray "Send file to client" action then
 * surfaces as the standard "user cancelled" no-op.
 *
 * §N.7 (v1.4.41): real impl replaces the v1.4.40 stub (which returned
 * std::nullopt unconditionally just to let the Linux server build link).
 */
#include "src/fs_picker.h"

#include "src/loggable_command.h"
#include "src/logging.h"

#include <boost/process/v1.hpp>
#include <boost/process/v1/args.hpp>
#include <boost/process/v1/child.hpp>
#include <boost/process/v1/io.hpp>
#include <boost/process/v1/pipe.hpp>
#include <boost/process/v1/search_path.hpp>

#include <string>
#include <thread>
#include <vector>

namespace bp = boost::process::v1;

namespace fs_picker {

  std::optional<std::filesystem::path> pick_open_file(const open_options &opts) {
    auto zenity = bp::search_path("zenity");
    if (zenity.empty()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] Linux fs_picker: zenity not in PATH. "
                            "Install with: apt install zenity / dnf install zenity / "
                            "pacman -S zenity.  Returning nullopt (Send-file-to-"
                            "client tray action will no-op).";
      return std::nullopt;
    }

    // Argv vector — zenity invoked WITHOUT shell, so no quoting / escaping
    // needed for user-supplied title/default_dir strings.
    std::vector<std::string> args = {"--file-selection"};
    if (!opts.title.empty()) {
      args.push_back("--title=" + opts.title);
    }
    if (!opts.default_dir.empty()) {
      // Trailing slash tells zenity "this is a directory; start the browser
      // here" vs "pre-select this file path".
      std::string dir = opts.default_dir;
      if (dir.empty() || dir.back() != '/') dir += '/';
      args.push_back("--filename=" + dir);
    }

    // §REVIEW-1215 R006：stderr 管線沒人排空時，zenity／GTK 警告超過 pipe buffer 會卡在 write，
    // 父行程也卡在 stdout 的 getline，雙方死結。stderr 直接丟到 /dev/null（只少了失敗時 log 裡的那一行）；
    // 不用背景執行緒讀到 EOF：zenity 帶起的常駐子行程握著管線時 EOF 不會來，選檔會卡住。
    bp::ipstream out_stream;
    bp::child child_proc;
    try {
      child_proc = bp::child(zenity.string(),
                             bp::args(args),
                             bp::std_in < bp::null,  // limit_handles 會連沒有重新導向的 fd 0 一起關掉
                             bp::std_out > out_stream,
                             bp::std_err > bp::null,
                             // §REVIEW-1223 R9-L5：不把 server 的監聽 socket 留給對話框與它帶起的常駐子行程
                             bp::limit_handles);
    } catch (const std::exception &e) {
      BOOST_LOG(warning) << "[VIPLE-XFER] Linux fs_picker: spawning zenity failed: " << e.what();
      return std::nullopt;
    }

    // zenity prints one line of output (selected path) then exits.  Reading
    // before wait() is fine since the pipe buffer holds the small string.
    std::string path_str;
    std::getline(out_stream, path_str);

    child_proc.wait();
    int exit_code = child_proc.exit_code();

    // zenity exit codes:
    //   0 = OK (selection made; stdout has the path)
    //   1 = user cancelled (no error, no log)
    //   5 = timeout (not used unless --timeout)
    //   other = backend error (display unavailable, etc.) → warn
    if (exit_code == 1) {
      BOOST_LOG(debug) << "[VIPLE-XFER] Linux fs_picker: user cancelled";
      return std::nullopt;
    }
    if (exit_code != 0) {
      BOOST_LOG(warning) << "[VIPLE-XFER] Linux fs_picker: zenity exit=" << exit_code;
      return std::nullopt;
    }

    if (path_str.empty()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] Linux fs_picker: zenity exit=0 but empty stdout";
      return std::nullopt;
    }
    // Defensive trim in case any version of zenity emits CRLF.
    while (!path_str.empty() && (path_str.back() == '\r' || path_str.back() == '\n')) {
      path_str.pop_back();
    }
    if (path_str.empty()) {
      BOOST_LOG(warning) << "[VIPLE-XFER] Linux fs_picker: zenity exit=0 but empty stdout after trim";
      return std::nullopt;
    }

    BOOST_LOG(info) << "[VIPLE-XFER] Linux fs_picker: picked a file (" << loggable::file(path_str) << ')';  // §REVIEW-1224 S4-4
    return std::filesystem::path(path_str);
  }

}  // namespace fs_picker
