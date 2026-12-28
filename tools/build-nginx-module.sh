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

# build-nginx-module.sh -- build ngx_http_upstream_ntlm_module.so for the
# nginx installed on this machine - Debian 13 "trixie" or Ubuntu 26.04 LTS
# "resolute", which package nginx alike - and optionally its Debian package
# and a local apt repository that serves it (--repo), so that every proxy
# installs it with apt.
#
# The module is compiled against the Debian-patched nginx tree of nginx-dev
# (/usr/share/nginx/src) with the configure flags of the Debian build
# (conf_flags) and Debian's hardening flags, the way Debian builds its own
# libnginx-mod-* packages. Then it is checked before anyone loads it:
#
#   - source tree, binary and packages are the same nginx version
#   - module signature equals the one in the nginx binary
#   - ELF: no text relocations, no executable stack, RELRO and BIND_NOW,
#     exports nothing but the module table
#   - it takes nothing from outside itself but nginx's own functions and
#     the system interfaces that are listed with their reasons (nginx/,
#     common/ and vmsrt/calls.txt, vmsrt/toolchain.txt): no memory, string
#     or formatting routine of the C library
#   - the installed nginx loads it and accepts ntlm (nginx -t)
#
# The .deb depends on the nginx ABI it was built for (nginx-abi-*), so apt
# never combines it with an nginx it does not fit.
#
# Run as a normal user; installing the .deb needs root.

set -Eeuo pipefail
umask 022
export LC_ALL=C

PROG=${0##*/}
# the project the package is built from. It is the source package the
# package names (Source:), the upstream name in its copyright file, and the
# origin and label of the apt repository - what "apt-cache policy" shows
# for it, and what a pin would name (Pin: release o=nginx-ntlm-libvmsrt).
PROJECT=nginx-ntlm-libvmsrt
MODULE=ngx_http_upstream_ntlm_module
PKG=$PROJECT
# the .deb files of this script (arguments of find)
DEB_FILES=( -name "${PKG}_*.deb" )
CONF_NAME=mod-http-upstream-ntlm.conf

SELF_DIR=$(cd -- "$(dirname -- "$0")" && pwd)
# the project's tree: this script is in its tools/
ROOT_DIR=$(cd -- "$SELF_DIR/.." && pwd)

NGINX_SRC=/usr/share/nginx/src
NGINX_SRC_GIVEN=no
BUILD=$ROOT_DIR/build
MAKE_DEB=no
REPO=
RUN_TESTS=yes
LOAD_TEST=yes
JOBS=$(nproc 2>/dev/null || echo 2)

usage() {
    cat <<EOF
Usage: $PROG [options]

Builds $MODULE.so for the installed nginx from the
nginx-dev tree and the configure flags of the Debian build, checks it, and
optionally packages it as $PKG.

  --deb              also build the package $PKG
                     (depends on the nginx ABI it fits)
  --repo DIR         --deb, and put it into a local apt repository in DIR
                     (Packages, Packages.gz, Release) for
                     "deb [trusted=yes] file:DIR ./" or your own web server
  --nginx-src DIR    nginx tree other than $NGINX_SRC (must be the
                     source of the installed nginx, with Debian's patches)
  --builddir DIR     output directory (default: build/ in the project)
  --no-test          skip the tests of VMSRT and of the module
  --no-load-test     skip loading the module into nginx (nginx -t)
  -j N               parallel make jobs (default: $JOBS)
  -h, --help         this text

Environment: VMSRT (default vmsrt/ in the project), NTLM_COMMON (the base
library's descriptor module, default common/ in the project), DEBFULLNAME
and DEBEMAIL for the package maintainer field.
EOF
}

say()  { printf '%s: %s\n' "$PROG" "$*"; }
warn() { printf '%s: warning: %s\n' "$PROG" "$*" >&2; }
die()  { printf '%s: error: %s\n' "$PROG" "$*" >&2; exit 1; }
usage_error() { printf '%s: %s (see --help)\n' "$PROG" "$*" >&2; exit 2; }

trap 'die "unexpected failure in line $LINENO: $BASH_COMMAND"' ERR

need_arg() { [ $# -ge 2 ] && [ -n "$2" ] || usage_error "$1 needs a value"; }

while [ $# -gt 0 ]; do
    case $1 in
        --deb)           MAKE_DEB=yes ;;
        --repo)          need_arg "$@"; REPO=$2; MAKE_DEB=yes; shift ;;
        --repo=*)        REPO=${1#*=}; MAKE_DEB=yes ;;
        --nginx-src)     need_arg "$@"; NGINX_SRC=$2; NGINX_SRC_GIVEN=yes; shift ;;
        --nginx-src=*)   NGINX_SRC=${1#*=}; NGINX_SRC_GIVEN=yes ;;
        --builddir)      need_arg "$@"; BUILD=$2; shift ;;
        --builddir=*)    BUILD=${1#*=} ;;
        --no-test)       RUN_TESTS=no ;;
        --no-load-test)  LOAD_TEST=no ;;
        -j)              need_arg "$@"; JOBS=$2; shift ;;
        -j[0-9]*)        JOBS=${1#-j} ;;
        -h|--help)       usage; exit 0 ;;
        *)               usage_error "unknown option: $1" ;;
    esac
    shift
done
case $JOBS in ''|*[!0-9]*|0) usage_error "-j needs a positive number" ;; esac

# the user's CFLAGS must not leak into the Makefiles (CFLAGS ?= ...)
unset CFLAGS CPPFLAGS LDFLAGS CXXFLAGS

VMSRT_DIR=${VMSRT:-$ROOT_DIR/vmsrt}
[ -f "$VMSRT_DIR/Makefile" ] && [ -f "$VMSRT_DIR/include/descrip.h" ] \
    || die "VMSRT not found in $VMSRT_DIR (set VMSRT=)"
VMSRT_DIR=$(cd -- "$VMSRT_DIR" && pwd)
COMMON_DIR=${NTLM_COMMON:-$ROOT_DIR/common}
[ -f "$COMMON_DIR/dsc.c" ] && [ -f "$COMMON_DIR/dsc.h" ] \
    || die "the descriptor module (dsc.c, dsc.h) is not in $COMMON_DIR (set NTLM_COMMON=)"
COMMON_DIR=$(cd -- "$COMMON_DIR" && pwd)
export NTLM_COMMON=$COMMON_DIR
mkdir -p -- "$BUILD"
BUILD=$(cd -- "$BUILD" && pwd)
if [ -n "$REPO" ]; then
    mkdir -p -- "$REPO"
    REPO=$(cd -- "$REPO" && pwd)
fi

# nginx's build system splits paths at white space
for d in "$ROOT_DIR" "$VMSRT_DIR" "$COMMON_DIR" "$BUILD"; do
    case $d in *[[:space:]]*) die "path contains white space, nginx cannot build there: $d" ;; esac
done
[ "$(id -u)" -ne 0 ] || warn "running as root; a normal user is enough (only installing needs root)"

TMPD=$(mktemp -d)
trap 'rm -rf -- "${TMPD:?}"' EXIT

# ---- the distribution ---------------------------------------------------------
# Debian 13 and Ubuntu 26.04 are what this has been written for. The
# packages carry the release in their version (+deb13, +ubuntu26.04) and the
# repository its codename: a package built on one is never offered to the
# other. NTLM_OS_RELEASE is a test hook (test/test_tools.sh).
OS_RELEASE=${NTLM_OS_RELEASE:-/etc/os-release}
[ -r "$OS_RELEASE" ] || OS_RELEASE=/usr/lib/os-release
OS_ID='' OS_VER='' OS_CODE=''
if [ -r "$OS_RELEASE" ]; then
    while IFS= read -r line; do
        case $line in
            ID=*)               OS_ID=${line#ID=} ;;
            VERSION_ID=*)       OS_VER=${line#VERSION_ID=} ;;
            VERSION_CODENAME=*) OS_CODE=${line#VERSION_CODENAME=} ;;
        esac
    done < "$OS_RELEASE"
fi
OS_ID=${OS_ID//\"/}; OS_VER=${OS_VER//\"/}; OS_CODE=${OS_CODE//\"/}
case $OS_ID in
    debian) OS_TAG=deb${OS_VER%%.*} ;;
    ubuntu) OS_TAG=ubuntu${OS_VER} ;;
    *)      OS_TAG=${OS_ID:-unknown}${OS_VER} ;;
esac
OS_TAG=${OS_TAG//[^A-Za-z0-9.]/}
case $OS_ID:$OS_CODE in
    debian:trixie)   say "Debian $OS_VER ($OS_CODE)" ;;
    ubuntu:resolute) say "Ubuntu $OS_VER ($OS_CODE)" ;;
    *) warn "this is ${OS_ID:-?} ${OS_VER:-?} (${OS_CODE:-?}): written for Debian 13 and Ubuntu 26.04, the checks below still apply" ;;
esac

# ---- tools -------------------------------------------------------------------
need=(gcc make readelf nm strings dpkg-buildflags)
[ $MAKE_DEB = no ] || need+=(dpkg-deb dpkg-shlibdeps strip md5sum)
[ -z "$REPO" ] || need+=(dpkg-scanpackages gzip sha256sum)
for c in "${need[@]}"; do
    command -v "$c" >/dev/null 2>&1 \
        || die "$c not found; run tools/install-prereqs.sh first"
done

# ---- nginx: binary, packages, source ----------------------------------------
NGINX=$(command -v nginx 2>/dev/null) || NGINX=/usr/sbin/nginx
[ -x "$NGINX" ] || die "nginx is not installed: the module is built for the installed nginx"
NGX_V=$("$NGINX" -v 2>&1 | sed -n 's|^nginx version: nginx/\([0-9][0-9.]*\).*|\1|p')
[ -n "$NGX_V" ] || die "cannot read the version of $NGINX"

pkg_version() {
    local out
    out=$(dpkg-query -W -f='${db:Status-Abbrev} ${Version}\n' "$1" 2>/dev/null) || return 0
    awk '$1 == "ii" && !f { print $2; f = 1 }' <<< "$out"
}
NGX_PKGV=$(pkg_version nginx)
NGX_DEVV=$(pkg_version nginx-dev)

[ -x "$NGINX_SRC/configure" ] && [ -f "$NGINX_SRC/src/core/nginx.h" ] \
    || die "no nginx source tree in $NGINX_SRC (package nginx-dev, or --nginx-src)"
NGINX_SRC=$(cd -- "$NGINX_SRC" && pwd)
SRC_V=$(sed -n 's/^#define NGINX_VERSION *"\([^"]*\)".*/\1/p' "$NGINX_SRC/src/core/nginx.h")
[ "$SRC_V" = "$NGX_V" ] \
    || die "$NGINX_SRC is nginx ${SRC_V:-?}, but $NGINX is nginx $NGX_V"

if [ $NGINX_SRC_GIVEN = no ]; then
    [ -n "$NGX_DEVV" ] || die "nginx-dev is not installed"
    [ "$NGX_PKGV" = "$NGX_DEVV" ] \
        || die "nginx $NGX_PKGV and nginx-dev $NGX_DEVV differ; install the same version of both"
    say "nginx $NGX_V (package $NGX_PKGV), tree from nginx-dev"
else
    warn "--nginx-src: $NGINX_SRC must carry Debian's patches of nginx ${NGX_PKGV:-$NGX_V};"
    warn "an upstream tarball can differ in internal structures; the checks below catch only some of that"
fi

NGX_ABI=$(dpkg-query -W -f='${Provides}\n' nginx 2>/dev/null || true)
NGX_ABI=$(grep -o 'nginx-abi-[^ ,]*' <<< "$NGX_ABI" || true)
NGX_ABI=${NGX_ABI%%$'\n'*}

# ---- configure flags of the Debian build ------------------------------------
if [ -r "$NGINX_SRC/conf_flags" ]; then
    FLAGSRC="$NGINX_SRC/conf_flags"
    grep -v '^[[:space:]]*#' "$NGINX_SRC/conf_flags" > "$TMPD/flags" || true
else
    FLAGSRC="$NGINX -V"
    "$NGINX" -V 2>&1 | sed -n 's/^configure arguments: //p' > "$TMPD/flags"
fi
[ -s "$TMPD/flags" ] || die "no configure flags in $FLAGSRC"
# split like the shell would (quotes), without evaluating anything
xargs -n 1 printf '%s\n' < "$TMPD/flags" > "$TMPD/tokens" 2>"$TMPD/xargs.err" \
    || die "cannot split the configure flags of $FLAGSRC: $(cat "$TMPD/xargs.err")"
mapfile -t TOKENS < "$TMPD/tokens"

# nginx-dev writes conf_flags as the assignment of a shell array, for build
# scripts that source it:
#     NGX_CONF_FLAGS=( --prefix=/usr/share/nginx ... --with-threads )
# This script sources nothing it did not write, so the two ends of the
# assignment are taken off the list of words instead: the name with the
# opening parenthesis from the first word, the closing parenthesis from the
# last. Only together - a last word that ends in ")" without the name in
# front is a flag like any other and is judged below.
if [ ${#TOKENS[@]} -ge 2 ]; then
    first=${TOKENS[0]}
    last=${TOKENS[${#TOKENS[@]}-1]}
    case "$first|$last" in
        'NGX_CONF_FLAGS=('*'|'*')')
            TOKENS[0]=${first#'NGX_CONF_FLAGS=('}
            TOKENS[${#TOKENS[@]}-1]=${last%')'}
            WORDS=()
            for t in "${TOKENS[@]}"; do
                [ -z "$t" ] || WORDS+=("$t")
            done
            TOKENS=(${WORDS[@]+"${WORDS[@]}"})
            ;;
    esac
fi
[ ${#TOKENS[@]} -gt 0 ] || die "no configure flags in $FLAGSRC"

# Keep nginx's own options. Replace compiler and linker options (Debian's
# hardening flags follow below), drop Debian's module paths and the other
# dynamic modules: with --with-compat they do not affect this module, and
# leaving them out spares their libraries (GeoIP, GD, XSLT, Perl).
KEEP=()
DROPPED=()
skip=no
for t in "${TOKENS[@]}"; do
    case $t in
        --with-cc-opt=*|--with-ld-opt=*|--with-cpu-opt=*|--with-cc=*|--with-cpp=*)
            skip=yes ;;
        --add-module=*|--add-dynamic-module=*)
            skip=yes; DROPPED+=("$t") ;;
        --with-*=dynamic)
            skip=no; DROPPED+=("$t") ;;
        --builddir=*)
            skip=no ;;
        --prefix=*|--*-path=*|--user=*|--group=*|--build=*|--crossbuild=*|--with-*|--without-*)
            skip=no; KEEP+=("$t") ;;
        *)
            [ $skip = yes ] || die "unexpected configure flag '$t' in $FLAGSRC" ;;
    esac
done
for t in "${KEEP[@]}"; do
    case $t in *[\'\"\\]*) die "configure flag with quotes or backslash in $FLAGSRC: $t" ;; esac
done
has_flag() { local f; for f in "${KEEP[@]}"; do [ "$f" != "$1" ] || return 0; done; return 1; }
has_flag --with-compat \
    || die "nginx was not built with --with-compat; a dynamic module would need an identical rebuild of nginx"
if has_flag --with-http_ssl_module; then SSL=yes; else SSL=no; fi
say "configure flags from $FLAGSRC: ${#KEEP[@]} kept, ${#DROPPED[@]} dynamic modules left out, SSL: $SSL"

# optimize=-lto: Ubuntu's dpkg-buildflags add -flto=auto. Link-time
# optimisation compiles the code again at the link, where -fno-builtin is
# no longer in force, and GCC turned VMSRT's measuring loops back into
# strlen calls - the C library the code must not use (coding standard 11;
# the import check below would refuse such a build).
export DEB_BUILD_MAINT_OPTIONS="hardening=+all optimize=-lto"
DEB_CFLAGS=$(dpkg-buildflags --get CFLAGS)
DEB_CPPFLAGS=$(dpkg-buildflags --get CPPFLAGS)
DEB_LDFLAGS=$(dpkg-buildflags --get LDFLAGS)
CC_OPT="$DEB_CFLAGS -fPIC $DEB_CPPFLAGS"
LD_OPT="$DEB_LDFLAGS -fPIC"

# ---- VMSRT with the same hardening, then the test suites ---------------------
say "VMSRT (libvmsrt.a) with Debian's hardening flags"
make -s -B -C "$VMSRT_DIR" libvmsrt.a \
    CFLAGS="-std=gnu11 -Wall -Wextra -Wno-unused-parameter -fPIC -fno-builtin $DEB_CFLAGS $DEB_CPPFLAGS" \
    > "$BUILD/vmsrt.log" 2>&1 || { tail -n 20 "$BUILD/vmsrt.log" >&2; die "VMSRT failed (log: $BUILD/vmsrt.log)"; }

if [ $RUN_TESTS = yes ]; then
    # The tests of what the package is made of, with this distribution's
    # compiler: VMSRT (zones, descriptors, STR$, OTS$ - the archive linked
    # into the module) and the module itself, against stand-in headers of
    # nginx, in every build nginx has.
    say "tests: VMSRT"
    make -C "$VMSRT_DIR" test > "$BUILD/test-vmsrt.log" 2>&1 \
        || { tail -n 20 "$BUILD/test-vmsrt.log" >&2; die "VMSRT tests failed (log: $BUILD/test-vmsrt.log)"; }
    # the tests built objects of their own; the archive is the one made
    # above, with the hardening flags
    say "tests: the nginx module (stand-in nginx)"
    make -C "$ROOT_DIR/test" test VMSRT="$VMSRT_DIR" COMMON="$COMMON_DIR" > "$BUILD/test-module.log" 2>&1 \
        || { tail -n 20 "$BUILD/test-module.log" >&2; die "module tests failed (log: $BUILD/test-module.log)"; }
fi

# ---- configure and build ----------------------------------------------------
NGX_BUILD=$BUILD/nginx-$NGX_V
if [ -e "$NGX_BUILD" ]; then
    [ -f "$NGX_BUILD/.ntlm-build" ] || die "$NGX_BUILD exists and was not made by $PROG; remove it yourself"
    rm -rf -- "${NGX_BUILD:?}"
fi
mkdir -p -- "$NGX_BUILD"
cp -R --preserve=mode,timestamps -- "$NGINX_SRC/." "$NGX_BUILD/"
: > "$NGX_BUILD/.ntlm-build"

say "configure nginx $NGX_V for the module"
( cd -- "$NGX_BUILD" && VMSRT=$VMSRT_DIR ./configure "${KEEP[@]}" \
      --with-cc-opt="$CC_OPT" --with-ld-opt="$LD_OPT" \
      --add-dynamic-module="$ROOT_DIR/nginx" ) > "$BUILD/configure.log" 2>&1 \
    || { tail -n 20 "$BUILD/configure.log" >&2; die "configure failed (log: $BUILD/configure.log)"; }

AUTO=$NGX_BUILD/objs/ngx_auto_config.h
grep -q '^#define NGX_COMPAT  *1' "$AUTO" || die "configure did not enable NGX_COMPAT"
if [ $SSL = yes ]; then
    grep -q '^#define NGX_HTTP_SSL  *1' "$AUTO" || die "configure did not enable NGX_HTTP_SSL"
fi

# configure writes the rules into objs/Makefile. The tree of nginx.org also
# gets a small Makefile at its top that hands "make modules" on to that one;
# the tree of nginx-dev does not (Debian builds its modules outside the
# tree, with "make -f <builddir>/Makefile modules"). So the Makefile with
# the rules is named here, which is right for both trees. (Up to
# 25 Dec 2026 the script ran "make modules" at the top and ended with "No
# rule to make target 'modules'" on the first real nginx-dev.)
say "make modules (-j$JOBS)"
make -C "$NGX_BUILD" -f objs/Makefile -j"$JOBS" modules > "$BUILD/make.log" 2>&1 \
    || { tail -n 30 "$BUILD/make.log" >&2; die "build failed (log: $BUILD/make.log)"; }
SO=$NGX_BUILD/objs/$MODULE.so
[ -f "$SO" ] || die "build produced no $MODULE.so"
cp -f -- "$SO" "$BUILD/$MODULE.so"
SO=$BUILD/$MODULE.so

# ---- checks on the shared object --------------------------------------------
say "checking $MODULE.so"
signatures() {        # module signatures in an ELF file, one per line
    local out
    out=$(strings -a -- "$1") || return 0
    grep -E '^[0-9]+,[0-9]+,[0-9]+,[01]{20,}$' <<< "$out" | sort -u || true
}
SIG_SO=$(signatures "$SO")
SIG_NGX=$(signatures "$NGINX")
case $SIG_SO in
    ''|*$'\n'*) die "cannot find exactly one module signature in $MODULE.so" ;;
esac
case $SIG_NGX in
    "$SIG_SO") say "  signature $SIG_SO matches nginx" ;;
    *$'\n'*|"") warn "  cannot read one signature from $NGINX; the load test decides" ;;
    *) die "signature $SIG_SO differs from nginx's $SIG_NGX: not binary compatible" ;;
esac

DYN=$(readelf -dW -- "$SO")
PH=$(readelf -lW -- "$SO")
if grep -q 'TEXTREL' <<< "$DYN"; then die "$MODULE.so has text relocations"; fi
# hardening=+all was asked for (above): a module that comes out without
# full RELRO was not linked with the flags this script passed, and is not
# what the package says it is.
grep -Eq 'BIND_NOW|FLAGS_1.*NOW' <<< "$DYN" || die "$MODULE.so is not linked with BIND_NOW (-z now)"
if grep -q 'GNU_STACK.*RWE' <<< "$PH"; then die "$MODULE.so wants an executable stack"; fi
grep -q 'GNU_RELRO' <<< "$PH" || die "$MODULE.so has no RELRO segment (-z relro)"
EXPORTS=$(nm -D --defined-only -- "$SO" | awk '{ print $NF }')
BAD=$(grep -v '^ngx_module' <<< "$EXPORTS" || true)
[ -z "$BAD" ] || die "$MODULE.so exports more than the module table: $(tr '\n' ' ' <<< "$BAD")"
grep -qx 'ngx_modules' <<< "$EXPORTS" || die "$MODULE.so has no ngx_modules table"
say "  ELF: no TEXTREL, no executable stack, exports only the module table"
# Coding standards 11 and 18, on the module as it was linked here, with
# this machine's compiler and flags: every name it takes from outside
# itself is nginx's own (ngx_...) or stands, with its reason, on one of
# four lists - the module's, dsc.c's, VMSRT's, the toolchain's. A list of
# what is allowed: a pattern of forbidden names (memcpy, strlen, printf
# ...) says nothing of a name nobody thought of, and does not match
# __snprintf_chk. "make check-linked" makes this check with stand-in
# headers; here it is made on the real file.
LISTS=("$ROOT_DIR/nginx/calls.txt" "$COMMON_DIR/calls.txt" "$VMSRT_DIR/calls.txt" "$VMSRT_DIR/toolchain.txt")
IMPORTS_N=0
only_listed() {       # only_listed FILE
    local f bad noreason allowed imports
    for f in "${LISTS[@]}"; do
        [ -s "$f" ] || die "the list of allowed calls is not there: $f"
    done
    noreason=$(sed 's/#.*//' "${LISTS[@]}" | awk 'NF == 1 { print $1 }')
    [ -z "$noreason" ] || die "listed without a reason: $(tr '\n' ' ' <<< "$noreason")"
    allowed=$(sed 's/#.*//' "${LISTS[@]}" | awk 'NF >= 2 { print $1 }' | sort -u)
    imports=$(nm -D --undefined-only -- "$1" | awk '{ print $NF }' | sed 's/@.*//' | { grep -v '^ngx_' || true; } | sort -u)
    # a module of nginx that takes nothing from outside does not exist: nm
    # has read something else, and an empty list would pass every check
    [ -n "$imports" ] || die "${1##*/} takes nothing from outside itself: not read as a module"
    bad=$(comm -23 <(printf '%s\n' "$imports") <(printf '%s\n' "$allowed"))
    [ -z "$bad" ] || die "${1##*/} takes from outside what is on no list: $(tr '\n' ' ' <<< "$bad")- the lists are nginx/calls.txt, common/calls.txt, vmsrt/calls.txt and vmsrt/toolchain.txt. If this compiler or glibc gives a listed call another name (__NAME_chk, __NAME_2), that name needs a line beside the call; anything else is a call the coding standards do not allow (11, 18)"
    IMPORTS_N=$(wc -l <<< "$imports")
}
only_listed "$SO"
say "  takes from outside only nginx's own functions and $IMPORTS_N listed names: nothing of the C library for memory, strings or formatting"

# ---- load test: the installed nginx loads it --------------------------------
if [ $LOAD_TEST = yes ]; then
    LT=$BUILD/loadtest
    rm -rf -- "${LT:?}"
    mkdir -p -- "$LT/logs"
    cat > "$LT/nginx.conf" <<EOF
# written by $PROG: loads the module and parses both directives
load_module $SO;
pid $LT/nginx.pid;
error_log $LT/logs/error.log;
events { worker_connections 16; }
http {
    access_log off;
    client_body_temp_path $LT/body;
    proxy_temp_path $LT/proxy;
    fastcgi_temp_path $LT/fastcgi;
    uwsgi_temp_path $LT/uwsgi;
    scgi_temp_path $LT/scgi;
    upstream ntlm_loadtest {
        ip_hash;
        ntlm;
        server 127.0.0.1:9;
        server 127.0.0.2:9;
    }
    server {
        listen 127.0.0.1:65080;
        location / {
            proxy_pass http://ntlm_loadtest;
            proxy_http_version 1.1;
            proxy_set_header Connection "";
        }
    }
}
EOF
    if "$NGINX" -t -q -p "$LT/" -e "$LT/logs/error.log" -c "$LT/nginx.conf" > "$LT/out" 2>&1; then
        say "  nginx -t: the installed nginx loads the module and accepts ntlm"
    else
        cat "$LT/out" "$LT/logs/error.log" 2>/dev/null >&2 || true
        die "the installed nginx refuses the module (see above; config: $LT/nginx.conf)"
    fi
fi

# ---- build record -----------------------------------------------------------
# the project's version: the one line of the file VERSION
VERSION=$(head -n 1 -- "$ROOT_DIR/VERSION" 2>/dev/null) || VERSION=
case $VERSION in
    [0-9]*.[0-9]*.[0-9]*) ;;
    *) die "no version in $ROOT_DIR/VERSION" ;;
esac
{
    printf 'module:          %s.so, %s %s\n' "$MODULE" "$PROJECT" "$VERSION"
    printf 'nginx:           %s (package %s, %s)\n' "$NGX_V" "${NGX_PKGV:-?}" "${NGX_ABI:-no nginx-abi}"
    printf 'tree:            %s\n' "$NGINX_SRC"
    printf 'signature:       %s\n' "$SIG_SO"
    printf 'configure:       %s\n' "${KEEP[*]}"
    printf 'left out:        %s\n' "${DROPPED[*]:-}"
    printf 'cc-opt:          %s\n' "$CC_OPT"
    printf 'ld-opt:          %s\n' "$LD_OPT"
    printf 'compiler:        %s\n' "$(gcc --version | head -n 1)"
    printf 'built:           %s by %s on %s\n' "$(date -u +%Y-%m-%dT%H:%M:%SZ)" "$(id -un)" "$(hostname)"
    printf 'sha256:          %s\n' "$(sha256sum -- "$SO" | cut -d' ' -f1)"
} > "$BUILD/BUILDINFO"

# ---- .deb -------------------------------------------------------------------
DEB=
build_deb() {
    local arch ver nv stage doc deps shl md lst
    arch=$(dpkg --print-architecture)
    nv=${NGX_PKGV:-$NGX_V}
    nv=${nv#*:}                       # no epoch
    nv=${nv//-/.}
    nv=${nv//[^A-Za-z0-9.+~]/.}
    ver="$VERSION-1+nginx$nv"
    dpkg --validate-version "$ver" 2>/dev/null || die "invalid package version $ver"

    stage=$BUILD/deb/$PKG
    doc=$stage/usr/share/doc/$PKG
    rm -rf -- "${BUILD:?}/deb"
    # packages of an earlier build here are no longer what was built
    find "${BUILD:?}" -maxdepth 1 -type f \( "${DEB_FILES[@]}" \) -delete
    mkdir -p -- "$stage/DEBIAN" "$stage/usr/lib/nginx/modules" \
                "$stage/usr/share/nginx/modules-available" "$doc"
    install -m 0644 -- "$SO" "$stage/usr/lib/nginx/modules/$MODULE.so"
    strip --strip-unneeded --remove-section=.comment --remove-section=.note \
        -- "$stage/usr/lib/nginx/modules/$MODULE.so"
    printf 'load_module modules/%s.so;\n' "$MODULE" \
        > "$stage/usr/share/nginx/modules-available/$CONF_NAME"
    install -m 0644 -- "$BUILD/BUILDINFO" "$doc/BUILDINFO"
    cat > "$doc/copyright" <<EOF
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: $PROJECT
Comment: $MODULE.so contains VMSRT (zones, descriptors,
 STR\$) and the descriptor module of the base library, statically linked.

Files: *
Copyright: Bruli, 2026
License: LGPL-2.1+
 This library is free software; you can redistribute it and/or
 modify it under the terms of the GNU Lesser General Public
 License as published by the Free Software Foundation; either
 version 2.1 of the License, or (at your option) any later version.
 .
 This library is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 Lesser General Public License for more details.
 .
 On Debian systems, the complete text of the GNU Lesser General Public
 License version 2.1 is in /usr/share/common-licenses/LGPL-2.1.
EOF

    # shared library dependencies (libc6) the Debian way
    mkdir -p -- "$TMPD/shl/debian"
    printf 'Source: %s\n\nPackage: %s\nArchitecture: any\n' "$PROJECT" "$PKG" > "$TMPD/shl/debian/control"
    shl=$(cd -- "$TMPD/shl" && dpkg-shlibdeps --warnings=0 -O -e"$stage/usr/lib/nginx/modules/$MODULE.so" 2>/dev/null) \
        || die "dpkg-shlibdeps failed on $MODULE.so"
    shl=${shl#shlibs:Depends=}
    if [ -n "$NGX_ABI" ]; then
        deps="$NGX_ABI"
    else
        warn "nginx declares no nginx-abi-*: the package depends on exactly nginx ${NGX_PKGV:-?}"
        [ -n "$NGX_PKGV" ] || die "nginx is not a Debian package here; cannot state the dependency"
        deps="nginx (= $NGX_PKGV)"
    fi
    [ -z "$shl" ] || deps="$deps, $shl"

    cat > "$stage/DEBIAN/control" <<EOF
Package: $PKG
Source: $PROJECT
Version: $ver
Architecture: $arch
Maintainer: ${DEBFULLNAME:-Bruli} <${DEBEMAIL:-$(id -un)@$(hostname -f 2>/dev/null || hostname)}>
Installed-Size: $(du -sk --exclude=DEBIAN -- "$stage" | cut -f1)
Depends: $deps
Section: httpd
Priority: optional
Description: nginx module for NTLM connection binding ("ntlm")
 ngx_http_upstream_ntlm_module, built for nginx $NGX_V:
 .
  ntlm        binds the backend connection to the client connection, for
              NTLM and Negotiate (Exchange, SharePoint, IIS); an
              open-source counterpart of the directive of nginx Plus
 .
 All memory of the module comes from VMSRT zones (no-execute mappings,
 guard pages, checked header and trailer around every block); the binding
 records of a worker are kept in a balanced tree in that memory.
 .
 The balancer is nginx's own: ip_hash, hash or another one built on round
 robin, written before ntlm in the upstream block.
EOF

    cat > "$stage/DEBIAN/preinst" <<EOF
#!/bin/sh
set -e
# dpkg calls this with "install" when the package is not installed at this
# moment - it never was, or it was removed and dpkg has kept only its
# record (state "rc") - and with "upgrade" when a version of it is
# installed. The postinst cannot tell a package that was removed and is
# installed again from an upgrade: dpkg hands it the version configured
# last in both cases. So this script leaves a mark for the postinst of the
# same run: the package is being installed, the module is to be switched
# on. Without it a package that was removed and then installed - "dpkg -r"
# and "dpkg -i", the way to a new version on a machine without a repository
# - would end with the module switched off, and nginx would refuse every
# site with: unknown directive "ntlm".
# In a subshell: a redirection that fails ends a shell outright when the
# command is one of its special ones (":"), "|| true" or not - and an
# installation must not fail because there is no /run to write to. The
# module then stays off, and the postinst says so.
if [ "\$1" = install ]; then
    ( : > /run/$PKG.install ) 2> /dev/null || true
fi
exit 0
EOF
    cat > "$stage/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
link=/etc/nginx/modules-enabled/50-$CONF_NAME
# Switch the module on when the package is installed: for the first time
# (\$2 is empty), or again after it had been removed (the mark of the
# preinst). Not on an upgrade: an administrator who removed the link keeps
# it removed.
if [ "\$1" = configure ] && [ -d /etc/nginx/modules-enabled ]; then
    if [ -z "\$2" ] || [ -e /run/$PKG.install ]; then
        if [ ! -e "\$link" ] && [ ! -L "\$link" ]; then
            ln -s /usr/share/nginx/modules-available/$CONF_NAME "\$link"
        fi
    fi
fi
rm -f /run/$PKG.install
if [ "\$1" = configure ]; then
    # Installed and not switched on - the administrator took the link away,
    # or the mark of the preinst could not be written: said, with the
    # command, because nginx's own message for it (unknown directive
    # "ntlm", in a site file) names neither the module nor the link.
    if [ ! -e "\$link" ] && [ ! -L "\$link" ]; then
        echo "$PKG: the module is installed but NOT switched on: nginx will not know \"ntlm\"."
        echo "$PKG: to switch it on:  ln -s /usr/share/nginx/modules-available/$CONF_NAME \$link"
    fi
    echo "$PKG: check and restart nginx: nginx -t && systemctl restart nginx"
fi
exit 0
EOF
    cat > "$stage/DEBIAN/postrm" <<EOF
#!/bin/sh
set -e
# the mark of the preinst does not outlive an installation that failed
rm -f /run/$PKG.install
if [ "\$1" = remove ] || [ "\$1" = purge ]; then
    link=/etc/nginx/modules-enabled/50-$CONF_NAME
    if [ -L "\$link" ] && [ "\$(readlink "\$link")" = /usr/share/nginx/modules-available/$CONF_NAME ]; then
        rm -f "\$link"
    fi
fi
exit 0
EOF
    chmod 0755 -- "$stage/DEBIAN/preinst" "$stage/DEBIAN/postinst" "$stage/DEBIAN/postrm"
    md=$(cd -- "$stage" && find usr -type f -print0 | sort -z | xargs -0 md5sum)
    printf '%s\n' "$md" > "$stage/DEBIAN/md5sums"

    DEB=$BUILD/${PKG}_${ver}_${arch}.deb
    dpkg-deb --root-owner-group -Zxz --build "$stage" "$DEB" > "$BUILD/deb.log" 2>&1 \
        || { cat "$BUILD/deb.log" >&2; die "dpkg-deb failed"; }
    # the listing into a variable first: grep -q ends early, and under
    # pipefail dpkg-deb's broken pipe would fail the test
    lst=$(dpkg-deb -c "$DEB")
    grep -q "usr/lib/nginx/modules/$MODULE.so" <<< "$lst" || die "package lacks the module"
    say "package $DEB"
    say "  Depends: $deps"
}
[ $MAKE_DEB = no ] || build_deb

# ---- local apt repository -----------------------------------------------------
# A flat repository ("./"): the packages, Packages(.gz) from
# dpkg-scanpackages and a Release with their checksums. Served from the
# directory (file:) or by any web server of your own; unsigned, so apt is
# told to trust it ([trusted=yes]) - sign the Release with your own key if
# the repository leaves the machine. Older versions of the package in DIR
# are replaced; nothing else in it is touched.
make_repo() {
    local f
    say "apt repository in $REPO"
    find "${REPO:?}" -maxdepth 1 -type f \( "${DEB_FILES[@]}" \) -delete
    cp -f -- "$DEB" "$REPO/"
    ( cd -- "$REPO" && dpkg-scanpackages --multiversion . /dev/null > Packages 2> "$BUILD/scan.log" ) \
        || { cat "$BUILD/scan.log" >&2; die "dpkg-scanpackages failed"; }
    gzip -9nkf -- "$REPO/Packages"
    {
        printf 'Origin: %s\nLabel: %s\nSuite: %s\nCodename: %s\n' "$PROJECT" "$PROJECT" "${OS_CODE:-unknown}" "${OS_CODE:-unknown}"
        printf 'Architectures: %s\n' "$(dpkg --print-architecture)"
        printf 'Description: %s %s: the nginx module\n' "$PROJECT" "$VERSION"
        printf 'Date: %s\n' "$(LC_ALL=C date -u '+%a, %d %b %Y %H:%M:%S UTC')"
        printf 'SHA256:\n'
        for f in Packages Packages.gz; do
            printf ' %s %s %s\n' "$(sha256sum -- "$REPO/$f" | cut -d' ' -f1)" \
                "$(stat -c %s -- "$REPO/$f")" "$f"
        done
    } > "$REPO/Release"
    grep -q "^Package: $PKG\$" "$REPO/Packages" || die "the repository index lacks the package"
}
[ -z "$REPO" ] || make_repo

# ---- done -------------------------------------------------------------------
say "done: $SO (build record: $BUILD/BUILDINFO)"
if [ -n "$REPO" ]; then
    cat <<EOF

Install with apt (root), on this machine or on any that sees $REPO
(copy it, or serve it with your own web server and use http:// instead):
    echo 'deb [trusted=yes] file:$REPO ./' > /etc/apt/sources.list.d/$PROJECT.list
    apt update
    apt install $PKG
    nginx -t && systemctl restart nginx
EOF
elif [ -n "$DEB" ]; then
    cat <<EOF

Install (root):
    apt install $DEB
    nginx -t && systemctl restart nginx
EOF
else
    cat <<EOF

Install by hand (root), or build the package with --deb:
    install -m 0644 $SO /usr/lib/nginx/modules/
    echo 'load_module modules/$MODULE.so;' > /etc/nginx/modules-enabled/50-$CONF_NAME
    nginx -t && systemctl restart nginx
EOF
fi
