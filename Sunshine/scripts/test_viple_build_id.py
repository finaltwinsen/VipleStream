#!/usr/bin/env python3
"""§VRDUAL-7A：build id 兩份實作的對照測試。

server 用 cmake/prep/write_viple_build_id.cmake、SteamVR driver 用
src/platform/windows/steamvr_driver/Get-VipleBuildId.ps1，兩邊各算一次 build id；算出來不同，
每一場 VR 就印一行 [VIPLE-VR-BUILDID] mismatch。這支在暫存目錄建一個小 git repo，逐步提交、改檔，
確認兩份實作每一步都得到同一個值，而且只有動到 driver／IPC 路徑的提交才會改變它。

用法：python scripts/test_viple_build_id.py [--cmake <cmake>] [--git-dir <含 git 的目錄>]...
  --git-dir 可以給多次：每個都放到 PATH 最前面跑一輪（Windows 上 MSYS2 的 git 與 Git for Windows 各一輪）。
沒有 PowerShell 的平台只測 cmake 那一份。結束碼 0＝全部通過。
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
SUNSHINE = os.path.dirname(HERE)
CMAKE_SCRIPT = os.path.join(SUNSHINE, 'cmake', 'prep', 'write_viple_build_id.cmake')
PS_SCRIPT = os.path.join(SUNSHINE, 'src', 'platform', 'windows', 'steamvr_driver', 'Get-VipleBuildId.ps1')

failures = []


def run(cmd, cwd=None, env=None, check=True):
    p = subprocess.run(cmd, cwd=cwd, env=env, capture_output=True, text=True, encoding='utf-8', errors='replace')
    if check and p.returncode != 0:
        raise RuntimeError('%s failed (%d): %s%s' % (cmd, p.returncode, p.stdout, p.stderr))
    return p.stdout.strip()


def write(root, rel, text):
    path = os.path.join(root, *rel.split('/'))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8', newline='\n') as f:
        f.write(text)


class Fixture:
    def __init__(self, env, cmake, shells):
        self.env = env
        self.cmake = cmake
        self.shells = shells
        self.tmp = tempfile.mkdtemp(prefix='viple_bid_')
        self.root = os.path.join(self.tmp, 'repo')
        self.sunshine = os.path.join(self.root, 'Sunshine')
        os.makedirs(self.sunshine)
        self.git('init', '-q')
        self.git('config', 'user.email', 'test@example.invalid')
        self.git('config', 'user.name', 'test')
        self.git('config', 'core.autocrlf', 'false')
        self.git('config', 'commit.gpgsign', 'false')

    def close(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def git(self, *args):
        return run([shutil.which('git', path=self.env['PATH']) or 'git', '-C', self.root] + list(args), env=self.env)

    def commit(self, msg):
        self.git('add', '-A')
        self.git('commit', '-q', '-m', msg)
        return self.git('rev-parse', 'HEAD')[:12]

    def cmake_id(self, sunshine=None):
        out = os.path.join(self.tmp, 'gen', 'viple_build_id_gen.h')
        if os.path.exists(out):
            os.remove(out)
        run([self.cmake, '-DSOURCE_DIR=' + (sunshine or self.sunshine).replace('\\', '/'), '-DOUT=' + out.replace('\\', '/'),
             '-P', CMAKE_SCRIPT], env=self.env)
        text = open(out, encoding='utf-8').read()
        packed = re.search(r'#define VIPLE_BUILD_ID_PACKED (0x[0-9A-Fa-f]+)ull', text).group(1)
        ident = re.search(r'#define VIPLE_BUILD_ID_TEXT "([^"]*)"', text).group(1)
        return packed, ident

    def ps_ids(self, sunshine=None):
        out = []
        for shell in self.shells:
            line = run([shell, '-NoProfile', '-ExecutionPolicy', 'Bypass', '-Command',
                        "$ErrorActionPreference = 'Stop'; $r = & '%s' -SunshineDir '%s'; Write-Output ($r.Packed + ' ' + $r.Text)"
                        % (PS_SCRIPT, sunshine or self.sunshine)], env=self.env)
            packed, ident = line.split()[-2:]
            out.append((shell, packed, ident))
        return out

    def expect(self, step, want_text):
        want_packed = '0x8000000000000000'
        if want_text != 'unknown':
            want_packed = ('0xC000' if want_text.endswith('-dirty') else '0x8000') + want_text[:12]
        got = [('cmake',) + self.cmake_id()] + self.ps_ids()
        for who, packed, ident in got:
            ok = ident == want_text and packed.lower() == want_packed.lower()
            print('  %-4s %-34s %-10s %s %s' % ('ok' if ok else 'FAIL', step, os.path.basename(who), packed, ident))
            if not ok:
                failures.append('%s [%s]: got %s %s, want %s %s' % (step, who, packed, ident, want_packed, want_text))


def scenario(env, cmake, shells):
    fx = Fixture(env, cmake, shells)
    try:
        write(fx.root, 'Sunshine/src/vr/vr_ipc_abi.h', '// abi 1\n')
        write(fx.root, 'Sunshine/src/platform/windows/steamvr_driver/driver_main.cpp', '// driver 1\n')
        write(fx.root, 'Sunshine/src/platform/windows/steamvr_driver/driver_version.h', '// 1.0.1\n')
        write(fx.root, 'Sunshine/src/platform/linux/vr_linux.cpp', '// linux 1\n')
        write(fx.root, 'Sunshine/CMakeLists.txt', '# 1.0.1\n')
        write(fx.root, 'moonlight-qt/app/main.cpp', '// client 1\n')
        write(fx.root, 'version.json', '{"v": 1}\n')
        c1 = fx.commit('initial')
        fx.expect('initial commit', c1)

        # 升版號（version.ps1 會改 driver_version.h）不改變 build id：還沒提交時不算 dirty，提交之後也還是原本的值。
        # 這樣「升版號 → 開始建置 → 建到一半才提交」時 server 與 driver 仍然相同。
        write(fx.root, 'Sunshine/CMakeLists.txt', '# 1.0.2\n')
        write(fx.root, 'Sunshine/src/platform/windows/steamvr_driver/driver_version.h', '// 1.0.2\n')
        write(fx.root, 'version.json', '{"v": 2}\n')
        fx.expect('version bump, not committed', c1)
        fx.commit('bump version')
        fx.expect('version bump commit', c1)
        bump = c1
        # 2026-12-05 host log 的案例：bump 版號的提交之後，接一個只改 Linux 檔的提交。
        write(fx.root, 'Sunshine/src/platform/linux/vr_linux.cpp', '// linux 2\n')
        fx.commit('linux only')
        fx.expect('later Sunshine commit elsewhere', bump)
        write(fx.root, 'moonlight-qt/app/main.cpp', '// client 2\n')
        fx.commit('client only')
        fx.expect('later client commit', bump)

        # 範圍外的未提交改動與沒追蹤的檔不算 dirty
        write(fx.root, 'moonlight-qt/app/main.cpp', '// client 3 (uncommitted)\n')
        write(fx.root, 'Sunshine/src/platform/linux/vr_linux.cpp', '// linux 3 (uncommitted)\n')
        write(fx.root, 'Sunshine/src/vr/untracked_note.txt', 'untracked\n')
        fx.expect('dirty outside the paths', bump)

        # 範圍內的未提交改動 → dirty
        write(fx.root, 'Sunshine/src/vr/vr_ipc_abi.h', '// abi 2 (uncommitted)\n')
        fx.expect('dirty inside the paths', bump + '-dirty')

        os.remove(os.path.join(fx.root, 'Sunshine', 'src', 'vr', 'untracked_note.txt'))
        c4 = fx.commit('abi 2 and the rest')
        fx.expect('commit touching the paths', c4)

        # 不在 git 工作樹裡 → unknown（兩邊都 unknown 時握手視為相同）
        outside = os.path.join(fx.tmp, 'plain', 'Sunshine')
        os.makedirs(os.path.join(outside, 'src', 'vr'))
        env2 = dict(env)
        env2['GIT_CEILING_DIRECTORIES'] = fx.tmp
        fx.env = env2
        got = [('cmake',) + fx.cmake_id(outside)] + [(s, p, t) for s, p, t in fx.ps_ids(outside)]
        for who, packed, ident in got:
            ok = ident == 'unknown' and packed.lower() == '0x8000000000000000'
            print('  %-4s %-34s %-10s %s %s' % ('ok' if ok else 'FAIL', 'outside a git work tree', os.path.basename(who), packed, ident))
            if not ok:
                failures.append('outside a git work tree [%s]: got %s %s' % (who, packed, ident))
    finally:
        fx.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--cmake', default=shutil.which('cmake') or 'cmake')
    ap.add_argument('--git-dir', action='append', default=[])
    args = ap.parse_args()

    shells = []
    if os.name == 'nt':
        for name in ('powershell', 'pwsh'):
            path = shutil.which(name)
            if path:
                shells.append(path)

    # 兩份實作的路徑清單要一樣
    cm = open(CMAKE_SCRIPT, encoding='utf-8').read()
    ps = open(PS_SCRIPT, encoding='utf-8-sig').read()
    cm_paths = re.search(r'set\(VIPLE_BID_PATHS ([^)]*)\)', cm).group(1).split()
    ps_paths = re.findall(r"'([^']+)'", re.search(r'\$VipleBuildIdPaths = @\(([^)]*)\)', ps).group(1))
    ok = cm_paths == ps_paths and len(cm_paths) > 0
    print('  %-4s path lists match: %s' % ('ok' if ok else 'FAIL', cm_paths))
    if not ok:
        failures.append('path lists differ: cmake %s, powershell %s' % (cm_paths, ps_paths))

    rounds = args.git_dir or [None]
    for git_dir in rounds:
        env = dict(os.environ)
        if git_dir:
            env['PATH'] = git_dir + os.pathsep + env['PATH']
        print('git: %s' % run([shutil.which('git', path=env['PATH']) or 'git', '--version'], env=env))
        scenario(env, args.cmake, shells)

    if failures:
        print('FAILED (%d)' % len(failures))
        for f in failures:
            print('  ' + f)
        return 1
    print('PASSED')
    return 0


if __name__ == '__main__':
    sys.exit(main())
