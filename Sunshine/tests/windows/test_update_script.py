#!/usr/bin/env python3
"""Windows 更新腳本（src/self_update.cpp 內嵌的 kWindowsScript）與安裝程式檢查更新鎖的行為測試。

  python test_update_script.py [--work <資料夾>] [--source <self_update.cpp>] [--jobs N] [情境 …]

不進單元測試：腳本是 PowerShell，要真的搬檔案才驗得到。改到內嵌腳本時手動跑。全部通過回 0。
只動 --work（不給就開新的暫存資料夾）底下自己做的假安裝目錄。服務、登錄機碼與 server 都是假的，
不監聽任何連接埠、不需要系統管理員，也不碰這台真正安裝的那一份。
需要 Windows PowerShell 5.1 與 .NET Framework 附的 csc.exe（Windows 內建）。
"""
import argparse
import concurrent.futures
import hashlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import zipfile

HERE = pathlib.Path(__file__).resolve().parent
SUNSHINE = HERE.parent.parent
WINDIR = os.environ.get('SystemRoot', r'C:\Windows')
POWERSHELL = os.path.join(WINDIR, r'System32\WindowsPowerShell\v1.0\powershell.exe')
CSC = os.path.join(WINDIR, r'Microsoft.NET\Framework64\v4.0.30319\csc.exe')
NO_WINDOW = 0x08000000 | 0x00004000  # CREATE_NO_WINDOW｜BELOW_NORMAL_PRIORITY_CLASS

# 假的 server：--version 印版號（UT_PROBE 是「還要失敗幾次」的檔）；其他情況照 config\fake.cfg 活著或馬上結束
FAKE_SERVER = r'''
using System; using System.IO; using System.Threading;
static class P {
  static int Main(string[] a) {
    const string ver = "@VER@";
    if (a.Length > 0 && a[0] == "--version") {
      string f = Environment.GetEnvironmentVariable("UT_PROBE");
      if (!string.IsNullOrEmpty(f)) {
        int left = int.Parse(File.ReadAllText(f));
        if (left > 0) { File.WriteAllText(f, (left - 1).ToString()); return 5; }
      }
      Console.WriteLine("[2026-01-01 00:00:00.000]: Info: VipleStream-Server version: " + ver + " commit: ");
      return 0;
    }
    string cfg = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "config", "fake.cfg");
    if (File.Exists(cfg) && File.ReadAllText(cfg).Contains("exit " + ver)) return 3;
    Thread.Sleep(120000);
    return 0;
  }
}
'''

# 測試用的掛鉤：服務是假的、指定的那一步直接結束自己（＝斷電）
HOOK = r'''
function Stop-Here([string]$where) {
    if ($env:UT_KILL -eq $where) { [Diagnostics.Process]::GetCurrentProcess().Kill(); Start-Sleep -Seconds 30 }
}
$script:fakeState = 'Running'
$script:startFails = [int]$env:UT_START_FAILS
function Get-Service { param([string]$Name, $ErrorAction) return [pscustomobject]@{ Name = $Name; Status = $script:fakeState } }
function Stop-Service { param([string]$Name, [switch]$Force, $ErrorAction)
    Get-InstallProcess @('viplestream-server') | Stop-Process -Force -ErrorAction SilentlyContinue
    $script:fakeState = 'Stopped'
}
function Start-Service { param([string]$Name, $ErrorAction)
    if ($script:startFails -gt 0) { $script:startFails--; throw 'the fake service cannot be started' }
    $script:fakeState = 'Running'
    Start-Process -FilePath (Join-Path $InstallPath 'viplestream-server.exe') -WorkingDirectory $InstallPath -WindowStyle Hidden
}
'''


def embedded_script(source):
    text = pathlib.Path(source).read_text('utf-8-sig')
    start = text.index('R"PS1(', text.index('kWindowsScript')) + 6
    return text[start:text.index(')PS1"', start)]


def patched_script(source):
    """每一個取代都核對出現次數：腳本改了而這裡沒跟上時直接失敗，不會悄悄測到別的東西。"""
    text = embedded_script(source)

    def rep(old, new, count=1):
        nonlocal text
        found = text.count(old)
        if found != count:
            raise SystemExit(f'test_update_script.py needs updating: {old[:70]!r} found {found} times, expected {count}')
        text = text.replace(old, new)

    rep(r"'HKLM:\Software\Microsoft\Windows\CurrentVersion\Uninstall\VipleStreamServer'", r"'HKLM:\Software\VipleStreamUnitTest\None'")
    rep('$serviceMode = $false\ntry {\n    $imagePath', '$serviceMode = $true\ntry {\n    $imagePath')
    rep('$needAdmin = $serviceMode\n', '$needAdmin = $false\n')
    rep('[int]$baseSeconds = 90, [int]$maxSeconds = 180, [int]$stableSeconds = 10, [int]$aliveSeconds = 30',
        '[int]$baseSeconds = 4, [int]$maxSeconds = 8, [int]$stableSeconds = 1, [int]$aliveSeconds = 2')
    rep('.TotalSeconds -ge 60) { $stableBefore', '.TotalSeconds -ge 0) { $stableBefore')
    rep('$renamed $created $ts $false 60\n', '$renamed $created $ts $false 6\n')
    rep("$ErrorActionPreference = 'Stop'\ntry { New-Item", HOOK + "$ErrorActionPreference = 'Stop'\ntry { New-Item")
    rep("    Set-Phase 'restarting'\n", "    Set-Phase 'restarting'\n    Stop-Here 'placed'\n")
    # 測試不去讀 phase：Python 開著它的時候，腳本會因為共用違規而寫不進去
    rep("    Set-Phase 'verifying'\n", "    Set-Phase 'verifying'\n    [IO.File]::WriteAllText((Join-Path $InstallPath 'config\\ut_checking'), 'x')\n    Stop-Here 'verifying'\n")
    # 服務程式的路徑上有沒有空檔：把那幾毫秒拉長到看得見
    rep('    else { Move-Item -LiteralPath $src -Destination $dst -Force -ErrorAction Stop }\n',
        '    else { Move-Item -LiteralPath $src -Destination $dst -Force -ErrorAction Stop }\n'
        "    if ($env:UT_SLOW -and $src -match 'viplestream-svc') { Start-Sleep -Milliseconds 400 }\n")
    return text


def sha256(path):
    return hashlib.sha256(pathlib.Path(path).read_bytes()).hexdigest()


class Bench:
    def __init__(self, work, source):
        self.work = pathlib.Path(work)
        self.script = self.work / 'self_update_test.ps1'
        # 內容要跟正式的一樣帶 BOM，5.1 才不會用系統字碼頁讀
        self.script.write_bytes(b'\xef\xbb\xbf' + patched_script(source).replace('\n', '\r\n').encode('utf-8'))
        self.exe = {}
        for ver in ('1.0.1', '1.0.2', '1.0.3'):
            src, out = self.work / f'fake-{ver}.cs', self.work / f'fake-{ver}.exe'
            src.write_text(FAKE_SERVER.replace('@VER@', ver), 'utf-8')
            subprocess.run([CSC, '/nologo', '/target:winexe', f'/out:{out}', str(src)], check=True, creationflags=NO_WINDOW)
            self.exe[ver] = out.read_bytes()

    def files(self, ver):
        return {
            'viplestream-server.exe': self.exe[ver], 'viplestream-svc.exe': self.exe[ver], 'audio-info.exe': f'audio {ver}'.encode(),
            r'assets\web\index.html': f'html {ver}'.encode(), rf'assets\web\assets\app-{ver}.js': b'js', r'vr\layer.dll': f'vr {ver}'.encode(),
        }


class Case:
    """一個假的安裝目錄（路徑含空格、單引號與非英文字元），裝著 1.0.1。"""

    def __init__(self, bench, number):
        self.bench = bench
        self.dir = bench.work / f"{number} it's 測試" / 'VipleStream-Server'
        self.write(bench.files('1.0.1'))
        self.write({r'tools\viplestream-svc.exe': bench.exe['1.0.1'], 'notes.txt': b'mine'})
        (self.dir / 'config').mkdir()

    def write(self, files):
        for rel, data in files.items():
            path = self.dir / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)

    def config(self, name):
        path = self.dir / 'config' / name
        return path.read_text('utf-8', 'replace').strip() if path.exists() else None

    def log(self):
        return self.config('self_update.log') or ''

    def start(self, rel='viplestream-server.exe'):
        return subprocess.Popen([str(self.dir / rel)], cwd=self.dir, creationflags=NO_WINDOW)

    def run(self, args, env):
        full = {k: v for k, v in os.environ.items() if not k.startswith('UT_')}
        full.update({k: str(v) for k, v in env.items()})
        done = subprocess.run([POWERSHELL, '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-File', *map(str, args)],
                              cwd=self.dir, env=full, creationflags=NO_WINDOW, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        return done.returncode

    def update(self, ver, **env):
        work = self.dir / 'config' / 'update'
        work.mkdir(parents=True, exist_ok=True)
        package = work / f'VipleStream-Server-{ver}-windows-x64.zip'
        with zipfile.ZipFile(package, 'w') as z:
            for rel, data in self.bench.files(ver).items():
                z.writestr(rel.replace('\\', '/'), data)
        script = work / 'self_update.ps1'
        shutil.copyfile(self.bench.script, script)
        return self.run([script, '-ZipPath', package, '-InstallPath', self.dir, '-WorkDir', work, '-ServiceName', 'VipleStreamUnitTestNoService',
                         '-Version', ver, '-Sha256', sha256(package), '-ScriptSha256', sha256(script), '-PhaseFile', work / 'phase'], env)

    def recover(self, **env):
        """開機：服務程式看到還要還原的記錄時做的事"""
        return self.run([self.dir / r'config\update\recover.ps1', '-InstallPath', self.dir, '-RecoverOnly'], env)

    def when(self, rel, text, action):
        """另一條執行緒等 rel 這個檔的內容出現 text，再做 action"""
        def wait():
            for _ in range(3000):
                try:
                    found = text in (self.dir / rel).read_text('utf-8')
                except OSError:
                    found = False
                if found:
                    return action()
                time.sleep(0.02)
        thread = threading.Thread(target=wait)
        thread.start()
        return thread

    def when_checking(self, action):
        return self.when(r'config\ut_checking', 'x', action)

    def kill(self):
        # 只收這個假安裝目錄底下的行程
        prefix = str(self.dir).replace("'", "''")
        subprocess.run([POWERSHELL, '-NoProfile', '-NonInteractive', '-Command',
                        "Get-Process viplestream-server,viplestream-svc -ErrorAction SilentlyContinue | Where-Object { $_.Path -and "
                        f"$_.Path.StartsWith('{prefix}\\', 'OrdinalIgnoreCase') }} | ForEach-Object {{ $_.Kill(); [void]$_.WaitForExit(5000) }}"],
                       creationflags=NO_WINDOW, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    # ---- 檢查 ----
    def installed(self):
        """目前裝著哪一版：每個檔都要一致，否則回 mixed"""
        for ver in self.bench.exe:
            want = dict(self.bench.files(ver))
            want[r'tools\viplestream-svc.exe'] = self.bench.exe[ver]
            if all((self.dir / rel).is_file() and (self.dir / rel).read_bytes() == data for rel, data in want.items()):
                return ver
        return 'mixed'

    def check(self, what, got, want):
        if got != want:
            raise AssertionError(f'{what}: got {got!r}, expected {want!r}\n' + self.log())


def bad(case):
    text = case.config('self_update.bad')
    return text.split()[0] if text else None


def busy_folder(c):
    """要搬走 assets\\ 的那一刻有人開著裡面的檔，1 秒後放開：等一下就好，不可以整次失敗。"""
    handle = open(c.dir / r'assets\web\index.html', 'rb')

    def release():
        time.sleep(1)
        handle.close()
    # 記錄先寫、檔案後動：看到這一行就是正要搬
    thread = c.when(r'config\self_update.swap', 'assets.old', release)
    c.check('exit code', c.update('1.0.2'), 0)
    thread.join()
    c.check('files', c.installed(), '1.0.2')
    c.check('result', c.config('self_update.result'), '1.0.2')
    c.check('record left', c.config('self_update.swap'), None)
    c.check('user file', (c.dir / 'notes.txt').read_bytes(), b'mine')


def folder_never_released(c):
    """一直開著就換回舊版，而且結果檔說得出原因。"""
    with open(c.dir / r'assets\web\index.html', 'rb'):
        c.check('exit code', c.update('1.0.2'), 1)
    c.check('files', c.installed(), '1.0.1')
    c.check('result', c.config('self_update.result'), 'FAILED cannot move assets aside; a file in it may be in use')
    c.check('bad', bad(c), None)


def reinstalled_while_checking(c):
    """確認期間有人重新安裝了另一版（舊的安裝程式、手動解壓縮不看更新鎖）：不可以把舊檔搬回來。"""
    (c.dir / r'config\fake.cfg').write_text('exit 1.0.2')  # 假的 server 啟動時就讀，要先寫好
    c.start()

    def reinstall():
        time.sleep(0.5)
        c.kill()
        c.write(c.bench.files('1.0.3'))
        c.write({r'tools\viplestream-svc.exe': c.bench.exe['1.0.3']})
    thread = c.when_checking(reinstall)
    c.check('exit code', c.update('1.0.2'), 1)
    thread.join()
    c.check('files', c.installed(), '1.0.3')
    c.check('record left', c.config('self_update.swap'), None)
    c.check('bad', bad(c), None)
    c.check('result', c.config('self_update.result'), None)


def new_server_removed(c):
    """新的執行檔不見了（例如被防毒隔離）不是重新安裝：要換回舊版。"""
    (c.dir / r'config\fake.cfg').write_text('exit 1.0.2')  # 假的 server 啟動時就讀，要先寫好
    c.start()

    def remove():
        time.sleep(0.5)
        (c.dir / 'viplestream-server.exe').unlink()
    thread = c.when_checking(remove)
    c.check('exit code', c.update('1.0.2'), 1)
    thread.join()
    c.check('files', c.installed(), '1.0.1')
    c.check('bad', bad(c), '1.0.2')


def service_program_always_there(c):
    """開機還原時服務程式正在執行：換回舊版的過程中，它的路徑上隨時都要有完整的檔案。"""
    c.update('1.0.2', UT_KILL='verifying')
    c.kill()
    path = c.dir / r'tools\viplestream-svc.exe'
    c.check('service program before', path.read_bytes() == c.bench.exe['1.0.2'], True)
    running = c.start(r'tools\viplestream-svc.exe')
    missing, stop = [], threading.Event()

    def watch():
        while not stop.is_set():
            if not path.exists():
                missing.append(time.time())
            time.sleep(0.002)
    thread = threading.Thread(target=watch)
    thread.start()
    rc = c.recover(UT_SLOW=1)
    stop.set()
    thread.join()
    c.check('exit code', rc, 0)
    c.check('service program still running', running.poll(), None)
    c.check('times the service program was missing', len(missing), 0)
    c.check('files', c.installed(), '1.0.1')


def service_cannot_start(c):
    """新版的服務啟動不了：換回舊版，而且記成壞的，不可以每天再試一次。"""
    c.start()
    c.check('exit code', c.update('1.0.2', UT_START_FAILS=1), 1)
    c.check('files', c.installed(), '1.0.1')
    c.check('bad', bad(c), '1.0.2')
    c.check('record left', c.config('self_update.swap'), None)


def service_cannot_start_unsteady(c):
    """更新前就沒有活得穩的 server：照樣換回舊版，但不能怪新版。"""
    c.check('exit code', c.update('1.0.2', UT_START_FAILS=1), 1)
    c.check('files', c.installed(), '1.0.1')
    c.check('bad', bad(c), None)


def interrupted_twice(c):
    """新版啟動之後斷電：第一次可能只是剛好，同一版第二次才算壞的。"""
    for ver, want_note, want_bad in (('1.0.2', '1.0.2', None), ('1.0.3', '1.0.3', None), ('1.0.2', '1.0.2', None), ('1.0.2', None, '1.0.2')):
        c.update(ver, UT_KILL='verifying')
        c.kill()
        c.check('files after the power cut', c.installed(), ver)
        c.check('recover', c.recover(), 0)
        c.check('files after recovery', c.installed(), '1.0.1')
        c.check('interrupted version', c.config('self_update.interrupted'), want_note)
        c.check('bad', bad(c), want_bad)


def interrupted_before_start(c):
    """新版還沒啟動就斷電：跟新版無關，不記。"""
    c.update('1.0.2', UT_KILL='placed')
    c.check('recover', c.recover(), 0)
    c.check('files', c.installed(), '1.0.1')
    c.check('interrupted version', c.config('self_update.interrupted'), None)


def success_forgets_the_interruption(c):
    """斷電過一次，之後裝成功：之前那一次不再算數。"""
    c.update('1.0.2', UT_KILL='verifying')
    c.kill()
    c.recover()
    c.check('interrupted version', c.config('self_update.interrupted'), '1.0.2')
    c.check('exit code', c.update('1.0.2'), 0)
    c.check('files', c.installed(), '1.0.2')
    c.check('interrupted version', c.config('self_update.interrupted'), None)
    c.check('bad', bad(c), None)


def probe_fails(c, times, rc, files, want_bad):
    counter = c.dir / r'config\probe'
    counter.write_text(str(times))
    c.check('exit code', c.update('1.0.2', UT_PROBE=counter), rc)
    c.check('files', c.installed(), files)
    c.check('bad', bad(c), want_bad)


def probe_fails_once(c):
    """試跑失敗一次可能是記憶體不足或正在關機：再試一次就好。"""
    probe_fails(c, 1, 0, '1.0.2', None)


def probe_fails_twice(c):
    probe_fails(c, 2, 10, '1.0.1', '1.0.2')


def record_cannot_be_deleted(c):
    """確認成功但記錄刪不掉（有人開著）：要寫明不必還原，下次開機才不會換回舊版。"""
    held = []
    thread = c.when_checking(lambda: held.append(open(c.dir / r'config\self_update.swap', 'rb')))
    c.check('exit code', c.update('1.0.2'), 0)
    thread.join()
    c.kill()
    held[0].close()
    c.check('last line of the record', (c.dir / r'config\self_update.swap').read_text('utf-8').split('\n')[-2], 'S\t\t')
    c.check('recover', c.recover(), 0)
    c.check('files', c.installed(), '1.0.2')


def installer_waits_for_the_updater(c):
    """安裝程式檢查更新鎖的那一段指令：只有真的有人拿著才算忙。"""
    nsi = (SUNSHINE / 'src_assets/windows/installer/viplestream-server-setup.nsi').read_text('utf-8')
    macro = nsi[nsi.index('!macro VIPLE_WAIT_UPDATE_LOCK'):]
    command = re.search(r'!insertmacro PS_STACK "(.*)"\n', macro[:macro.index('!macroend')]).group(1).replace('$$', '$')

    def ask():
        env = dict(os.environ, VIPLE_INSTDIR=str(c.dir))
        return subprocess.run([POWERSHELL, '-NoProfile', '-NonInteractive', '-ExecutionPolicy', 'Bypass', '-Command', command],
                              env=env, creationflags=NO_WINDOW, stdout=subprocess.PIPE).stdout.decode().strip()
    lock = c.dir / r'config\self_update.lock'
    c.check('no lock file', ask(), 'ok')
    c.check('lock file created by the check', lock.exists(), False)
    lock.write_bytes(b'')
    c.check('nobody holds it', ask(), 'ok')
    # 真的更新腳本握著鎖的時候問一次
    answer = []
    thread = c.when_checking(lambda: answer.append(ask()))
    (c.dir / r'config\fake.cfg').write_text('exit 1.0.2')
    c.update('1.0.2')
    thread.join()
    c.check('an update is running', answer, ['busy'])
    c.check('after the update', ask(), 'ok')


CASES = [busy_folder, folder_never_released, reinstalled_while_checking, new_server_removed, service_program_always_there, service_cannot_start,
         service_cannot_start_unsteady, interrupted_twice, interrupted_before_start, success_forgets_the_interruption, probe_fails_once,
         probe_fails_twice, record_cannot_be_deleted, installer_waits_for_the_updater]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--work', help='folder for the fake installs (default: a new temporary folder)')
    parser.add_argument('--source', default=SUNSHINE / 'src/self_update.cpp')
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('cases', nargs='*')
    args = parser.parse_args()
    if os.name != 'nt':
        raise SystemExit('this test needs Windows')
    if args.work:
        os.makedirs(args.work, exist_ok=True)
    base = tempfile.mkdtemp(prefix='vu-', dir=args.work)
    if len(base) > 150:
        # 解壓縮的暫存資料夾還會再加約 100 個字元；超過 260 時假的 server 開不起來，結果沒有意義
        os.rmdir(base)
        raise SystemExit(f'the work folder path is too long: {base}')
    sys.stdout.reconfigure(errors='replace')
    bench = Bench(base, args.source)

    def one(func):
        case = Case(bench, CASES.index(func))
        try:
            func(case)
            return func.__name__, ''
        except Exception as ex:  # 一個情境壞了，其他的照跑
            return func.__name__, f'{type(ex).__name__}: {ex}'
        finally:
            case.kill()

    chosen = [f for f in CASES if not args.cases or f.__name__ in args.cases]
    failed = 0
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        for name, error in pool.map(one, chosen):
            failed += bool(error)
            print(('FAIL ' if error else 'ok   ') + name + ('\n' + error if error else ''), flush=True)
    shutil.rmtree(base, ignore_errors=True)
    print(f'{len(chosen) - failed}/{len(chosen)} passed')
    return 1 if failed or not chosen else 0


if __name__ == '__main__':
    sys.exit(main())
