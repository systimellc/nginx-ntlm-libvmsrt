# Installing the module

`ngx_http_upstream_ntlm_module` gives nginx the directive `ntlm`: a client connection keeps its backend connection, for NTLM and Negotiate (Kerberos). What it does and how it is made is in `nginx/README.md`. This file is the way from the source to a running nginx: build, install, configure, look.

nginx as a reverse proxy - sites, TLS, certificates - is documented by nginx itself (https://nginx.org/en/docs/). This file has only what the module adds to it.

## 1. Build

The module is built for one nginx, and its package depends on exactly that one. Build on a machine that has the nginx of the proxy: the same release of the same distribution. The scripts are written for Debian 13 (trixie, nginx 1.26), where every release is built and tested on a running site, and for Ubuntu 26.04 LTS (nginx 1.28).

Needed: nginx 1.24 or later built with `--with-compat`, its `nginx-dev`, gcc and make; for `make check` also python3 and clang 16 or later. `install-prereqs.sh` installs all of it from the apt sources the machine has (a local mirror will do), and `--check` says what is missing without installing anything.

```sh
tar xzf nginx-ntlm-libvmsrt-0.5.7.tar.gz       # into a path without spaces
cd nginx-ntlm-libvmsrt-0.5.7

sudo tools/install-prereqs.sh --dry-run        # look first
sudo tools/install-prereqs.sh --checks         # --checks: also what "make check" needs

make check                                     # the coding standards; optional
make test                                      # the tests; optional
tools/build-nginx-module.sh --deb              # as a normal user
ls build/*.deb                                 # nginx-ntlm-libvmsrt_<version>-1+nginx<its version>_amd64.deb
```

`build-nginx-module.sh` builds against the nginx tree of `nginx-dev` with the configure flags and the hardening flags of the distribution's own build, runs the tests of VMSRT and of the module, and checks the result before anybody loads it:

- the module's signature against the installed nginx,
- no text relocations, no executable stack, RELRO and BIND_NOW, no export but the module table,
- nothing taken from outside but nginx's own functions and the names on the lists (`nginx/README.md`, *What the module takes from outside itself*): no memory, string or formatting routine of the C library,
- and the module loaded into the installed nginx as a trial (`nginx -t` with `ip_hash; ntlm;`).

It stops at the first of these that fails. `--repo DIR` also puts the package into a local apt repository in `DIR`; without `--deb` or `--repo` the script leaves the module in `build/`.

**Another system, or nginx built from source:**

```sh
make -C vmsrt                                        # libvmsrt.a
cd /path/to/nginx-source
./configure --with-compat --add-dynamic-module=/path/to/nginx-ntlm-libvmsrt/nginx   # plus your own flags
make modules
```

`VMSRT=` and `NTLM_COMMON=` name the two directories if they are not beside `nginx/`.

## 2. Install

One package, and nothing beside nginx that it needs: it depends on the nginx it was built for, and on `libc6` and `libgcc-s1`, which every Debian and Ubuntu system has. Copy the file to the proxy - a proxy that reaches no network needs nothing else - and, as root:

```sh
apt install ./nginx-ntlm-libvmsrt_*.deb        # or: dpkg -i, which has nothing to resolve here
ls -l /etc/nginx/modules-enabled/ | grep ntlm  # 50-mod-http-upstream-ntlm.conf -> /usr/share/nginx/modules-available/mod-http-upstream-ntlm.conf
nginx -t && systemctl restart nginx
```

With a repository made by `--repo`, served by your own web server or copied to the proxy:

```sh
echo 'deb [trusted=yes] file:/srv/nginx-ntlm-repo ./' > /etc/apt/sources.list.d/nginx-ntlm-libvmsrt.list
apt update && apt install nginx-ntlm-libvmsrt
```

**The link switches the module on.** The package makes it whenever it is installed. An upgrade leaves it as it finds it: whoever took the link away keeps it away, and the package then says that the module is off. Without the link nginx refuses every site that says `ntlm;` with `unknown directive "ntlm"`, a message that names the site file and not its cause. This switches the module on:

```sh
ln -s /usr/share/nginx/modules-available/mod-http-upstream-ntlm.conf /etc/nginx/modules-enabled/50-mod-http-upstream-ntlm.conf
nginx -t && systemctl restart nginx
```

**A restart, not a reload,** whenever the package changes: a reloaded nginx goes on running a module file that was replaced under its name.

## 3. Configure

`ntlm` stands in the upstream block, after the balancer:

```nginx
upstream exchange {
    ip_hash;                         # the same backend for the same client
    ntlm;                            # and the client's connection keeps its backend connection
    server 10.0.0.11:443 max_fails=3 fail_timeout=10s;
    server 10.0.0.12:443 max_fails=3 fail_timeout=10s;
}

server {
    listen 443 ssl;                  # no http2 on this server: NTLM needs HTTP/1.1
    server_name mail.example.ch;
    keepalive_timeout  300s;         # the client connection carries the authentication
    keepalive_requests 100000;

    location / {
        proxy_pass https://exchange;
        proxy_http_version 1.1;          # required
        proxy_set_header Connection "";  # required
        proxy_set_header Host $host;
        proxy_read_timeout 3600s;        # long-lived MAPI/RPC requests
        proxy_buffering off;
        proxy_request_buffering off;
    }
}
```

| Form | Binds |
|---|---|
| `ntlm;` or `ntlm auth;` | from the first request with `Authorization: NTLM …` or `Negotiate …` on, like nginx Plus |
| `ntlm always;` | every HTTP/1.x client connection from its first request on |

What nginx holds you to, and what it does not:

- **The balancer comes before `ntlm`.** Every balancer built on round robin will do: the default, `hash`, `ip_hash`, `least_conn`, `random`. Written after `ntlm`, nginx refuses to start and says why.
- **No `keepalive` in that upstream.** Its cache would pass authenticated connections between users. After `ntlm` it is refused at start; before `ntlm`, every request to the upstream is refused.
- **HTTP/1.1 towards the clients.** HTTP/2 and HTTP/3 carry several requests at once on one connection and cannot carry a connection-bound authentication; their requests are not bound.
- **`proxy_set_header` is inherited only into a level that sets none.** A `proxy_set_header` in a location, also one that an `include` brings there, switches off every `proxy_set_header` of the server block for that location: the backend then gets the name of the upstream as `Host` and `Connection: close`, and a backend that closes its connection after every answer leaves nothing to bind. Set all of them at one level.
- **Never behind a front proxy that shares its connections between users**, and no location that sends credentials of its own to an upstream with `ntlm`: `nginx/README.md`, *NTLM connection binding*, has both cases and the rest of the design.

## 4. Look

The module writes nothing while all is well. Two places show what it does (`nginx/README.md`, *Checking it on a running nginx*):

- **nginx's error log,** when something is wrong: `grep -E 'ntlm|DSC-F' /var/log/nginx/error.log`. No line is the good answer; the README has the table of the messages.
- **nginx's access log,** once its format records the client connection, the backend and the time to connect of every request. The README has the format and two checks that read such a log: every authenticated client connection on one backend, and every request after a logon on the backend connection of that logon.

## 5. Updates

- **nginx:** build the package for the new version first (step 1), then `apt update && apt full-upgrade`, `nginx -t`, `systemctl restart nginx`. apt never combines the module with an nginx it does not fit.
- **The module:** install the new package, then `nginx -t && systemctl restart nginx`.

## How a release is tested

The module runs in production. Every release passes the checks and the tests of the tree (`make check`, `make test`), is built as a package and installed with dpkg and apt, and is then tested on the running site: Debian 13 (trixie), in front of Exchange Server, with real clients. `nginx/README.md`, *Limits and what has been verified*, has the details.
