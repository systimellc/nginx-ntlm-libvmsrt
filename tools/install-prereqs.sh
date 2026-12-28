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

# install-prereqs.sh -- build prerequisites for VMSRT and the nginx module
# (ntlm) on Debian 13 "trixie" and Ubuntu 26.04 LTS "resolute" (26.04.1
# included).
#
# Both distributions package nginx the same way (Ubuntu merges Debian's
# nginx): nginx-dev with the patched tree and the configure flags, and the
# nginx-abi-* virtual package. On Ubuntu nginx-dev is in "universe".
#
# Written for airgapped machines: packages come only from the apt sources
# configured on this machine (a local mirror), optionally added with --repo,
# plus .deb files from a directory (--debs). Nothing is fetched from anywhere
# else. All packages are checked for availability before anything is
# installed, so a mirror that lacks one of them changes nothing.
#
# Afterwards, as a normal user:  tools/build-nginx-module.sh --deb

set -Eeuo pipefail
umask 022
export LC_ALL=C
export DEBIAN_FRONTEND=noninteractive

PROG=${0##*/}
VERSION=0.5.6

# Test hook only (test/test_tools.sh): prefix for /etc and /usr/share paths.
ROOTDIR=${NTLM_PREREQ_ROOT:-}

# ---- packages ---------------------------------------------------------------
# build-essential: gcc, make, libc6-dev, dpkg-dev (dpkg-buildflags,
#                  dpkg-shlibdeps), binutils (readelf, nm, strings); with gcc
#                  come libasan/libubsan for the sanitizer tests of VMSRT
# nginx-dev:       the Debian-patched nginx headers, configure scripts and the
#                  configure flags of the Debian build (/usr/share/nginx/src);
#                  pulls in nginx's build dependencies and requires the same
#                  nginx version
# clang, python3: only for "make check" (--checks) - the coding-standard
#                  checks are python3 scripts, and the check of rule 21
#                  (no subscripts, no pointer arithmetic) is clang's
#                  -Wunsafe-buffer-usage, which needs clang 16 or later.
#                  The packages are built without either.
PKGS_BUILD=(build-essential)
PKGS_NGINX=(nginx nginx-dev libssl-dev libpcre2-dev zlib1g-dev)
PKGS_CHECKS=(clang python3)

# the file --repo writes: the local repository the build packages come from
SOURCES_FILE=/etc/apt/sources.list.d/nginx-ntlm-libvmsrt-build.sources
NGX_SRC=/usr/share/nginx/src

# ---- options ----------------------------------------------------------------
REPO=
SUITES=()
COMPONENTS=                  # default after check_release: by distribution
SIGNED_BY=
TRUSTED=no
WITH_SRC=no
DEBS_DIR=
WITH_NGINX=yes
WITH_CHECKS=no
DO_UPDATE=yes
CHECK_ONLY=no
DRY_RUN=no
ANY_RELEASE=no

usage() {
    cat <<EOF
Usage: $PROG [options]

Installs what is needed to build VMSRT and the nginx module on
Debian 13 (trixie) or Ubuntu 26.04 LTS (resolute), from the apt sources
configured on this machine.

Repository (optional; without it the configured sources are used as they are):
  --repo URI           add a local repository as $SOURCES_FILE,
                       e.g. http://repo.example.lan/debian or file:/srv/mirror/debian
  --suite NAME         suite of --repo, repeatable (default: the release's
                       codename, trixie or resolute)
  --components LIST    components of --repo (default: main on Debian,
                       "main universe" on Ubuntu)
  --signed-by FILE     keyring (.gpg, .asc, .pgp) that signs the --repo
                       (default: the keys apt trusts, e.g. debian-archive-keyring
                       or ubuntu-keyring, right for an unmodified mirror)
  --trusted            accept the --repo unsigned (not recommended)
  --with-src           also add deb-src for the --repo

Packages:
  --debs DIR           also install the .deb files in DIR (packages the mirror lacks)
  --no-nginx           only what VMSRT and its tests need: no nginx, no nginx-dev
  --checks             also install clang and python3 (to run "make check", the
                       coding-standard checks; not needed to build the packages)
  --no-update          do not run apt-get update

Modes:
  --check              install nothing, only verify this machine (no root needed)
  -n, --dry-run        show what would be done; apt-get simulates (no root needed)
  --any-release        do not insist on Debian 13 or Ubuntu 26.04
  -h, --help           this text
  -V, --version        version

Exit status: 0 ready to build, 1 something is missing, 2 usage error.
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
        --repo)        need_arg "$@"; REPO=$2; shift ;;
        --repo=*)      REPO=${1#*=} ;;
        --suite)       need_arg "$@"; SUITES+=("$2"); shift ;;
        --suite=*)     SUITES+=("${1#*=}") ;;
        --components)  need_arg "$@"; COMPONENTS=$2; shift ;;
        --components=*) COMPONENTS=${1#*=} ;;
        --signed-by)   need_arg "$@"; SIGNED_BY=$2; shift ;;
        --signed-by=*) SIGNED_BY=${1#*=} ;;
        --trusted)     TRUSTED=yes ;;
        --with-src)    WITH_SRC=yes ;;
        --debs)        need_arg "$@"; DEBS_DIR=$2; shift ;;
        --debs=*)      DEBS_DIR=${1#*=} ;;
        --no-nginx)    WITH_NGINX=no ;;
        --checks)      WITH_CHECKS=yes ;;
        --no-update)   DO_UPDATE=no ;;
        --check)       CHECK_ONLY=yes ;;
        -n|--dry-run)  DRY_RUN=yes ;;
        --any-release) ANY_RELEASE=yes ;;
        -h|--help)     usage; exit 0 ;;
        -V|--version)  echo "$PROG $VERSION"; exit 0 ;;
        *)             usage_error "unknown option: $1" ;;
    esac
    shift
done

if [ -z "$REPO" ]; then
    { [ ${#SUITES[@]} -eq 0 ] && [ -z "$SIGNED_BY" ] && [ $TRUSTED = no ] \
      && [ $WITH_SRC = no ] && [ -z "$COMPONENTS" ]; } \
        || usage_error "--suite, --components, --signed-by, --trusted and --with-src belong to --repo"
fi
[ -z "$SIGNED_BY" ] || [ $TRUSTED = no ] || usage_error "--signed-by and --trusted exclude each other"

# What --repo and its options say goes into an apt sources file, one field a
# line. A value with a line break in it would add fields of its own there -
# "Trusted: yes" behind a suite name switches the signature check off, a
# second "URIs:" adds an archive. So each value must be what its field
# holds and nothing else; this is checked here, before anything is read or
# written, for a value from a command line, a variable or another script
# alike.
for v in ${SUITES[@]+"${SUITES[@]}"}; do
    [[ $v =~ ^[A-Za-z0-9][A-Za-z0-9._/-]*$ ]] \
        || usage_error "--suite: not a suite name: '${v//[^[:print:]]/?}' (letters, digits, . _ - /)"
done
if [ -n "$COMPONENTS" ]; then
    [[ $COMPONENTS =~ ^[A-Za-z0-9][A-Za-z0-9._/-]*(\ [A-Za-z0-9][A-Za-z0-9._/-]*)*$ ]] \
        || usage_error "--components: not a list of component names: '${COMPONENTS//[^[:print:]]/?}' (names of letters, digits, . _ - /, one blank between them)"
fi
case $REPO in
    *[[:cntrl:][:space:]]*) usage_error "--repo: the URI contains white space or a control character" ;;
esac
case $SIGNED_BY in
    *[[:cntrl:][:space:]]*) usage_error "--signed-by: the file name contains white space or a control character, which the field Signed-By cannot hold" ;;
esac
[ $CHECK_ONLY = no ] || [ -z "$REPO$DEBS_DIR" ] || usage_error "--check installs nothing: no --repo, no --debs"

PKGS=("${PKGS_BUILD[@]}")
[ $WITH_NGINX = no ] || PKGS+=("${PKGS_NGINX[@]}")
[ $WITH_CHECKS = no ] || PKGS+=("${PKGS_CHECKS[@]}")

# ---- helpers ----------------------------------------------------------------
TMPD=
cleanup() { [ -z "$TMPD" ] || rm -rf -- "$TMPD"; }
trap cleanup EXIT

APT_OPTS=(-o DPkg::Lock::Timeout=120
          -o Dpkg::Options::=--force-confdef
          -o Dpkg::Options::=--force-confold)

nginx_bin() {
    local n
    n=$(command -v nginx 2>/dev/null) || n=/usr/sbin/nginx
    [ -x "$n" ] && printf '%s\n' "$n"
}

# Output is read completely (no early exit of awk or grep -q): with pipefail,
# a writer killed by SIGPIPE would turn a match into a failure.
pkg_version() {       # installed version or nothing
    local out
    out=$(dpkg-query -W -f='${db:Status-Abbrev} ${Version}\n' "$1" 2>/dev/null) || return 0
    awk '$1 == "ii" && !f { print $2; f = 1 }' <<< "$out"
}

candidate() {         # version apt would install, or nothing
    local out
    out=$(apt-cache policy -- "$1" 2>/dev/null) || return 0
    awk '$1 == "Candidate:" && !f { print $2; f = 1 }' <<< "$out"
}

# ---- 1. release -------------------------------------------------------------
check_release() {
    local f=$ROOTDIR/etc/os-release id='' ver='' code='' line
    [ -r "$f" ] || f=$ROOTDIR/usr/lib/os-release
    [ -r "$f" ] || die "cannot read os-release"
    while IFS= read -r line; do
        case $line in
            ID=*)               id=${line#ID=} ;;
            VERSION_ID=*)       ver=${line#VERSION_ID=} ;;
            VERSION_CODENAME=*) code=${line#VERSION_CODENAME=} ;;
        esac
    done < "$f"
    id=${id//\"/}; ver=${ver//\"/}; code=${code//\"/}
    OS_ID=$id
    OS_CODE=$code
    if [ "$id" = debian ] && { [ "$code" = trixie ] || [ "$ver" = 13 ]; }; then
        say "Debian ${ver:-13} ($code), $(dpkg --print-architecture)"
        OS_CODE=${code:-trixie}
    elif [ "$id" = ubuntu ] && { [ "$code" = resolute ] || [ "${ver%%.*}" = 26 ]; }; then
        say "Ubuntu ${ver:-26.04} ($code), $(dpkg --print-architecture)"
        OS_CODE=${code:-resolute}
    elif [ $ANY_RELEASE = yes ]; then
        warn "this is ${id:-?} ${ver:-?} (${code:-?}), not Debian 13 or Ubuntu 26.04; continuing (--any-release)"
    else
        die "this is ${id:-?} ${ver:-?} (${code:-?}), not Debian 13 (trixie) or Ubuntu 26.04 (resolute); --any-release to try anyway"
    fi
    # the defaults of --repo follow the release
    [ ${#SUITES[@]} -gt 0 ] || SUITES=("${OS_CODE:-trixie}")
    if [ -z "$COMPONENTS" ]; then
        if [ "$OS_ID" = ubuntu ]; then COMPONENTS="main universe"; else COMPONENTS=main; fi
    fi
}

# ---- 2. local repository ----------------------------------------------------
repo_path() {         # directory of a file: or copy: URI
    local p=${1#*:}
    p=${p#//}
    printf '/%s\n' "${p#/}"
}

write_sources() {
    local dest=$ROOTDIR$SOURCES_FILE new types=deb backup

    case $REPO in
        http://?*|https://?*|ftp://?*) ;;
        file:/*|copy:/*)
            [ -d "$(repo_path "$REPO")" ] || die "--repo: no directory $(repo_path "$REPO")" ;;
        *) die "--repo: unsupported URI '$REPO' (http://, https://, ftp://, file:/, copy:/)" ;;
    esac
    if [ -n "$SIGNED_BY" ]; then
        case $SIGNED_BY in /*) ;; *) SIGNED_BY=$(realpath -- "$SIGNED_BY") ;; esac
        [ -r "$SIGNED_BY" ] && [ -s "$SIGNED_BY" ] || die "--signed-by: cannot read $SIGNED_BY"
        case $SIGNED_BY in
            *.gpg|*.asc|*.pgp) ;;
            *) warn "--signed-by: apt expects a .gpg, .asc or .pgp keyring: $SIGNED_BY" ;;
        esac
    fi
    [ $WITH_SRC = no ] || types="deb deb-src"

    new=$(
        printf '# Local Debian mirror, written by %s %s\n' "$PROG" "$VERSION"
        printf 'Types: %s\n' "$types"
        printf 'URIs: %s\n' "$REPO"
        printf 'Suites: %s\n' "${SUITES[*]}"
        printf 'Components: %s\n' "$COMPONENTS"
        [ -z "$SIGNED_BY" ] || printf 'Signed-By: %s\n' "$SIGNED_BY"
        [ $TRUSTED = no ] || printf 'Trusted: yes\n'
    )

    if [ $TRUSTED = yes ]; then
        warn "--trusted: packages from $REPO are installed without signature check"
    elif [ -z "$SIGNED_BY" ]; then
        say "no --signed-by: $REPO must be signed with a key apt already trusts"
    fi

    if [ -f "$dest" ] && [ "$(cat -- "$dest")" = "$new" ]; then
        say "$SOURCES_FILE is up to date"
        return
    fi
    if [ $DRY_RUN = yes ]; then
        say "would write $SOURCES_FILE:"
        printf '%s\n' "$new" | sed 's/^/    /'
        return
    fi
    if [ -f "$dest" ]; then
        # not next to it: apt complains about unknown files in sources.list.d
        backup=$ROOTDIR/var/backups/${SOURCES_FILE##*/}.$(date +%Y%m%d-%H%M%S)
        mkdir -p -- "${backup%/*}"
        cp -p -- "$dest" "$backup"
        say "previous $SOURCES_FILE saved as ${backup#"$ROOTDIR"}"
    fi
    mkdir -p -- "${dest%/*}"
    printf '%s\n' "$new" > "$dest.tmp.$$"
    chmod 0644 -- "$dest.tmp.$$"
    mv -f -- "$dest.tmp.$$" "$dest"
    say "wrote $SOURCES_FILE"
}

# ---- 3. local .deb files ----------------------------------------------------
DEBS=()
DEB_NAMES=()
collect_debs() {
    local f name
    [ -d "$DEBS_DIR" ] || die "--debs: no directory $DEBS_DIR"
    shopt -s nullglob
    for f in "$DEBS_DIR"/*.deb; do
        f=$(realpath -- "$f")
        name=$(dpkg-deb -f "$f" Package 2>/dev/null) || die "--debs: not a Debian package: $f"
        DEBS+=("$f")
        DEB_NAMES+=("$name")
    done
    shopt -u nullglob
    [ ${#DEBS[@]} -gt 0 ] || die "--debs: no .deb files in $DEBS_DIR"
    say "${#DEBS[@]} local package(s) from $DEBS_DIR: ${DEB_NAMES[*]}"
}

# ---- 4. apt -----------------------------------------------------------------
apt_update() {
    if [ $DRY_RUN = yes ]; then
        say "would run: apt-get update"
        return
    fi
    say "apt-get update"
    if ! apt-get "${APT_OPTS[@]}" update; then
        die "apt-get update failed. On an airgapped machine, sources that point
       to the internet (deb.debian.org, archive.ubuntu.com ...) cannot be reached:
       disable them, or use only the local mirror (--repo URI)."
    fi
}

check_candidates() {
    local p n missing=() have pol
    pol=$(apt-cache policy 2>/dev/null) || pol=
    if ! grep -Eq '^ *-?[0-9]+ (https?|ftp|file|copy|cdrom|mirror[^ ]*):' <<< "$pol"; then
        [ ${#DEBS[@]} -gt 0 ] || die "apt has no package sources; give the local mirror with --repo URI"
    fi
    for p in "${PKGS[@]}"; do
        have=no
        for n in "${DEB_NAMES[@]}"; do
            [ "$n" != "$p" ] || have=yes
        done
        [ $have = yes ] && continue
        n=$(candidate "$p")
        if [ -z "$n" ] || [ "$n" = "(none)" ]; then
            missing+=("$p")
        fi
    done
    if [ ${#missing[@]} -gt 0 ]; then
        printf '%s: error: not available from the configured sources: %s\n' "$PROG" "${missing[*]}" >&2
        cat >&2 <<EOF
    Nothing has been installed. The mirror must contain these packages of
    Debian 13 (trixie) or Ubuntu 26.04 (resolute) and their dependencies;
    nginx-dev is built from the nginx source package (Architecture: all) -
    in "main" on Debian, in "universe" on Ubuntu: on Ubuntu, enable
    universe. Either add them to the mirror, or copy the .deb files to a
    directory and pass --debs DIR.
EOF
        exit 1
    fi
    say "all packages available: ${PKGS[*]}"
}

apt_install() {
    local p n names=() args out
    # a package given as .deb is installed from that file only
    for p in "${PKGS[@]}"; do
        for n in "${DEB_NAMES[@]}"; do
            [ "$n" != "$p" ] || continue 2
        done
        names+=("$p")
    done
    args=(-y --no-install-recommends install "${names[@]}" "${DEBS[@]}")
    if [ $DRY_RUN = yes ]; then
        say "would run: apt-get install ${args[*]:3}"
        if ! out=$(apt-get "${APT_OPTS[@]}" -s "${args[@]}" 2>&1); then
            printf '%s\n' "$out" >&2
            die "apt-get could not resolve the installation (see above)"
        fi
        grep -E '^(Inst|Remv) ' <<< "$out" || say "nothing to install"
        return
    fi
    say "apt-get install ${args[*]:3}"
    if ! apt-get "${APT_OPTS[@]}" "${args[@]}"; then
        die "apt-get install failed (see above). Usually the mirror lacks a
       dependency (nginx-dev pulls in nginx's build dependencies), or nginx
       and nginx-dev come from different sources: both must be the same
       Debian version."
    fi
}

# ---- 5. verification --------------------------------------------------------
NFAIL=0
NWARN=0
ok()   { printf '  [ OK ] %s\n' "$*"; }
bad()  { printf '  [FAIL] %s\n' "$*"; NFAIL=$((NFAIL + 1)); }
note() { printf '  [WARN] %s\n' "$*"; NWARN=$((NWARN + 1)); }

verify_tools() {
    local c missing=()
    for c in gcc make ar readelf nm strings dpkg-buildflags dpkg-shlibdeps dpkg-deb; do
        command -v "$c" >/dev/null 2>&1 || missing+=("$c")
    done
    if [ ${#missing[@]} -eq 0 ]; then
        ok "toolchain: $(gcc -dumpfullversion 2>/dev/null || gcc -dumpversion), make, binutils, dpkg-dev"
    else
        bad "missing programs: ${missing[*]} (build-essential)"
    fi
}

# the sanitizers of the compiler: VMSRT's tests and one build of the module's
# test run with them
verify_sanitizers() {
    local cc=${CC:-gcc}
    TMPD=${TMPD:-$(mktemp -d)}
    printf 'int main(void) { return 0; }\n' > "$TMPD/san.c"
    if "$cc" -fsanitize=address,undefined -o "$TMPD/san" "$TMPD/san.c" >/dev/null 2>&1; then
        ok "ASan/UBSan available (make -C vmsrt test)"
    else
        note "no ASan/UBSan runtime: the tests fail, also those of tools/build-nginx-module.sh (--no-test builds without them)"
    fi
}

verify_nginx() {
    local bin v vdev vng vsrc flags abi
    bin=$(nginx_bin) || { bad "nginx not installed"; return; }
    v=$("$bin" -v 2>&1 | sed -n 's|^nginx version: nginx/\([0-9][0-9.]*\).*|\1|p')
    [ -n "$v" ] || { bad "cannot read the version of $bin"; return; }
    vng=$(pkg_version nginx || true)
    vdev=$(pkg_version nginx-dev || true)
    if [ -z "$vdev" ]; then
        bad "nginx-dev not installed"
    elif [ "$vng" != "$vdev" ]; then
        bad "nginx $vng and nginx-dev $vdev differ: the module must be built for the installed nginx"
    else
        ok "nginx $v, packages nginx and nginx-dev $vng"
    fi

    if [ ! -x "$ROOTDIR$NGX_SRC/configure" ] || [ ! -f "$ROOTDIR$NGX_SRC/src/core/nginx.h" ]; then
        bad "$NGX_SRC incomplete (nginx-dev)"
        return
    fi
    vsrc=$(sed -n 's/^#define NGINX_VERSION *"\([^"]*\)".*/\1/p' "$ROOTDIR$NGX_SRC/src/core/nginx.h")
    if [ "$vsrc" = "$v" ]; then
        ok "$NGX_SRC is nginx $vsrc"
    else
        bad "$NGX_SRC is nginx ${vsrc:-?}, the binary is nginx $v"
    fi

    if [ -r "$ROOTDIR$NGX_SRC/conf_flags" ]; then
        flags=$(tr '\n' ' ' < "$ROOTDIR$NGX_SRC/conf_flags")
        case " $flags " in
            *" --with-compat "*) ok "Debian build uses --with-compat" ;;
            *) bad "conf_flags lacks --with-compat: dynamic modules would need an exact rebuild" ;;
        esac
        case " $flags " in
            *" --with-http_ssl_module "*) ok "Debian build has http_ssl (the module is built with SSL)" ;;
            *) note "conf_flags lacks --with-http_ssl_module" ;;
        esac
    else
        bad "$NGX_SRC/conf_flags missing (nginx-dev)"
    fi

    abi=$(dpkg-query -W -f='${Provides}\n' nginx 2>/dev/null || true)
    abi=$(grep -o 'nginx-abi-[^ ,]*' <<< "$abi" || true)
    abi=${abi%%$'\n'*}
    if [ -n "$abi" ]; then
        ok "nginx provides $abi (dependency of the module package)"
    else
        note "nginx declares no nginx-abi-*: the module .deb gets no ABI dependency"
    fi
}

verify_checks() {
    local v
    if ! command -v python3 >/dev/null 2>&1; then
        bad "python3 missing (--checks): make check cannot run"
    else
        ok "python3 $(python3 -c 'import sys; print("%d.%d" % sys.version_info[:2])' 2>/dev/null || echo '?')"
    fi
    if ! command -v clang >/dev/null 2>&1; then
        bad "clang missing (--checks): the check of coding standard 21 cannot run"
        return
    fi
    v=$(clang -dumpversion 2>/dev/null || true)
    v=${v%%.*}
    case $v in
        ''|*[!0-9]*) note "cannot read the version of clang; -Wunsafe-buffer-usage needs 16 or later" ;;
        *) if [ "$v" -ge 16 ]; then ok "clang $v (make check: -Wunsafe-buffer-usage)"
           else bad "clang $v is too old: the check of coding standard 21 needs 16 or later"; fi ;;
    esac
}

verify() {
    say "checking the build environment"
    verify_tools
    verify_sanitizers
    [ $WITH_NGINX = no ] || verify_nginx
    [ $WITH_CHECKS = no ] || verify_checks
    if [ $NFAIL -gt 0 ]; then
        say "$NFAIL check(s) failed, $NWARN warning(s)"
        return 1
    fi
    say "ready, $NWARN warning(s). Next, as a normal user:"
    if [ $WITH_NGINX = yes ]; then
        printf '    %s/build-nginx-module.sh --deb\n' "$(cd -- "$(dirname -- "$0")" && pwd)"
    else
        printf '    make -C %s test\n' "$(cd -- "$(dirname -- "$0")/.." && pwd)"
    fi
}

# ---- main -------------------------------------------------------------------
check_release

if [ $CHECK_ONLY = yes ]; then
    verify || exit 1
    exit 0
fi

if [ $DRY_RUN = no ] && [ -z "$ROOTDIR" ] && [ "$(id -u)" -ne 0 ]; then
    die "must run as root (or --check / --dry-run)"
fi

[ -z "$REPO" ] || write_sources
[ -z "$DEBS_DIR" ] || collect_debs
[ $DO_UPDATE = no ] || apt_update
if [ $DRY_RUN = yes ] && [ -n "$REPO" ] && ! [ -f "$ROOTDIR$SOURCES_FILE" ]; then
    say "dry run: --repo not yet configured, availability is checked against the current sources"
fi
check_candidates
apt_install

if [ $DRY_RUN = yes ]; then
    say "dry run: nothing changed"
    exit 0
fi
verify || exit 1
