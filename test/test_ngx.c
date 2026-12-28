/*
 * Copyright (C) Bruli, 2026
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see
 * <https://www.gnu.org/licenses/>.
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */

/*
 * test_ngx.c -- runs ngx_http_upstream_ntlm_module.c without nginx.
 *
 * The module is included into this file, compiled against the stand-in
 * headers in test/ngx (nginx warning flags, -Werror) and driven through
 * configuration, init_module, init_process and upstream requests. Round
 * robin, pools, connections and logging are small imitations of nginx's;
 * the balancer below ntlm chooses by the client's address, as ip_hash does.
 *
 * Backend connections are real socket pairs. The backend end is a small
 * NTLM model: authentication belongs to the TCP connection (type 1 message
 * -> 401 challenge, type 3 message on the same connection -> authenticated
 * as that user, later requests on it run as that user). That is what makes
 * the connection-binding tests meaningful:
 *
 *   - ntlm: handshake across requests on one bound connection
 *   - ntlm: another client connection never gets that connection
 *   - ntlm: client connection closes -> its backend connection closes
 *   - ntlm: backend closes a parked connection (with and without event)
 *   - ntlm: bound connection breaks during a request -> same backend again,
 *           not counted as a backend failure
 *   - ntlm: bound backend goes down -> the client connection moves and the
 *           client re-authenticates; a new client connection goes where the
 *           balancer sends it
 *   - ntlm: HTTP/2 not bound, "ntlm always", directive order, keepalive
 *           rejected, cached connections from an inner module refused
 *   - the tree of binding records: against a model, with every rule of the
 *           tree checked while records come and go (built a second and a
 *           third time with a small minimum degree, for deep trees), and
 *           when its zone has no memory left
 *   - memory: where the module's memory comes from (zones, nothing in a
 *           pool), and that damage - in a node, a record, a request's
 *           state - ends the worker with a report (a program error, coding
 *           standard 20)
 */
#include "../nginx/ngx_http_upstream_ntlm_module.c"

/* VMSRT's own view of a zone, for the tests: what it has given out, how it
 * is mapped */
#include <vrt$routines.h>

#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <signal.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
    fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fails++; } } while (0)

/* ------------------------------------------------------------------------ */
/* nginx imitations                                                         */
/* ------------------------------------------------------------------------ */

time_t ngx_stub_time = 1700000000;
static ngx_log_t   stub_log;
static ngx_cycle_t stub_cycle = { NULL, &stub_log, NULL, 0 };
volatile ngx_cycle_t *ngx_cycle = &stub_cycle;
ngx_module_t ngx_http_upstream_module;
ngx_uint_t   ngx_exiting;
/* two HTTP modules in this "nginx": the upstream module (index 0) and
 * ntlm (index 1); every array of server configurations has two
 * elements */
ngx_uint_t   ngx_http_max_module = 2;
sig_atomic_t ngx_terminate;

static int  n_alert, n_warn, n_emerg;
static char last_alert[512], last_warn[512], last_emerg[512];

static void vfmt(char *out, size_t n, const char *fmt, va_list ap)
{
    size_t o = 0;
    while (*fmt && o + 1 < n) {
        if (*fmt != '%') { out[o++] = *fmt++; continue; }
        fmt++;
        if (*fmt == '%') { out[o++] = '%'; fmt++; continue; }
        if (!strncmp(fmt, "08XD", 4)) {
            o += (size_t)snprintf(out + o, n - o, "%08X", va_arg(ap, unsigned int));
            fmt += 4;
        } else if (*fmt == 'V') {
            ngx_str_t *s = va_arg(ap, ngx_str_t *);
            o += (size_t)snprintf(out + o, n - o, "%.*s", (int)s->len, (char *)s->data);
            fmt++;
        } else if (*fmt == 's') {
            o += (size_t)snprintf(out + o, n - o, "%s", va_arg(ap, char *));
            fmt++;
        } else if (*fmt == 'd') {
            o += (size_t)snprintf(out + o, n - o, "%d", va_arg(ap, int));
            fmt++;
        } else {
            out[o++] = '?';
            fmt++;
        }
        if (o >= n) o = n - 1;
    }
    out[o] = 0;
}

static void vlog(ngx_uint_t level, const char *fmt, va_list ap)
{
    char buf[512];
    vfmt(buf, sizeof buf, fmt, ap);
    if (level <= NGX_LOG_EMERG) {
        n_emerg++;
        snprintf(last_emerg, sizeof last_emerg, "%s", buf);
    } else if (level <= NGX_LOG_ALERT) {
        n_alert++;
        snprintf(last_alert, sizeof last_alert, "%s", buf);
    } else {
        n_warn++;
        snprintf(last_warn, sizeof last_warn, "%s", buf);
    }
    if (getenv("NGX_TEST_VERBOSE"))
        fprintf(stderr, "[log %d] %s\n", (int)level, buf);
}

void ngx_log_error(ngx_uint_t level, ngx_log_t *log, int err, const char *fmt, ...)
{
    va_list ap;
    (void)log; (void)err;
    va_start(ap, fmt);
    vlog(level, fmt, ap);
    va_end(ap);
}

void ngx_conf_log_error(ngx_uint_t level, ngx_conf_t *cf, int err, const char *fmt, ...)
{
    va_list ap;
    (void)cf; (void)err;
    va_start(ap, fmt);
    vlog(level, fmt, ap);
    va_end(ap);
}

/* pools: malloc'ed chunks plus cleanup handlers, like ngx_destroy_pool */
static ngx_pool_t *pool_new(void) { return calloc(1, sizeof(ngx_pool_t)); }

/* what the stand-in pools have given out: the tests hold it against what
 * the module may take from a pool - nothing of its own */
static uint64_t pool_bytes;

void *ngx_palloc(ngx_pool_t *p, size_t size)
{
    void *m = malloc(size ? size : 1);
    pool_bytes += size;
    p->chunks = realloc(p->chunks, sizeof(void *) * (size_t)(p->n + 1));
    p->chunks[p->n++] = m;
    return m;
}

void *ngx_pcalloc(ngx_pool_t *p, size_t size)
{
    void *m = ngx_palloc(p, size);
    memset(m, 0, size);
    return m;
}

ngx_pool_cleanup_t *ngx_pool_cleanup_add(ngx_pool_t *p, size_t size)
{
    ngx_pool_cleanup_t *c = ngx_palloc(p, sizeof *c);
    c->data = size ? ngx_palloc(p, size) : NULL;
    c->handler = NULL;
    c->next = p->cleanup;
    p->cleanup = c;
    return c;
}

void ngx_destroy_pool(ngx_pool_t *p)
{
    ngx_pool_cleanup_t *c;
    int i;
    for (c = p->cleanup; c; c = c->next)
        if (c->handler)
            c->handler(c->data);
    for (i = 0; i < p->n; i++)
        free(p->chunks[i]);
    free(p->chunks);
    free(p);
}

ngx_int_t ngx_cmp_sockaddr(struct sockaddr *sa1, socklen_t slen1,
    struct sockaddr *sa2, socklen_t slen2, ngx_uint_t cmp_port)
{
    (void)slen1; (void)slen2;
    if (sa1->sa_family != sa2->sa_family)
        return NGX_DECLINED;
    if (sa1->sa_family == AF_INET) {
        struct sockaddr_in *a = (void *)sa1, *b = (void *)sa2;
        if (cmp_port && a->sin_port != b->sin_port) return NGX_DECLINED;
        return a->sin_addr.s_addr == b->sin_addr.s_addr ? NGX_OK : NGX_DECLINED;
    }
    {
        struct sockaddr_in6 *a = (void *)sa1, *b = (void *)sa2;
        if (cmp_port && a->sin6_port != b->sin6_port) return NGX_DECLINED;
        return memcmp(&a->sin6_addr, &b->sin6_addr, 16) == 0 ? NGX_OK : NGX_DECLINED;
    }
}

ngx_int_t ngx_handle_read_event(ngx_event_t *rev, ngx_uint_t flags)
{
    (void)rev; (void)flags;
    return NGX_OK;
}

/* ------------------------------------------------------------------------ */
/* upstream: three servers, round robin by rotation                         */
/* ------------------------------------------------------------------------ */

#define NPEERS 3
static const char *peer_names[NPEERS] = { "10.0.0.1:443", "10.0.0.2:443", "[fd00::3]:443" };
static struct sockaddr_in6           peer_sa[NPEERS];
static ngx_http_upstream_rr_peer_t   peers[NPEERS];
static ngx_http_upstream_rr_peers_t  peerset;
static unsigned int                  rr_next;
#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
/* nginx 1.27.3 and later: the list is in a zone, its servers can change */
static ngx_uint_t                    peer_config = 1;
static int                           peers_freed;
static ngx_http_upstream_rr_peer_t  *last_freed;

/* the slab's stand-in: a peer that is freed is poisoned, so that whoever
 * touches it afterwards is found (its address pointer faults, its count is
 * checked at the end) */
void ngx_stub_peer_free(ngx_http_upstream_rr_peers_t *ps, ngx_http_upstream_rr_peer_t *peer)
{
    (void)ps;
    peers_freed++;
    last_freed = peer;
    peer->sockaddr = NULL;
    peer->conns = 0xDEAD;
    peer->refs = 0xDEAD;
}
#endif

static void peers_init(void)
{
    int i;
    memset(&peerset, 0, sizeof peerset);
    peerset.number = NPEERS;
    peerset.peer = &peers[0];
#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    peerset.shpool = &peerset;
    peerset.config = &peer_config;
#endif
    for (i = 0; i < NPEERS; i++) {
        memset(&peer_sa[i], 0, sizeof peer_sa[i]);
        if (i < 2) {
            struct sockaddr_in *s = (void *)&peer_sa[i];
            s->sin_family = AF_INET;
            s->sin_port = htons(443);
            inet_pton(AF_INET, i == 0 ? "10.0.0.1" : "10.0.0.2", &s->sin_addr);
            peers[i].socklen = sizeof(struct sockaddr_in);
        } else {
            peer_sa[i].sin6_family = AF_INET6;
            peer_sa[i].sin6_port = htons(443);
            inet_pton(AF_INET6, "fd00::3", &peer_sa[i].sin6_addr);
            peers[i].socklen = sizeof(struct sockaddr_in6);
        }
        peers[i].sockaddr = (struct sockaddr *)&peer_sa[i];
        peers[i].name.data = (u_char *)peer_names[i];
        peers[i].name.len = strlen(peer_names[i]);
        peers[i].max_fails = 1;          /* nginx default: one failure counts */
        peers[i].fail_timeout = 10;
        peers[i].next = i + 1 < NPEERS ? &peers[i + 1] : NULL;
    }
}

static int peer_index(struct sockaddr *sa)
{
    int i;
    for (i = 0; i < NPEERS; i++)
        if (sa == peers[i].sockaddr)
            return i;
    return -1;
}

ngx_int_t ngx_http_upstream_init_round_robin(ngx_conf_t *cf, ngx_http_upstream_srv_conf_t *us)
{
    (void)cf;
    us->peer.init = ngx_http_upstream_init_round_robin_peer;
    us->peer.data = &peerset;            /* as nginx: the upstream's peer list */
    return NGX_OK;
}

ngx_int_t ngx_http_upstream_init_round_robin_peer(ngx_http_request_t *r,
    ngx_http_upstream_srv_conf_t *us)
{
    ngx_http_upstream_rr_peer_data_t *rrp = r->upstream->peer.data;
    (void)us;
    /* as nginx's round robin: a balancer built on it hands its own data
       in, and round robin used directly makes it from the request's pool */
    if (rrp == NULL) {
        rrp = ngx_palloc(r->pool, sizeof *rrp);
        if (rrp == NULL)
            return NGX_ERROR;
        r->upstream->peer.data = rrp;
    }
    rrp->peers = &peerset;
    rrp->current = NULL;
    rrp->data = 0;
    rrp->tried = &rrp->data;
#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    rrp->config = *peerset.config;
#endif
    r->upstream->peer.get = ngx_http_upstream_get_round_robin_peer;
    r->upstream->peer.free = ngx_http_upstream_free_round_robin_peer;
    r->upstream->peer.tries = NPEERS;
    return NGX_OK;
}

/* Where the balancer starts to look for a peer: a function of the client's
 * address alone, as with ip_hash or hash. The same client gets the same
 * backend on every new connection as long as that backend takes
 * connections, and goes back to it when it does again. (Before the first
 * request of a client, peers take turns.) */
/* the address of the client whose request is being served: a copy, taken
 * when the request begins (the client's own structure may be gone by the
 * time a test asks the balancer by hand) */
static struct sockaddr_in6  cur_client;
static int                  have_client;

static unsigned int rr_start(void)
{
    if (!have_client)
        return rr_next;
    if (cur_client.sin6_family == AF_INET6)
        return cur_client.sin6_addr.s6_addr[15];
    return ((const unsigned char *)&((const struct sockaddr_in *)(const void *)&cur_client)->sin_addr)[3];
}

ngx_int_t ngx_http_upstream_get_round_robin_peer(ngx_peer_connection_t *pc, void *data)
{
    ngx_http_upstream_rr_peer_data_t *rrp = data;
    unsigned int k, start = rr_start();
#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    /* as nginx: a list that changed since the request began is "busy" */
    if (rrp->peers->config && rrp->config != *rrp->peers->config)
        return NGX_BUSY;
#endif
    for (k = 0; k < NPEERS; k++) {
        unsigned int i = (start + k) % NPEERS;
        uintptr_t m = (uintptr_t)1 << i;
        if ((rrp->tried[0] & m) || peers[i].down || peers[i].sockaddr == NULL
            || (peers[i].fails >= peers[i].max_fails
                && ngx_time() - peers[i].checked <= peers[i].fail_timeout)
            || (peers[i].max_conns && peers[i].conns >= peers[i].max_conns))
            continue;
        rr_next = i + 1;
        rrp->tried[0] |= m;
        rrp->current = &peers[i];
#if (NGX_NTLM_RR_REFS)
        ngx_http_upstream_rr_peer_ref(rrp->peers, rrp->current);
#endif
        pc->sockaddr = peers[i].sockaddr;
        pc->socklen = peers[i].socklen;
        pc->name = &peers[i].name;
        peers[i].conns++;
        return NGX_OK;
    }
    return NGX_ERROR;
}

void ngx_http_upstream_free_round_robin_peer(ngx_peer_connection_t *pc, void *data,
    ngx_uint_t state)
{
    ngx_http_upstream_rr_peer_data_t *rrp = data;
    if (rrp->current) {
        if (rrp->current->conns)
            rrp->current->conns--;
        if (state & NGX_PEER_FAILED) {
            rrp->current->fails++;
            rrp->current->checked = ngx_time();
        }
#if (NGX_NTLM_RR_REFS)
        /* as nginx: the request's reference goes back; a zombie whose last
         * one this was is freed here */
        (void)ngx_http_upstream_rr_peer_unref(rrp->peers, rrp->current);
#endif
    }
    if (pc->tries)
        pc->tries--;
}

/* ------------------------------------------------------------------------ */
/* connections: client side and backend side (NTLM model)                   */
/* ------------------------------------------------------------------------ */

typedef struct {
    ngx_connection_t  c;                 /* first: the module sees only this */
    ngx_event_t       rev, wev;
    int               backend_fd;        /* the backend's end of the pair */
    int               peer;
    int               id;
    int               state;             /* 0 new, 1 challenged, 2 authenticated */
    char              user[16];
    int               closed_by_nginx;
} upconn;

#define MAXUP 4096
static upconn *ups[MAXUP];
static int     nups, open_ups;

static upconn *up_new(int peer)
{
    int sv[2];
    upconn *u = calloc(1, sizeof *u);
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) { perror("socketpair"); exit(2); }
    fcntl(sv[0], F_SETFL, O_NONBLOCK);
    u->c.fd = sv[0];
    u->backend_fd = sv[1];
    u->c.read = &u->rev;
    u->c.write = &u->wev;
    u->rev.data = &u->c;
    u->wev.data = &u->c;
    u->wev.write = 1;
    u->c.pool = pool_new();
    u->peer = peer;
    u->id = nups;
    ups[nups++] = u;
    open_ups++;
    return u;
}

/* nginx's close: called by the module (parked connections) and the harness */
void ngx_close_connection(ngx_connection_t *c)
{
    upconn *u = (upconn *)c;
    close(c->fd);
    c->fd = -1;
    u->closed_by_nginx = 1;
    open_ups--;
}

#if (NGX_SSL)
/* TLS shutdown of a parked backend connection: NGX_AGAIN first, then done */
static int        n_ssl_shutdown;
static ngx_int_t  ssl_shutdown_rc;

ngx_int_t ngx_ssl_shutdown(ngx_connection_t *c)
{
    (void)c;
    n_ssl_shutdown++;
    return ssl_shutdown_rc;
}
#endif

/* the backend saw the close? */
static int backend_sees_eof(upconn *u)
{
    char b;
    return read(u->backend_fd, &b, 1) == 0;
}

/* backend closes a connection on its own (restart, idle timeout) */
static void backend_close(upconn *u)
{
    close(u->backend_fd);
    u->backend_fd = -1;
}

/* the backend's answer to one request on connection u */
static int backend_serve(upconn *u, const char *auth, char *user)
{
    user[0] = 0;
    if (auth && !strncmp(auth, "NTLM T1", 7)) {
        u->state = 1;
        return 401;
    }
    if (auth && !strncmp(auth, "NTLM T3:", 8)) {
        if (u->state != 1) {             /* no challenge on this connection */
            u->state = 0;
            return 401;
        }
        u->state = 2;
        snprintf(u->user, sizeof u->user, "%s", auth + 8);
    }
    if (u->state == 2) {
        snprintf(user, 16, "%s", u->user);
        return 200;
    }
    return 401;
}

typedef struct {
    ngx_connection_t    c;
    ngx_event_t         rev, wev;
    struct sockaddr_in6 sa;
    int                 h2;
} client;

/* nginx counts every connection it accepts, and no number is given twice */
static ngx_atomic_uint_t  conn_counter;

static client *client_new(const char *addr)
{
    client *cl = calloc(1, sizeof *cl);
    cl->c.number = ++conn_counter;
    if (strchr(addr, ':')) {
        cl->sa.sin6_family = AF_INET6;
        inet_pton(AF_INET6, addr, &cl->sa.sin6_addr);
    } else {
        struct sockaddr_in *s = (void *)&cl->sa;
        s->sin_family = AF_INET;
        inet_pton(AF_INET, addr, &s->sin_addr);
    }
    cl->c.sockaddr = (struct sockaddr *)&cl->sa;
    cl->c.read = &cl->rev;
    cl->c.write = &cl->wev;
    cl->c.pool = pool_new();
    return cl;
}

static void client_close(client *cl)
{
    ngx_destroy_pool(cl->c.pool);        /* runs the binding cleanup */
    free(cl);
}

/* configuration: one upstream block using ntlm */
static ngx_http_upstream_srv_conf_t   uscf;
static void                          *srv_confs[2];
static ngx_http_conf_ctx_t            conf_ctx = { NULL, srv_confs, NULL };
static ngx_http_upstream_srv_conf_t  *upstream_list[1] = { &uscf };
static ngx_http_upstream_main_conf_t  umcf;
static ngx_http_upstream_ntlm_conf_t *dcf;

ngx_http_upstream_main_conf_t *ngx_stub_upstream_main_conf(ngx_cycle_t *c)
{
    (void)c;
    return &umcf;
}

typedef struct {
    int    status;
    int    peer;                         /* backend that answered */
    int    conn;                         /* backend connection id */
    int    reused;                       /* get returned NGX_DONE */
    char   user[16];
} result;

/*
 * One request on a client connection, the way ngx_http_upstream drives the
 * balancer: init peer, get, connect or reuse, request, free, close what the
 * balancer did not keep. fail_once: the reused connection breaks during the
 * request (backend closed it just before), nginx retries.
 */
static result request(client *cl, const char *auth, int fail_once)
{
    ngx_http_upstream_t up;
    ngx_http_request_t r;
    ngx_table_elt_t h;
    ngx_peer_connection_t *pc;
    result res;
    upconn *u = NULL;
    ngx_int_t rc;

    memset(&res, 0, sizeof res);
    res.peer = res.conn = -1;
    memset(&up, 0, sizeof up);
    memset(&r, 0, sizeof r);
    r.connection = &cl->c;
    cur_client = cl->sa;
    have_client = 1;
    r.pool = pool_new();
    r.upstream = &up;
    r.main = &r;
    r.http_version = cl->h2 ? NGX_HTTP_VERSION_20 : NGX_HTTP_VERSION_11;
    if (auth) {
        h.value.data = (u_char *)auth;
        h.value.len = strlen(auth);
        r.headers_in.authorization = &h;
    }
    pc = &up.peer;
    pc->log = &stub_log;

    CHECK(uscf.peer.init(&r, &uscf) == NGX_OK, "init peer");

    for (;;) {
        rc = pc->get(pc, pc->data);
        if (rc == NGX_DONE) {
            u = (upconn *)pc->connection;
            res.reused = 1;
            CHECK(u->peer == peer_index(pc->sockaddr),
                  "reused connection goes to its own backend (%d vs %d)",
                  u->peer, peer_index(pc->sockaddr));
        } else if (rc == NGX_OK) {
            CHECK(pc->connection == NULL, "no connection on NGX_OK");
            u = up_new(peer_index(pc->sockaddr));
            pc->connection = &u->c;
        } else {
            break;
        }
        pc->connection->requests++;
        if (fail_once && res.reused) {
            fail_once = 0;
            /* the request hits a connection the backend has just closed */
            pc->free(pc, pc->data, NGX_PEER_FAILED);
            if (pc->connection) {
                ngx_destroy_pool(pc->connection->pool);
                ngx_close_connection(pc->connection);
                pc->connection = NULL;
            }
            res.reused = 0;
            continue;
        }
        res.status = backend_serve(u, auth, res.user);
        res.peer = u->peer;
        res.conn = u->id;
        up.keepalive = 1;
        up.request_body_sent = 1;
        pc->free(pc, pc->data, 0);
        break;
    }
    if (pc->connection) {                /* not kept: nginx closes it */
        ngx_destroy_pool(pc->connection->pool);
        ngx_close_connection(pc->connection);
        pc->connection = NULL;
    }
    ngx_destroy_pool(r.pool);
    return res;
}

static uint64_t zone_blocks(unsigned int zone)
{
    uint64_t mapped = 0, inuse = 0, blocks = 0;
    if (zone)
        vrt$zone_stats(&zone, &mapped, &inuse, &blocks);
    return blocks;
}

static ngx_conf_t make_cf(ngx_str_t *args, ngx_uint_t n, ngx_array_t *arr)
{
    ngx_conf_t cf;
    memset(&cf, 0, sizeof cf);
    arr->elts = args;
    arr->nelts = n;
    cf.args = arr;
    cf.cycle = &stub_cycle;
    cf.pool = pool_new();
    cf.log = &stub_log;
    cf.ctx = &conf_ctx;
    return cf;
}

static void configure(void)
{
    static ngx_str_t a2[] = { ngx_string("ntlm") };
    static ngx_array_t arr2;
    ngx_conf_t cf2;
    uint64_t pool_before;

    ngx_http_upstream_module.ctx_index = 0;
    ngx_http_upstream_ntlm_module.ctx_index = 1;
    uscf.srv_conf = srv_confs;
    srv_confs[0] = &uscf;
    cf2 = make_cf(a2, 1, &arr2);
    pool_before = pool_bytes;
    srv_confs[1] = dcf = ngx_http_upstream_ntlm_create_conf(&cf2);
    umcf.upstreams.elts = upstream_list;
    umcf.upstreams.nelts = 1;

    CHECK(dcf != NULL && ngx_ntlm_conf_zone != 0 && zone_blocks(ngx_ntlm_conf_zone) == 1,
          "the configuration is a block of the zone NTLM$CONF");
    CHECK(pool_bytes == pool_before + sizeof(ngx_pool_cleanup_t),
          "and nothing of it lies in nginx's pool but nginx's own cleanup record (%llu bytes taken)",
          (unsigned long long)(pool_bytes - pool_before));
    CHECK(dcf->ntlm == NGX_NTLM_OFF && dcf->id == 0, "unset: no ntlm, no number");
    CHECK(ngx_http_upstream_ntlm(&cf2, NULL, dcf) == NGX_CONF_OK, "ntlm accepted");
    CHECK(dcf->ntlm == NGX_NTLM_AUTH && dcf->id != 0, "\"ntlm\" is \"ntlm auth\", and the block has its number");
    CHECK(uscf.peer.init_upstream == ngx_http_upstream_init_ntlm
          && dcf->ntlm_original_init == ngx_http_upstream_init_round_robin, "ntlm wraps round robin");
    CHECK(uscf.peer.init_upstream(&cf2, &uscf) == NGX_OK && uscf.peer.init, "init_upstream");
}

/* other directive orders and combinations, on scratch configurations */
static void test_config_rules(void)
{
    static ngx_str_t a1[] = { ngx_string("ntlm"), ngx_string("always") };
    static ngx_str_t a3[] = { ngx_string("ntlm"), ngx_string("sometimes") };
    static ngx_str_t a4[] = { ngx_string("ntlm"), ngx_string("auth") };
    static ngx_array_t r1, r3, r4;
    ngx_http_upstream_srv_conf_t us2;
    void *confs2[2];
    ngx_http_conf_ctx_t ctx2 = { NULL, confs2, NULL };
    ngx_http_upstream_ntlm_conf_t *d2;
    ngx_conf_t cf1 = make_cf(a1, 2, &r1), cf3 = make_cf(a3, 2, &r3), cf4 = make_cf(a4, 2, &r4);
    uint64_t blocks;
    int e;

    memset(&us2, 0, sizeof us2);
    us2.srv_conf = confs2;
    confs2[0] = &us2;
    cf1.ctx = cf3.ctx = cf4.ctx = &ctx2;
    blocks = zone_blocks(ngx_ntlm_conf_zone);
    confs2[1] = d2 = ngx_http_upstream_ntlm_create_conf(&cf1);

    CHECK(ngx_http_upstream_ntlm(&cf1, NULL, d2) == NGX_CONF_OK && d2->ntlm == NGX_NTLM_ALWAYS,
          "ntlm always");
    CHECK(d2->id != 0 && d2->id != dcf->id, "every upstream block with ntlm has a number of its own (%lu, %lu)",
          (unsigned long)dcf->id, (unsigned long)d2->id);
    CHECK(us2.peer.init_upstream == ngx_http_upstream_init_ntlm
          && d2->ntlm_original_init == ngx_http_upstream_init_round_robin, "no balancer named: round robin");
    CHECK(ngx_http_upstream_ntlm(&cf3, NULL, d2) != NGX_CONF_OK, "duplicate ntlm rejected");
    d2->ntlm = NGX_NTLM_OFF;
    e = n_emerg;
    CHECK(ngx_http_upstream_ntlm(&cf3, NULL, d2) == NGX_CONF_ERROR && n_emerg == e + 1,
          "bad ntlm parameter rejected");
    CHECK(ngx_http_upstream_ntlm(&cf4, NULL, d2) == NGX_CONF_OK && d2->ntlm == NGX_NTLM_AUTH, "ntlm auth");
    d2->ntlm = NGX_NTLM_ALWAYS;

    /* keepalive after ntlm wraps it: refused when the upstream is initialised */
    us2.peer.init_upstream = (ngx_http_upstream_init_pt)ngx_http_upstream_init_round_robin;
    e = n_emerg;
    CHECK(ngx_http_upstream_init_ntlm(&cf1, &us2) == NGX_ERROR && n_emerg == e + 1
          && strstr(last_emerg, "keepalive"), "keepalive around ntlm rejected: %s", last_emerg);

    /* a balancer directive after ntlm replaced it: refused at startup */
    {
        ngx_http_upstream_srv_conf_t *saved = upstream_list[0];
        upstream_list[0] = &us2;
        e = n_emerg;
        CHECK(ngx_http_upstream_ntlm_init_module(&stub_cycle) == NGX_ERROR && n_emerg == e + 1
              && strstr(last_emerg, "must follow"), "replaced ntlm rejected: %s", last_emerg);
        upstream_list[0] = saved;
    }

    /* the scratch configuration goes back to its zone with its pool, as a
       configuration does that a reload has replaced */
    CHECK(zone_blocks(ngx_ntlm_conf_zone) == blocks + 1, "a second configuration: a second block");
    ngx_destroy_pool(cf1.pool);
    CHECK(zone_blocks(ngx_ntlm_conf_zone) == blocks, "given back by the cleanup of the configuration's pool");
    printf("config rules: ok (always, auth, numbers, keepalive and replacement rejected, zone NTLM$CONF)\n");
}

/* an inner module offering a cached connection is never trusted */
static ngx_connection_t *fake_cached;
static ngx_int_t fake_get(ngx_peer_connection_t *pc, void *data)
{
    ngx_int_t rc = ngx_http_upstream_get_round_robin_peer(pc, data);
    upconn *u;
    if (rc != NGX_OK)
        return rc;
    u = up_new(peer_index(pc->sockaddr));
    u->state = 2;
    strcpy(u->user, "mallory");
    fake_cached = &u->c;
    pc->connection = &u->c;
    pc->cached = 1;
    return NGX_DONE;
}

static void test_inner_cache(void)
{
    ngx_ntlm_peer_data_t np;
    ngx_http_upstream_rr_peer_data_t rrp;
    ngx_http_request_t r;
    ngx_peer_connection_t pc;
    client *cl = client_new("192.0.2.99");
    int a = n_alert;

    memset(&np, 0, sizeof np);
    memset(&rrp, 0, sizeof rrp);
    memset(&r, 0, sizeof r);
    memset(&pc, 0, sizeof pc);
    rrp.peers = &peerset;
    rrp.tried = &rrp.data;
#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    rrp.config = *peerset.config;
#endif
    r.connection = &cl->c;
    r.main = &r;
    r.http_version = NGX_HTTP_VERSION_11;
    np.conf = dcf;
    np.request = &r;
    np.data = &rrp;
    np.tried_words = 1;
    np.bindable = 1;
    np.original_get_peer = fake_get;
    np.original_free_peer = ngx_http_upstream_free_round_robin_peer;
    pc.log = &stub_log;

    CHECK(ngx_http_upstream_get_ntlm_peer(&pc, &np) == NGX_OK && pc.connection == NULL && !pc.cached,
          "cached connection from inner module refused");
    CHECK(((upconn *)fake_cached)->closed_by_nginx, "and closed");
    CHECK(n_alert == a + 1 && strstr(last_alert, "keepalive"), "alert: %s", last_alert);
    ngx_http_upstream_free_round_robin_peer(&pc, &rrp, 0);
    client_close(cl);
    printf("inner cache: ok (another user's connection is closed, not used)\n");
}

/*
 * Every callback that nginx calls with peer.data must reach the balancer
 * with the balancer's own data: notify always, the TLS session callbacks
 * whenever nginx has them (SSL or --with-compat).
 */
/* a balancer built on round robin, as nginx's own are: its data begins with
 * round robin's */
static struct {
    ngx_http_upstream_rr_peer_data_t  rrp;
    int                               own;
} cb_inner;
static int          cb_calls, cb_foreign;
static void        *cb_data;
static ngx_uint_t   cb_type, cb_with;

static void cb_notify(ngx_peer_connection_t *pc, void *data, ngx_uint_t type)
{
    (void)pc;
    cb_data = data;
    cb_type = type;
    cb_calls++;
}

#if (NGX_SSL || NGX_COMPAT)
static ngx_int_t cb_set(ngx_peer_connection_t *pc, void *data)
{
    (void)pc;
    cb_data = data;
    cb_calls++;
    return NGX_OK;
}

static void cb_save(ngx_peer_connection_t *pc, void *data)
{
    (void)pc;
    cb_data = data;
    cb_calls++;
}
#endif

static ngx_int_t cb_init_peer(ngx_http_request_t *r, ngx_http_upstream_srv_conf_t *us)
{
    static long foreign[8];              /* data of another kind altogether */

    if (cb_foreign) {
        r->upstream->peer.data = foreign;
        return NGX_OK;
    }
    memset(&cb_inner, 0, sizeof cb_inner);
    r->upstream->peer.data = &cb_inner;
    if (ngx_http_upstream_init_round_robin_peer(r, us) != NGX_OK)
        return NGX_ERROR;
    r->upstream->peer.get = fake_get;
    r->upstream->peer.free = ngx_http_upstream_free_round_robin_peer;
    r->upstream->peer.notify = cb_with ? cb_notify : NULL;
#if (NGX_SSL || NGX_COMPAT)
    r->upstream->peer.set_session = cb_with ? cb_set : NULL;
    r->upstream->peer.save_session = cb_with ? cb_save : NULL;
#endif
    return NGX_OK;
}

static void test_callbacks(void)
{
    ngx_http_upstream_init_peer_pt saved = dcf->ntlm_original_init_peer;
    ngx_http_upstream_t up;
    ngx_http_request_t r;
    ngx_peer_connection_t *pc = &up.peer;
    client *cl = client_new("192.0.2.98");

    dcf->ntlm_original_init_peer = cb_init_peer;
    for (cb_with = 0; cb_with < 2; cb_with++) {
        memset(&up, 0, sizeof up);
        memset(&r, 0, sizeof r);
        r.connection = &cl->c;
        r.pool = pool_new();
        r.upstream = &up;
        r.main = &r;
        r.http_version = NGX_HTTP_VERSION_11;
        pc->log = &stub_log;
        CHECK(ngx_http_upstream_init_ntlm_peer(&r, &uscf) == NGX_OK, "init");
        CHECK(pc->data != &cb_inner, "peer.data is the ntlm state");
        cb_calls = 0;
        cb_data = NULL;
        if (!cb_with) {
            CHECK(pc->notify == NULL, "no notify when the balancer has none");
        } else {
            pc->notify(pc, pc->data, 5);
            CHECK(cb_calls == 1 && cb_data == &cb_inner && cb_type == 5,
                  "notify reaches the balancer with its own data");
        }
#if (NGX_SSL || NGX_COMPAT)
        cb_calls = 0;
        cb_data = NULL;
        CHECK(pc->set_session(pc, pc->data) == NGX_OK, "set_session");
        pc->save_session(pc, pc->data);
        if (!cb_with) {
            CHECK(cb_calls == 0, "balancer without session callbacks: no reuse, no call");
        } else {
            CHECK(cb_calls == 2 && cb_data == &cb_inner,
                  "session callbacks reach the balancer with its own data");
        }
#endif
        ngx_destroy_pool(r.pool);
    }
    /* a balancer that is not built on round robin: refused, with a reason,
     * before its data is read as round robin's */
    {
        int al = n_alert;
        memset(&up, 0, sizeof up);
        memset(&r, 0, sizeof r);
        r.connection = &cl->c;
        r.pool = pool_new();
        r.upstream = &up;
        r.main = &r;
        r.http_version = NGX_HTTP_VERSION_11;
        cb_foreign = 1;
        CHECK(ngx_http_upstream_init_ntlm_peer(&r, &uscf) == NGX_ERROR && n_alert == al + 1
              && strstr(last_alert, "round robin"), "foreign balancer refused: %s", last_alert);
        cb_foreign = 0;
        n_alert = al;                    /* expected; the end counts the others */
        ngx_destroy_pool(r.pool);
    }
    dcf->ntlm_original_init_peer = saved;
    client_close(cl);
#if (NGX_SSL || NGX_COMPAT)
    printf("callbacks: ok (notify, set_session, save_session get the balancer's data; "
           "a balancer not built on round robin is refused)\n");
#else
    printf("callbacks: ok (notify gets the balancer's data; no TLS session fields; "
           "a balancer not built on round robin is refused)\n");
#endif
}

/* a module built without SSL refuses to run in an nginx with SSL */
static void test_ssl_build(void)
{
#if !(NGX_HTTP_SSL)
    ngx_module_t  fake_ssl, *mods[3];
    int e = n_emerg;

    memset(&fake_ssl, 0, sizeof fake_ssl);
    fake_ssl.name = "ngx_http_ssl_module";
    mods[0] = &ngx_http_upstream_module;
    mods[1] = &fake_ssl;
    mods[2] = NULL;
    stub_cycle.modules = mods;
    stub_cycle.modules_n = 2;
    CHECK(ngx_http_upstream_ntlm_init_module(&stub_cycle) == NGX_ERROR && n_emerg == e + 1
          && strstr(last_emerg, "without SSL"), "non-SSL build refused: %s", last_emerg);
    stub_cycle.modules = NULL;
    stub_cycle.modules_n = 0;
    printf("SSL build check: ok (module without SSL refused in an nginx with SSL)\n");
#else
    upconn *u = up_new(0);
    struct ngx_ssl_connection_s ssl;

    /* parked TLS connection: closed only after the TLS shutdown completed */
    memset(&ssl, 0, sizeof ssl);
    u->c.ssl = &ssl;
    ssl_shutdown_rc = NGX_AGAIN;
    ngx_ntlm_close(&u->c);
    CHECK(n_ssl_shutdown == 1 && ssl.no_wait_shutdown && ssl.no_send_shutdown
          && ssl.handler == ngx_ntlm_close && !u->closed_by_nginx,
          "TLS shutdown pending: connection stays open");
    ssl_shutdown_rc = NGX_OK;
    ssl.handler(&u->c);
    CHECK(n_ssl_shutdown == 2 && u->closed_by_nginx && backend_sees_eof(u),
          "closed after the TLS shutdown");
    printf("SSL build check: ok (parked TLS connections shut down before close)\n");
#endif
}

/* a full NTLM handshake on client connection cl; returns the result of the
   authenticated request */
static result handshake(client *cl, const char *user)
{
    char t3[32];
    result r1, r2, r3;
    snprintf(t3, sizeof t3, "NTLM T3:%s", user);
    r1 = request(cl, "NTLM T1", 0);
    r2 = request(cl, t3, 0);
    r3 = request(cl, NULL, 0);
    CHECK(r1.status == 401 && r2.status == 200 && r3.status == 200 && !strcmp(r3.user, user),
          "handshake %s: %d %d %d %s", user, r1.status, r2.status, r3.status, r3.user);
    CHECK(r1.conn == r2.conn && r2.conn == r3.conn && r2.reused && r3.reused,
          "one backend connection for the whole handshake (%d %d %d)", r1.conn, r2.conn, r3.conn);
    return r3;
}

/* ------------------------------------------------------------------------ */
/* the tree of binding records                                              */
/* ------------------------------------------------------------------------ */

/* what a walk over the whole tree finds */
typedef struct {
    uint64_t  nodes, records;
    int       leaf_depth;                /* -1 until the first leaf */
    int       bad;
} tree_walk;

#define TREE_BAD(w, ...)  do { if (!(w)->bad) { printf("  tree: "); printf(__VA_ARGS__); printf("\n"); } (w)->bad++; } while (0)

static int key_lt(uint64_t c1, uint64_t u1, uint64_t c2, uint64_t u2)
{
    return c1 < c2 || (c1 == c2 && u1 < u2);
}

/*
 * Every rule of the tree, checked on the node at block and below it (the
 * comment on the tree in the module has the rules). lo and hi are the
 * bounds the node's keys have from the separators above it: lo <= key < hi.
 * A test program may call itself and index by hand; the module does
 * neither.
 */
static void tree_check_node(tree_walk *w, const uint64_t *n, int depth, int is_root,
    int has_lo, uint64_t lo_c, uint64_t lo_u, int has_hi, uint64_t hi_c, uint64_t hi_u)
{
    uint64_t leaf = n[NGX_NTLM_BT_LEAF], count = n[NGX_NTLM_BT_COUNT], i;

    w->nodes++;
    if (leaf > 1 || count > NGX_NTLM_BT_KEYS) {
        TREE_BAD(w, "a node with kind %llu and %llu keys", (unsigned long long)leaf, (unsigned long long)count);
        return;
    }
    if (!is_root && count < NGX_NTLM_BT_MIN)
        TREE_BAD(w, "a node below the root with %llu keys (fewer than %d)", (unsigned long long)count, NGX_NTLM_BT_MIN);
    if (is_root && count == 0)
        TREE_BAD(w, "a root without a key (an empty tree has no root)");
    for (i = 0; i < count; i++) {
        uint64_t c = n[NGX_NTLM_BT_CONN + i], u = n[NGX_NTLM_BT_UPS + i];
        if (i > 0 && !key_lt(n[NGX_NTLM_BT_CONN + i - 1], n[NGX_NTLM_BT_UPS + i - 1], c, u))
            TREE_BAD(w, "keys of a node not in ascending order at %llu", (unsigned long long)i);
        if (has_lo && key_lt(c, u, lo_c, lo_u))
            TREE_BAD(w, "a key below the separator left of its node");
        if (has_hi && !key_lt(c, u, hi_c, hi_u))
            TREE_BAD(w, "a key not below the separator right of its node");
    }
    /* the words a node does not use are zero */
    for (i = count; i < NGX_NTLM_BT_KEYS; i++)
        if (n[NGX_NTLM_BT_CONN + i] || n[NGX_NTLM_BT_UPS + i])
            TREE_BAD(w, "a key word beyond the node's count is not zero");
    for (i = leaf ? count : count + 1; i < NGX_NTLM_BT_KEYS + 1; i++)
        if (n[NGX_NTLM_BT_LINK + i])
            TREE_BAD(w, "a link word beyond the node's count is not zero");

    if (leaf) {
        if (w->leaf_depth < 0)
            w->leaf_depth = depth;
        if (depth != w->leaf_depth)
            TREE_BAD(w, "leaves at depths %d and %d", w->leaf_depth, depth);
        for (i = 0; i < count; i++)
            if (n[NGX_NTLM_BT_LINK + i] == 0)
                TREE_BAD(w, "a key of a leaf without its record");
        w->records += count;
    } else {
        for (i = 0; i <= count; i++) {
            const uint64_t *child = (const uint64_t *)(uintptr_t)n[NGX_NTLM_BT_LINK + i];
            if (child == NULL) {
                TREE_BAD(w, "an inner node without child %llu", (unsigned long long)i);
            } else {
                tree_check_node(w, child, depth + 1, 0,
                                i > 0 ? 1 : has_lo,
                                i > 0 ? n[NGX_NTLM_BT_CONN + i - 1] : lo_c,
                                i > 0 ? n[NGX_NTLM_BT_UPS + i - 1] : lo_u,
                                i < count ? 1 : has_hi,
                                i < count ? n[NGX_NTLM_BT_CONN + i] : hi_c,
                                i < count ? n[NGX_NTLM_BT_UPS + i] : hi_u);
            }
        }
    }
}

/* the whole tree: its rules, its count, and that it holds exactly the
 * nodes its zone has given out. 1 if all is in order */
static int tree_ok(uint64_t expect_records, int *levels)
{
    tree_walk w;
    memset(&w, 0, sizeof w);
    w.leaf_depth = -1;
    if (ngx_ntlm_tree_root != NULL)
        tree_check_node(&w, ngx_ntlm_tree_root, 0, 1, 0, 0, 0, 0, 0, 0);
    if (w.records != expect_records)
        TREE_BAD(&w, "%llu records in the leaves, %llu expected", (unsigned long long)w.records,
                 (unsigned long long)expect_records);
    if (ngx_ntlm_tree_count != w.records)
        TREE_BAD(&w, "the tree counts %lu records and holds %llu", (unsigned long)ngx_ntlm_tree_count,
                 (unsigned long long)w.records);
    if (zone_blocks(ngx_ntlm_tree_zone) != w.nodes)
        TREE_BAD(&w, "%llu nodes in the tree, %llu blocks out of its zone", (unsigned long long)w.nodes,
                 (unsigned long long)zone_blocks(ngx_ntlm_tree_zone));
    if (levels)
        *levels = w.leaf_depth + 1;
    return w.bad == 0;
}

/* the address a test puts in for the record of key (conn, ups): the tree
 * keeps it and hands it back, and never looks at what it points to */
static ngx_ntlm_pin_t *tree_rec(uint64_t conn, uint64_t ups)
{
    return (ngx_ntlm_pin_t *)(uintptr_t)(0x100000u + conn * 8u + ups);
}

#define TREE_CONNS  ((uint64_t)(NGX_NTLM_BT_T < 8 ? 700 : 6000))
#define TREE_UPS    3u

static void test_tree(void)
{
    static unsigned char have[6000][TREE_UPS];
    uint64_t in_tree = 0, c, u, seed = 0x2545F4914F6CDD1DULL;
    unsigned long ops, n_ops = NGX_NTLM_BT_T < 8 ? 60000 : 400000;
    int levels = 0, deepest = 0, ok = 1, grow;
    unsigned long inserted = 0, removed = 0, missed = 0;

    CHECK(ngx_ntlm_tree_root == NULL && ngx_ntlm_tree_count == 0 && zone_blocks(ngx_ntlm_tree_zone) == 0,
          "tree test starts on an empty tree");
    CHECK(ngx_ntlm_bt_find(1, 1) == NULL && ngx_ntlm_bt_delete(1, 1) == NULL, "an empty tree has no record and gives none");

    /* records come and go at random, more coming than going at first and
       the other way round at the end; the model says what must be there */
    for (ops = 0; ops < n_ops && ok; ops++) {
        seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
        c = 1 + (seed >> 33) % TREE_CONNS;
        u = 1 + (seed >> 20) % TREE_UPS;
        grow = (int)((seed >> 12) % 100) < (ops < n_ops / 2 ? 65 : 35);

        if (grow && !have[c - 1][u - 1]) {
            if (ngx_ntlm_bt_insert(c, u, tree_rec(c, u)) != NGX_OK) { ok = 0; printf("  insert refused\n"); }
            have[c - 1][u - 1] = 1; in_tree++; inserted++;
        } else if (!grow) {
            ngx_ntlm_pin_t *got = ngx_ntlm_bt_delete(c, u);
            if (have[c - 1][u - 1]) {
                if (got != tree_rec(c, u)) { ok = 0; printf("  delete gave %p for a record that was there\n", (void *)got); }
                have[c - 1][u - 1] = 0; in_tree--; removed++;
            } else {
                if (got != NULL) { ok = 0; printf("  delete gave a record for a key that was not there\n"); }
                missed++;
            }
        }
        if (ngx_ntlm_bt_find(c, u) != (have[c - 1][u - 1] ? tree_rec(c, u) : NULL)) {
            ok = 0; printf("  find is wrong right after the change\n");
        }
        if (ops % 211 == 0 || ops + 1 == n_ops) {
            if (!tree_ok(in_tree, &levels)) ok = 0;
            if (levels > deepest) deepest = levels;
        }
    }
    CHECK(ok, "records come and go at random: every rule of the tree holds, every answer is the model's");
    /* every key of the model, there or not */
    for (c = 1; c <= TREE_CONNS && ok; c++)
        for (u = 1; u <= TREE_UPS; u++)
            if (ngx_ntlm_bt_find(c, u) != (have[c - 1][u - 1] ? tree_rec(c, u) : NULL)) ok = 0;
    CHECK(ok, "every key of the model is found if and only if it is in the tree");
    printf("tree: ok (T = %d: %lu put in, %lu taken out, %lu asked to go that were not there; "
           "%llu records left on %d levels, %d at most)\n", NGX_NTLM_BT_T, inserted, removed, missed,
           (unsigned long long)in_tree, levels, deepest);
    CHECK(NGX_NTLM_BT_T >= 8 || deepest >= 5, "the small minimum degree made a deep tree (%d levels)", deepest);

    /* ascending, then descending: the orders that fill one edge of a tree */
    for (c = 1; c <= TREE_CONNS; c++)
        for (u = 1; u <= TREE_UPS; u++)
            if (have[c - 1][u - 1]) { ok = ok && ngx_ntlm_bt_delete(c, u) == tree_rec(c, u); have[c - 1][u - 1] = 0; }
    CHECK(ok && ngx_ntlm_tree_root == NULL && tree_ok(0, NULL), "taken out in ascending order: the tree is gone, its zone empty");
    for (c = 1; c <= TREE_CONNS; c++)
        ok = ok && ngx_ntlm_bt_insert(c, 1, tree_rec(c, 1)) == NGX_OK;
    CHECK(ok && tree_ok(TREE_CONNS, &levels), "put in in ascending order (%d levels)", levels);
    for (c = TREE_CONNS; c >= 1; c--)
        ok = ok && ngx_ntlm_bt_delete(c, 1) == tree_rec(c, 1);
    CHECK(ok && ngx_ntlm_tree_root == NULL && tree_ok(0, NULL), "taken out in descending order");
    for (c = TREE_CONNS; c >= 1; c--)
        ok = ok && ngx_ntlm_bt_insert(c, 2, tree_rec(c, 2)) == NGX_OK;
    CHECK(ok && tree_ok(TREE_CONNS, NULL), "put in in descending order");
    /* the two halves of a key: the connection's number decides first */
    CHECK(ngx_ntlm_bt_find(5, 1) == NULL && ngx_ntlm_bt_find(5, 2) == tree_rec(5, 2) && ngx_ntlm_bt_find(5, 3) == NULL,
          "a key is the pair: the same connection under another upstream block is another key");
    CHECK(ngx_ntlm_bt_insert(UINT64_MAX, UINT64_MAX, tree_rec(1, 1)) == NGX_OK
          && ngx_ntlm_bt_insert(0, 0, tree_rec(2, 1)) == NGX_OK
          && ngx_ntlm_bt_find(UINT64_MAX, UINT64_MAX) == tree_rec(1, 1) && ngx_ntlm_bt_find(0, 0) == tree_rec(2, 1)
          && tree_ok(TREE_CONNS + 2, NULL), "the smallest and the largest key there is");
    CHECK(ngx_ntlm_bt_delete(UINT64_MAX, UINT64_MAX) == tree_rec(1, 1) && ngx_ntlm_bt_delete(0, 0) == tree_rec(2, 1), "and out again");
    for (c = 1; c <= TREE_CONNS; c++)
        ok = ok && ngx_ntlm_bt_delete(c, 2) == tree_rec(c, 2);
    CHECK(ok && ngx_ntlm_tree_root == NULL && tree_ok(0, NULL), "empty again");

    /* no memory: a zone of the same blocks that may not grow. Insertion is
       refused when it runs out - and the tree is a valid one, with every
       record that was accepted */
    {
        static const $DESCRIPTOR(k_small, "TEST$SMALLTREE");
        unsigned int real = ngx_ntlm_tree_zone, small = 0, st, flags = LIB$M_VM_GET_FILL0|LIB$M_VM_FREE_FILL1;
        int alg = LIB$K_VM_FIXED, size = (int)NGX_NTLM_BT_BYTES;
        unsigned int extend = 16, initial = 16, limit = 16;
        uint64_t accepted = 0;

        st = lib$create_vm_zone(&small, &alg, &size, &flags, &extend, &initial, NULL, NULL, &limit, NULL,
                                &k_small, NULL, NULL);
        CHECK($VMS_STATUS_SUCCESS(st) && small != 0, "a zone that may not grow (status %#x)", st);
        ngx_ntlm_tree_zone = small;
        for (c = 1; c <= 100000 && ngx_ntlm_bt_insert(c, 1, tree_rec(c, 1)) == NGX_OK; c++)
            accepted++;
        CHECK(accepted > 0 && accepted < 100000, "insertion refused when the zone had no memory left (after %llu records)",
              (unsigned long long)accepted);
        CHECK(tree_ok(accepted, &levels), "the tree is valid after the refusal (%d levels)", levels);
        CHECK(ngx_ntlm_bt_find(accepted + 1, 1) == NULL, "the refused record is not in it");
        for (c = 1, ok = 1; c <= accepted; c++)
            ok = ok && ngx_ntlm_bt_find(c, 1) == tree_rec(c, 1);
        CHECK(ok, "every record accepted before is found");
        /* removal needs no memory, and makes room again */
        for (c = 1; c <= accepted; c += 2)
            ok = ok && ngx_ntlm_bt_delete(c, 1) == tree_rec(c, 1);
        CHECK(ok && tree_ok(accepted / 2, NULL), "every second record taken out of the full zone");
        CHECK(ngx_ntlm_bt_insert(accepted + 1, 1, tree_rec(accepted + 1, 1)) == NGX_OK
              && ngx_ntlm_bt_delete(accepted + 1, 1) == tree_rec(accepted + 1, 1), "and there is room again");
        for (c = 2; c <= accepted; c += 2)
            ok = ok && ngx_ntlm_bt_delete(c, 1) == tree_rec(c, 1);
        CHECK(ok && ngx_ntlm_tree_root == NULL && tree_ok(0, NULL), "empty, and every node back in the small zone");
        ngx_ntlm_tree_zone = real;
        printf("tree without memory: ok (refused after %llu records, valid, nothing lost)\n", (unsigned long long)accepted);
    }
}

int main(void)
{
    int i, p, q, bound;
    ngx_uint_t pf;
    client *a, *b, *cl;
    result r, ra;
    uint64_t pins, nodes;

    peers_init();
    configure();
    test_config_rules();
    test_ssl_build();

    /* the master has read the configuration; the worker after the "fork" */
    {
        static ngx_module_t *mods[3];
        ngx_http_upstream_module.name = "ngx_http_upstream_module";
        ngx_http_upstream_ntlm_module.name = "ngx_http_upstream_ntlm_module";
        mods[0] = &ngx_http_upstream_module;
        mods[1] = &ngx_http_upstream_ntlm_module;
        stub_cycle.modules = mods;
        stub_cycle.modules_n = 2;
    }
    CHECK(ngx_http_upstream_ntlm_init_module(&stub_cycle) == NGX_OK, "init_module");
    CHECK(ngx_ntlm_zone == 0 && ngx_ntlm_pin_zone == 0 && ngx_ntlm_tree_zone == 0,
          "the master has no zone for requests, records or the tree");
    CHECK(ngx_http_upstream_ntlm_init_process(&stub_cycle) == NGX_OK, "init_process");
    CHECK(ngx_ntlm_zone && ngx_ntlm_pin_zone && ngx_ntlm_tree_zone, "worker zones created");
    CHECK(vrt$zone_check_nx(&ngx_ntlm_zone) == SS$_NORMAL && vrt$zone_check_nx(&ngx_ntlm_pin_zone) == SS$_NORMAL
          && vrt$zone_check_nx(&ngx_ntlm_tree_zone) == SS$_NORMAL && vrt$zone_check_nx(&ngx_ntlm_conf_zone) == SS$_NORMAL,
          "all four zones: no execute permission, guard pages");
    {
        unsigned int z1 = ngx_ntlm_zone, z2 = ngx_ntlm_pin_zone, z3 = ngx_ntlm_tree_zone;
        CHECK(ngx_http_upstream_ntlm_init_process(&stub_cycle) == NGX_OK && z1 == ngx_ntlm_zone
              && z2 == ngx_ntlm_pin_zone && z3 == ngx_ntlm_tree_zone, "init_process a second time (nginx without a master, reload): the same zones");
    }

    /* --- the balancer of the tests: by address, as ip_hash --------------- */
    cl = client_new("192.0.2.10"); p = request(cl, NULL, 0).peer; client_close(cl);
    CHECK(p >= 0, "first request routed");
    for (i = 0; i < 5; i++) {
        cl = client_new("192.0.2.10");
        CHECK(request(cl, NULL, 0).peer == p, "the balancer below sends the address to %d again", p);
        client_close(cl);
    }
    bound = p;
    CHECK(ngx_ntlm_tree_root == NULL && zone_blocks(ngx_ntlm_pin_zone) == 0,
          "requests without NTLM leave no binding record and no tree");

    /* --- ntlm: handshake and isolation ---------------------------------- */
    a = client_new("192.0.2.10");
    r = request(a, NULL, 0);
    CHECK(r.status == 401 && r.peer == bound, "anonymous request: 401 from the backend the balancer chose");
    CHECK(((upconn *)ups[r.conn])->closed_by_nginx, "\"ntlm\": unauthenticated connection not kept");
    ra = handshake(a, "alice");
    CHECK(ra.peer == bound, "handshake on that backend");
    CHECK(ngx_ntlm_tree_count == 1 && zone_blocks(ngx_ntlm_pin_zone) == 1 && zone_blocks(ngx_ntlm_tree_zone) == 1
          && ngx_ntlm_bt_find((uint64_t)a->c.number, (uint64_t)dcf->id) != NULL,
          "alice's binding record is in the tree under her connection's number: one record, one node");
    for (i = 0; i < 10; i++) {
        r = request(a, NULL, 0);
        CHECK(r.status == 200 && !strcmp(r.user, "alice") && r.conn == ra.conn, "alice keeps her connection");
    }

    /* another client connection from the same address: same backend, never
       alice's connection */
    b = client_new("192.0.2.10");
    r = request(b, NULL, 0);
    CHECK(r.peer == bound && r.conn != ra.conn && r.status == 401 && r.user[0] == 0,
          "second client connection does not inherit alice's authentication (%d %s)",
          r.status, r.user);
    r = handshake(b, "bob");
    CHECK(r.conn != ra.conn, "bob has his own backend connection");
    r = request(a, NULL, 0);
    CHECK(r.status == 200 && !strcmp(r.user, "alice"), "alice still alice");
    CHECK(ngx_ntlm_tree_count == 2 && tree_ok(2, NULL), "two records in the tree");
    printf("ntlm handshake: ok (one connection per client connection, never shared)\n");

    /* a connection structure that nginx uses again: the next client in the
       same structure has another number and finds nothing of alice's */
    {
        ngx_atomic_uint_t alice = a->c.number;
        a->c.number = ++conn_counter;
        CHECK(ngx_ntlm_pin_find(&(ngx_http_request_t){ .connection = &a->c }, dcf) == NULL,
              "the same connection structure under a new number: no record");
        a->c.number = alice;
    }

    /* client connection closes: its backend connection closes too */
    {
        upconn *au = ups[ra.conn];
        uint64_t before = zone_blocks(ngx_ntlm_pin_zone);
        uint64_t key = (uint64_t)a->c.number;
        client_close(a);
        CHECK(au->closed_by_nginx && backend_sees_eof(au), "alice's backend connection closed with her client connection");
        CHECK(zone_blocks(ngx_ntlm_pin_zone) == before - 1, "binding record freed");
        CHECK(ngx_ntlm_bt_find(key, (uint64_t)dcf->id) == NULL && tree_ok(1, NULL), "and out of the tree");
    }
    printf("ntlm close: ok\n");

    /* backend closes bob's parked connection, nginx gets no event: the
       liveness check notices, same backend, fresh connection, re-auth */
    r = request(b, NULL, 0);
    pf = peers[r.peer].fails;
    backend_close(ups[r.conn]);
    q = r.conn;
    r = request(b, NULL, 0);
    CHECK(r.peer == bound && r.conn != q && !r.reused && r.status == 401,
          "dead parked connection: same backend, fresh connection, 401");
    CHECK(peers[bound].fails == pf, "not counted as backend failure");
    handshake(b, "bob");

    /* the same with an event: the idle handler drops the connection */
    r = request(b, NULL, 0);
    q = r.conn;
    backend_close(ups[q]);
    ups[q]->rev.ready = 1;
    ups[q]->rev.handler(&ups[q]->rev);
    CHECK(ups[q]->closed_by_nginx, "idle handler closed the dead connection");
    r = request(b, NULL, 0);
    CHECK(r.peer == bound && r.conn != q && r.status == 401, "next request: the same backend, new connection");
    handshake(b, "bob");

    /* the bound connection breaks during a request: retried on the same
       backend, fresh connection, no failure counted */
    pf = peers[bound].fails;
    r = request(b, NULL, 1);
    CHECK(r.peer == bound && r.status == 401 && !r.reused, "broken bound connection: same backend again");
    CHECK(peers[bound].fails == pf, "no backend failure counted");
    handshake(b, "bob");
    printf("ntlm stale connections: ok (same backend, re-authentication, no failure counted)\n");

    /* the bound backend goes down: the client connection moves, the client
       re-authenticates */
    peers[bound].down = 1;
    r = request(b, NULL, 0);
    CHECK(r.peer != bound && r.status == 401, "backend down: moved (%d), 401", r.peer);
    p = r.peer;
    r = handshake(b, "bob");
    CHECK(r.peer == p, "re-authenticated on the new backend");
    peers[bound].down = 0;
    r = request(b, NULL, 0);
    CHECK(r.peer == p && r.status == 200 && !strcmp(r.user, "bob"),
          "bob's client connection stays on its backend connection when the old backend returns");
    cl = client_new("192.0.2.10");
    CHECK(request(cl, NULL, 0).peer == bound,
          "a new client connection goes where the balancer sends it: the old backend again");
    client_close(cl);
    printf("ntlm backend down: ok (%s -> %s for the bound connection, %s again for new ones)\n",
           peer_names[bound], peer_names[p], peer_names[bound]);

    /* HTTP/2: never bound, logged once */
    cl = client_new("192.0.2.77");
    cl->h2 = 1;
    i = n_warn;
    r = request(cl, "NTLM T1", 0);
    CHECK(((upconn *)ups[r.conn])->closed_by_nginx, "HTTP/2 request not bound");
    CHECK(n_warn == i + 1 && strstr(last_warn, "HTTP/2"), "warned: %s", last_warn);
    request(cl, "NTLM T1", 0);
    CHECK(n_warn == i + 1, "warned only once");
    client_close(cl);

    /* ntlm always: bound from the first request on */
    dcf->ntlm = NGX_NTLM_ALWAYS;
    cl = client_new("192.0.2.88");
    r = request(cl, NULL, 0);
    q = r.conn;
    r = request(cl, NULL, 0);
    CHECK(r.reused && r.conn == q, "\"ntlm always\": bound without authentication");
    client_close(cl);
    dcf->ntlm = NGX_NTLM_AUTH;
    printf("ntlm http2/always: ok\n");

    test_inner_cache();
    test_callbacks();

    /* --- attacks ---------------------------------------------------------- */
    /* one client connection, two end users: a front proxy that shares its
       connections, seen through realip. Dave's connection is never reused
       for the other address. */
    cl = client_new("192.0.2.130");
    ra = handshake(cl, "dave");
    {
        struct sockaddr_in *s4 = (void *)&cl->sa;
        inet_pton(AF_INET, "192.0.2.131", &s4->sin_addr);
    }
    i = n_warn;
    r = request(cl, NULL, 0);
    CHECK(r.conn != ra.conn && r.status == 401 && r.user[0] == 0,
          "another address on the same client connection does not get dave's connection (%d %s)",
          r.status, r.user);
    CHECK(ups[ra.conn]->closed_by_nginx, "dave's backend connection closed, not handed over");
    CHECK(n_warn == i + 1 && strstr(last_warn, "client address changed"), "warned: %s", last_warn);
    r = request(cl, NULL, 0);
    CHECK(r.status == 401 && r.user[0] == 0, "and the new address is not authenticated either");
    client_close(cl);
    printf("attack shared front connection: ok (closed, not handed to the next user)\n");

    /* parked connections count against max_conns (bob's connection is
       still parked somewhere, hence counts before and after) */
    {
        ngx_uint_t before[NPEERS];
        for (i = 0; i < NPEERS; i++)
            before[i] = peers[i].conns;
        cl = client_new("192.0.2.140");
        ra = handshake(cl, "carol");
        p = ra.peer;
        CHECK(peers[p].conns == before[p] + 1, "the parked connection is counted (%lu -> %lu)",
              (unsigned long)before[p], (unsigned long)peers[p].conns);
        q = (int)before[p];
    }
    peers[p].max_conns = peers[p].conns;          /* full, counting carol's */
    {
        client *c2 = client_new("192.0.2.140");   /* same address: the balancer would choose p */
        r = request(c2, NULL, 0);
        CHECK(r.peer >= 0 && r.peer != p, "max_conns holds while a connection is parked (%d)", r.peer);
        client_close(c2);
    }
    r = request(cl, NULL, 0);
    CHECK(r.reused && r.status == 200 && !strcmp(r.user, "carol") && r.peer == p,
          "the owner still uses its own parked connection at the limit");
    peers[p].max_conns = 0;
    client_close(cl);
    CHECK(peers[p].conns == (ngx_uint_t)q, "count given back when the client connection closes (%lu)",
          (unsigned long)peers[p].conns);
    printf("attack idle bound connections: ok (max_conns counts parked connections)\n");

    /* --- many clients at once: the records in the tree --------------------- */
    /* 300 client connections are bound at the same time, then closed in an
       order that is not the one they came in. Each finds its own record
       and its own backend connection all the while. (300: every bound
       connection is a pair of sockets here, and the test must run within
       the 1024 descriptors a user has by default. test_tree goes to
       thousands of records, without sockets.) */
    {
        enum { MANY = 300 };
        static client *many[MANY];
        static int     conn_of[MANY];
        int levels = 0, wrong = 0;
        char addr[32];

        pins = zone_blocks(ngx_ntlm_pin_zone);
        for (i = 0; i < MANY; i++) {
            snprintf(addr, sizeof addr, "198.51.%d.%d", 100 + i / 150, 1 + i % 150);
            many[i] = client_new(addr);
            conn_of[i] = handshake(many[i], "user").conn;
        }
        CHECK(zone_blocks(ngx_ntlm_pin_zone) == pins + MANY && tree_ok(pins + MANY, &levels),
              "%d bound client connections: %d records in a valid tree of %d levels", MANY, MANY, levels);
        nodes = zone_blocks(ngx_ntlm_tree_zone);
        for (i = 0; i < MANY; i++) {
            r = request(many[i], NULL, 0);
            if (!(r.reused && r.conn == conn_of[i] && r.status == 200))
                wrong++;
        }
        CHECK(wrong == 0, "every one of them is served on its own backend connection (%d were not)", wrong);
        for (i = 0; i < MANY; i++) {
            int k = (int)(((unsigned)i * 1237u) % MANY);       /* 1237 and 300 share no factor: every k once */
            client_close(many[k]);
            if (!ups[conn_of[k]]->closed_by_nginx)
                wrong++;
            backend_close(ups[conn_of[k]]);                    /* the backend's end: its descriptor back */
            if (i % 50 == 25 && !tree_ok(pins + (uint64_t)(MANY - i - 1), NULL))
                wrong++;
        }
        CHECK(wrong == 0 && tree_ok(pins, NULL) && zone_blocks(ngx_ntlm_pin_zone) == pins,
              "closed in another order: each backend connection goes with its client, the tree stays valid and gives every record back");
        printf("many clients: ok (%d records at once in %llu nodes on %d levels, T = %d)\n", MANY,
               (unsigned long long)nodes, levels, NGX_NTLM_BT_T);
    }

    /* --- accounting -------------------------------------------------------- */
    for (i = 0; i < 300; i++) {
        char addr[32];
        snprintf(addr, sizeof addr, "198.51.100.%d", i % 250);
        cl = client_new(addr);
        handshake(cl, "user");
        client_close(cl);
    }
    client_close(b);
    CHECK(open_ups == 0, "backend connections left open: %d", open_ups);
    for (i = 0; i < NPEERS; i++)
        CHECK(peers[i].conns == 0, "peer %d connection count back to 0 (%lu)", i,
              (unsigned long)peers[i].conns);
#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    for (i = 0; i < NPEERS; i++)
        CHECK(peers[i].refs == 0, "peer %d: every reference given back (%lu)", i,
              (unsigned long)peers[i].refs);
#endif
    CHECK(zone_blocks(ngx_ntlm_pin_zone) == 0, "binding records left: %llu",
          (unsigned long long)zone_blocks(ngx_ntlm_pin_zone));
    CHECK(zone_blocks(ngx_ntlm_zone) == 0, "per-request blocks left");
    CHECK(ngx_ntlm_tree_root == NULL && ngx_ntlm_tree_count == 0 && zone_blocks(ngx_ntlm_tree_zone) == 0,
          "the tree is gone with its last record, its zone empty");
    CHECK(n_alert == 1, "only the expected alert so far (%d: %s)", n_alert, last_alert);
    printf("accounting: ok (%d backend connections opened, all closed, zones empty)\n", nups);

    /* --- where the memory of a request comes from -------------------------- */
    /* One bound request: the module takes its state and the record from
       its zones, and puts nothing of its own into a pool of nginx - what
       the pools give out for it is nginx's own cleanup record, once for the
       request and once for the client connection. (The request's pool also
       holds the state of the stand-in round robin, which is the
       balancer's.) */
    {
        uint64_t before = pool_bytes, per_request;
        cl = client_new("192.0.2.150");
        request(cl, NULL, 0);                      /* nothing bound: request state only */
        per_request = pool_bytes - before;
        CHECK(per_request == sizeof(ngx_pool_cleanup_t) + sizeof(ngx_http_upstream_rr_peer_data_t),
              "a request: one cleanup record of nginx and the balancer's state in the pool, nothing else (%llu bytes)",
              (unsigned long long)per_request);
        before = pool_bytes;
        request(cl, "NTLM T1", 0);                 /* bound: the record is made */
        CHECK(pool_bytes - before == per_request + sizeof(ngx_pool_cleanup_t),
              "a request that binds: one more cleanup record, on the client connection's pool (%llu bytes)",
              (unsigned long long)(pool_bytes - before));
        client_close(cl);
        printf("memory: ok (zones only; the pools hold nginx's cleanup records and the balancer's state)\n");
    }

    test_tree();

    /* --- a backend on a unix socket is not parked -------------------------- */
    /* The binding record keeps the backend's socket address to find its
     * peer again, and has room for an IP address. The path of a unix
     * socket does not fit there, and an address cut short could not be
     * compared without reading past the record. */
    {
        ngx_ntlm_peer_data_t npd;
        ngx_http_upstream_t up;
        ngx_http_request_t rq;
        ngx_peer_connection_t *pc = &up.peer;
        struct sockaddr_un sun;
        struct sockaddr_in sin;
        upconn *u = up_new(0);

        memset(&npd, 0, sizeof npd);
        memset(&up, 0, sizeof up);
        memset(&rq, 0, sizeof rq);
        memset(&sin, 0, sizeof sin);
        memset(&sun, 0, sizeof sun);
        rq.upstream = &up;
        npd.request = &rq;
        npd.conf = dcf;
        npd.bindable = 1;
        up.keepalive = 1;
        up.request_body_sent = 1;
        pc->connection = &u->c;
        sin.sin_family = AF_INET;
        pc->sockaddr = (struct sockaddr *)&sin;
        pc->socklen = sizeof sin;
        CHECK(ngx_ntlm_parkable(&npd, pc, 0) == 1, "a connection to a TCP backend can be parked");
        CHECK(ngx_ntlm_parkable(&npd, pc, NGX_PEER_FAILED) == 0, "one that failed cannot");
        sun.sun_family = AF_UNIX;
        strcpy(sun.sun_path, "/run/backend.sock");
        pc->sockaddr = (struct sockaddr *)&sun;
        pc->socklen = sizeof sun;
        CHECK(ngx_ntlm_parkable(&npd, pc, 0) == 0, "a connection to a unix-socket backend is not parked");
        ngx_destroy_pool(u->c.pool);
        ngx_close_connection(&u->c);
        printf("unix-socket backend: ok (not parked: the record keeps IP addresses)\n");
    }

#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    /* --- servers that are resolved again (nginx 1.27.3 and later) ---------- */
    {
        client *x = client_new("198.51.100.200");
        result rx = handshake(x, "dora");
        int px = rx.peer, was_open;

        /* 1. a parked connection counts against its peer and holds a
              reference on it, as a request does */
        CHECK(peers[px].refs == 1 && peers[px].conns == 1,
              "parked: one reference and one connection on its peer (%lu, %lu)",
              (unsigned long)peers[px].refs, (unsigned long)peers[px].conns);

        /* 2. the servers are resolved anew between a request's init and its
              pick: the tried bitmap was sized for the old list. No peer is
              picked by the module - nginx's own balancers answer "busy" */
        {
            ngx_http_upstream_t up;
            ngx_http_request_t rq;
            ngx_peer_connection_t *pc = &up.peer;
            ngx_int_t rc;

            memset(&up, 0, sizeof up);
            memset(&rq, 0, sizeof rq);
            rq.connection = &x->c;
            rq.pool = pool_new();
            rq.upstream = &up;
            rq.main = &rq;
            rq.http_version = NGX_HTTP_VERSION_11;
            pc->log = &stub_log;
            was_open = open_ups;
            CHECK(uscf.peer.init(&rq, &uscf) == NGX_OK, "init peer");
            peer_config++;
            rc = pc->get(pc, pc->data);
            CHECK(rc == NGX_BUSY && pc->connection == NULL && pc->sockaddr == NULL,
                  "a list that changed after the request began: no peer picked (%ld)", (long)rc);
            CHECK(open_ups == was_open - 1, "the parked connection was closed, not handed over");
            CHECK(peers[px].refs == 0 && peers[px].conns == 0,
                  "its reference and its count were given back (%lu, %lu)",
                  (unsigned long)peers[px].refs, (unsigned long)peers[px].conns);
            ngx_destroy_pool(rq.pool);
        }
        rx = handshake(x, "dora");
        px = rx.peer;
        CHECK(peers[px].refs == 1, "bound again, on a list the request was begun for");

        /* 3. DNS drops the server a connection is parked on. nginx takes the
              peer out of the list; it stays in memory as a "zombie" for as
              long as somebody holds a reference - here the binding record.
              Without that reference the peer would be freed at once, with
              the record still pointing to it. */
        if (px == 0)
            peerset.peer = peers[0].next;
        else
            peers[px - 1].next = peers[px].next;
        peerset.number--;
        peer_config++;
        ngx_http_upstream_rr_peer_free_locked(&peerset, &peers[px]);
        CHECK(peers[px].zombie && peers_freed == 0, "removed while a connection is parked on it: kept as a zombie");
        rx = request(x, NULL, 0);
        CHECK(peers_freed == 1 && last_freed == &peers[px],
              "freed when the record gave its reference back (%d freed)", peers_freed);
        CHECK(rx.peer >= 0 && rx.peer != px && !rx.reused,
              "the client goes to a server that is still there, on a fresh connection (%d)", rx.peer);
        CHECK(peers[rx.peer].refs == (ngx_uint_t)(rx.status == 200 || rx.status == 401),
              "and that connection is parked with its own reference (%lu)", (unsigned long)peers[rx.peer].refs);
        client_close(x);
        for (i = 0; i < NPEERS; i++)
            CHECK(i == px ? peers[i].refs == 0xDEAD && peers[i].conns == 0xDEAD
                          : peers[i].refs == 0 && peers[i].conns == 0,
                  "peer %d: %s (%lu, %lu)", i, i == px ? "not touched after it was freed" : "nothing left",
                  (unsigned long)peers[i].refs, (unsigned long)peers[i].conns);
        CHECK(open_ups == 0, "backend connections left open: %d", open_ups);
        printf("re-resolvable servers: ok (references on picked and parked peers, a changed list declined, "
               "a removed peer freed only with its last reference)\n");
    }
#else
    printf("re-resolvable servers: not in this nginx (no reference counts on peers)\n");
#endif

    /* --- memory damage: a program error ends the worker ----------------- */
    /*
     * Damage is no alert and nothing is replaced: the worker ends with
     * the report (coding standard 20). Each case runs in a child
     * whose stderr - nginx's error log - comes back through a pipe; the
     * parent goes on with an intact process.
     */
    {
        enum { CASES = 6 };
        static const char *what[CASES] = {
            "tree node overrun", "request state overrun", "segmentation fault",
            "a node that is no node", "a record under another key", "binding record overrun"
        };
        static const char *kind[CASES] = {
            "%DSC-F-BUGCHECK", "%DSC-F-BUGCHECK", "%DSC-F-ACCVIO",
            "%DSC-F-BUGCHECK", "%DSC-F-BUGCHECK", "%DSC-F-BUGCHECK"
        };
        static const char *want[CASES] = {
            "LIB$_BADTAGVAL", "LIB$_BADTAGVAL", "write to 0x0000000000000010",
            "holds more keys than it has room for", "handed out the record of another client connection",
            "LIB$_BADTAGVAL"
        };
        int k;
        for (k = 0; k < CASES; k++) {
            int fds[2], wst;
            char buf[4096];
            ssize_t nr, got = 0;
            pid_t pid;

            CHECK(pipe(fds) == 0, "pipe");
            fflush(stdout);
            fflush(stderr);
            pid = fork();
            if (pid == 0) {
                dup2(fds[1], 2);
                close(fds[0]);
                if (k == 2) {
                    /* a write the processor refuses - as a write into the
                     * guard page behind a zone is: init_process has set
                     * the report (dsc_fault_init), and the worker ends by
                     * the signal all the same */
                    *(volatile char *)(uintptr_t)16 = 1;
                } else if (k == 1) {
                    /* one byte past the request's state, found by the pool
                     * cleanup's LIB$FREE_VM */
                    ngx_http_upstream_t up;
                    ngx_http_request_t rq;
                    ngx_ntlm_peer_data_t *np;
                    cl = client_new("192.0.2.10");
                    memset(&up, 0, sizeof up);
                    memset(&rq, 0, sizeof rq);
                    rq.connection = &cl->c;
                    rq.pool = pool_new();
                    rq.upstream = &up;
                    rq.main = &rq;
                    rq.http_version = NGX_HTTP_VERSION_11;
                    if (uscf.peer.init(&rq, &uscf) == NGX_OK) {
                        np = up.peer.data;
                        ((u_char *)np)[sizeof(ngx_ntlm_peer_data_t)] ^= 0x40;
                        ngx_destroy_pool(rq.pool);
                    }
                } else {
                    /* one bound client connection: one record, and a tree
                     * that is one leaf */
                    ngx_ntlm_pin_t *pin;
                    cl = client_new("192.0.2.10");
                    handshake(cl, "eve");
                    pin = ngx_ntlm_bt_find((uint64_t)cl->c.number, (uint64_t)dcf->id);
                    if (pin != NULL && ngx_ntlm_tree_root != NULL) {
                        if (k == 0) {
                            /* one byte past the node, found when the node
                             * goes back to its zone with the last record */
                            ((unsigned char *)ngx_ntlm_tree_root)[NGX_NTLM_BT_BYTES] ^= 0x10;
                            client_close(cl);
                        } else if (k == 3) {
                            /* a count no node can have, found by the next
                             * look into the tree */
                            ((uint64_t *)ngx_ntlm_tree_root)[NGX_NTLM_BT_COUNT] = NGX_NTLM_BT_KEYS + 5;
                            request(cl, NULL, 0);
                        } else if (k == 4) {
                            /* the record says it belongs to another
                             * connection than the key it is found under */
                            pin->number += 1;
                            request(cl, NULL, 0);
                        } else {
                            /* one byte past the record, found when it goes
                             * back to its zone */
                            ((unsigned char *)pin)[sizeof(ngx_ntlm_pin_t)] ^= 0x04;
                            client_close(cl);
                        }
                    }
                }
                _exit(0);                         /* survived: fails below */
            }
            close(fds[1]);
            while (got < (ssize_t)sizeof buf - 1
                   && (nr = read(fds[0], buf + got, sizeof buf - 1 - (size_t)got)) > 0)
                got += nr;
            buf[got] = 0;
            close(fds[0]);
            CHECK(waitpid(pid, &wst, 0) == pid, "waitpid");
            CHECK(WIFSIGNALED(wst) && (k == 2 ? WTERMSIG(wst) == SIGSEGV
                                              : WTERMSIG(wst) == SIGABRT || WTERMSIG(wst) == SIGILL
                                                || WTERMSIG(wst) == SIGTRAP),
                  "%s: the worker went on, or ended another way (status %#x)", what[k], wst);
            CHECK(strstr(buf, kind[k]) && strstr(buf, want[k]) && strstr(buf, "-DSC-I-FRAME"),
                  "%s: report without %s, %s or its frames:\n%s", what[k], kind[k], want[k], buf);
            printf("%s: ok (the worker ends with the report, %s)\n", what[k], want[k]);
        }
    }

    if (fails) {
        fprintf(stderr, "%d FAILURES\n", fails);
        return 1;
    }
    printf("NGINX MODULE TESTS PASSED\n");
    return 0;
}
