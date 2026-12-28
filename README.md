# nginx-ntlm-libvmsrt

NTLM connection binding for nginx: the directive `ntlm`, an open-source
counterpart of the one in nginx Plus. A client connection keeps its backend
connection, which is what NTLM and Negotiate (Kerberos) need, because they
authenticate a TCP connection and not a request. Exchange, SharePoint, Skype
for Business and other IIS backends work behind nginx with it.

The module is written on libvmsrt (VMSRT, the OpenVMS run-time library for
Linux): its memory comes from named zones with guard pages and checked
blocks, never from the heap, and its strings are descriptors. No memory,
string or formatting routine of the C library is linked into it, and the
build proves that on the module it has linked.

```nginx
upstream exchange {
    ip_hash;        # nginx's own: the same backend for the same client
    ntlm;           # this module: the client's connection keeps its backend connection
    server 10.0.0.11:443;
    server 10.0.0.12:443;
}
```

The module runs in production: Debian 13 (trixie), in front of Exchange
Server, with Outlook and phones as its clients. Every release is tested on
that running site before it is published. Linux only.

GNU Lesser General Public License, version 2.1 or later (`LICENSE`),
© Bruli, 2026. The version is the one line of the file `VERSION`.

## Documents

| File | What |
|---|---|
| `INSTALL.md` | build the package, install it, configure `ntlm`, see it work |
| `nginx/README.md` | the module: what it binds and how that is kept safe, its memory, what it takes from outside itself, how to check it on a running nginx, limits and what was verified |
| `vmsrt/README.md` | VMSRT as it is here: zones, descriptors, strings |
| `CODING-STANDARDS.md` | the 21 rules the sources are written to, and the checks that hold them |

## Layout

| Directory | Contents |
|---|---|
| `nginx/` | the module `ngx_http_upstream_ntlm_module` |
| `vmsrt/` | VMSRT, cut down to memory and strings: zones (`LIB$` virtual memory), descriptors, `STR$`, `OTS$`, the block moves |
| `common/` | the descriptor module (`dsc.c`, `dsc.h`) and the accessors (`dscacc.h`): checked descriptor parameters, the report of a program error, every byte through its descriptor |
| `tools/` | `install-prereqs.sh` and `build-nginx-module.sh`: the build prerequisites and the package |
| `test/` | the module's tests without an nginx, and the tests of the two scripts |
| `standards/` | the checks of the coding standards |

VMSRT, `common/` and `standards/` come from the Open Office Online Server
repository (`base/vmsrt` 0.4.0, commit `860a89c`).

## Build and test

```sh
sudo tools/install-prereqs.sh --checks      # Debian 13 or Ubuntu 26.04
make check                                  # the coding standards; needs python3 and clang 16+
make test                                   # VMSRT, the module in every build nginx has, the two scripts
tools/build-nginx-module.sh --deb           # the package, for the nginx of this machine
```

`INSTALL.md` has the rest. The single suites:

```sh
make -C vmsrt test             # VMSRT: zones, arrays, strings, block moves, guard pages, program errors
make -C test test              # the module, six builds and one with sanitizers: binding, isolation, the tree, memory
make -C test test-tools        # the two scripts against stand-ins for apt, dpkg, nginx: Debian 13 and Ubuntu 26.04
```

## Building the packages on GitHub

`.github/workflows/packages.yml` builds the package with the same two
scripts in a `debian:trixie` and an `ubuntu:26.04` container. With the
contents of this folder at the root of a repository it runs on every push
to `main`, on tags `v*`, on pull requests, on Mondays (to follow the nginx
updates of the distributions) and by hand (*Actions > packages > Run
workflow*).

1. Optional, under *Settings > Secrets and variables > Actions*: variables
   `DEBFULLNAME` and `DEBEMAIL` (the packages' maintainer), secrets
   `APT_SIGNING_KEY` (ASCII-armored private key) and
   `APT_SIGNING_PASSPHRASE`. Without the key the repository is unsigned. A
   pull request's packages are never signed.
2. A run has the job *coding standards and tests* (`make check`, `make
   test`) and one build job per distribution. Its summary page shows which
   nginx version each package is for; compare it with your proxy.
3. The artifacts `nginx-ntlm-libvmsrt-debian13` and
   `nginx-ntlm-libvmsrt-ubuntu2604` are each a flat apt repository, kept 30
   days. After a failure, `build-logs-<distribution>` holds the logs of
   `build/`.

The package is only as current as the archive on the day of the run: the
module loads into exactly the nginx it was built for.
