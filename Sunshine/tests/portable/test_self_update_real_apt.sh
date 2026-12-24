#!/bin/bash
# 在丟棄式容器裡用真的 apt／dpkg 跑主機的更新 helper（假工具的版本是 test_self_update_helper_deb.sh）。
# 套件是名稱相同的空殼，只看「裝不了時舊版留著、裝到一半修得好」。把 self-update-helper.sh 與 layout-common.sh
# 放進同一個資料夾，掛成 /h：
#   podman run --rm -v <資料夾>:/h:ro docker.io/library/ubuntu:26.04 bash /h/test_self_update_real_apt.sh
# ⚠ 會改系統的 dpkg 狀態、移走 apt-get，只能在容器裡跑。
if [ ! -f /run/.containerenv ] && [ ! -f /.dockerenv ]; then
  echo "run this in a throw-away container only" >&2
  exit 2
fi
FAILS=0
export DEBIAN_FRONTEND=noninteractive; H=/usr/libexec/vs; mkdir -p $H; cp /h/self-update-helper.sh $H/self-update; cp /h/layout-common.sh $H/; chmod 755 $H/*; mkdir -p /t; cd /t
mk() { # 名稱 版號 depends 檔名 [壞程式]
 rm -rf p; mkdir -p p/DEBIAN p/usr/bin; printf 'Package: %s\nVersion: %s\nArchitecture: amd64\nMaintainer: t <t@example.invalid>\nDescription: t\n%s' "$1" "$2" "${3:+Depends: $3
}" > p/DEBIAN/control
 if [ "$1" = viplestream-server ]; then printf '#!/bin/sh\necho "VipleStream %s"\n%s\n' "$2" "${5:-exit 0}" > p/usr/bin/viplestream-server; chmod 755 p/usr/bin/viplestream-server; else mkdir -p p/usr/share/$1; echo x > p/usr/share/$1/f; fi
 dpkg-deb -b --root-owner-group p "$4" >/dev/null; }
run() { timeout 200 $H/self-update "/t/$1" "$(sha256sum /t/$1 | cut -d' ' -f1)" "${2:-0}" > /t/out 2>&1; RC=$?; }
st() { echo "$(dpkg-query -W -f='${db:Status-Abbrev}|${Version}' viplestream-server 2>/dev/null) / $(/usr/bin/viplestream-server 2>/dev/null | head -1)"; }
ck() { if [ "$RC" = "$2" ] && [ "$(st)" = "$3" ]; then echo "PASS $1 rc=$RC [$(st)]"; else FAILS=$((FAILS+1)); echo "FAIL $1 rc=$RC want=$2 [$(st)] want=[$3]"; tail -6 /t/out; fi; echo "     last: $(tail -1 /t/out | cut -c1-170)"; }
mk viplestream-server 2.1.204 "libc6" v204.deb; mk viplestream-server 2.1.205 "libc6 (>= 9.9)" bad.deb; mk viplestream-server 2.1.206 "libc6" v206.deb; mk viplestream-server 2.1.207 "libc6" nostart.deb 'exit 3'; mk viplestream-server 2.1.208 "libc6" v208.deb; mk brokenpkg 1 "no-such-package-xyz" broken.deb
run v204.deb; ck first-install 0 "ii |2.1.204 / VipleStream 2.1.204"
run bad.deb; ck unmet-dependency 7 "ii |2.1.204 / VipleStream 2.1.204"
dpkg --unpack v206.deb >/dev/null 2>&1; echo "     (half state: $(st))"; run v206.deb; ck repair-half-same 0 "ii |2.1.206 / VipleStream 2.1.206"
dpkg --unpack v206.deb >/dev/null 2>&1; run v208.deb; ck repair-half-newer 0 "ii |2.1.208 / VipleStream 2.1.208"
hx() { sed -i '/^Package: viplestream-server$/,/^$/s/^Status: .*/Status: install '"$1"'/' /var/lib/dpkg/status; }
hx "reinstreq half-installed"; echo "     (state: $(st))"; run v208.deb; ck repair-reinstreq-same 0 "ii |2.1.208 / VipleStream 2.1.208"
dpkg -P viplestream-server >/dev/null 2>&1; run v204.deb; hx "reinstreq half-installed"; run v206.deb; ck repair-reinstreq-newer 0 "ii |2.1.206 / VipleStream 2.1.206"
hx "ok half-configured"; run v206.deb; ck repair-halfconf-same 0 "ii |2.1.206 / VipleStream 2.1.206"
run v206.deb 1; ck reinstall-same 0 "ii |2.1.206 / VipleStream 2.1.206"
dpkg -P viplestream-server >/dev/null 2>&1; run v204.deb
dpkg -i broken.deb >/dev/null 2>&1; run v206.deb; ck other-package-broken 2 "ii |2.1.204 / VipleStream 2.1.204"; dpkg -P --force-all brokenpkg >/dev/null 2>&1
run nostart.deb; ck does-not-start 5 "ii |2.1.207 / VipleStream 2.1.207"
dpkg -P viplestream-server >/dev/null 2>&1; run v204.deb; mv /usr/bin/apt-get /usr/bin/apt-get.off
run bad.deb; ck no-apt-unmet 7 "ii |2.1.204 / VipleStream 2.1.204"; run v206.deb; ck no-apt-ok 0 "ii |2.1.206 / VipleStream 2.1.206"
echo "real apt helper test: $FAILS failed"
[ "$FAILS" = 0 ]
