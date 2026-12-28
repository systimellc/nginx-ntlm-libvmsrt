#!/bin/bash
# Copyright (C) Bruli, 2026
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 2.1 of the License, or (at your option) any later version.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# Lesser General Public License for more details.
#
# You should have received a copy of the GNU Lesser General Public
# License along with this library; if not, see
# <https://www.gnu.org/licenses/>.
#
# SPDX-License-Identifier: LGPL-2.1-or-later

# test_tools.sh -- tests tools/install-prereqs.sh and
# tools/build-nginx-module.sh without touching the machine, as on Debian 13
# (trixie) and on Ubuntu 26.04 (resolute).
#
# apt-get, apt-cache, dpkg-query, dpkg-shlibdeps and nginx are mocks; the
# nginx tree is a stand-in whose configure sources nginx/config exactly as
# nginx does and links a stand-in module with the real VMSRT and the
# module's linker flags. gcc, make, binutils,
# dpkg-deb and dpkg-buildflags are the real ones. Needs no root, no network.

set -uo pipefail
export LC_ALL=C

HERE=$(cd -- "$(dirname -- "$0")" && pwd)
# the project's tree: this script is in its test/
ROOT=$(cd -- "$HERE/.." && pwd)
VMSRT=${VMSRT:-$ROOT/vmsrt}
VMSRT=$(cd -- "$VMSRT" && pwd)
INSTALLER=$ROOT/tools/install-prereqs.sh
BUILDER=$ROOT/tools/build-nginx-module.sh

W=$(mktemp -d)
trap '[ -n "${KEEP_W:-}" ] || rm -rf -- "$W"' EXIT
fails=0
checks=0

check() {        # check DESCRIPTION COMMAND...
    local d=$1; shift
    checks=$((checks + 1))
    if "$@"; then :; else
        printf 'FAIL: %s\n' "$d" >&2
        fails=$((fails + 1))
    fi
}
has()    { grep -q -- "$1" "$2"; }
hasnt()  { ! grep -q -- "$1" "$2"; }

SIG=8,4,8,0000111111010111001110111111000110
NGX_V=1.26.3
PKG_V=1.26.3-3+deb13u7
ABI=nginx-abi-1.26.3-1

# ---- stand-ins --------------------------------------------------------------
mkdir -p "$W/bin" "$W/inc" "$W/lib" "$W/state"

# nginx binary: version, configure arguments, the signature of its modules,
# and -t: loads the module if its signature matches
make_nginx() {   # make_nginx VERSION SIGNATURE
    cat > "$W/bin/nginx" <<EOF
#!/bin/bash
: <<'SIGNATURE'
$2
SIGNATURE
case "\$1" in
    -v) echo "nginx version: nginx/$1" >&2 ;;
    -V) echo "nginx version: nginx/$1" >&2
        echo "configure arguments: \${MOCK_NGX_ARGS:-}" >&2 ;;
    -t) conf=
        while [ \$# -gt 0 ]; do [ "\$1" = -c ] && conf=\$2; shift; done
        so=\$(sed -n 's/^load_module \\(.*\\);\$/\\1/p' "\$conf")
        [ -f "\$so" ] || { echo "nginx: [emerg] dlopen() \$so failed" >&2; exit 1; }
        grep -q '^ *ip_hash;' "\$conf" && grep -q '^ *ntlm;' "\$conf" || exit 1
        strings -a "\$so" | grep -qx "$2" \\
            || { echo "nginx: [emerg] module \$so is not binary compatible" >&2; exit 1; }
        exit 0 ;;
esac
EOF
    chmod 755 "$W/bin/nginx"
}

# dpkg-query: installed packages from $W/state/installed ("name version")
cat > "$W/bin/dpkg-query" <<'EOF'
#!/bin/bash
fmt= pkg=
for a; do
    case $a in -f=*|--showformat=*) fmt=${a#*=} ;; -W|--show) ;; -*) ;; *) pkg=$a ;; esac
done
case $fmt in
    *Provides*) [ "$pkg" = nginx ] && [ -n "${MOCK_PROVIDES:-}" ] && echo "$MOCK_PROVIDES"; exit 0 ;;
esac
v=$(awk -v p="$pkg" '$1 == p { print $2 }' "$MOCK_STATE/installed" 2>/dev/null)
[ -n "$v" ] || { echo "dpkg-query: no packages found matching $pkg" >&2; exit 1; }
echo "ii  $v"
EOF

# apt-cache: candidates from $MOCK_STATE/available, sources if MOCK_SOURCES=1
cat > "$W/bin/apt-cache" <<'EOF'
#!/bin/bash
[ "$1" = policy ] || exit 1
shift; [ "${1:-}" = -- ] && shift
if [ $# -eq 0 ]; then
    echo "Package files:"
    echo " 100 /var/lib/dpkg/status"
    [ "${MOCK_SOURCES:-1}" = 1 ] && echo " 500 file:/srv/mirror/debian trixie/main amd64 Packages"
    exit 0
fi
v=$(awk -v p="$1" '$1 == p { print $2 }' "$MOCK_STATE/available")
[ -n "$v" ] || exit 0
printf '%s:\n  Installed: (none)\n  Candidate: %s\n' "$1" "$v"
EOF

# apt-get: logs its arguments; install marks packages installed
cat > "$W/bin/apt-get" <<'EOF'
#!/bin/bash
echo "apt-get $*" >> "$MOCK_STATE/apt.log"
sim=no install=no pkgs=()
for a; do
    case $a in
        -s) sim=yes ;;
        update) exit "${MOCK_UPDATE_RC:-0}" ;;
        install) install=yes ;;
        -o|-y|--no-install-recommends) ;;
        -*|DPkg::*|Dpkg::*) ;;
        *) [ $install = yes ] && pkgs+=("$a") ;;
    esac
done
for p in "${pkgs[@]}"; do
    case $p in
        /*.deb) n=$(dpkg-deb -f "$p" Package); v=$(dpkg-deb -f "$p" Version) ;;
        *) n=$p; v=$(awk -v p="$p" '$1 == p { print $2 }' "$MOCK_STATE/available") ;;
    esac
    if [ $sim = yes ]; then echo "Inst $n ($v trixie [amd64])"
    else echo "$n $v" >> "$MOCK_STATE/installed"; fi
done
EOF

cat > "$W/bin/dpkg-shlibdeps" <<'EOF'
#!/bin/bash
echo "shlibs:Depends=libc6 (>= 2.34)"
EOF
chmod 755 "$W/bin/"*
export PATH=$W/bin:$PATH MOCK_STATE=$W/state

# nginx tree as nginx-dev installs it (headers, configure, conf_flags)
make_tree() {    # make_tree DIR VERSION CONF_FLAGS|-
    local t=$1
    rm -rf "$t"
    mkdir -p "$t/src/core" "$t/auto"
    printf '#define NGINX_VERSION      "%s"\n' "$2" > "$t/src/core/nginx.h"
    [ "$3" = - ] || printf '%s\n' "$3" > "$t/conf_flags"
    cat > "$t/stand_in_module.c" <<EOF
/* stand-in for objs/*_modules.c and the module: table, signature, imports */
#include <stddef.h>
extern unsigned int lib\$get_vm(unsigned int *, void **, unsigned int *);
const char ngx_module_signature[] = "$SIG";
void *ngx_modules[2];
char *ngx_module_names[2] = { "ngx_http_upstream_ntlm_module", NULL };
int stand_in_internal(void)
{
    unsigned int n = 16;
    void *p;
    ${STAND_IN_EXTRA:-}
    return (int) lib\$get_vm(&n, &p, NULL);
}
EOF
    : > "$t/auto/module"
    cat > "$t/configure" <<'EOF'
#!/bin/bash
# stand-in for nginx's configure: records the arguments, runs the addon's
# config like auto/module does, writes objs/Makefile and
# objs/ngx_auto_config.h. No Makefile at the top of the tree: the configure
# of nginx-dev writes none there (Debian took that part out), and a stand-in
# that wrote one let "make modules" at the top pass here and fail on the
# first real nginx-dev.
printf '%s\n' "$@" > configure.args
ngx_addon_dir= cc_opt= ld_opt= ssl=no
for a; do
    case $a in
        --add-dynamic-module=*) ngx_addon_dir=${a#*=} ;;
        --with-cc-opt=*) cc_opt=${a#*=} ;;
        --with-ld-opt=*) ld_opt=${a#*=} ;;
        --with-http_ssl_module) ssl=yes ;;
        --with-*=dynamic|--add-module=*) echo "unexpected: $a" >&2; exit 1 ;;
    esac
done
[ -f "$ngx_addon_dir/config" ] || { echo "no addon config" >&2; exit 1; }
ngx_module_link=DYNAMIC
. "$ngx_addon_dir/config" || exit 1
mkdir -p objs
{
    for a; do [ "$a" = --with-compat ] && printf '#ifndef NGX_COMPAT\n#define NGX_COMPAT  1\n#endif\n'; done
    [ $ssl = yes ] && printf '#ifndef NGX_HTTP_SSL\n#define NGX_HTTP_SSL  1\n#endif\n'
} > objs/ngx_auto_config.h
printf 'modules:\n\tgcc %s -shared -o objs/%s.so stand_in_module.c %s %s\n' \
    "$cc_opt" "$ngx_module_name" "$ngx_module_libs" "$ld_opt" > objs/Makefile
EOF
    chmod 755 "$t/configure"
}

DEBIAN_FLAGS="--with-cc-opt=-g -O2 -fstack-protector-strong -Wformat -fPIC --with-ld-opt=-Wl,-z,relro -Wl,-z,now -fPIC --prefix=/usr/share/nginx --conf-path=/etc/nginx/nginx.conf --http-log-path=/var/log/nginx/access.log --error-log-path=stderr --lock-path=/var/lock/nginx.lock --pid-path=/run/nginx.pid --modules-path=/usr/lib/nginx/modules --http-client-body-temp-path=/var/lib/nginx/body --with-compat --with-debug --with-pcre-jit --with-http_ssl_module --with-http_v2_module --with-threads --with-http_geoip_module=dynamic --with-http_xslt_module=dynamic --with-mail=dynamic --with-mail_ssl_module --with-stream=dynamic"

# conf_flags as nginx-dev really writes it: the assignment of a shell array
# on one line, with nginx's own options and neither compiler options nor
# dynamic modules. This is the file of nginx-dev 1.24.0-2ubuntu7.23, word
# for word. (DEBIAN_FLAGS above is the plain list the script was written
# against before it met a real nginx-dev; it stays accepted and tested.)
NGINX_DEV_FLAGS='NGX_CONF_FLAGS=( --prefix=/usr/share/nginx --conf-path=/etc/nginx/nginx.conf --http-log-path=/var/log/nginx/access.log --error-log-path=stderr --lock-path=/var/lock/nginx.lock --pid-path=/run/nginx.pid --modules-path=/usr/lib/nginx/modules --http-client-body-temp-path=/var/lib/nginx/body --http-fastcgi-temp-path=/var/lib/nginx/fastcgi --http-proxy-temp-path=/var/lib/nginx/proxy --http-scgi-temp-path=/var/lib/nginx/scgi --http-uwsgi-temp-path=/var/lib/nginx/uwsgi --with-compat --with-debug --with-pcre-jit --with-http_ssl_module --with-http_stub_status_module --with-http_realip_module --with-http_auth_request_module --with-http_v2_module --with-http_dav_module --with-http_slice_module --with-threads )'

reset_state() {  # reset_state  (nginx + nginx-dev installed, all available)
    : > "$W/state/apt.log"
    printf 'nginx %s\nnginx-dev %s\n' "$PKG_V" "$PKG_V" > "$W/state/installed"
    printf '%s\n' "build-essential 12.12" "nginx $PKG_V" \
        "nginx-dev $PKG_V" "libssl-dev 3.5.1-1" "libpcre2-dev 10.45-1" \
        "zlib1g-dev 1:1.3.dfsg+really1.3.1-1+b1" > "$W/state/available"
    export MOCK_PROVIDES=$ABI MOCK_SOURCES=1 MOCK_UPDATE_RC=0
    make_nginx "$NGX_V" "$SIG"
}

# ============================================================================
# build-nginx-module.sh
# ============================================================================
TREE=$W/usr/share/nginx/src
B=$W/build
# the release the build script sees (its test hook NTLM_OS_RELEASE)
printf 'ID=debian\nVERSION_ID="13"\nVERSION_CODENAME=trixie\n' > "$W/os-debian"
printf 'ID=ubuntu\nVERSION_ID="26.04"\nVERSION_CODENAME=resolute\n' > "$W/os-ubuntu"
export NTLM_OS_RELEASE=$W/os-debian
build() {        # build LOGNAME ARGS...
    local log=$W/$1.log; shift
    "$BUILDER" --nginx-src "$TREE" --builddir "$B" --no-test "$@" > "$log" 2>&1
}

reset_state
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"

# 1. the normal case, with the package
build b1 --deb; rc=$?
check "build succeeds (log: $(tail -n 3 "$W/b1.log"))" [ $rc -eq 0 ]
check "module copied to the build directory" [ -f "$B/ngx_http_upstream_ntlm_module.so" ]
check "Debian cc-opt replaced by dpkg-buildflags" has "^--with-cc-opt=.*-fPIC" "$B/nginx-$NGX_V/configure.args"
check "Debian's cc-opt words are gone" hasnt "^-O2$" "$B/nginx-$NGX_V/configure.args"
check "other dynamic modules left out" hasnt "=dynamic" "$B/nginx-$NGX_V/configure.args"
check "nginx flags kept" has "^--with-http_ssl_module$" "$B/nginx-$NGX_V/configure.args"
check "module added" has "^--add-dynamic-module=$ROOT/nginx$" "$B/nginx-$NGX_V/configure.args"
check "signature compared" has "signature $SIG matches nginx" "$W/b1.log"
check "ELF checks passed" has "exports only the module table" "$W/b1.log"
check "load test ran" has "nginx -t: the installed nginx loads the module" "$W/b1.log"
SO=$B/ngx_http_upstream_ntlm_module.so
check "VMSRT symbols hidden (--exclude-libs)" bash -c "! nm -D '$SO' | grep -q 'lib\\\$'"
check "internal symbols hidden (version script)" bash -c "! nm -D --defined-only '$SO' | grep -q stand_in_internal"
check "what the linked module takes from outside is held against the lists" \
    has "takes from outside only nginx's own functions and [0-9]* listed names" "$W/b1.log"
check "the linked module imports no routine of stdio, no string routine, no getenv" \
    bash -c "! nm -D --undefined-only '$SO' | grep -qE ' (f?printf|s?n?printf|__[a-z]*printf_chk|fopen|fgets|fclose|sscanf|__isoc[0-9]*_sscanf|getenv|strlen|memcpy|memset|malloc|free)(@|\$)'"
DEB=$(ls "$B"/nginx-ntlm-libvmsrt_*.deb 2>/dev/null)
check "package built" [ -f "$DEB" ]
check "package version" [ "$(dpkg-deb -f "$DEB" Version)" = "0.5.7-1+nginx1.26.3.3+deb13u7" ]
check "package has the project's name" [ "$(dpkg-deb -f "$DEB" Package)" = "nginx-ntlm-libvmsrt" ]
check "package breaks, conflicts with, replaces and recommends nothing" \
    [ -z "$(dpkg-deb -f "$DEB" Breaks)$(dpkg-deb -f "$DEB" Conflicts)$(dpkg-deb -f "$DEB" Replaces)$(dpkg-deb -f "$DEB" Recommends)" ]
check "package names the project as its source" [ "$(dpkg-deb -f "$DEB" Source)" = "nginx-ntlm-libvmsrt" ]
check "package depends on the nginx ABI and on the C library, and on nothing else" \
    [ "$(dpkg-deb -f "$DEB" Depends)" = "$ABI, libc6 (>= 2.34)" ]
dpkg-deb -c "$DEB" > "$W/deb.list"
check "package: module" has "./usr/lib/nginx/modules/ngx_http_upstream_ntlm_module.so" "$W/deb.list"
check "package: load file" has "./usr/share/nginx/modules-available/mod-http-upstream-ntlm.conf" "$W/deb.list"
check "package: nothing but the module, its load file and its documents" bash -c "[ \"\$(grep -c '^-' '$W/deb.list')\" -eq 4 ]"
check "package: copyright, build record" has "./usr/share/doc/nginx-ntlm-libvmsrt/BUILDINFO" "$W/deb.list"
check "package files owned by root" bash -c "! grep -v ' root/root ' '$W/deb.list'"
check "BUILDINFO lists the ABI" has "$ABI" "$B/BUILDINFO"

# maintainer scripts, with /etc/nginx and /run redirected
mkdir -p "$W/pi" && dpkg-deb -e "$DEB" "$W/pi/DEBIAN"
check "the package has a preinst, a postinst and a postrm, each executable" \
    bash -c "[ -x '$W/pi/DEBIAN/preinst' ] && [ -x '$W/pi/DEBIAN/postinst' ] && [ -x '$W/pi/DEBIAN/postrm' ]"
for f in preinst postinst postrm; do
    sed -e "s|/etc/nginx|$W/etc/nginx|g" -e "s|/run/|$W/run/|g" "$W/pi/DEBIAN/$f" > "$W/pi/$f"
done
mkdir -p "$W/etc/nginx/modules-enabled" "$W/run"
MARK=$W/run/nginx-ntlm-libvmsrt.install
LINK=$W/etc/nginx/modules-enabled/50-mod-http-upstream-ntlm.conf
sh "$W/pi/postinst" configure "" > /dev/null
check "postinst enables the module on first installation" [ -L "$LINK" ]
rm -f "$LINK"
sh "$W/pi/preinst" upgrade 0.5.1-1+nginx1.26.3.3+deb13u6
sh "$W/pi/postinst" configure 0.5.1-1+nginx1.26.3.3+deb13u6 > "$W/postinst-off.out"
check "postinst keeps it disabled on upgrade" [ ! -e "$LINK" ]
check "... and says that the module is not switched on, with the command that does it" \
    bash -c "grep -q 'installed but NOT switched on' '$W/postinst-off.out' && grep -q 'ln -s /usr/share/nginx/modules-available/mod-http-upstream-ntlm.conf .*modules-enabled/50-mod-http-upstream-ntlm.conf' '$W/postinst-off.out'"
# Removed, then installed again: dpkg keeps the record of a removed package
# (state rc) and hands the postinst the version configured last, as on an
# upgrade. The preinst is called with "install" there, and marks it.
sh "$W/pi/postrm" remove
sh "$W/pi/preinst" install 0.5.1-1+nginx1.26.3.3+deb13u7
check "removed and installed again: the preinst leaves its mark" [ -e "$MARK" ]
sh "$W/pi/postinst" configure 0.5.1-1+nginx1.26.3.3+deb13u7 > "$W/postinst-again.out"
check "removed and installed again: the module is switched on" \
    [ "$(readlink "$LINK")" = /usr/share/nginx/modules-available/mod-http-upstream-ntlm.conf ]
check "... the mark is gone, and nothing is said about a module that is off" \
    bash -c "[ ! -e '$MARK' ] && ! grep -q 'NOT switched on' '$W/postinst-again.out'"
# an upgrade leaves no mark, and a mark does not outlive a failed installation
sh "$W/pi/preinst" upgrade 0.5.1-1+nginx1.26.3.3+deb13u7
check "an upgrade leaves no mark" [ ! -e "$MARK" ]
sh "$W/pi/preinst" install
sh "$W/pi/postrm" abort-install
check "an installation that failed: its mark is taken away" [ ! -e "$MARK" ]
# where the mark cannot be written, the installation goes on, the module
# stays off, and that is said
rm -f "$LINK"; rmdir "$W/run"
sh "$W/pi/preinst" install 0.5.1-1+nginx1.26.3.3+deb13u7; rc=$?
sh "$W/pi/postinst" configure 0.5.1-1+nginx1.26.3.3+deb13u7 > "$W/postinst-nomark.out"
check "no place for the mark: the preinst does not fail, and the postinst says the module is off" \
    bash -c "[ $rc -eq 0 ] && [ ! -e '$LINK' ] && grep -q 'installed but NOT switched on' '$W/postinst-nomark.out'"
mkdir -p "$W/run"
# an upgrade with the module in use: the link stays, a restart is asked for
sh "$W/pi/postinst" configure "" > /dev/null
sh "$W/pi/preinst" upgrade 0.5.1-1+nginx1.26.3.3+deb13u7
sh "$W/pi/postinst" configure 0.5.1-1+nginx1.26.3.3+deb13u7 > "$W/postinst-up.out"
check "upgrade with the module in use: the link stays, and nothing says it is off" \
    bash -c "[ -L '$LINK' ] && ! grep -q 'NOT switched on' '$W/postinst-up.out'"
check "the postinst asks for a restart of nginx" has "nginx -t && systemctl restart nginx" "$W/postinst-up.out"
# dpkg calls the old version's postrm with "upgrade" when a new one comes
sh "$W/pi/postrm" upgrade 0.6.0-1+nginx1.26.3.3+deb13u7 > "$W/postrm-fwd.out"
check "the postrm of an upgrade leaves the link alone and says nothing" \
    bash -c "[ -L '$LINK' ] && [ ! -s '$W/postrm-fwd.out' ]"
# a link of the same name that is not the package's own
rm -f "$LINK"; ln -s /somewhere/else.conf "$LINK"
sh "$W/pi/postrm" remove
check "postrm leaves a link alone that is not the package's own" [ "$(readlink "$LINK")" = /somewhere/else.conf ]
rm -f "$LINK"
sh "$W/pi/postinst" configure "" > /dev/null
sh "$W/pi/postrm" remove
check "postrm removes the link" [ ! -e "$LINK" ]

# the apt repository
R=$W/repo
# a repository that holds an older version of the package, and a file that
# is none of this script's
mkdir -p "$R"
: > "$R/nginx-ntlm-libvmsrt_0.5.1-1+nginx1.26.3.3+deb13u7_amd64.deb"
: > "$R/something-else_1.0_amd64.deb.keep"
build b1r --repo "$R"; rc=$?
check "build with --repo succeeds (log: $(tail -n 3 "$W/b1r.log"))" [ $rc -eq 0 ]
check "repository: the package" bash -c "ls '$R'/nginx-ntlm-libvmsrt_*.deb > /dev/null"
check "repository: the older version of the package is replaced: $(cd "$R" && ls | tr '\n' ' ')" \
    bash -c "[ \"\$(ls '$R' | grep -c '^nginx-ntlm-libvmsrt_.*\\.deb\$')\" -eq 1 ] && ! ls '$R' | grep -q '_0\\.5\\.1-'"
check "repository: nothing else in the directory is touched" [ -f "$R/something-else_1.0_amd64.deb.keep" ]
check "repository: Packages lists the module" has "^Package: nginx-ntlm-libvmsrt$" "$R/Packages"
check "repository: Packages lists it once, under no other name" \
    bash -c "[ \"\$(grep -c '^Package: ' '$R/Packages')\" -eq 1 ]"
check "repository: Packages.gz is Packages" bash -c "zcat '$R/Packages.gz' | cmp -s - '$R/Packages'"
check "repository: Release has the checksum of Packages" \
    bash -c "grep -q \" \$(sha256sum '$R/Packages' | cut -d' ' -f1) [0-9]* Packages\$\" '$R/Release'"
check "repository: Release names trixie" has "^Suite: trixie$" "$R/Release"
check "repository: its origin and label are the project" \
    bash -c "grep -qx 'Origin: nginx-ntlm-libvmsrt' '$R/Release' && grep -qx 'Label: nginx-ntlm-libvmsrt' '$R/Release'"
check "the log says how to install with apt" has "deb \[trusted=yes\] file:$R ./" "$W/b1r.log"
check "and names the apt source after the project" has "sources.list.d/nginx-ntlm-libvmsrt.list" "$W/b1r.log"
: > "$R/unrelated.txt"
build b1r2 --repo "$R"; rc=$?
check "a second --repo replaces the packages and keeps other files" \
    bash -c "[ $rc -eq 0 ] && [ -f '$R/unrelated.txt' ] && [ \$(ls '$R'/nginx-ntlm-libvmsrt_*.deb | wc -l) -eq 1 ]"

# the same on Ubuntu 26.04 LTS (resolute): nginx 1.28.3 as Ubuntu packages it
U_V=1.28.3
U_PKG=1.28.3-2ubuntu1.8
U_ABI=nginx-abi-1.28.3-1
printf 'nginx %s\nnginx-dev %s\n' "$U_PKG" "$U_PKG" > "$W/state/installed"
export MOCK_PROVIDES=$U_ABI NTLM_OS_RELEASE=$W/os-ubuntu
make_nginx "$U_V" "$SIG"
make_tree "$TREE" "$U_V" "${DEBIAN_FLAGS/--prefix/--build=Ubuntu --prefix}"
RU=$W/repo-ubuntu
build bu --repo "$RU"; rc=$?
check "Ubuntu 26.04: build with --repo succeeds (log: $(tail -n 3 "$W/bu.log"))" [ $rc -eq 0 ]
check "Ubuntu 26.04: release recognised" has "Ubuntu 26.04 (resolute)" "$W/bu.log"
UDEB=$(ls "$RU"/nginx-ntlm-libvmsrt_*.deb 2>/dev/null)
check "Ubuntu 26.04: module version" [ "$(dpkg-deb -f "$UDEB" Version)" = "0.5.7-1+nginx1.28.3.2ubuntu1.8" ]
check "Ubuntu 26.04: module depends on Ubuntu's nginx ABI" \
    [ "$(dpkg-deb -f "$UDEB" Depends)" = "$U_ABI, libc6 (>= 2.34)" ]
check "Ubuntu 26.04: repository for resolute" has "^Suite: resolute$" "$RU/Release"
check "Ubuntu 26.04: Debian's packages are not in it" bash -c "! grep -q '+deb13' '$RU/Packages'"
export NTLM_OS_RELEASE=$W/os-debian
reset_state
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"

# 2. no nginx-abi: exact nginx version
export MOCK_PROVIDES=
build b2 --deb; rc=$?
DEB=$(ls "$B"/nginx-ntlm-libvmsrt_*.deb 2>/dev/null)
check "without nginx-abi the package depends on exactly this nginx" \
    bash -c "[ $rc -eq 0 ] && dpkg-deb -f '$DEB' Depends | grep -q '^nginx (= $PKG_V), libc6'"
reset_state

# 3. flags from nginx -V (quoted cc-opt), no conf_flags
make_tree "$TREE" "$NGX_V" -
export MOCK_NGX_ARGS="--with-cc-opt='-g -O2 -ffile-prefix-map=/build/nginx=. -fPIC' --with-ld-opt='-Wl,-z,relro -Wl,-z,now -fPIC' --prefix=/usr/share/nginx --with-compat --with-http_ssl_module --add-dynamic-module=/build/nginx/debian/modules/http-echo"
build b3; rc=$?
check "flags from nginx -V (quoted)" [ $rc -eq 0 ]
check "Debian's module paths dropped" hasnt "debian/modules" "$B/nginx-$NGX_V/configure.args"
unset MOCK_NGX_ARGS
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"

# 4. refusals
# a module that calls something no list names: a string routine of the C
# library, and a system call nobody gave a reason for
STAND_IN_EXTRA='extern char *getenv(const char *); extern unsigned int sleep(unsigned int); if (getenv("STAND_IN")) sleep(1);'
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"
build b3x; rc=$?
check "a module that takes an unlisted name from outside: refused, and the names are said" \
    bash -c "[ $rc -ne 0 ] && grep -q 'takes from outside what is on no list: .*getenv' '$W/b3x.log' && grep -q 'takes from outside what is on no list: .*sleep' '$W/b3x.log'"
check "... and no package of it is built" bash -c "! grep -q '^build-nginx-module.sh: package ' '$W/b3x.log'"
STAND_IN_EXTRA=
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"
reset_state
make_nginx 1.26.4 "$SIG"
build b4; rc=$?
check "version of tree and binary differ: refused" bash -c "[ $rc -ne 0 ] && grep -q 'but .*nginx is nginx 1.26.4' '$W/b4.log'"
make_nginx "$NGX_V" "8,4,8,0000111111010111001110111111000111"
build b5; rc=$?
check "different signature: refused" bash -c "[ $rc -ne 0 ] && grep -q 'not binary compatible' '$W/b5.log'"
reset_state
make_tree "$TREE" "$NGX_V" "${DEBIAN_FLAGS/--with-compat /}"
build b6; rc=$?
check "nginx without --with-compat: refused" bash -c "[ $rc -ne 0 ] && grep -q 'not built with --with-compat' '$W/b6.log'"
make_tree "$TREE" "$NGX_V" "--prefix=/usr/share/nginx stray --with-compat"
build b7; rc=$?
check "unparsable flags: refused" bash -c "[ $rc -ne 0 ] && grep -q \"unexpected configure flag 'stray'\" '$W/b7.log'"
# conf_flags in the form nginx-dev gives it
make_tree "$TREE" "$NGX_V" "$NGINX_DEV_FLAGS"
build b7a; rc=$?
check "conf_flags of nginx-dev (array assignment): build succeeds (log: $(tail -n 2 "$W/b7a.log"))" [ $rc -eq 0 ]
check "array assignment: 23 flags kept" has "23 kept, 0 dynamic modules left out, SSL: yes" "$W/b7a.log"
check "array assignment: first flag passed on" has "--prefix=/usr/share/nginx" "$B/nginx-$NGX_V/configure.args"
check "array assignment: last flag passed on" bash -c "grep -qx -- '--with-threads' '$B/nginx-$NGX_V/configure.args'"
check "array assignment: its two ends are not passed on" bash -c "! grep -Eq 'NGX_CONF_FLAGS|^\\)\$|\\)\$' '$B/nginx-$NGX_V/configure.args'"
check "no Makefile at the top of the tree, the module is built all the same" bash -c "[ ! -e '$B/nginx-$NGX_V/Makefile' ] && [ -f '$B/nginx-$NGX_V/objs/Makefile' ] && [ -f '$B/ngx_http_upstream_ntlm_module.so' ]"
make_tree "$TREE" "$NGX_V" "NGX_CONF_FLAGS=(--prefix=/usr/share/nginx --with-compat --with-http_ssl_module)"
build b7b; rc=$?
check "array assignment without blanks at its ends" bash -c "[ $rc -eq 0 ] && grep -q '3 kept' '$W/b7b.log' && grep -qx -- '--with-http_ssl_module' '$B/nginx-$NGX_V/configure.args'"
make_tree "$TREE" "$NGX_V" "--prefix=/usr/share/nginx --with-compat )"
build b7c; rc=$?
check "a closing parenthesis without the assignment: refused" bash -c "[ $rc -ne 0 ] && grep -q \"unexpected configure flag ')'\" '$W/b7c.log'"
make_tree "$TREE" "$NGX_V" "NGX_CONF_FLAGS=( )"
build b7d; rc=$?
check "an empty array: refused" bash -c "[ $rc -ne 0 ] && grep -q 'no configure flags' '$W/b7d.log'"
make_tree "$TREE" "$NGX_V" "NGX_CONF_FLAGS=( --prefix=/usr/share/nginx \$(id) --with-compat )"
build b7e; rc=$?
check "the file is read, not run: a command in it is a word that is refused" bash -c "[ $rc -ne 0 ] && grep -q 'unexpected configure flag' '$W/b7e.log' && ! grep -q 'uid=' '$W/b7e.log'"
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"
mkdir -p "$W/other/nginx-$NGX_V"
"$BUILDER" --nginx-src "$TREE" --builddir "$W/other" --no-test > "$W/b8.log" 2>&1; rc=$?
check "foreign build directory not deleted" bash -c "[ $rc -ne 0 ] && [ -d '$W/other/nginx-$NGX_V' ] && grep -q 'not made by' '$W/b8.log'"
sed -i "s/^nginx-dev .*/nginx-dev 1.26.3-3+deb13u6/" "$W/state/installed"
"$BUILDER" --builddir "$B" --no-test > "$W/b9.log" 2>&1; rc=$?
check "default tree missing or nginx-dev differs: refused" [ $rc -ne 0 ]
reset_state

# ============================================================================
# install-prereqs.sh
# ============================================================================
R=$W/root
mkdir -p "$R/etc" "$R/usr/share/nginx"
ln -s "$TREE" "$R/usr/share/nginx/src"
os_release() {   # os_release ID VERSION_ID CODENAME
    printf 'PRETTY_NAME="x"\nID=%s\nVERSION_ID="%s"\nVERSION_CODENAME=%s\n' "$1" "$2" "$3" > "$R/etc/os-release"
}
inst() {         # inst LOGNAME ARGS...
    local log=$W/$1.log; shift
    NTLM_PREREQ_ROOT=$R "$INSTALLER" "$@" > "$log" 2>&1
}
os_release debian 13 trixie

reset_state; : > "$W/state/installed"
inst i1 --dry-run; rc=$?
check "dry run succeeds" [ $rc -eq 0 ]
check "dry run only simulates" bash -c "! grep -v ' -s ' '$W/state/apt.log' | grep -q install"
check "dry run lists nginx-dev" has "^Inst nginx-dev" "$W/i1.log"
check "dry run installs nothing" [ ! -s "$W/state/installed" ]

reset_state; : > "$W/state/installed"
sed -i '/^nginx-dev /d' "$W/state/available"
inst i2; rc=$?
check "missing package: exit 1" [ $rc -eq 1 ]
check "missing package named" has "not available from the configured sources: nginx-dev" "$W/i2.log"
check "missing package: nothing installed" bash -c "! grep -q ' install' '$W/state/apt.log'"

mkdir -p "$W/debs/st/DEBIAN"
printf 'Package: nginx-dev\nVersion: %s\nArchitecture: all\nMaintainer: x <x@x>\nDescription: x\n' "$PKG_V" \
    > "$W/debs/st/DEBIAN/control"
dpkg-deb --root-owner-group --build "$W/debs/st" "$W/debs/nginx-dev_${PKG_V}_all.deb" > /dev/null
inst i3 --debs "$W/debs"; rc=$?
check "--debs fills the gap (log: $(tail -n 2 "$W/i3.log"))" [ $rc -eq 0 ]
check "--debs passed to apt-get" bash -c "grep ' install ' '$W/state/apt.log' | grep -q 'nginx-dev_.*_all.deb'"
check "verification passed" has "ready, " "$W/i3.log"

reset_state; : > "$W/state/installed"
inst i4; rc=$?
check "full run: ready" bash -c "[ $rc -eq 0 ] && grep -q 'ready, ' '$W/i4.log'"
check "apt-get update ran" has "apt-get .* update" "$W/state/apt.log"
check "no recommends" has "--no-install-recommends install build-essential nginx nginx-dev" "$W/state/apt.log"
check "nginx-abi reported" has "nginx provides $ABI" "$W/i4.log"

# local repository
mkdir -p "$W/mirror/debian" && printf 'key' > "$W/key.gpg"
inst i5 --repo "file:$W/mirror/debian" --suite trixie --suite trixie-updates --signed-by "$W/key.gpg" --no-update; rc=$?
SRC=$R/etc/apt/sources.list.d/nginx-ntlm-libvmsrt-build.sources
check "--repo written" bash -c "[ $rc -eq 0 ] && grep -qx 'URIs: file:$W/mirror/debian' '$SRC' && grep -qx 'Suites: trixie trixie-updates' '$SRC' && grep -qx 'Signed-By: $W/key.gpg' '$SRC'"
inst i6 --repo "file:$W/mirror/debian" --suite trixie --suite trixie-updates --signed-by "$W/key.gpg" --no-update
check "--repo again: unchanged" has "is up to date" "$W/i6.log"
inst i7 --repo "file:$W/mirror/debian" --trusted --no-update
check "changed --repo: old file kept in /var/backups" bash -c "ls '$R/var/backups/'nginx-ntlm-libvmsrt-build.sources.* >/dev/null 2>&1 && grep -qx 'Trusted: yes' '$SRC'"
check "--trusted warns" has "without signature check" "$W/i7.log"
inst i8 --repo "file:$W/nonexistent"; rc=$?
check "--repo to a missing directory: refused" [ $rc -eq 1 ]
inst i9 --repo "gopher://x"; rc=$?
check "--repo with an unknown scheme: refused" [ $rc -eq 1 ]

# usage and environment
inst i10 --suite trixie; rc=$?
check "--suite without --repo: usage error" [ $rc -eq 2 ]
inst i11 --signed-by "$W/key.gpg" --trusted --repo "file:$W/mirror/debian"; rc=$?
check "--signed-by with --trusted: usage error" [ $rc -eq 2 ]

# a value of --repo's options must not add fields of its own to the sources
# file: "Trusted: yes" behind a suite name would switch the signature check
# off. Each is refused before anything is written.
cp "$SRC" "$W/sources.before"
inst i11a --repo "file:$W/mirror/debian" --signed-by "$W/key.gpg" --no-update --suite $'trixie\nTrusted: yes'; rc=$?
check "--suite with a line break in it: usage error" bash -c "[ $rc -eq 2 ] && grep -q 'not a suite name' '$W/i11a.log'"
inst i11b --repo "file:$W/mirror/debian" --signed-by "$W/key.gpg" --no-update --components $'main\nURIs: http://evil.example/debian'; rc=$?
check "--components with a line break in it: usage error" bash -c "[ $rc -eq 2 ] && grep -q 'not a list of component names' '$W/i11b.log'"
inst i11c --repo "file:$W/mirror/debian" --signed-by "$W/key.gpg" --no-update --components "main  universe"; rc=$?
check "--components with two blanks: usage error" [ $rc -eq 2 ]
inst i11d --repo "file:$W/mirror/debian" --signed-by "$W/key.gpg" --no-update --suite "trixie; rm -rf /"; rc=$?
check "--suite with other characters: usage error" [ $rc -eq 2 ]
inst i11e --repo $'file:'"$W"$'/mirror/debian\nTrusted: yes' --no-update; rc=$?
check "--repo with a line break in it: usage error" [ $rc -eq 2 ]
printf 'key' > "$W/key 2.gpg"
inst i11f --repo "file:$W/mirror/debian" --signed-by "$W/key 2.gpg" --no-update; rc=$?
check "--signed-by with a blank in the name: usage error" [ $rc -eq 2 ]
check "none of them changed the sources file" cmp -s "$SRC" "$W/sources.before"
check "nor left a second archive in it" bash -c "! grep -q 'evil' '$SRC'"
inst i11g --repo "file:$W/mirror/debian" --signed-by "$W/key.gpg" --no-update --suite stable/updates --components "main contrib non-free-firmware"; rc=$?
check "suites and components as archives name them are taken" \
    bash -c "[ $rc -eq 0 ] && grep -qx 'Suites: stable/updates' '$SRC' && grep -qx 'Components: main contrib non-free-firmware' '$SRC'"

# --checks: clang and python3 for "make check"
reset_state
inst i11h --checks; rc=$?
check "--checks, and the mirror has no clang: nothing installed" \
    bash -c "[ $rc -eq 1 ] && grep -q 'not available from the configured sources: clang python3' '$W/i11h.log' && ! grep -q ' install ' '$W/state/apt.log'"
printf '%s\n' "clang 1:19.0-63" "python3 3.13.5-1" >> "$W/state/available"
inst i11i --checks; rc=$?
check "--checks installs clang and python3" has "install build-essential nginx nginx-dev libssl-dev libpcre2-dev zlib1g-dev clang python3" "$W/state/apt.log"
check "--checks verifies them: $(grep -E 'clang|python3' "$W/i11i.log" 2>/dev/null | tr '\n' ' ' | cut -c1-120)" \
    bash -c "grep -q 'python3 [0-9]' '$W/i11i.log' && grep -Eq 'clang [0-9]+ \(make check' '$W/i11i.log'"
os_release debian 12 bookworm
inst i12 --check; rc=$?
check "bookworm refused" bash -c "[ $rc -eq 1 ] && grep -q 'not Debian 13' '$W/i12.log'"
inst i13 --check --any-release; rc=$?
check "--any-release continues" bash -c "[ $rc -eq 0 ] && grep -q 'continuing' '$W/i13.log'"
os_release ubuntu 26.04 resolute
inst i13u --check; rc=$?
check "Ubuntu 26.04 accepted" bash -c "[ $rc -eq 0 ] && grep -q 'Ubuntu 26.04 (resolute)' '$W/i13u.log'"
inst i13r --repo "file:$W/mirror/debian" --signed-by "$W/key.gpg" --no-update; rc=$?
check "Ubuntu 26.04: --repo for resolute with main and universe" \
    bash -c "[ $rc -eq 0 ] && grep -qx 'Suites: resolute' '$SRC' && grep -qx 'Components: main universe' '$SRC'"
os_release debian 13 trixie
reset_state
MOCK_UPDATE_RC=100 inst i14; rc=$?
check "apt-get update fails: stop with a hint" bash -c "[ $rc -eq 1 ] && grep -q 'cannot be reached' '$W/i14.log'"
MOCK_SOURCES=0 inst i15 --no-update; rc=$?
check "no sources at all: stop" bash -c "[ $rc -eq 1 ] && grep -q 'no package sources' '$W/i15.log'"

# --check after the fact
reset_state
sed -i "s/^nginx-dev .*/nginx-dev 1.26.3-3+deb13u6/" "$W/state/installed"
inst i16 --check; rc=$?
check "--check: nginx and nginx-dev differ" bash -c "[ $rc -eq 1 ] && grep -q 'FAIL.*differ' '$W/i16.log'"
reset_state
make_tree "$TREE" "$NGX_V" "${DEBIAN_FLAGS/--with-compat /}"
inst i17 --check; rc=$?
check "--check: Debian build without --with-compat" bash -c "[ $rc -eq 1 ] && grep -q 'lacks --with-compat' '$W/i17.log'"
make_tree "$TREE" "$NGX_V" "$DEBIAN_FLAGS"
inst i18 --check --no-nginx; rc=$?
check "--check --no-nginx" bash -c "[ $rc -eq 0 ] && grep -q 'make -C' '$W/i18.log'"

if [ $fails -ne 0 ]; then
    printf '%d of %d tool checks FAILED (logs kept in %s)\n' "$fails" "$checks" "$W" >&2
    trap - EXIT
    exit 1
fi
printf 'TOOL TESTS PASSED (%d checks)\n' "$checks"
