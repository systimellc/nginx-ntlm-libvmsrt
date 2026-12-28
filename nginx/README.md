# The nginx module: `ntlm`

`ngx_http_upstream_ntlm_module` binds a client connection to its backend
connection, for NTLM and Negotiate (Kerberos): an open-source counterpart of
the `ntlm` directive of nginx Plus, written on VMSRT - its memory comes from
VMSRT zones and from nothing else, and its strings are descriptors.

It keeps nothing that outlives a connection and shares nothing between
workers or proxies. What NTLM authenticates is a TCP connection, and a TCP
connection cannot be passed to another machine: when a proxy is lost, every
connection through it is lost with it, and the clients connect and
authenticate again. That a client finds its backend again - on its next
connection, on another proxy - is the balancer's work, and nginx's own
`ip_hash` and `hash` do it with no state to share: every proxy computes the
same backend from the same client address and the same list of servers.

Building and installing: `../INSTALL.md`. nginx as a reverse proxy is
documented by nginx itself (https://nginx.org/en/docs/).

## Layout

| Path | Contents |
|---|---|
| `ngx_http_upstream_ntlm_module.c` | the module: the directive, the binding, the tree of binding records |
| `config`, `ngx_http_upstream_ntlm_module.map` | nginx's build script for the add-on; the linker script that exports the module table and nothing else |
| `calls.txt` | the two calls into the C library the module makes, each with its reason (coding standard 18) |
| `../common/` | the descriptor module and its accessors, compiled into the module; `calls.txt`: what its fault report calls |
| `../vmsrt/` | VMSRT, linked into the module as an archive; `calls.txt` and `toolchain.txt`: what it and the toolchain take from outside |
| `../test/` | the module's tests without an nginx (`test_ngx.c`, six builds and one with sanitizers) and the tests of the two scripts |
| `../tools/` | `install-prereqs.sh` and `build-nginx-module.sh` (`../INSTALL.md`) |

## NTLM connection binding

NTLM and Negotiate authenticate a TCP connection, not a request. Exchange
(Outlook Anywhere, MAPI over HTTP, EWS, ActiveSync with NTLM), SharePoint
and other IIS backends therefore need every request of one client
connection on one and the same backend connection. `ntlm` keeps it there:

```nginx
upstream exchange {
    ip_hash;                         # the same backend for the same client, on every proxy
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

`ntlm` works with every balancer built on round robin: the default, `hash`,
`ip_hash`, `least_conn` and `random`. The balancer directive comes before
`ntlm`; nginx refuses to start otherwise, and says why.

**Which balancer.** `ip_hash` and `hash $remote_addr consistent` send a
client to the same backend on every new connection, from every proxy that
has the same list of servers - which is what a second proxy behind the same
address needs, and what Open Office Online Server needs without `ntlm` (its
sessions are authenticated by the URL, not by the connection). To take a
server out for a while, mark it `down` and leave its line where it is: the
other clients then keep their backends.

**Safety design.** Compared with nginx Plus and with other open-source `ntlm` modules:

- **No sharing, ever.** A backend connection is parked only in the record of its own client connection and closed by a cleanup of that client connection's pool. The record is found by the number nginx gives each connection, which it never gives twice, and there is no shared connection cache: a recycled `ngx_connection_t` can never inherit another user's authenticated connection.
- **`keepalive` has no place** in an upstream with `ntlm`: its cache would pass authenticated connections between users. Written after `ntlm` it is rejected at start (`nginx -t`). Written before `ntlm`, nginx starts, and every request to that upstream is refused with an alert in the error log - which names the balancer ("not built on round robin"), not `keepalive` (seen in nginx 1.24.0, 26 Dec 2026). If an inner module still offers a cached connection, it is closed unused and an alert is logged. No connection is shared in any of these cases.
- **The right backend, accounted right.** A bound connection is attributed to its own backend: current peer, connection counts, `max_conns`, `down` and `max_fails` apply to it, and `$upstream_addr` names it. Other implementations let the balancer pick any peer and then send the request over the bound connection anyway.
- **Stale connections.** Before a parked connection is used again, it is checked to be still open. If the backend closed it (restart, idle timeout) or it breaks during the request, the request goes to the same backend on a fresh connection. That is not counted as a backend failure and does not move the binding; the backend answers 401 and the client authenticates again on the new connection, which is then kept.
- **Backend down.** If the bound backend is marked down, failed or full, the balancer chooses another one for the client connection and the client authenticates there. The connection stays with that backend for its life; a new client connection goes where the balancer sends it.
- **HTTP/2 and HTTP/3** multiplex requests on one client connection and cannot carry connection-based authentication. Their requests are not bound; NTLM or Negotiate arriving that way is logged once per worker. Serve these sites with HTTP/1.1.
- **Memory** of the configuration, of binding records, of the tree that finds them and of per-request state comes from VMSRT zones with checked headers and trailers (*Memory* below). Nothing of the module lies in nginx's pools.
- **Parked connections count.** While parked, a bound connection counts against its backend like one in use, so `max_conns` and `least_conn` cannot be fooled by many idle clients that each hold a bound connection.
- **One end user per parked connection.** A parked connection is reused only for the client address it was authenticated for. Behind `realip`, a front proxy that sends several users over one client connection shows up as a changing address; the parked connection is then closed, never handed to the next user, and a warning is logged once per worker.

**Never put `ntlm` behind a front proxy that shares its connections between users** (an L7 load balancer, CDN or another nginx with `keepalive` towards this one) unless that proxy passes the client address and `realip` is set up for it: otherwise nginx sees one client connection carrying several users, and the first user's authentication would serve all of them. A connection-affine front proxy, or an L4 one (TCP, PROXY protocol), is fine.

**A location that sends its own credentials** (`proxy_set_header Authorization …`) must not proxy to an upstream with `ntlm`: IIS binds Negotiate to the connection, and the client's next request on that connection would run with those credentials. The parked connection belongs to the upstream block, not to a location, so all locations that use one `ntlm` upstream should send the same `Host` and TLS name (`proxy_ssl_name`): a reused connection keeps the TLS name it was opened with.

## More than one proxy

The module holds nothing a second proxy would need. Two or more proxies
behind one service address work when each has the same site files (so the
same servers in the same order in every upstream), the same certificates,
and `ip_hash` or `hash` as the balancer: a client that arrives on another
proxy is sent to the backend it had, opens a new connection there and
authenticates again - which it has to do after a failover in any case,
since its old connection ended with the proxy it went through. Holding the
address (keepalived or what you prefer) and carrying the files between the
proxies are outside this project.

## Memory

All memory of the module comes from four named VMSRT zones - private
mappings without execute permission that carry the zone's name, each area
followed by a guard page, every block between a keyed header and trailer
that `LIB$FREE_VM` checks:

| Zone | Holds | Made by |
|---|---|---|
| `NTLM$CONF` | the configuration of each upstream block | the master, while it reads the configuration (a worker has its own copy-on-write image) |
| `NTLM$PEERS` | the state of a request while it runs | each worker |
| `NTLM$PINS` | binding records: one for each client connection and upstream block | each worker |
| `NTLM$TREE` | the nodes of the tree of binding records | each worker |

Every block is given back by a cleanup of the pool whose life it shares.
What still lies in nginx's pools is nginx's own, allocated by nginx: the
record of each such cleanup (the module registers it with a size of 0) and
the state of the balancer below `ntlm`.

Damage is a program error and is not handled: a block written past its end,
a block freed twice, a node of the tree that is no node, a record found
under another key than its own, and a write into a guard page all end the
worker with a report and a stack dump in nginx's error log
(`%DSC-F-BUGCHECK`, `%DSC-F-ACCVIO`). nginx starts a new worker. In a
worker's memory map the zones show by name
(`grep VMS:NTLM /proc/<pid>/maps`).

### The tree of binding records

A B+ tree with minimum degree 16: a node is one block of `NTLM$TREE`, an
array of 64-bit words reached by index through its array descriptor - no
structure is laid over it, and an index outside the node is a program error
of the accessor. The key is two numbers: the number nginx gave the client
connection when it accepted it (counted up for the whole nginx instance and
never given twice), and the number of the upstream block. The address of
nginx's connection structure is not the key, because nginx uses a structure
again for the next client.

Insertion and removal go down once from the root to a leaf and put the tree
in order on their way (a full node is split before it is entered, a node
with the fewest keys is filled before it is entered), so nothing goes back
up and no function calls itself. A million bound connections in one worker
make a tree of at most five levels. If a node cannot be had, the insertion
is refused, the tree stays valid, and that client connection is not bound.

## What the module takes from outside itself

The package depends on nginx's ABI, on `libc6` and on `libgcc-s1`. Both
libraries are on every Debian and Ubuntu system (`libc6` itself depends on
`libgcc-s1`), and the dependency does not mean that a memory or string
routine of the C library is used. This is all of it:

| From | Names | For |
|---|---|---|
| nginx | `ngx_...` | the interface the module is written against |
| the C library, for the module | `recv`, `errno` | is a parked backend connection still open |
| the C library, for the fault report (`dsc.c`) | `write`, `sigaction`, `sigemptyset`, `raise`, `alarm`, `pause`, `dladdr` | the report of a program error or a fault, and the end of the process |
| the C library, for VMSRT | `mmap`, `munmap`, `mprotect`, `memfd_create`, `ftruncate`, `close`, `prctl`, `sysconf`, `getrandom`, `time`; `open`, `read`, `lseek`; the mutexes and `pthread_once`; `environ`; `write`, `dladdr`, `abort` | the zones' memory, guard pages and names; the kernel's table of mappings; locks; the two settings; what VMSRT says, and the end of the process |
| the compiler's run time (`libgcc_s`) | `_Unwind_Backtrace`, `_Unwind_GetIP` | the call stack in a report |
| compiler and linker | `__stack_chk_fail`, `__tls_get_addr`, `__cxa_finalize`, and three weak names of the start files | stack protector, a thread's own variable, unloading |

`nm -D --undefined-only ngx_http_upstream_ntlm_module.so` shows them.

Every source has a list of what it may take from outside, a name and its
reason a line: `calls.txt` here, `../common/calls.txt`,
`../vmsrt/calls.txt`, and `../vmsrt/toolchain.txt` for what compiler and
linker add. `make check-calls` holds each source to its own list. `make
check-linked` links the module as nginx loads it and fails for every name
it takes from outside itself that is neither nginx's nor on a list, and
`build-nginx-module.sh` makes the same check on the real module before it
packages it.

## Checking it on a running nginx

The module writes nothing while all is well, and it keeps no log of the
bindings it makes. Two places show what it does: nginx's error log when
something is wrong, and nginx's access log, once it is told to record the
client connection and the backend of every request.

### The error log: only when something is wrong

```sh
grep -E 'ntlm|DSC-F' /var/log/nginx/error.log
```

No line is the good answer. The lines there can be:

| Message begins | Level | What it means |
|---|---|---|
| `unknown directive "ntlm"` | emerg, at start | the module is installed and not switched on: the link in `/etc/nginx/modules-enabled` is missing (`../INSTALL.md`, step 2) |
| `"ntlm" must follow the load balancing directive` | emerg, at start | a balancer (`hash`, `ip_hash`, `least_conn`, `random`, also a second one) is written after `ntlm` and has replaced it; keep one balancer and write `ntlm` after it |
| `"ntlm" cannot be combined with "keepalive"` | emerg, at start | `keepalive` is written after `ntlm`; remove it |
| `ngx_http_upstream_ntlm_module was built without SSL` | emerg, at start | the module was not built for this nginx; build it with `build-nginx-module.sh` on a machine with the same nginx |
| `ntlm: cannot create VMSRT zone` | emerg, at start | a zone could not be mapped (memory, or a limit on mappings); the worker does not start |
| `ntlm: the balancer of this upstream is not built on round robin` | alert, per request | something else than nginx's own balancers is below `ntlm` - also `keepalive` written before `ntlm`; the request is refused |
| `ntlm: refused a cached upstream connection` | alert, per request | a module below `ntlm` offered a connection from a cache; it was closed unused; remove `keepalive` |
| `ntlm: NTLM/Negotiate over HTTP/2 or HTTP/3 cannot be bound` | warn, per request | the client spoke HTTP/2 or HTTP/3; serve the site with HTTP/1.1 only (no `http2` on its `listen`) |
| `ntlm: the client address changed on one client connection` | warn, per request | a proxy in front shares its connections between users; see the warning under *NTLM connection binding* |
| `%DSC-F-BUGCHECK`, `%DSC-F-ACCVIO` | from a worker that ends | a program error or a fault (*Memory*); the lines after it are the report - please send them with the version of the module |

### The access log: which client connection reached which backend

In the file of the site, above its `server` block. A file of `sites-enabled` is read inside `http { }`, where `map` and `log_format` belong; in `conf.d` they would be there for every site of the machine.

```nginx
# which scheme the client offered - never the header itself: it carries the credentials
map $http_authorization $auth_scheme {
    default        "-";
    "~*^NTLM"      "NTLM";
    "~*^Negotiate" "Negotiate";
    "~*^Basic"     "Basic";
}
log_format sticky '$time_iso8601 client=$remote_addr conn=$connection req=$connection_requests '
                  '"$request" status=$status auth=$auth_scheme '
                  'backend=$upstream_addr connect=$upstream_connect_time';
```

In the `server` block that proxies to the upstream:

```nginx
access_log /var/log/nginx/sticky.log sticky;
```

The name of the format belongs to `access_log`; `error_log` takes a level there and answers `invalid log level "sticky"`. Then `nginx -t && systemctl reload nginx`, and `tail -f /var/log/nginx/sticky.log`. A logon looks like this:

```
... client=10.1.2.3 conn=41 req=1 "GET /ews/exchange.asmx HTTP/1.1" status=401 auth=NTLM backend=10.0.0.11:443 connect=0.004
... client=10.1.2.3 conn=41 req=2 "GET /ews/exchange.asmx HTTP/1.1" status=200 auth=NTLM backend=10.0.0.11:443 connect=0.000
```

`conn` is nginx's number of the client connection, `req` the count of requests on it. What to read from the lines:

- **The binding (`ntlm`).** All lines of one `conn` show the same `backend`. The logon is one or two `401` followed by `200` on that one `conn`, and the user is not asked again.
- **The backend connection is used again.** `connect` is `0.000` from the second request of a `conn` on. A new connection to an `https` backend shows the time of its TLS handshake there, a few milliseconds; to a backend without TLS on the same network it can be `0.000` as well and says nothing.
- **The balancer's stickiness (`ip_hash`, `hash`).** One `client` shows one `backend`, also across different `conn`. This needs two servers or more in the upstream; with one there is nothing to see. Each client with the backends it reached:

  ```sh
  awk '{ for (i = 1; i <= NF; i++) { if ($i ~ /^client=/) c = $i; if ($i ~ /^backend=/) b = $i }
         n[c " " b]++ } END { for (k in n) print k, n[k] }' /var/log/nginx/sticky.log | sort
  ```

  A client that appears with two backends was moved: after a backend failed, which is as it should be, or because the balancer does not hold it.
- **Every authenticated connection on one backend.** The first point, for the whole file at once: each client connection that offered NTLM or Negotiate, with the backends its requests reached. The request is cut out of each line first, so that nothing a client sends can stand in for a field; a line nginx answered itself (`backend=-`) is left out.

  ```sh
  awk '{ gsub(/"[^"]*"/, ""); c = a = b = ""
         for (i = 1; i <= NF; i++) { if ($i ~ /^client=/) c = $i; if ($i ~ /^conn=/) c = c " " $i; if ($i ~ /^auth=/) a = $i; if ($i ~ /^backend=/) b = $i }
         if (a ~ /NTLM|Negotiate/ && b != "" && b != "backend=-" && !((c, b) in s)) { s[c, b] = 1; n[c]++; k[c] = k[c] " " b } }
       END { for (c in n) if (n[c] > 1) { bad++; print "MORE THAN ONE:", c, k[c] } else good++
             print good + 0, "authenticated client connections stayed on one backend;", bad + 0, "did not" }' /var/log/nginx/sticky.log
  ```

  The last line counts them, and `0 did not` is what `ntlm` is for. A line `MORE THAN ONE:` names a client connection whose requests reached two backends: its backend failed while the connection lived, nginx tried a second server for one request (`backend=` then holds two addresses), or nginx was started again within the file and gave the number to a new connection - or the binding did not hold. The check compares addresses: that the same backend connection carried the requests is the next check, and how a logon ended is in `status`.
- **Every request after a logon on the backend connection of that logon.** The second point, for the whole file at once: on each client connection, every request to a backend that follows the first one with NTLM or Negotiate, counted by whether nginx had to open a backend connection for it.

  ```sh
  awk '{ t = $1; gsub(/"[^"]*"/, ""); c = a = b = k = r = st = ""
         for (i = 1; i <= NF; i++) { if ($i ~ /^client=/) c = $i; if ($i ~ /^conn=/) c = c " " $i; if ($i ~ /^req=/) r = $i
             if ($i ~ /^status=/) st = $i; if ($i ~ /^auth=/) a = $i; if ($i ~ /^backend=/) b = $i; if ($i ~ /^connect=/) { k = $i; seen++ } }
         if (b == "" || b == "backend=-") next
         if (c in bound) { if (k == "connect=0.000") reused++; else if (++opened <= 10) line[opened] = t " " c " " r " " st " " a " " k }
         else if (a ~ /NTLM|Negotiate/) bound[c] = 1 }
       END { if (!seen) { print "this log has no connect= field: the check cannot be made with it"; exit }
             for (i = 1; i <= opened && i <= 10; i++) print "NEW CONNECTION:", line[i]
             print reused + opened + 0, "requests came after a logon on their client connection:", reused + 0, "reused the backend connection,", opened + 0, "opened a new one" }' /var/log/nginx/sticky.log
  ```

  `reused` is what `ntlm` is for. `opened a new one` is not a fault by itself: a backend closes a connection that was idle for too long, the module then connects to the same backend again, and the client logs on once more - the first ten are printed as `NEW CONNECTION:` and should show `status=401`. Most requests on new connections would mean that the binding does not hold. It needs the field `connect=` in the format, and says so where there is none.

### With and without `ntlm`

The plainest proof needs a site with Windows authentication behind nginx. Open it once with `ntlm;` in the upstream and once with the line commented out. Without it nginx opens a new backend connection for every request, the two messages of the handshake reach two connections, and the logon fails or asks again and again. With it the logon works.

### The backend connections

On the nginx machine, the connections to one backend:

```sh
ss -tn dst 10.0.0.11
```

There is one established connection for each client connection that logged on, never fewer: no two clients share one.

## Limits and what has been verified

Every release passes, in the development environment (Ubuntu 24.04, nginx
1.24.0, gcc 13, clang 18):

- `make check`: the coding standards hold for the module (function headers,
  descriptors, no jump in the normal course of a function, no access to
  memory but through a descriptor, no call into the C library but the two
  in `calls.txt`); `dsc.c` and VMSRT call nothing of the C library but what
  their lists name, with gcc and clang, optimised and not; and the module
  linked with them takes nothing from outside that is on no list, with both
  compilers at both levels of `_FORTIFY_SOURCE`.
- `make test`: VMSRT's tests; the module's test in six builds (nginx
  without SSL, with SSL and `--with-compat`, with `--with-compat` alone,
  with re-resolvable servers, and two with a tree of minimum degree 2 and
  3) and once more under the address and undefined-behaviour sanitizers;
  the scripts' tests. The tree is tested against a model while records come
  and go at random, in ascending and descending order, with a zone that has
  no memory left, and by ten deliberate faults in its code, each of which
  the tests catch.
- The package, built by `build-nginx-module.sh`, with dpkg and apt in an
  overlay: the module is switched on at a first installation and at one
  after the package was removed and not purged; a link that was taken away
  stays away over an upgrade, and the package then says that the module is
  off; nginx accepts a site with `ntlm` after each installation that
  switches it on.
- The installed package in the distribution's nginx with two workers, in
  front of two TLS backends that keep their connections: binding for NTLM
  and Negotiate, none for Basic, `ntlm always`, 200 client connections at
  once and 150 more through a reload - no backend connection served two
  client connections, no request of a client connection went over a second
  backend connection.

The module runs in production, and every release is tested on that
running site before it is published: Debian 13 (trixie) with its nginx
1.26.3 and the package that `build-nginx-module.sh --deb` makes, on a
proxy in front of Exchange Server with `ip_hash; ntlm;`, with real
clients. With the two checks of *Checking it on a running nginx*, the
site's access log showed every client connection that authenticated with
NTLM or Negotiate with all its requests on one backend, none on two, and
every request that followed a logon on its client connection on the
backend connection that was there, none on a new one. Outlook (classic,
for Windows) logs on through it and works. So does the mail client of an
iPhone, which authenticates with Basic: `ntlm` does not bind that, and its
requests pass the same upstream without a binding.

Limits:

- HTTP/1.x only: a connection-based authentication cannot be carried by
  HTTP/2 or HTTP/3.
- Backends on IPv4 or IPv6; a connection to a backend on a unix socket is
  not kept.
- One backend connection for each client connection and upstream block: a
  thousand logged-on clients are a thousand connections to the backends.
  Size `worker_connections` for two connections a client.
