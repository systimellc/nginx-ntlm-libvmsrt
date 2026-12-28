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
 * ngx_http_upstream_ntlm_module -- "ntlm" for nginx upstreams: connection
 * binding for NTLM and Negotiate (Kerberos), an open-source counterpart of
 * nginx Plus' "ntlm" directive.
 *
 *   upstream exchange {
 *       ip_hash;
 *       ntlm;
 *       server 10.0.0.11:443 max_fails=3 fail_timeout=10s;
 *       server 10.0.0.12:443 max_fails=3 fail_timeout=10s;
 *   }
 *
 *   location / {
 *       proxy_pass https://exchange;
 *       proxy_http_version 1.1;
 *       proxy_set_header Connection "";
 *   }
 *
 * What the module does not do. It keeps nothing that outlives a connection
 * and shares nothing between workers or proxies. What NTLM authenticates is
 * a TCP connection, and a TCP connection cannot be passed to another
 * machine: when a proxy is lost, every connection through it is lost with
 * it, and the clients connect and authenticate again. That a client finds
 * its backend again is the balancer's work, and nginx's own "ip_hash" and
 * "hash" do it with no state to share: every proxy computes the same
 * answer from the same list of servers.
 *
 * ntlm [auth | always]
 *   NTLM and Negotiate authenticate a TCP connection, not a request.
 *   Exchange, SharePoint and other IIS backends therefore need every request
 *   of one client connection on one and the same backend connection.
 *   "ntlm" binds the backend connection to the client connection from the
 *   first request that carries "Authorization: NTLM ..." or "Negotiate ...",
 *   as nginx Plus does ("ntlm" = "ntlm auth"); "ntlm always" binds every
 *   HTTP/1.x client connection from its first request on. Works with every
 *   balancer built on round robin: the default, hash, ip_hash, least_conn
 *   and random.
 *
 *   Differences to nginx Plus and to other open-source ntlm modules:
 *   - A backend connection is never handed to another client connection.
 *     It is parked in the record of its own client connection only, and
 *     closed by a cleanup of that client connection's pool, so a recycled
 *     ngx_connection_t can never inherit it. No shared connection cache
 *     exists, and "keepalive" has no place in the same upstream: its cache
 *     would pass authenticated connections between users. Written after
 *     "ntlm" it is rejected at startup. Written before "ntlm" it is not
 *     (seen in nginx 1.24.0, 26 Dec 2026; this comment said "rejected at
 *     startup" for both until then): nginx starts, the per-request check
 *     finds that the balancer below is not round robin's, and the request
 *     is refused with an alert that names the balancer, not "keepalive".
 *     Should an inner module still offer a cached connection, it is closed
 *     unused. No connection is shared in any of these cases.
 *   - The bound connection really goes to its own backend: the balancer's
 *     state (current peer, connection counts, max_conns, down/max_fails) is
 *     set for that backend, so $upstream_addr, limits and failure counting
 *     stay right.
 *   - Before a parked connection is used again it is checked to be still
 *     open. If the backend has closed it (restart, idle timeout) or it broke
 *     during a request, the request goes to the same backend on a fresh
 *     connection. That is not counted as a backend failure; the backend
 *     asks the client to authenticate again on the new connection.
 *   - A new client connection has no backend connection, whatever came
 *     before it: its backend is chosen by the balancer below (with ip_hash
 *     or hash the one the client had), the connection to it is new, and the
 *     client authenticates on it (401 from the backend, then the usual
 *     handshake). Nothing outside a client connection is ever taken as
 *     proof that an authenticated connection exists.
 *   - HTTP/2 and HTTP/3 multiplex requests on one client connection and
 *     cannot carry connection-based authentication. Their requests are not
 *     bound; NTLM or Negotiate arriving that way is logged once per worker.
 *   - Binding records, the tree that finds them and per-request state
 *     live in VMSRT zones (below).
 *   - A parked connection counts against its backend's connections, as one
 *     in use does: max_conns cannot be exceeded by parking.
 *   - A parked connection is only reused for the client address it was
 *     authenticated for. Behind realip, a front proxy that sends several
 *     users over one client connection shows up as a changing address; the
 *     parked connection is closed instead of handed to the next user. A
 *     front proxy that shares connections without telling (no realip
 *     header) cannot be detected: never put "ntlm" behind one.
 *   - A location that sends its own credentials to the backend
 *     (proxy_set_header Authorization) must not use an upstream with
 *     "ntlm": IIS binds Negotiate to the connection, and the client's next
 *     request on it would run with those credentials. The parked
 *     connection is kept per upstream block, not per location, so all
 *     locations of one "ntlm" upstream should also send the same Host and
 *     TLS name (proxy_ssl_name): a reused connection keeps the TLS name it
 *     was opened with.
 *
 *   Required in the location: proxy_http_version 1.1 and
 *   proxy_set_header Connection "" -- otherwise nginx asks the backend to
 *   close every connection, and nothing can be kept. The client side must
 *   keep its connections too (keepalive_timeout, keepalive_requests).
 *
 * Design notes (the "why")
 *   - The balancer below stays the selection engine. ntlm only decides
 *     that a client connection which has a backend connection goes on
 *     using it; which backend a new one gets, weights, max_fails and
 *     retries are the stock code of nginx, so the module cannot drift from
 *     nginx's own failure semantics.
 *   - The binding records of a worker are found through a balanced tree in
 *     the worker's memory (a B+ tree, "the tree of binding records" below).
 *     Its key is the number nginx gives every connection it accepts - never
 *     the address of the connection's structure, which nginx uses again for
 *     the next client - with the upstream block. A worker is one thread,
 *     and a client connection belongs to one worker for its life, so the
 *     tree needs no lock and nothing of it is shared.
 *   - Memory (VMSRT): all of the module's own memory comes from named
 *     VMSRT zones (mmap without execute permission, a guard page behind
 *     every area, keyed header and trailer around every block), none of it
 *     from the heap - neither malloc nor a pool of nginx, which is malloc:
 *       NTLM$CONF   the configuration of each upstream block (made by the
 *                   master while it reads the configuration; a worker has
 *                   its own copy-on-write image of it)
 *       NTLM$PEERS  per-request state
 *       NTLM$PINS   binding records (one per client connection and
 *                   upstream block)
 *       NTLM$TREE   the nodes of the tree of binding records
 *     Every block is given back by a cleanup of the pool whose life it
 *     shares, and LIB$FREE_VM checks it there. What still lies in nginx's
 *     pools is nginx's own, allocated by nginx: the record of each cleanup
 *     (ngx_pool_cleanup_add with a size of 0: the module puts nothing of
 *     its own into the pool) and the state of the balancer below.
 */

#include <ngx_config.h>
#include <ngx_core.h>
#include <ngx_http.h>

/* VMSRT: descriptors and LIB$ zones */
#include <descrip.h>
#include <lib$routines.h>
#include <libvmdef.h>
#include <libdef.h>
#include <ssdef.h>
#include <stsdef.h>
#include <str$routines.h>

/* the base library's descriptor module (common/dsc.c): mem_move,
 * mem_fill, mem_eq, z_len - nginx's ngx_memcpy, ngx_memzero and ngx_strcmp
 * families are the C library's under other names (coding standard 11) */
#include "dsc.h"
/* bytes, characters and array elements through their descriptors, each
 * access held against the length (coding standards 12, 13, 21) */
#include "dscacc.h"


/*
 * Servers of an upstream that are resolved again while nginx runs ("server
 * ... resolve" in an upstream with a "zone", nginx 1.27.3 and later): the
 * list of peers changes under the workers, and a peer that DNS has dropped
 * is freed from the zone's shared memory. nginx keeps such a peer alive
 * with a reference count for as long as a request works with it
 * (ngx_http_upstream_rr_peer_ref and _unref in ngx_http_upstream_round_robin.h;
 * a peer removed while referenced is a "zombie" until the last reference
 * goes), and gives every request the number of the configuration its tried
 * bitmap was sized for (rrp->config against *peers->config).
 *
 * This module picks peers itself (ngx_ntlm_rr_select) and keeps one for as
 * long as a backend connection is parked. It therefore does what nginx's
 * own balancers do: it declines a list that has changed since the request
 * began, takes a reference with every peer it picks - the stock
 * free_round_robin_peer gives one back, whoever picked -, and holds one for
 * every parked connection. Without that, a peer's count would go below zero
 * with such an upstream, a peer could be freed while a parked connection
 * still points to it, and the tried bitmap could be indexed past its end.
 *
 * The macro is how the nginx the module is built against says that it has
 * all this; an older one (1.26, Debian 13) has neither the count nor
 * servers that change.
 */
#if defined(ngx_http_upstream_rr_peer_ref)
#define NGX_NTLM_RR_REFS  1
#else
#define NGX_NTLM_RR_REFS  0
#endif

/* the tried bitmap of round robin is an array of uintptr_t, reached here
 * as an array of size_t (arr_sz): the same word on every machine nginx
 * runs on */
_Static_assert(sizeof(uintptr_t) == sizeof(size_t), "tried bitmap word");


/*
* Function: ngx_ntlm_srv_conf
*
* Description: The configuration of the module with index ctx_index in an array
*              of server configurations - an upstream block's, or the one a
*              directive is parsed into. nginx's own macros for this
*              (ngx_http_conf_upstream_srv_conf,
*              ngx_http_conf_get_module_srv_conf) subscript the array with the
*              index and nothing else; here the index is held against the
*              number of elements nginx gave every such array,
*              ngx_http_max_module, and one beyond it is a program error
*              (coding standards 20, 21). nginx counts that number so that it
*              is large enough for the modules of the cycle before a reload as
*              well (ngx_count_modules), so an index nginx assigned is always
*              inside.
*
* Parameters:
*
*       Parameter  Datatype    const/volatile  Input/Output/Both
*       srv_conf   void **     -               IN/OUT
*       ctx_index  ngx_uint_t  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void *
ngx_ntlm_srv_conf(void **srv_conf, ngx_uint_t ctx_index)
{
    struct dsc$descriptor_a  confs;

    arr_view(&confs, srv_conf, sizeof(void *), ngx_http_max_module);

    return arr_ptr(&confs, ctx_index);
}

/*
* Function: ngx_ntlm_is
*
* Description: the whole of s is word
*
* Parameters:
*
*       Parameter  Datatype          const/volatile  Input/Output/Both
*       s          ngx_str_t *       const           IN
*       word       dsc$descriptor *  const           IN
*
* Side effects: Stops the process with a stack dump (dsc_fatal) if word is not
*               a valid descriptor.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added; descriptor parameters checked
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_is(const ngx_str_t *s, const struct dsc$descriptor *word)
{
    DSC_IN(word);
    struct dsc$descriptor  v;

    return s->len == word->dsc$w_length
           && $VMS_STATUS_SUCCESS(dsc_view(&v, s->data, s->len))
           && str$compare_eql(&v, word) == 0;
}


/*
* Function: ngx_ntlm_starts_ci
*
* Description: s begins with pfx, letters compared without their case (an HTTP
*              authentication scheme, RFC 9110 11.1); 1 or 0.
*
* Parameters:
*
*       Parameter  Datatype          const/volatile  Input/Output/Both
*       s          ngx_str_t *       const           IN
*       pfx        dsc$descriptor *  const           IN
*
* Side effects: Stops the process with a stack dump (dsc_fatal) if pfx is not a
*               valid descriptor.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added; descriptor parameters checked
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_starts_ci(const ngx_str_t *s, const struct dsc$descriptor *pfx)
{
    DSC_IN(pfx);
    struct dsc$descriptor  v;

    /* STR$CASE_BLIND_COMPARE folds the case of both (DEC MCS, ASCII
     * letters included) */
    return s->len >= pfx->dsc$w_length
           && $VMS_STATUS_SUCCESS(dsc_view(&v, s->data, pfx->dsc$w_length))
           && str$case_blind_compare(&v, pfx) == 0;
}


#if !(NGX_HTTP_SSL)
/*
* Function: ngx_ntlm_z_is
*
* Description: a module name nginx hands over as a C string is word: measured
*              once, here (z_len), and compared as a view
*
* Parameters:
*
*       Parameter  Datatype          const/volatile  Input/Output/Both
*       z          char *            const           IN
*       word       dsc$descriptor *  const           IN
*
* Side effects: Stops the process with a stack dump (dsc_fatal) if word is not
*               a valid descriptor.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added; descriptor parameters checked
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_z_is(const char *z, const struct dsc$descriptor *word)
{
    DSC_IN(word);
    struct dsc$descriptor  v;

    return $VMS_STATUS_SUCCESS(dsc_view(&v, z, z_len(z))) && str$compare_eql(&v, word) == 0;
}
#endif


#define NGX_NTLM_OFF     0
#define NGX_NTLM_AUTH    1        /* bind on NTLM / Negotiate */
#define NGX_NTLM_ALWAYS  2        /* bind every client connection */


/*
 * The configuration of one upstream block, in the zone NTLM$CONF (nginx
 * makes one for every block that can hold the directive, also where "ntlm"
 * is not written: ntlm is then NGX_NTLM_OFF and nothing else is used).
 */
typedef struct {
    ngx_uint_t                   ntlm;          /* NGX_NTLM_* */
    /* which of the upstream blocks with "ntlm" this is, counted from 1 as
     * the directive is read: the second half of the key a binding record
     * is kept under (the tree of binding records) */
    ngx_uint_t                   id;
    ngx_http_upstream_init_pt    ntlm_original_init;
    ngx_http_upstream_init_peer_pt  ntlm_original_init_peer;
} ngx_http_upstream_ntlm_conf_t;


/* a backend address of either family without allocation; compared with
 * ngx_cmp_sockaddr(), the same function round robin uses */
typedef struct {
    socklen_t                             socklen;
    union {
        struct sockaddr                   sa;
        struct sockaddr_in                sin;
#if (NGX_HAVE_INET6)
        struct sockaddr_in6               sin6;
#endif
    } u;
} ngx_ntlm_addr_t;


/*
 * Binding record of one client connection and one upstream block, in the
 * zone NTLM$PINS. Found through the tree of binding records, under the
 * client connection's number and the upstream block's; taken out of the
 * tree and released by a cleanup on the client connection's pool.
 */
typedef struct {
    /*
     * Lifetime rules: the record belongs to the client connection (its pool
     * cleanup frees it). inuse = a request is running on the parked
     * connection right now; closed = the client connection is already gone.
     * If the client connection closes while a request still runs, the cleanup
     * only sets closed, and the request's free_peer frees the record.
     * authed: the binding was made because of NTLM/Negotiate, so "ntlm" (auth
     * mode) keeps rebinding later requests that carry no Authorization header -
     * with connection-based authentication the browser sends it only once.
     */
    ngx_http_upstream_ntlm_conf_t        *conf;      /* upstream block */
    /* the number nginx gave the client connection when it accepted it, and
     * the number of the upstream block: the key of this record in the tree.
     * Kept here so that the cleanup takes the record out of the tree
     * without reading anything but the record, and so that a record the
     * tree hands out can be held against the key that was asked for */
    ngx_atomic_uint_t                     number;
    ngx_uint_t                            id;        /* conf->id, as it was then */
    ngx_connection_t                     *up;        /* parked and idle, or NULL */
    ngx_ntlm_addr_t                       addr;      /* backend of the binding */
    ngx_uint_t                            inuse;     /* a request runs on it */
    ngx_uint_t                            closed;    /* client connection gone */
    ngx_uint_t                            authed;    /* NTLM/Negotiate seen */
    /* the client address the parked connection belongs to (realip!) */
    ngx_ntlm_addr_t                       client;
    /* while parked, the connection counts against this peer - and holds a
     * reference on it where nginx counts them, so that the peer outlives
     * its removal from the upstream until the connection is taken out
     * again (ngx_ntlm_peer_hold, ngx_ntlm_unpark) */
    ngx_http_upstream_rr_peers_t         *peers;
    ngx_http_upstream_rr_peer_t          *peer;
} ngx_ntlm_pin_t;


/*
 * Per-request state, in the zone NTLM$PEERS: what nginx hands the wrapped
 * callbacks as peer.data.
 */
typedef struct {
    ngx_http_upstream_ntlm_conf_t        *conf;
    ngx_http_request_t                   *request;
    void                                 *data;      /* the balancer's data */
    ngx_event_get_peer_pt                 original_get_peer;
    ngx_event_free_peer_pt                original_free_peer;
    ngx_event_notify_peer_pt              original_notify;
    /*
     * The session callbacks exist whenever nginx was built with SSL or
     * --with-compat (the field guard of ngx_peer_connection_t): they receive
     * peer.data, which is this structure, and must see the balancer's data.
     */
#if (NGX_SSL || NGX_COMPAT)
    ngx_event_set_peer_session_pt         original_set_session;
    ngx_event_save_peer_session_pt        original_save_session;
#endif
    ngx_ntlm_pin_t                       *pin;
    ngx_uint_t                            attempts;
    /* attempts counts get() calls of this request: the first may use the
     * parked connection, later ones are nginx's retries */
    ngx_uint_t                            bindable;  /* HTTP/1.x main request */
    ngx_uint_t                            using_pin; /* on the parked connection */
    ngx_uint_t                            pin_stale; /* it broke: same backend again */
    /* the words of round robin's tried bitmap, as its init sized it for
     * this request (ngx_ntlm_tried_words): what ngx_ntlm_rr_select holds a
     * peer's index against */
    ngx_uint_t                            tried_words;
} ngx_ntlm_peer_data_t;


/*
 * Security model, from the attacker's side:
 *   - Remote clients control their address (within the network's rules),
 *     the Authorization header, the pace of requests and how many
 *     connections they open. They must not get another user's backend
 *     connection (isolation per client connection, address check, no
 *     shared cache, a key in the tree that nginx never gives twice), and
 *     must not exceed backend limits (parked connections are counted).
 *   - What a client can make the module allocate is bounded by what nginx
 *     lets it open: one binding record for each of its connections and
 *     upstream block, one entry in the tree for each record, one block of
 *     per-request state while a request runs. All of it goes back when the
 *     connection or the request ends; nothing a client sends is a length
 *     or an index of the module's memory.
 *   - Nothing comes from outside the worker. The backend of a binding
 *     record is the one nginx's balancer chose, and it is held against the
 *     servers of the upstream before it is used again
 *     (ngx_ntlm_rr_select): the list can change under a worker.
 */

/* per process: VMSRT zones. NTLM$CONF is made by the master (and by every
 * process that reads a configuration); the other three by each worker
 * after the fork */
static unsigned int  ngx_ntlm_conf_zone;       /* NTLM$CONF */
static unsigned int  ngx_ntlm_zone;            /* NTLM$PEERS */
static unsigned int  ngx_ntlm_pin_zone;        /* NTLM$PINS */
static unsigned int  ngx_ntlm_tree_zone;       /* NTLM$TREE */
/* per worker: the tree of binding records - its root node (NULL while it
 * holds no record) and the number of records in it */
static void         *ngx_ntlm_tree_root;
static ngx_uint_t    ngx_ntlm_tree_count;
/* the upstream blocks with "ntlm" read so far by this process: the next
 * one's number is this plus one (never 0, and never used twice in a
 * process, also not after a reload) */
static ngx_uint_t    ngx_ntlm_upstreams;
/* warnings that would otherwise repeat on every request: once per worker */
static ngx_uint_t    ngx_ntlm_warned_h2;
static ngx_uint_t    ngx_ntlm_warned_cached;
static ngx_uint_t    ngx_ntlm_warned_addr;


static ngx_int_t ngx_http_upstream_init_ntlm(ngx_conf_t *cf,
    ngx_http_upstream_srv_conf_t *us);
static ngx_int_t ngx_http_upstream_init_ntlm_peer(ngx_http_request_t *r,
    ngx_http_upstream_srv_conf_t *us);
static ngx_int_t ngx_http_upstream_get_ntlm_peer(ngx_peer_connection_t *pc,
    void *data);
static void ngx_http_upstream_free_ntlm_peer(ngx_peer_connection_t *pc,
    void *data, ngx_uint_t state);
static void ngx_http_upstream_ntlm_notify(ngx_peer_connection_t *pc,
    void *data, ngx_uint_t type);
#if (NGX_SSL || NGX_COMPAT)
static ngx_int_t ngx_http_upstream_ntlm_set_session(ngx_peer_connection_t *pc,
    void *data);
static void ngx_http_upstream_ntlm_save_session(ngx_peer_connection_t *pc,
    void *data);
#endif
static void *ngx_http_upstream_ntlm_create_conf(ngx_conf_t *cf);
static char *ngx_http_upstream_ntlm(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static ngx_int_t ngx_http_upstream_ntlm_init_module(ngx_cycle_t *cycle);
static ngx_int_t ngx_http_upstream_ntlm_init_process(ngx_cycle_t *cycle);


static ngx_command_t  ngx_http_upstream_ntlm_commands[] = {

    { ngx_string("ntlm"),
      NGX_HTTP_UPS_CONF|NGX_CONF_NOARGS|NGX_CONF_TAKE1,
      ngx_http_upstream_ntlm,
      NGX_HTTP_SRV_CONF_OFFSET,
      0,
      NULL },

      ngx_null_command
};


static ngx_http_module_t  ngx_http_upstream_ntlm_module_ctx = {
    NULL,                                  /* preconfiguration */
    NULL,                                  /* postconfiguration */

    NULL,                                  /* create main configuration */
    NULL,                                  /* init main configuration */

    ngx_http_upstream_ntlm_create_conf, /* create server configuration */
    NULL,                                  /* merge server configuration */

    NULL,                                  /* create location configuration */
    NULL                                   /* merge location configuration */
};


ngx_module_t  ngx_http_upstream_ntlm_module = {
    NGX_MODULE_V1,
    &ngx_http_upstream_ntlm_module_ctx, /* module context */
    ngx_http_upstream_ntlm_commands, /* module directives */
    NGX_HTTP_MODULE,                       /* module type */
    NULL,                                  /* init master */
    ngx_http_upstream_ntlm_init_module, /* init module */
    ngx_http_upstream_ntlm_init_process, /* init process */
    NULL,                                  /* init thread */
    NULL,                                  /* exit thread */
    /* nothing to do when a worker ends: the zones stay - request and
     * connection pools that are still alive then give their blocks back
     * into them -, and the process ends anyway */
    NULL,                                  /* exit process */
    NULL,                                  /* exit master */
    NGX_MODULE_V1_PADDING
};


/* ------------------------------------------------------------------------ */
/* common helpers                                                           */
/* ------------------------------------------------------------------------ */

/*
* Function: ngx_ntlm_vm_damaged
*
* Description: Damage LIB$FREE_VM finds in a block of the module's zones - the
*              per-request state or a binding record written past its end, a
*              block freed twice - is a program error (coding standard 20): a
*              worker that went on would run on memory nobody can vouch for.
*              The worker ends here with the report (nginx's error log: the
*              worker's stderr), and the master starts a new one. Called only
*              with a status that is not a success.
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       st         unsigned int  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_vm_damaged(unsigned int st)
{
    PROGRAM_ERROR_IF(st == LIB$_BADTAGVAL,
                     "a block of a zone of the ntlm module or a neighbour is damaged: header or trailer written over (LIB$_BADTAGVAL)");
    PROGRAM_ERROR_IF(st == LIB$_MEMALRFRE, "a block of a zone of the ntlm module was freed twice (LIB$_MEMALRFRE)");
    PROGRAM_ERROR_IF(st == LIB$_BADBLOSIZ, "a block of a zone of the ntlm module was freed with another size (LIB$_BADBLOSIZ)");
    PROGRAM_ERROR_IF(st == LIB$_BADBLOADR, "an address given to a zone of the ntlm module is no block of it (LIB$_BADBLOADR)");
    PROGRAM_ERROR_IF(1, "a zone of the ntlm module reported a condition that is neither success nor exhaustion");
}


/*
* Function: ngx_ntlm_mkzone
*
* Description: A VMSRT zone of fixed-size blocks named zn - one of the four of
*              the module -; its id, or 0 if it cannot be created (logged).
*
* Parameters:
*
*       Parameter  Datatype          const/volatile  Input/Output/Both
*       log        ngx_log_t *       -               IN/OUT
*       zn         dsc$descriptor *  const           IN
*       block      size_t            -               IN
*
* Side effects: Stops the process with a stack dump (dsc_fatal) if zn is not a
*               valid descriptor.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*   2026-12-27  Bruli       Claude       0.5.0: takes the log to write to, not a cycle - the zone of the configuration is made while a configuration is read, before there is a cycle to speak of
*
* Copyright: (C) Bruli, 2026
*
*/
static unsigned int
ngx_ntlm_mkzone(ngx_log_t *log, const struct dsc$descriptor *zn, size_t block)
{
    DSC_IN(zn);
    int                       alg, size;
    unsigned int              id, st, flags, extend;

    /*
     * Fixed block size: every block is one record or one node, so freeing
     * needs no search and the zone never fragments. Zeroed on allocation
     * (what takes a block relies on it), poisoned on release. 64 KB extents
     * (128 pagelets).
     */
    alg = LIB$K_VM_FIXED;
    size = (int) block;
    flags = LIB$M_VM_GET_FILL0|LIB$M_VM_FREE_FILL1;
    extend = 128;
    id = 0;

    st = lib$create_vm_zone(&id, &alg, &size, &flags, &extend, NULL, NULL,
                            NULL, NULL, NULL, zn, NULL, NULL);

    if (!$VMS_STATUS_SUCCESS(st)) {
        ngx_log_error(NGX_LOG_EMERG, log, 0,
                      "ntlm: cannot create VMSRT zone %*s "
                      "(status %%X%08XD)", (size_t) zn->dsc$w_length,
                      zn->dsc$a_pointer, st);
        id = 0;
    }

    return id;
}


/*
* Function: ngx_ntlm_get
*
* Description: A block of size bytes from a zone of the module, zeroed by the
*              zone. NULL when the zone has no memory: a data error - the
*              request fails, the client gets no binding, the configuration is
*              refused - as it is when a pool of nginx has none. Any other
*              refusal is a damaged zone and ends the process
*              (ngx_ntlm_vm_damaged). The module's memory comes from here and
*              from nowhere else (coding standard 10).
*
* Parameters:
*
*       Parameter  Datatype        const/volatile  Input/Output/Both
*       zone       unsigned int *  -               IN/OUT
*       size       size_t          -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new - a block and nothing else; the cleanup that gives it back is its caller's, registered with a size of 0, so that nothing of the module lies in a pool of nginx
*
* Copyright: (C) Bruli, 2026
*
*/
static void *
ngx_ntlm_get(unsigned int *zone, size_t size)
{
    int            n;
    void          *p;
    unsigned int   st;

    /* every zone is made before its first block is asked for: NTLM$CONF
     * where a configuration is read, the others before the worker takes its
     * first request (init_process, which fails without them) */
    PROGRAM_ERROR_IF(*zone == 0, "a block asked for from a zone of the ntlm module that was not made");

    n = (int) size;
    p = NULL;

    st = lib$get_vm(&n, &p, zone);

    if (!$VMS_STATUS_SUCCESS(st)) {
        p = NULL;

        /* a zone that refuses for another reason than exhaustion is
         * damaged */
        if (st != LIB$_INSVIRMEM && st != LIB$_PAGLIMEXC) {
            ngx_ntlm_vm_damaged(st);
        }
    }

    return p;
}


/*
* Function: ngx_ntlm_put
*
* Description: Gives a block of size bytes back to its zone. LIB$FREE_VM checks
*              header, trailer, neighbours and size there; damage it finds ends
*              the process (ngx_ntlm_vm_damaged).
*
* Parameters:
*
*       Parameter  Datatype        const/volatile  Input/Output/Both
*       zone       unsigned int *  -               IN/OUT
*       block      void *          -               IN/OUT
*       size       size_t          -               IN
*
* Side effects: Can give the memory of block back (it is empty then).
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new - one way back for every block of the module
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_put(unsigned int *zone, void *block, size_t size)
{
    int           n;
    unsigned int  st;

    n = (int) size;

    st = lib$free_vm(&n, &block, zone);

    if (!$VMS_STATUS_SUCCESS(st)) {
        ngx_ntlm_vm_damaged(st);
    }
}


/*
* Function: ngx_ntlm_peer_cleanup
*
* Description: The cleanup of a request's pool: gives the request's state back
*              to the zone NTLM$PEERS.
*
* Parameters:
*
*       Parameter  Datatype  const/volatile  Input/Output/Both
*       data       void *    -               IN/OUT
*
* Side effects: Changes ngx_ntlm_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new - the cleanup's data is the block itself
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_peer_cleanup(void *data)
{
    ngx_ntlm_put(&ngx_ntlm_zone, data, sizeof(ngx_ntlm_peer_data_t));
}


/*
* Function: ngx_ntlm_conf_cleanup
*
* Description: The cleanup of a configuration's pool: gives the configuration
*              of one upstream block back to the zone NTLM$CONF - in the master
*              when a reload has replaced the configuration, in a process that
*              only tested one when it is done.
*
* Parameters:
*
*       Parameter  Datatype  const/volatile  Input/Output/Both
*       data       void *    -               IN/OUT
*
* Side effects: Changes ngx_ntlm_conf_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new - the configuration comes from a zone, no longer from nginx's pool
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_conf_cleanup(void *data)
{
    ngx_ntlm_put(&ngx_ntlm_conf_zone, data, sizeof(ngx_http_upstream_ntlm_conf_t));
}


/*
* Function: ngx_ntlm_tried_words
*
* Description: The words of the tried bitmap round robin's init has just made
*              for this request: one word (rrp->data itself) for up to as many
*              peers as a word has bits, else as many words as the larger of
*              the two peer lists needs
*              (ngx_http_upstream_init_round_robin_peer). Read under the lock
*              the list is changed under.
*
* Parameters:
*
*       Parameter  Datatype                            const/volatile  Input/Output/Both
*       rrp        ngx_http_upstream_rr_peer_data_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_tried_words(ngx_http_upstream_rr_peer_data_t *rrp)
{
    ngx_uint_t  n, bits;

    bits = 8 * sizeof(uintptr_t);

    ngx_http_upstream_rr_peers_rlock(rrp->peers);

    n = rrp->peers->number;

    if (rrp->peers->next && rrp->peers->next->number > n) {
        n = rrp->peers->next->number;
    }

    ngx_http_upstream_rr_peers_unlock(rrp->peers);

    return n <= bits ? 1 : (n + bits - 1) / bits;
}

/*
* Function: ngx_ntlm_rr_select
*
* Description: Select exactly the given peer in the round-robin state, with the
*              same availability rules and locking as round robin and the hash
*              balancer, and account the connection to it. Comparing socket
*              addresses (not names) makes "[fd00::1]:80" and nginx's own
*              spelling of the same address match. retry: the peer may have
*              been tried in this request already. tried_words: the size of the
*              request's tried bitmap (ngx_ntlm_tried_words). Where nginx
*              counts references on peers and numbers the configurations of a
*              list that can change (re-resolvable servers, see the top), a
*              changed list is declined and the peer chosen gets the request's
*              reference.
*
* Parameters:
*
*       Parameter    Datatype                            const/volatile  Input/Output/Both
*       rrp          ngx_http_upstream_rr_peer_data_t *  -               IN/OUT
*       pc           ngx_peer_connection_t *             -               OUT
*       addr         ngx_ntlm_addr_t *                   -               IN/OUT
*       retry        ngx_uint_t                          -               IN
*       tried_words  ngx_uint_t                          -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       With re-resolvable servers: a changed list is declined and the peer gets its reference; the tried bitmap is an array with its size (21); brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_ntlm_rr_select(ngx_http_upstream_rr_peer_data_t *rrp,
    ngx_peer_connection_t *pc, ngx_ntlm_addr_t *addr, ngx_uint_t retry,
    ngx_uint_t tried_words)
{
    time_t                        now;
    size_t                        bit, word;
    ngx_int_t                     rc;
    ngx_uint_t                    i, bits;
    struct dsc$descriptor_a       tried;
    ngx_http_upstream_rr_peer_t  *peer;

    now = ngx_time();
    rc = NGX_DECLINED;
    bits = 8 * sizeof(uintptr_t);

    /* round robin's tried bitmap, with the size its init gave it: a
     * peer's bit is read and set by its index, held against that size */
    arr_view(&tried, rrp->tried, sizeof(uintptr_t), tried_words);

    ngx_http_upstream_rr_peers_rlock(rrp->peers);

    peer = rrp->peers->peer;
    i = 0;

#if (NGX_NTLM_RR_REFS && NGX_HTTP_UPSTREAM_ZONE)
    /* the list is no longer the one this request's bitmap was sized for
     * (servers resolved anew): no peer is looked for, as in nginx's own
     * balancers - the balancer below answers "busy" for the same reason */
    if (rrp->peers->config && rrp->config != *rrp->peers->config) {
        peer = NULL;
    }
#endif

    /* the search has its "found" in its condition */
    while (peer != NULL
           && ngx_cmp_sockaddr(peer->sockaddr, peer->socklen,
                               &addr->u.sa, addr->socklen, 1)
              != NGX_OK)
    {
        peer = peer->next;
        i++;
    }

    word = i / bits;
    bit = (size_t) 1 << (i % bits);

    /* the tried bitmap is round robin's own: a peer tried in this request
     * is not chosen again unless this is an explicit retry of the same
     * peer. A peer whose index the bitmap has no bit for is not chosen at
     * all (the list grew): the balancer below decides. */
    if (peer != NULL && word < tried_words
        && (!(arr_sz(&tried, word) & bit) || retry))
    {
        ngx_http_upstream_rr_peer_lock(rrp->peers, peer);

        /* the availability rules of ngx_http_upstream_get_peer(): down,
         * max_fails within fail_timeout, max_conns */
        if (!(peer->down
              || (peer->max_fails
                  && peer->fails >= peer->max_fails
                  && now - peer->checked <= peer->fail_timeout)
              || (peer->max_conns && peer->conns >= peer->max_conns)))
        {
            rrp->current = peer;

#if (NGX_NTLM_RR_REFS)
            /* the request's reference on its peer: the stock
             * free_round_robin_peer gives it back */
            ngx_http_upstream_rr_peer_ref(rrp->peers, peer);
#endif

            pc->sockaddr = peer->sockaddr;
            pc->socklen = peer->socklen;
            pc->name = &peer->name;

            /* accounted like round robin (max_conns, least_conn); the stock
             * free_round_robin_peer gives it back when the request ends */
            peer->conns++;

            /* starts a new fail_timeout window, as round robin does on a
             * pick */
            if (now - peer->checked > peer->fail_timeout) {
                peer->checked = now;
            }

            arr_set_sz(&tried, word, arr_sz(&tried, word) | bit);

            rc = NGX_OK;
        }

        ngx_http_upstream_rr_peer_unlock(rrp->peers, peer);
    }

    ngx_http_upstream_rr_peers_unlock(rrp->peers);

    return rc;
}



/* ------------------------------------------------------------------------ */
/* the tree of binding records                                              */
/* ------------------------------------------------------------------------ */

/*
 * The binding records of a worker are found through a balanced tree in the
 * worker's memory, a B+ tree:
 *
 *   key      two 64-bit numbers, compared in this order: the number nginx
 *            gave the client connection when it accepted it (c->number:
 *            counted up for every connection of the nginx instance, never
 *            given twice), and the number of the upstream block (conf->id).
 *            The address of the connection's structure is not the key:
 *            nginx uses a structure again for the next client, a number
 *            never - so a record that a fault of this code left behind
 *            could not be found by the next owner of the structure.
 *   leaf     up to KEYS keys in ascending order, each with the address of
 *            its binding record (zone NTLM$PINS)
 *   inner    up to KEYS keys that separate up to KEYS + 1 children: child i
 *            holds the keys below key i, child i + 1 those from key i on.
 *            A separator need not be the key of a record: a record that is
 *            taken out leaves its separator where it is.
 *   balance  every leaf is at the same depth; every node but the root
 *            holds at least MIN = T - 1 keys, none more than
 *            KEYS = 2T - 1.
 *
 * Insertion and removal go down once, from the root to a leaf, and put the
 * tree in order on their way: a full child is split before it is entered
 * (ngx_ntlm_bt_split), a child with only MIN keys is filled before it is
 * entered (ngx_ntlm_bt_fill: with an entry of a sibling, or with the
 * sibling itself). The node a change arrives at therefore has room for it,
 * nothing has to go back up, and no function calls itself; the depth of
 * the work is the height of the tree - at most 5 levels for a million
 * records with T = 16. If a split finds no memory the insertion is
 * refused, and the tree is as valid as before: every split is complete
 * before the next one begins. Removal needs no memory.
 *
 * A node is one block of the zone NTLM$TREE: an array of 64-bit words,
 * reached by index through its array descriptor (coding standard 21) - no
 * structure is laid over the block:
 *
 *   word LEAF        1 a leaf, 0 an inner node
 *   word COUNT       the number of keys in the node
 *   words CONN + i   key i, first half: the connection's number
 *   words UPS + i    key i, second half: the upstream block's number
 *   words LINK + i   leaf: the address of the record of key i;
 *                    inner: the address of child i (COUNT + 1 of them)
 *
 * The words a node does not use are zero.
 *
 * Why a tree, when a client connection's pool could lead to its record (by
 * walking the cleanups of that pool): the
 * records of a worker are one structure of the module's own, in memory of
 * the module's own, and a record is found in a number of steps that grows
 * with the logarithm of the worker's connections and with nothing else -
 * not with whatever other modules hang on a connection's pool.
 */

/* the minimum degree T. A test build sets a small one (-DNGX_NTLM_BT_T=2),
 * so that a few hundred records make a tree several levels deep */
#ifndef NGX_NTLM_BT_T
#define NGX_NTLM_BT_T      16
#endif

#define NGX_NTLM_BT_KEYS   (2 * NGX_NTLM_BT_T - 1)   /* most keys of a node */
#define NGX_NTLM_BT_MIN    (NGX_NTLM_BT_T - 1)       /* fewest, but for the root */

/* the words of a node */
#define NGX_NTLM_BT_LEAF   0
#define NGX_NTLM_BT_COUNT  1
#define NGX_NTLM_BT_CONN   2
#define NGX_NTLM_BT_UPS    (NGX_NTLM_BT_CONN + NGX_NTLM_BT_KEYS)
#define NGX_NTLM_BT_LINK   (NGX_NTLM_BT_UPS + NGX_NTLM_BT_KEYS)
#define NGX_NTLM_BT_WORDS  (NGX_NTLM_BT_LINK + NGX_NTLM_BT_KEYS + 1)
#define NGX_NTLM_BT_BYTES  (NGX_NTLM_BT_WORDS * sizeof(uint64_t))

/* a split of 2T - 1 keys must leave at least one key on either side */
_Static_assert(NGX_NTLM_BT_T >= 2, "the minimum degree of the tree");
/* the address of a record or of a child is one word of a node */
_Static_assert(sizeof(void *) == sizeof(uint64_t), "a link is a word of a node");
/* a connection's number is the first half of a key */
_Static_assert(sizeof(ngx_atomic_uint_t) <= sizeof(uint64_t), "a connection's number is a word of a node");


/*
* Function: ngx_ntlm_bt_node
*
* Description: The array descriptor nd of the node in block, which is checked
*              to be one: the address of a block, a kind that is leaf or inner,
*              and no more keys than a node has room for. Only this code writes
*              a node, so anything else is memory written over or a fault of
*              the tree's own routines: a program error.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       nd         dsc$descriptor_a *  -               OUT
*       block      void *              -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_bt_node(struct dsc$descriptor_a *nd, void *block)
{
    PROGRAM_ERROR_IF(block == NULL, "a link of the tree of binding records leads nowhere");

    arr_view(nd, block, sizeof(uint64_t), NGX_NTLM_BT_WORDS);

    PROGRAM_ERROR_IF(arr_u64(nd, NGX_NTLM_BT_LEAF) > 1u,
                     "a node of the tree of binding records is neither a leaf nor an inner node");
    PROGRAM_ERROR_IF(arr_u64(nd, NGX_NTLM_BT_COUNT) > NGX_NTLM_BT_KEYS,
                     "a node of the tree of binding records holds more keys than it has room for");
}


/*
* Function: ngx_ntlm_bt_upper
*
* Description: The number of keys of the node nd that are not greater than the
*              key (conn, ups). In an inner node that is the index of the child
*              whose range holds the key; in a leaf the place the key would be
*              put at, and the key itself, if the leaf has it, is the one
*              before that place. The keys of a node are few (2T - 1) and lie
*              side by side: they are looked at one after the other.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       nd         dsc$descriptor_a *  const           IN
*       conn       uint64_t            -               IN
*       ups        uint64_t            -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_bt_upper(const struct dsc$descriptor_a *nd, uint64_t conn, uint64_t ups)
{
    ARR_IN(nd);
    uint64_t    kc, ku;
    ngx_uint_t  i, n, greater;

    n = (ngx_uint_t) arr_u64(nd, NGX_NTLM_BT_COUNT);
    i = 0;
    greater = 0;

    /* the search has its "found" in its condition: the first key greater
     * than the one asked for ends it */
    while (!greater && i < n) {
        kc = arr_u64(nd, NGX_NTLM_BT_CONN + i);
        ku = arr_u64(nd, NGX_NTLM_BT_UPS + i);

        if (conn < kc || (conn == kc && ups < ku)) {
            greater = 1;

        } else {
            i++;
        }
    }

    return i;
}


/*
* Function: ngx_ntlm_bt_gap
*
* Description: Makes room for one word at place pos in a range of a node: the
*              range starts at word base and holds count words, and those from
*              pos on move up by one. The word at pos is zero afterwards. The
*              caller has seen that the range has room for one more; a place
*              outside the node is a program error of the accessors.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       nd         dsc$descriptor_a *  const           IN
*       base       ngx_uint_t          -               IN
*       pos        ngx_uint_t          -               IN
*       count      ngx_uint_t          -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_bt_gap(const struct dsc$descriptor_a *nd, ngx_uint_t base, ngx_uint_t pos,
    ngx_uint_t count)
{
    ARR_IN(nd);
    ngx_uint_t  i;

    PROGRAM_ERROR_IF(pos > count, "room made in a node of the tree of binding records outside its range");

    /* from the top down: no word is written over before it has moved */
    for (i = count; i > pos; i--) {
        arr_set_u64(nd, base + i, arr_u64(nd, base + i - 1));
    }

    arr_set_u64(nd, base + pos, 0);
}


/*
* Function: ngx_ntlm_bt_close
*
* Description: Takes the word at place pos out of a range of a node: the range
*              starts at word base and holds count words, those above pos move
*              down by one, and the last word of the range is zero afterwards.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       nd         dsc$descriptor_a *  const           IN
*       base       ngx_uint_t          -               IN
*       pos        ngx_uint_t          -               IN
*       count      ngx_uint_t          -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_bt_close(const struct dsc$descriptor_a *nd, ngx_uint_t base, ngx_uint_t pos,
    ngx_uint_t count)
{
    ARR_IN(nd);
    ngx_uint_t  i;

    PROGRAM_ERROR_IF(pos >= count, "a word taken out of a node of the tree of binding records that its range does not hold");

    /* from the bottom up: no word is written over before it has moved */
    for (i = pos; i + 1 < count; i++) {
        arr_set_u64(nd, base + i, arr_u64(nd, base + i + 1));
    }

    arr_set_u64(nd, base + count - 1, 0);
}


/*
* Function: ngx_ntlm_bt_move
*
* Description: Moves n words from one node to another: from word si of src on
*              to word di of dst on. What is taken from src is zero there
*              afterwards (the words a node does not use are zero). The two are
*              different nodes.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       dst        dsc$descriptor_a *  const           IN
*       di         ngx_uint_t          -               IN
*       src        dsc$descriptor_a *  const           IN
*       si         ngx_uint_t          -               IN
*       n          ngx_uint_t          -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_bt_move(const struct dsc$descriptor_a *dst, ngx_uint_t di,
    const struct dsc$descriptor_a *src, ngx_uint_t si, ngx_uint_t n)
{
    ARR_IN(dst);
    ARR_IN(src);
    ngx_uint_t  i;

    PROGRAM_ERROR_IF(dst->dsc$a_pointer == src->dsc$a_pointer,
                     "words of a node of the tree of binding records moved onto the node itself");

    for (i = 0; i < n; i++) {
        arr_set_u64(dst, di + i, arr_u64(src, si + i));
        arr_set_u64(src, si + i, 0);
    }
}


/*
* Function: ngx_ntlm_bt_split
*
* Description: Splits the full node child, which is child ci of the node
*              parent, into two: the lower half stays, the upper half goes to a
*              new node that becomes child ci + 1, and the key between the two
*              becomes key ci of the parent. NGX_OK, or NGX_ERROR without
*              memory for the new node - nothing is changed then. The callers
*              split on their way down, so the parent has room for one more
*              key: a parent without is a program error, as a child that is not
*              full.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       parent     dsc$descriptor_a *  const           IN
*       ci         ngx_uint_t          -               IN
*       child      dsc$descriptor_a *  const           IN
*
* Side effects: Changes ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_ntlm_bt_split(const struct dsc$descriptor_a *parent, ngx_uint_t ci,
    const struct dsc$descriptor_a *child)
{
    ARR_IN(parent);
    ARR_IN(child);
    void                     *block;
    uint64_t                  leaf, sc, su;
    ngx_int_t                 rc;
    ngx_uint_t                pn;
    struct dsc$descriptor_a   right;

    pn = (ngx_uint_t) arr_u64(parent, NGX_NTLM_BT_COUNT);
    leaf = arr_u64(child, NGX_NTLM_BT_LEAF);

    PROGRAM_ERROR_IF(arr_u64(child, NGX_NTLM_BT_COUNT) != NGX_NTLM_BT_KEYS,
                     "a node of the tree of binding records split that is not full");
    PROGRAM_ERROR_IF(pn >= NGX_NTLM_BT_KEYS || ci > pn,
                     "a node of the tree of binding records split under a parent that has no room for it");

    rc = NGX_ERROR;

    /* zeroed by its zone: an inner node without keys, until it is told
     * otherwise */
    block = ngx_ntlm_get(&ngx_ntlm_tree_zone, NGX_NTLM_BT_BYTES);

    if (block != NULL) {
        arr_view(&right, block, sizeof(uint64_t), NGX_NTLM_BT_WORDS);
        arr_set_u64(&right, NGX_NTLM_BT_LEAF, leaf);

        if (leaf) {
            /* T - 1 entries stay, T go to the new leaf. The separator is a
             * copy of the new leaf's first key: "from this key on, right" */
            ngx_ntlm_bt_move(&right, NGX_NTLM_BT_CONN,
                             child, NGX_NTLM_BT_CONN + NGX_NTLM_BT_MIN, NGX_NTLM_BT_T);
            ngx_ntlm_bt_move(&right, NGX_NTLM_BT_UPS,
                             child, NGX_NTLM_BT_UPS + NGX_NTLM_BT_MIN, NGX_NTLM_BT_T);
            ngx_ntlm_bt_move(&right, NGX_NTLM_BT_LINK,
                             child, NGX_NTLM_BT_LINK + NGX_NTLM_BT_MIN, NGX_NTLM_BT_T);
            arr_set_u64(&right, NGX_NTLM_BT_COUNT, NGX_NTLM_BT_T);

            sc = arr_u64(&right, NGX_NTLM_BT_CONN);
            su = arr_u64(&right, NGX_NTLM_BT_UPS);

        } else {
            /* T - 1 keys stay with T children, the key in the middle goes
             * up - it separates, and an inner node holds no record that
             * would have to stay below -, and T - 1 keys go to the new node
             * with the other T children */
            sc = arr_u64(child, NGX_NTLM_BT_CONN + NGX_NTLM_BT_MIN);
            su = arr_u64(child, NGX_NTLM_BT_UPS + NGX_NTLM_BT_MIN);
            arr_set_u64(child, NGX_NTLM_BT_CONN + NGX_NTLM_BT_MIN, 0);
            arr_set_u64(child, NGX_NTLM_BT_UPS + NGX_NTLM_BT_MIN, 0);

            ngx_ntlm_bt_move(&right, NGX_NTLM_BT_CONN,
                             child, NGX_NTLM_BT_CONN + NGX_NTLM_BT_T, NGX_NTLM_BT_MIN);
            ngx_ntlm_bt_move(&right, NGX_NTLM_BT_UPS,
                             child, NGX_NTLM_BT_UPS + NGX_NTLM_BT_T, NGX_NTLM_BT_MIN);
            ngx_ntlm_bt_move(&right, NGX_NTLM_BT_LINK,
                             child, NGX_NTLM_BT_LINK + NGX_NTLM_BT_T, NGX_NTLM_BT_T);
            arr_set_u64(&right, NGX_NTLM_BT_COUNT, NGX_NTLM_BT_MIN);
        }

        arr_set_u64(child, NGX_NTLM_BT_COUNT, NGX_NTLM_BT_MIN);

        /* the parent: the separator at ci, the new node right of it */
        ngx_ntlm_bt_gap(parent, NGX_NTLM_BT_CONN, ci, pn);
        ngx_ntlm_bt_gap(parent, NGX_NTLM_BT_UPS, ci, pn);
        ngx_ntlm_bt_gap(parent, NGX_NTLM_BT_LINK, ci + 1, pn + 1);
        arr_set_u64(parent, NGX_NTLM_BT_CONN + ci, sc);
        arr_set_u64(parent, NGX_NTLM_BT_UPS + ci, su);
        arr_set_ptr(parent, NGX_NTLM_BT_LINK + ci + 1, block);
        arr_set_u64(parent, NGX_NTLM_BT_COUNT, pn + 1);

        rc = NGX_OK;
    }

    return rc;
}


/*
* Function: ngx_ntlm_bt_merge
*
* Description: Makes one node of the children li and li + 1 of the node parent:
*              the right one's keys follow the left one's - in an inner node
*              with the separator of the two between them -, the parent loses
*              that separator and its link to the right node, and the right
*              node goes back to its zone. The callers merge two nodes that fit
*              one (ngx_ntlm_bt_fill: both hold MIN keys); two that do not are
*              a program error.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       parent     dsc$descriptor_a *  const           IN
*       li         ngx_uint_t          -               IN
*
* Side effects: Changes ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_bt_merge(const struct dsc$descriptor_a *parent, ngx_uint_t li)
{
    ARR_IN(parent);
    void                     *rb;
    uint64_t                  leaf;
    ngx_uint_t                pn, ln, rn;
    struct dsc$descriptor_a   left, right;

    pn = (ngx_uint_t) arr_u64(parent, NGX_NTLM_BT_COUNT);

    PROGRAM_ERROR_IF(li >= pn, "two nodes of the tree of binding records merged that are not side by side");

    rb = arr_ptr(parent, NGX_NTLM_BT_LINK + li + 1);

    ngx_ntlm_bt_node(&left, arr_ptr(parent, NGX_NTLM_BT_LINK + li));
    ngx_ntlm_bt_node(&right, rb);

    ln = (ngx_uint_t) arr_u64(&left, NGX_NTLM_BT_COUNT);
    rn = (ngx_uint_t) arr_u64(&right, NGX_NTLM_BT_COUNT);
    leaf = arr_u64(&left, NGX_NTLM_BT_LEAF);

    /* siblings are of one kind: every leaf is at the same depth */
    PROGRAM_ERROR_IF(leaf != arr_u64(&right, NGX_NTLM_BT_LEAF),
                     "two nodes of the tree of binding records side by side, one a leaf and one not");
    PROGRAM_ERROR_IF(ln + rn + (leaf ? 0u : 1u) > NGX_NTLM_BT_KEYS,
                     "two nodes of the tree of binding records merged that do not fit one");

    if (leaf) {
        /* the entries of the right leaf follow those of the left one; the
         * separator of the two has nothing left to separate */
        ngx_ntlm_bt_move(&left, NGX_NTLM_BT_CONN + ln, &right, NGX_NTLM_BT_CONN, rn);
        ngx_ntlm_bt_move(&left, NGX_NTLM_BT_UPS + ln, &right, NGX_NTLM_BT_UPS, rn);
        ngx_ntlm_bt_move(&left, NGX_NTLM_BT_LINK + ln, &right, NGX_NTLM_BT_LINK, rn);
        arr_set_u64(&left, NGX_NTLM_BT_COUNT, ln + rn);

    } else {
        /* the separator comes down between the keys of the two: it is what
         * stands between the left node's last child and the right node's
         * first */
        arr_set_u64(&left, NGX_NTLM_BT_CONN + ln, arr_u64(parent, NGX_NTLM_BT_CONN + li));
        arr_set_u64(&left, NGX_NTLM_BT_UPS + ln, arr_u64(parent, NGX_NTLM_BT_UPS + li));

        ngx_ntlm_bt_move(&left, NGX_NTLM_BT_CONN + ln + 1, &right, NGX_NTLM_BT_CONN, rn);
        ngx_ntlm_bt_move(&left, NGX_NTLM_BT_UPS + ln + 1, &right, NGX_NTLM_BT_UPS, rn);
        ngx_ntlm_bt_move(&left, NGX_NTLM_BT_LINK + ln + 1, &right, NGX_NTLM_BT_LINK, rn + 1);
        arr_set_u64(&left, NGX_NTLM_BT_COUNT, ln + 1 + rn);
    }

    ngx_ntlm_bt_close(parent, NGX_NTLM_BT_CONN, li, pn);
    ngx_ntlm_bt_close(parent, NGX_NTLM_BT_UPS, li, pn);
    ngx_ntlm_bt_close(parent, NGX_NTLM_BT_LINK, li + 1, pn + 1);
    arr_set_u64(parent, NGX_NTLM_BT_COUNT, pn - 1);

    ngx_ntlm_put(&ngx_ntlm_tree_zone, rb, NGX_NTLM_BT_BYTES);
}


/*
* Function: ngx_ntlm_bt_fill
*
* Description: Gives child ci of the node parent, which holds only MIN keys,
*              one more before a removal enters it: an entry of its left
*              sibling if that one has more than MIN, else one of its right
*              sibling, and if neither has one to spare the child and a sibling
*              become one node (ngx_ntlm_bt_merge). Gives back the index the
*              child has in the parent afterwards: ci, or ci - 1 if it was
*              merged into its left sibling.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       parent     dsc$descriptor_a *  const           IN
*       ci         ngx_uint_t          -               IN
*
* Side effects: Through ngx_ntlm_bt_merge: changes ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_bt_fill(const struct dsc$descriptor_a *parent, ngx_uint_t ci)
{
    ARR_IN(parent);
    uint64_t                  leaf;
    ngx_uint_t                pn, cn, ln, rn, at;
    struct dsc$descriptor_a   child, left, right;

    pn = (ngx_uint_t) arr_u64(parent, NGX_NTLM_BT_COUNT);

    /* an inner node has a key, and so two children at least */
    PROGRAM_ERROR_IF(pn == 0 || ci > pn, "a node of the tree of binding records filled that has no sibling");

    ngx_ntlm_bt_node(&child, arr_ptr(parent, NGX_NTLM_BT_LINK + ci));

    cn = (ngx_uint_t) arr_u64(&child, NGX_NTLM_BT_COUNT);
    leaf = arr_u64(&child, NGX_NTLM_BT_LEAF);
    at = ci;

    /* the siblings there are; one that is not there has nothing to spare */
    ngx_ntlm_bt_node(&left, arr_ptr(parent, NGX_NTLM_BT_LINK + (ci > 0 ? ci - 1 : ci)));
    ngx_ntlm_bt_node(&right, arr_ptr(parent, NGX_NTLM_BT_LINK + (ci < pn ? ci + 1 : ci)));

    ln = ci > 0 ? (ngx_uint_t) arr_u64(&left, NGX_NTLM_BT_COUNT) : 0;
    rn = ci < pn ? (ngx_uint_t) arr_u64(&right, NGX_NTLM_BT_COUNT) : 0;

    if (ln > NGX_NTLM_BT_MIN) {
        ngx_ntlm_bt_gap(&child, NGX_NTLM_BT_CONN, 0, cn);
        ngx_ntlm_bt_gap(&child, NGX_NTLM_BT_UPS, 0, cn);

        if (leaf) {
            /* the left leaf's last entry becomes the first one here, and
             * its key the separator of the two */
            ngx_ntlm_bt_gap(&child, NGX_NTLM_BT_LINK, 0, cn);
            ngx_ntlm_bt_move(&child, NGX_NTLM_BT_CONN, &left, NGX_NTLM_BT_CONN + ln - 1, 1);
            ngx_ntlm_bt_move(&child, NGX_NTLM_BT_UPS, &left, NGX_NTLM_BT_UPS + ln - 1, 1);
            ngx_ntlm_bt_move(&child, NGX_NTLM_BT_LINK, &left, NGX_NTLM_BT_LINK + ln - 1, 1);

            arr_set_u64(parent, NGX_NTLM_BT_CONN + ci - 1, arr_u64(&child, NGX_NTLM_BT_CONN));
            arr_set_u64(parent, NGX_NTLM_BT_UPS + ci - 1, arr_u64(&child, NGX_NTLM_BT_UPS));

        } else {
            /* through the parent: its separator comes down as the first
             * key here, with the left node's last child as the first
             * child; the left node's last key goes up in its place */
            ngx_ntlm_bt_gap(&child, NGX_NTLM_BT_LINK, 0, cn + 1);
            arr_set_u64(&child, NGX_NTLM_BT_CONN, arr_u64(parent, NGX_NTLM_BT_CONN + ci - 1));
            arr_set_u64(&child, NGX_NTLM_BT_UPS, arr_u64(parent, NGX_NTLM_BT_UPS + ci - 1));
            ngx_ntlm_bt_move(&child, NGX_NTLM_BT_LINK, &left, NGX_NTLM_BT_LINK + ln, 1);

            arr_set_u64(parent, NGX_NTLM_BT_CONN + ci - 1, arr_u64(&left, NGX_NTLM_BT_CONN + ln - 1));
            arr_set_u64(parent, NGX_NTLM_BT_UPS + ci - 1, arr_u64(&left, NGX_NTLM_BT_UPS + ln - 1));
            arr_set_u64(&left, NGX_NTLM_BT_CONN + ln - 1, 0);
            arr_set_u64(&left, NGX_NTLM_BT_UPS + ln - 1, 0);
        }

        arr_set_u64(&left, NGX_NTLM_BT_COUNT, ln - 1);
        arr_set_u64(&child, NGX_NTLM_BT_COUNT, cn + 1);

    } else if (rn > NGX_NTLM_BT_MIN) {

        if (leaf) {
            /* the right leaf's first entry becomes the last one here; the
             * separator of the two is the right leaf's new first key */
            arr_set_u64(&child, NGX_NTLM_BT_CONN + cn, arr_u64(&right, NGX_NTLM_BT_CONN));
            arr_set_u64(&child, NGX_NTLM_BT_UPS + cn, arr_u64(&right, NGX_NTLM_BT_UPS));
            arr_set_u64(&child, NGX_NTLM_BT_LINK + cn, arr_u64(&right, NGX_NTLM_BT_LINK));

            ngx_ntlm_bt_close(&right, NGX_NTLM_BT_CONN, 0, rn);
            ngx_ntlm_bt_close(&right, NGX_NTLM_BT_UPS, 0, rn);
            ngx_ntlm_bt_close(&right, NGX_NTLM_BT_LINK, 0, rn);

            arr_set_u64(parent, NGX_NTLM_BT_CONN + ci, arr_u64(&right, NGX_NTLM_BT_CONN));
            arr_set_u64(parent, NGX_NTLM_BT_UPS + ci, arr_u64(&right, NGX_NTLM_BT_UPS));

        } else {
            /* through the parent: its separator comes down as the last key
             * here, with the right node's first child as the last child;
             * the right node's first key goes up in its place */
            arr_set_u64(&child, NGX_NTLM_BT_CONN + cn, arr_u64(parent, NGX_NTLM_BT_CONN + ci));
            arr_set_u64(&child, NGX_NTLM_BT_UPS + cn, arr_u64(parent, NGX_NTLM_BT_UPS + ci));
            arr_set_u64(&child, NGX_NTLM_BT_LINK + cn + 1, arr_u64(&right, NGX_NTLM_BT_LINK));

            arr_set_u64(parent, NGX_NTLM_BT_CONN + ci, arr_u64(&right, NGX_NTLM_BT_CONN));
            arr_set_u64(parent, NGX_NTLM_BT_UPS + ci, arr_u64(&right, NGX_NTLM_BT_UPS));

            ngx_ntlm_bt_close(&right, NGX_NTLM_BT_CONN, 0, rn);
            ngx_ntlm_bt_close(&right, NGX_NTLM_BT_UPS, 0, rn);
            ngx_ntlm_bt_close(&right, NGX_NTLM_BT_LINK, 0, rn + 1);
        }

        arr_set_u64(&right, NGX_NTLM_BT_COUNT, rn - 1);
        arr_set_u64(&child, NGX_NTLM_BT_COUNT, cn + 1);

    } else {
        /* no sibling has an entry to spare: each holds MIN keys, as the
         * child does, and two such nodes fit one. With the left sibling
         * where there is one, and the child is then that node */
        if (ci > 0) {
            at = ci - 1;
        }

        ngx_ntlm_bt_merge(parent, at);
    }

    return at;
}


/*
* Function: ngx_ntlm_bt_find
*
* Description: The binding record kept under the key (conn, ups) in the tree of
*              this worker, or NULL if there is none.
*
* Parameters:
*
*       Parameter  Datatype  const/volatile  Input/Output/Both
*       conn       uint64_t  -               IN
*       ups        uint64_t  -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_ntlm_pin_t *
ngx_ntlm_bt_find(uint64_t conn, uint64_t ups)
{
    void                     *found;
    ngx_uint_t                i;
    struct dsc$descriptor_a   nd;

    found = NULL;

    if (ngx_ntlm_tree_root != NULL) {
        ngx_ntlm_bt_node(&nd, ngx_ntlm_tree_root);

        /* down to the leaf whose range holds the key */
        while (!arr_u64(&nd, NGX_NTLM_BT_LEAF)) {
            i = ngx_ntlm_bt_upper(&nd, conn, ups);
            ngx_ntlm_bt_node(&nd, arr_ptr(&nd, NGX_NTLM_BT_LINK + i));
        }

        /* if the leaf has the key, it is the last one that is not greater */
        i = ngx_ntlm_bt_upper(&nd, conn, ups);

        if (i > 0
            && arr_u64(&nd, NGX_NTLM_BT_CONN + i - 1) == conn
            && arr_u64(&nd, NGX_NTLM_BT_UPS + i - 1) == ups)
        {
            found = arr_ptr(&nd, NGX_NTLM_BT_LINK + i - 1);
        }
    }

    return found;
}


/*
* Function: ngx_ntlm_bt_insert
*
* Description: Puts the binding record pin into the tree of this worker under
*              the key (conn, ups). NGX_OK, or NGX_ERROR without memory for a
*              node - the tree is then as it was, but for nodes that were split
*              on the way and stay split, which is a valid tree. A key the tree
*              already has is a program error: a record is made only after it
*              was looked for and not found.
*
* Parameters:
*
*       Parameter  Datatype          const/volatile  Input/Output/Both
*       conn       uint64_t          -               IN
*       ups        uint64_t          -               IN
*       pin        ngx_ntlm_pin_t *  -               IN/OUT
*
* Side effects: Changes ngx_ntlm_tree_count, ngx_ntlm_tree_root and
*               ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_ntlm_bt_insert(uint64_t conn, uint64_t ups, ngx_ntlm_pin_t *pin)
{
    void                     *block, *top;
    ngx_int_t                 rc;
    ngx_uint_t                i, n;
    struct dsc$descriptor_a   nd, child;

    /* the first record: the root is a leaf */
    if (ngx_ntlm_tree_root == NULL) {
        block = ngx_ntlm_get(&ngx_ntlm_tree_zone, NGX_NTLM_BT_BYTES);
        if (block == NULL) {
            return NGX_ERROR;
        }

        arr_view(&nd, block, sizeof(uint64_t), NGX_NTLM_BT_WORDS);
        arr_set_u64(&nd, NGX_NTLM_BT_LEAF, 1);

        ngx_ntlm_tree_root = block;
    }

    ngx_ntlm_bt_node(&child, ngx_ntlm_tree_root);

    /* A full root is split under a new one. The tree grows by a level
     * here, at its top, and nowhere else - which is what keeps every leaf
     * at the same depth. The new root is an inner node (zeroed by its
     * zone) with the old root as its one child, and gets its first key
     * from the split. */
    if (arr_u64(&child, NGX_NTLM_BT_COUNT) == NGX_NTLM_BT_KEYS) {
        top = ngx_ntlm_get(&ngx_ntlm_tree_zone, NGX_NTLM_BT_BYTES);
        if (top == NULL) {
            return NGX_ERROR;
        }

        arr_view(&nd, top, sizeof(uint64_t), NGX_NTLM_BT_WORDS);
        arr_set_ptr(&nd, NGX_NTLM_BT_LINK, ngx_ntlm_tree_root);

        if (ngx_ntlm_bt_split(&nd, 0, &child) != NGX_OK) {
            ngx_ntlm_put(&ngx_ntlm_tree_zone, top, NGX_NTLM_BT_BYTES);
            return NGX_ERROR;
        }

        ngx_ntlm_tree_root = top;
    }

    rc = NGX_OK;
    ngx_ntlm_bt_node(&nd, ngx_ntlm_tree_root);

    /* down to the leaf whose range holds the key; a full child is split
     * before it is entered, so that the node arrived at has room - for the
     * record in a leaf, for the separator of a split below in an inner
     * node */
    while (rc == NGX_OK && !arr_u64(&nd, NGX_NTLM_BT_LEAF)) {
        i = ngx_ntlm_bt_upper(&nd, conn, ups);
        ngx_ntlm_bt_node(&child, arr_ptr(&nd, NGX_NTLM_BT_LINK + i));

        if (arr_u64(&child, NGX_NTLM_BT_COUNT) == NGX_NTLM_BT_KEYS) {
            rc = ngx_ntlm_bt_split(&nd, i, &child);

            /* the split put a separator at i: the key belongs to the child
             * left of it, or to the new one from it on */
            if (rc == NGX_OK) {
                i = ngx_ntlm_bt_upper(&nd, conn, ups);
            }
        }

        if (rc == NGX_OK) {
            ngx_ntlm_bt_node(&nd, arr_ptr(&nd, NGX_NTLM_BT_LINK + i));
        }
    }

    if (rc == NGX_OK) {
        n = (ngx_uint_t) arr_u64(&nd, NGX_NTLM_BT_COUNT);
        i = ngx_ntlm_bt_upper(&nd, conn, ups);

        PROGRAM_ERROR_IF(n >= NGX_NTLM_BT_KEYS, "a leaf of the tree of binding records arrived at without room");
        PROGRAM_ERROR_IF(i > 0
                         && arr_u64(&nd, NGX_NTLM_BT_CONN + i - 1) == conn
                         && arr_u64(&nd, NGX_NTLM_BT_UPS + i - 1) == ups,
                         "a second binding record for one client connection and upstream block");

        ngx_ntlm_bt_gap(&nd, NGX_NTLM_BT_CONN, i, n);
        ngx_ntlm_bt_gap(&nd, NGX_NTLM_BT_UPS, i, n);
        ngx_ntlm_bt_gap(&nd, NGX_NTLM_BT_LINK, i, n);
        arr_set_u64(&nd, NGX_NTLM_BT_CONN + i, conn);
        arr_set_u64(&nd, NGX_NTLM_BT_UPS + i, ups);
        arr_set_ptr(&nd, NGX_NTLM_BT_LINK + i, pin);
        arr_set_u64(&nd, NGX_NTLM_BT_COUNT, n + 1);

        ngx_ntlm_tree_count++;
    }

    return rc;
}


/*
* Function: ngx_ntlm_bt_delete
*
* Description: Takes the key (conn, ups) out of the tree of this worker and
*              gives back the binding record that was kept under it, or NULL if
*              the tree does not have the key (it is then still put in order on
*              the way down, which changes its shape and nothing else). The
*              record itself is not touched: it is its owner's to give back.
*
* Parameters:
*
*       Parameter  Datatype  const/volatile  Input/Output/Both
*       conn       uint64_t  -               IN
*       ups        uint64_t  -               IN
*
* Side effects: Changes ngx_ntlm_tree_count, ngx_ntlm_tree_root and
*               ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-27  Bruli       Claude       0.5.0: new (the tree of binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_ntlm_pin_t *
ngx_ntlm_bt_delete(uint64_t conn, uint64_t ups)
{
    void                     *block, *below, *found;
    ngx_uint_t                i, n;
    struct dsc$descriptor_a   nd, child;

    found = NULL;
    block = ngx_ntlm_tree_root;

    if (block != NULL) {
        ngx_ntlm_bt_node(&nd, block);

        /* down to the leaf whose range holds the key; a child with only
         * MIN keys is filled before it is entered, so that the node arrived
         * at can lose one - its entry in a leaf, the separator of a merge
         * below in an inner node */
        while (!arr_u64(&nd, NGX_NTLM_BT_LEAF)) {
            i = ngx_ntlm_bt_upper(&nd, conn, ups);
            ngx_ntlm_bt_node(&child, arr_ptr(&nd, NGX_NTLM_BT_LINK + i));

            if (arr_u64(&child, NGX_NTLM_BT_COUNT) == NGX_NTLM_BT_MIN) {
                i = ngx_ntlm_bt_fill(&nd, i);
            }

            below = arr_ptr(&nd, NGX_NTLM_BT_LINK + i);

            /* A merge took the last key of this node: its one child is all
             * it leads to. Only the root can come to that - every other
             * node was filled before it was entered - and the child is the
             * root now. The tree loses a level here, at its top, and
             * nowhere else, which keeps every leaf at the same depth. */
            if (arr_u64(&nd, NGX_NTLM_BT_COUNT) == 0) {
                PROGRAM_ERROR_IF(block != ngx_ntlm_tree_root,
                                 "an inner node of the tree of binding records below the root was left without a key");

                ngx_ntlm_put(&ngx_ntlm_tree_zone, block, NGX_NTLM_BT_BYTES);
                ngx_ntlm_tree_root = below;
            }

            block = below;
            ngx_ntlm_bt_node(&nd, block);
        }

        n = (ngx_uint_t) arr_u64(&nd, NGX_NTLM_BT_COUNT);
        i = ngx_ntlm_bt_upper(&nd, conn, ups);

        if (i > 0
            && arr_u64(&nd, NGX_NTLM_BT_CONN + i - 1) == conn
            && arr_u64(&nd, NGX_NTLM_BT_UPS + i - 1) == ups)
        {
            found = arr_ptr(&nd, NGX_NTLM_BT_LINK + i - 1);

            ngx_ntlm_bt_close(&nd, NGX_NTLM_BT_CONN, i - 1, n);
            ngx_ntlm_bt_close(&nd, NGX_NTLM_BT_UPS, i - 1, n);
            ngx_ntlm_bt_close(&nd, NGX_NTLM_BT_LINK, i - 1, n);
            arr_set_u64(&nd, NGX_NTLM_BT_COUNT, n - 1);

            PROGRAM_ERROR_IF(ngx_ntlm_tree_count == 0, "a record taken out of the tree of binding records that counts none");
            ngx_ntlm_tree_count--;

            /* the last record of the worker: no tree. A leaf that is not
             * the root keeps MIN keys at least (it was filled before it
             * was entered) */
            if (n == 1) {
                PROGRAM_ERROR_IF(block != ngx_ntlm_tree_root || ngx_ntlm_tree_count != 0,
                                 "a leaf of the tree of binding records was emptied while the tree holds records");

                ngx_ntlm_put(&ngx_ntlm_tree_zone, block, NGX_NTLM_BT_BYTES);
                ngx_ntlm_tree_root = NULL;
            }
        }
    }

    return found;
}


/* ------------------------------------------------------------------------ */
/* ntlm: connection binding                                                 */
/* ------------------------------------------------------------------------ */

/* "Authorization: NTLM ..." or "Negotiate ..." (Kerberos or NTLM inside) */
/*
* Function: ngx_ntlm_auth_header
*
* Description: Authentication schemes are case-insensitive (RFC 9110); the
*              space after the scheme keeps "NTLMSSP"-like or longer scheme
*              names from matching. Negotiate (SPNEGO) carries Kerberos or
*              NTLM; IIS binds both to the connection by default
*              (authPersistNonNTLM).
*
* Parameters:
*
*       Parameter  Datatype              const/volatile  Input/Output/Both
*       r          ngx_http_request_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_auth_header(ngx_http_request_t *r)
{
    static const $DESCRIPTOR(k_ntlm, "NTLM ");
    static const $DESCRIPTOR(k_negotiate, "NEGOTIATE ");
    ngx_table_elt_t  *h = r->headers_in.authorization;

    return h != NULL
           && (ngx_ntlm_starts_ci(&h->value, &k_ntlm)
               || ngx_ntlm_starts_ci(&h->value, &k_negotiate));
}


static void ngx_ntlm_pin_cleanup(void *data);


/*
 * Found in the tree of binding records, under the number of the client
 * connection and the number of the upstream block. A connection structure
 * that nginx uses again for another client has another number, so it
 * cannot find a record of its previous owner - and that record is taken
 * out of the tree, and its backend connection closed, when the previous
 * owner's pool is destroyed (ngx_ntlm_pin_cleanup).
 */
/*
* Function: ngx_ntlm_pin_find
*
* Description: the binding record of this client connection for this upstream
*              block
*
* Parameters:
*
*       Parameter  Datatype                         const/volatile  Input/Output/Both
*       r          ngx_http_request_t *             -               IN/OUT
*       conf       ngx_http_upstream_ntlm_conf_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*   2026-12-27  Bruli       Claude       0.5.0: found in the tree of binding records by the connection's number, no longer by a walk through the cleanups of the connection's pool
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_ntlm_pin_t *
ngx_ntlm_pin_find(ngx_http_request_t *r,
    ngx_http_upstream_ntlm_conf_t *conf)
{
    ngx_ntlm_pin_t  *pin;

    pin = ngx_ntlm_bt_find((uint64_t) r->connection->number, (uint64_t) conf->id);

    /* a record is put into the tree under the key it carries itself
     * (ngx_ntlm_pin_create): one that carries another was written over, or
     * the tree's routines are wrong */
    PROGRAM_ERROR_IF(pin != NULL
                     && (pin->number != r->connection->number || pin->id != conf->id
                         || pin->conf != conf),
                     "the tree of binding records handed out the record of another client connection");

    return pin;
}


/*
* Function: ngx_ntlm_pin_create
*
* Description: A binding record for the client connection, from the NTLM$PINS
*              zone, put into the tree of binding records and taken out and
*              freed with the connection's pool; NULL without memory - for the
*              record, for a node of the tree or for nginx's cleanup.
*
* Parameters:
*
*       Parameter  Datatype                         const/volatile  Input/Output/Both
*       r          ngx_http_request_t *             -               IN/OUT
*       conf       ngx_http_upstream_ntlm_conf_t *  -               IN/OUT
*
* Side effects: Changes ngx_ntlm_pin_zone.
*               Through ngx_ntlm_bt_insert: changes ngx_ntlm_tree_count,
*               ngx_ntlm_tree_root and ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*   2026-12-27  Bruli       Claude       0.5.0: the record is put into the tree of binding records under the connection's number and the upstream block's; taken from its zone by ngx_ntlm_get
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_ntlm_pin_t *
ngx_ntlm_pin_create(ngx_http_request_t *r,
    ngx_http_upstream_ntlm_conf_t *conf)
{
    ngx_ntlm_pin_t      *pin;
    ngx_pool_cleanup_t  *cln;

    pin = NULL;

    /* The record must live exactly as long as the client connection: the
     * cleanup of that connection's pool is added first - with a size of 0,
     * nginx allocates its own record and nothing of the module's -, so
     * that no record is ever in the tree without the cleanup that takes it
     * out. nginx skips a cleanup whose handler is still NULL. */
    cln = ngx_pool_cleanup_add(r->connection->pool, 0);

    if (cln != NULL) {
        /* zeroed by its zone: nothing parked, not in use, not closed */
        pin = ngx_ntlm_get(&ngx_ntlm_pin_zone, sizeof(ngx_ntlm_pin_t));
    }

    if (pin != NULL) {
        pin->conf = conf;
        pin->number = r->connection->number;
        pin->id = conf->id;

        if (ngx_ntlm_bt_insert((uint64_t) pin->number, (uint64_t) pin->id, pin) == NGX_OK) {
            cln->handler = ngx_ntlm_pin_cleanup;
            cln->data = pin;

        } else {
            /* no memory for a node of the tree: a record nobody could find
             * is no record. The client gets no binding (a data error) */
            ngx_ntlm_put(&ngx_ntlm_pin_zone, pin, sizeof(ngx_ntlm_pin_t));
            pin = NULL;
        }
    }

    return pin;
}


/*
* Function: ngx_ntlm_peer_hold
*
* Description: A connection is parked: it goes on counting against its backend,
*              as one in use does (it occupies the backend just as much), so
*              neither max_conns nor least_conn can be fooled by idle clients
*              that hold bound connections. Where nginx counts references on
*              peers (see the top), the record also takes one: the peer then
*              outlives its removal from the upstream until ngx_ntlm_unpark
*              gives the reference back. Called while the request still holds
*              its own reference - before the balancer's free -, so the peer
*              cannot have gone meanwhile. Every round-robin based balancer
*              keeps its peer in rrp->current.
*
* Parameters:
*
*       Parameter  Datatype                            const/volatile  Input/Output/Both
*       pin        ngx_ntlm_pin_t *                    -               OUT
*       rrp        ngx_http_upstream_rr_peer_data_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_peer_hold(ngx_ntlm_pin_t *pin,
    ngx_http_upstream_rr_peer_data_t *rrp)
{
    ngx_http_upstream_rr_peer_t  *peer;

    peer = rrp->current;

    if (peer != NULL) {
        ngx_http_upstream_rr_peers_rlock(rrp->peers);
        ngx_http_upstream_rr_peer_lock(rrp->peers, peer);

        peer->conns++;

#if (NGX_NTLM_RR_REFS)
        ngx_http_upstream_rr_peer_ref(rrp->peers, peer);
#endif

        ngx_http_upstream_rr_peer_unlock(rrp->peers, peer);
        ngx_http_upstream_rr_peers_unlock(rrp->peers);

        pin->peer = peer;
        pin->peers = rrp->peers;
    }
}

/*
* Function: ngx_ntlm_unpark
*
* Description: Take the parked connection out of its record, and give back what
*              the record held on the connection's peer while it was parked:
*              the connection count and, where nginx counts them, the reference
*              (ngx_ntlm_peer_hold).
*
* Parameters:
*
*       Parameter  Datatype          const/volatile  Input/Output/Both
*       pin        ngx_ntlm_pin_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       The reference the parked connection held on its peer is given back (re-resolvable servers)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_connection_t *
ngx_ntlm_unpark(ngx_ntlm_pin_t *pin)
{
    ngx_connection_t  *c;

    c = pin->up;
    pin->up = NULL;

    if (pin->peer != NULL) {
        ngx_http_upstream_rr_peers_rlock(pin->peers);
        ngx_http_upstream_rr_peer_lock(pin->peers, pin->peer);

        if (pin->peer->conns) {
            pin->peer->conns--;
        }

#if (NGX_NTLM_RR_REFS)
        /* as nginx's own free does it: NGX_DONE says that the peer had been
         * removed from the upstream meanwhile and this was its last
         * reference - it has been freed, its lock with it */
        if (ngx_http_upstream_rr_peer_unref(pin->peers, pin->peer) == NGX_OK) {
            ngx_http_upstream_rr_peer_unlock(pin->peers, pin->peer);
        }
#else
        ngx_http_upstream_rr_peer_unlock(pin->peers, pin->peer);
#endif

        ngx_http_upstream_rr_peers_unlock(pin->peers);

        pin->peer = NULL;
        pin->peers = NULL;
    }

    return c;
}


/*
* Function: ngx_ntlm_set_client
*
* Description: remember the client address of the request that parks a
*              connection
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       pin        ngx_ntlm_pin_t *    -               OUT
*       c          ngx_connection_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Copied through descriptors: an address longer than the record's field is a program error (coding standards 13, 21)
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_set_client(ngx_ntlm_pin_t *pin, ngx_connection_t *c)
{
    size_t                   len;
    struct dsc64$descriptor  src, dst;

    mem_fill(&pin->client, 0, sizeof(ngx_ntlm_addr_t));

    /* an IP address is kept whole; of anything else (a unix socket) only
     * what fits, and ngx_ntlm_same_client compares only IP addresses */
    len = ngx_min((size_t) c->socklen, sizeof(pin->client.u));

    if (c->sockaddr->sa_family == AF_INET) {
        len = sizeof(struct sockaddr_in);
    }

#if (NGX_HAVE_INET6)
    if (c->sockaddr->sa_family == AF_INET6) {
        len = sizeof(struct sockaddr_in6);
    }
#endif

    (void) dsc64_view(&src, c->sockaddr, len);
    (void) dsc64_view(&dst, &pin->client.u, sizeof(pin->client.u));
    wr_set(&dst, 0, &src);
    pin->client.socklen = (socklen_t) len;
}


/*
* Function: ngx_ntlm_same_client
*
* Description: Same end user as the one the parked connection was authenticated
*              for? Without realip the address of a client connection never
*              changes, so this only matters behind a front proxy: realip sets
*              the connection's address per request, and a different one means
*              another user on the same front connection. A unix-socket client
*              has no address to compare.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       pin        ngx_ntlm_pin_t *    -               IN/OUT
*       c          ngx_connection_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_same_client(ngx_ntlm_pin_t *pin, ngx_connection_t *c)
{
    ngx_uint_t  same, ip;

    ip = c->sockaddr->sa_family == AF_INET;
#if (NGX_HAVE_INET6)
    ip = ip || c->sockaddr->sa_family == AF_INET6;
#endif

    if (pin->client.socklen == 0) {
        same = 1;                             /* nothing remembered yet */

    } else if (c->sockaddr->sa_family != pin->client.u.sa.sa_family) {
        same = 0;

    } else if (ip) {
        same = ngx_cmp_sockaddr(c->sockaddr, c->socklen, &pin->client.u.sa,
                                pin->client.socklen, 0)
               == NGX_OK;

    } else {
        same = 1;                             /* no address to compare */
    }

    return same;
}


/* As ngx_http_upstream_keepalive_close(): on an idle connection the TLS
 * close_notify exchange would only delay the close, so neither is sent nor
 * awaited. NGX_AGAIN: the shutdown continues from the event loop. */
/*
* Function: ngx_ntlm_close
*
* Description: close a backend connection that is not in a request (as
*              keepalive does)
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       c          ngx_connection_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_close(ngx_connection_t *c)
{
    ngx_uint_t  closed = 1;

#if (NGX_HTTP_SSL)

    if (c->ssl) {
        c->ssl->no_wait_shutdown = 1;
        c->ssl->no_send_shutdown = 1;

        if (ngx_ssl_shutdown(c) == NGX_AGAIN) {
            /* the shutdown continues from the event loop, which calls
             * this function again */
            c->ssl->handler = ngx_ntlm_close;
            closed = 0;
        }
    }

#endif

    if (closed) {
        if (c->pool) {
            ngx_destroy_pool(c->pool);
        }

        ngx_close_connection(c);
    }
}


/*
* Function: ngx_ntlm_pin_cleanup
*
* Description: The cleanup of a client connection's pool: the connection
*              closes, and its binding record leaves the tree of binding
*              records and its backend connection goes with it. The record
*              itself goes back to its zone here, or - if a request is still
*              running on the backend connection - when that request gives its
*              peer back (ngx_http_upstream_free_ntlm_peer).
*
* Parameters:
*
*       Parameter  Datatype  const/volatile  Input/Output/Both
*       data       void *    -               IN/OUT
*
* Side effects: Changes ngx_ntlm_pin_zone.
*               Through ngx_ntlm_bt_delete: changes ngx_ntlm_tree_count,
*               ngx_ntlm_tree_root and ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-27  Bruli       Claude       0.5.0: takes the record out of the tree of binding records
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_pin_cleanup(void *data)
{
    ngx_ntlm_pin_t  *pin = data;

    ngx_connection_t  *c;

    pin->closed = 1;

    /* Out of the tree first: from here on nothing can find the record.
     * It is there under the key it carries - it was put there when it was
     * made, and only this cleanup takes it out. */
    PROGRAM_ERROR_IF(ngx_ntlm_bt_delete((uint64_t) pin->number, (uint64_t) pin->id) != pin,
                     "a binding record is not in the tree of binding records under its key");

    if (pin->up != NULL) {
        c = ngx_ntlm_unpark(pin);
        ngx_ntlm_close(c);
    }

    if (!pin->inuse) {
        ngx_ntlm_put(&ngx_ntlm_pin_zone, pin, sizeof(ngx_ntlm_pin_t));
    }
}


/*
 * An idle HTTP/1.1 connection must have nothing to read. EOF means the
 * backend closed it; data means the backend sent something unsolicited (a
 * late response, a 408): either way the connection is out of step and must
 * not carry the next request. MSG_PEEK reads nothing; EAGAIN = alive.
 */
/*
* Function: ngx_ntlm_alive
*
* Description: Is a parked connection still open? Data or EOF on an idle one:
*              no.
*
* Parameters:
*
*       Parameter  Datatype            const/volatile  Input/Output/Both
*       c          ngx_connection_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_alive(ngx_connection_t *c)
{
    char        buf[1];
    ssize_t     n;
    ngx_err_t   err;
    ngx_uint_t  alive = 0;

    if (!(c->close || c->read->eof || c->read->error)) {
        n = recv(c->fd, buf, 1, MSG_PEEK);
        err = ngx_socket_errno;

        alive = n == -1 && err == NGX_EAGAIN;
    }

    return alive;
}


/*
* Function: ngx_ntlm_dummy_handler
*
* Description: nginx may call the write handler of any connection it watches
*
* Parameters:
*
*       Parameter  Datatype       const/volatile  Input/Output/Both
*       ev         ngx_event_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_dummy_handler(ngx_event_t *ev)
{
    /* nothing to write on a parked connection */
}


/* read event on a parked connection: the backend closed it, or shutdown */
/*
* Function: ngx_ntlm_idle_handler
*
* Description: re-armed while the connection is merely readable but alive
*              (spurious wakeup); closed on EOF, data, error or shutdown
*              (c->close)
*
* Parameters:
*
*       Parameter  Datatype       const/volatile  Input/Output/Both
*       ev         ngx_event_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_idle_handler(ngx_event_t *ev)
{
    ngx_connection_t    *c = ev->data;
    ngx_ntlm_pin_t  *pin = c->data;
    ngx_uint_t           keep = 0;

    if (!c->close && !ev->timedout && ngx_ntlm_alive(c)) {
        ev->ready = 0;

        keep = ngx_handle_read_event(c->read, 0) == NGX_OK;
    }

    if (!keep) {
        (void) ngx_ntlm_unpark(pin);      /* c is what it returns */
        ngx_ntlm_close(c);
    }
}


/*
* Function: ngx_http_upstream_init_ntlm
*
* Description: The configuration-time init of ntlm: runs the init of the
*              balancer below and puts its own per-request init in front of it.
*              NGX_OK or NGX_ERROR.
*
* Parameters:
*
*       Parameter  Datatype                        const/volatile  Input/Output/Both
*       cf         ngx_conf_t *                    -               IN/OUT
*       us         ngx_http_upstream_srv_conf_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_http_upstream_init_ntlm(ngx_conf_t *cf, ngx_http_upstream_srv_conf_t *us)
{
    ngx_http_upstream_ntlm_conf_t  *dcf;

    dcf = ngx_ntlm_srv_conf(us->srv_conf,
                           ngx_http_upstream_ntlm_module.ctx_index);

    /*
     * Someone wrapped us (keepalive after ntlm): their connection cache
     * would sit between the client and our binding and hand authenticated
     * backend connections to other users.
     */
    if (us->peer.init_upstream != ngx_http_upstream_init_ntlm) {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "\"ntlm\" cannot be combined with \"keepalive\": "
                           "it keeps backend connections itself, per client "
                           "connection, and never shares them");
        return NGX_ERROR;
    }

    if (dcf->ntlm_original_init(cf, us) != NGX_OK) {
        return NGX_ERROR;
    }

    dcf->ntlm_original_init_peer = us->peer.init;
    us->peer.init = ngx_http_upstream_init_ntlm_peer;

    return NGX_OK;
}


/*
* Function: ngx_http_upstream_init_ntlm_peer
*
* Description: The per-request init of ntlm: its peer data around the balancer
*              below, whose callbacks it wraps. NGX_OK or NGX_ERROR. ntlm finds
*              the peer of a bound connection in round robin's per-request
*              state, which every balancer of nginx itself begins its own data
*              with; a balancer whose data does not (its peer list is not the
*              upstream's) is refused here, before anything is read as round
*              robin's.
*
* Parameters:
*
*       Parameter  Datatype                        const/volatile  Input/Output/Both
*       r          ngx_http_request_t *            -               IN/OUT
*       us         ngx_http_upstream_srv_conf_t *  -               IN/OUT
*
* Side effects: Changes ngx_ntlm_warned_h2 and ngx_ntlm_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       The size of the balancer's tried bitmap is noted for ngx_ntlm_rr_select
*   2026-12-27  Bruli       Claude       0.5.0: the request's state is taken by ngx_ntlm_get and given back by a cleanup that holds nothing in nginx's pool
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_http_upstream_init_ntlm_peer(ngx_http_request_t *r,
    ngx_http_upstream_srv_conf_t *us)
{
    ngx_pool_cleanup_t                *cln;
    ngx_ntlm_peer_data_t              *np;
    ngx_http_upstream_ntlm_conf_t     *dcf;
    ngx_http_upstream_rr_peer_data_t  *rrp;

    dcf = ngx_ntlm_srv_conf(us->srv_conf,
                            ngx_http_upstream_ntlm_module.ctx_index);

    /* The request's state, from its zone, given back with the request's
     * pool. The cleanup is added first - with a size of 0: nginx allocates
     * its own record and nothing of the module's - so that a block is never
     * held without the cleanup that frees it; nginx skips a cleanup whose
     * handler is still NULL. Without memory the request fails, as it does
     * when nginx's own pool has none (the upstream answers 500). */
    cln = ngx_pool_cleanup_add(r->pool, 0);
    if (cln == NULL) {
        return NGX_ERROR;
    }

    np = ngx_ntlm_get(&ngx_ntlm_zone, sizeof(ngx_ntlm_peer_data_t));
    if (np == NULL) {
        return NGX_ERROR;
    }

    cln->handler = ngx_ntlm_peer_cleanup;
    cln->data = np;

    /* the balancer initialises its own state first; we then wrap whatever
     * callbacks it installed and keep its data for forwarding */
    if (dcf->ntlm_original_init_peer(r, us) != NGX_OK) {
        return NGX_ERROR;
    }

    /*
     * Is the balancer's data round robin's? ngx_http_upstream_init_round_
     * robin_peer() has then just set its peer list to the upstream's
     * (us->peer.data), and round robin, hash, ip_hash, least_conn and
     * random all begin their data so. A balancer with data of its
     * own kind fails the comparison - a plausibility check on a pointer
     * this module did not make, not a proof of its type, but it is what
     * stands between such a balancer and its data being read as a peer
     * list.
     */
    rrp = r->upstream->peer.data;

    if (rrp == NULL || us->peer.data == NULL
        || (void *) rrp->peers != us->peer.data)
    {
        ngx_log_error(NGX_LOG_ALERT, r->connection->log, 0,
                      "ntlm: the balancer of this upstream is not built on "
                      "round robin; \"ntlm\" works with round robin, hash, "
                      "ip_hash, least_conn and random");
        return NGX_ERROR;
    }

    np->conf = dcf;
    np->request = r;
    np->data = r->upstream->peer.data;
    np->original_get_peer = r->upstream->peer.get;
    np->original_free_peer = r->upstream->peer.free;
    np->pin = NULL;
    np->attempts = 0;
    np->using_pin = 0;
    np->pin_stale = 0;
    /* round robin's init has just sized the tried bitmap */
    np->tried_words = ngx_ntlm_tried_words(rrp);

    /*
     * Only HTTP/1.x main requests own their client connection. Subrequests
     * share it with their parent; HTTP/2 and HTTP/3 multiplex streams on it.
     */
    np->bindable = (r == r->main && r->http_version < NGX_HTTP_VERSION_20);

    if (!np->bindable && r->http_version >= NGX_HTTP_VERSION_20
        && !ngx_ntlm_warned_h2 && ngx_ntlm_auth_header(r))
    {
        ngx_ntlm_warned_h2 = 1;
        ngx_log_error(NGX_LOG_WARN, r->connection->log, 0,
                      "ntlm: NTLM/Negotiate over HTTP/2 or HTTP/3 cannot be "
                      "bound to a backend connection; serve this site "
                      "with HTTP/1.1 only");
    }

    r->upstream->peer.data = np;
    r->upstream->peer.get = ngx_http_upstream_get_ntlm_peer;
    r->upstream->peer.free = ngx_http_upstream_free_ntlm_peer;

    /* every callback that receives peer.data goes through this structure */
    np->original_notify = r->upstream->peer.notify;
    if (np->original_notify) {
        r->upstream->peer.notify = ngx_http_upstream_ntlm_notify;
    }

#if (NGX_SSL || NGX_COMPAT)
    np->original_set_session = r->upstream->peer.set_session;
    np->original_save_session = r->upstream->peer.save_session;
    r->upstream->peer.set_session = ngx_http_upstream_ntlm_set_session;
    r->upstream->peer.save_session = ngx_http_upstream_ntlm_save_session;
#endif

    return NGX_OK;
}


/*
* Function: ngx_ntlm_use_parked
*
* Description: The first pick of a request on a client connection that has a
*              parked backend connection. NGX_DONE: the parked connection is
*              handed to the request (pc->cached = 1 and NGX_DONE tell the
*              upstream to skip connect()). NGX_OK: the backend closed it while
*              it was parked - the same backend is taken, on a fresh
*              connection, which gets bound after this request. NGX_DECLINED:
*              nothing parked, or the binding cannot be kept (the parked
*              connection is closed then) - the balancer below picks.
*
* Parameters:
*
*       Parameter  Datatype                            const/volatile  Input/Output/Both
*       np         ngx_ntlm_peer_data_t *              -               IN/OUT
*       pc         ngx_peer_connection_t *             -               IN/OUT
*       rrp        ngx_http_upstream_rr_peer_data_t *  -               IN/OUT
*
* Side effects: Changes ngx_ntlm_warned_addr.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_ntlm_use_parked(ngx_ntlm_peer_data_t *np, ngx_peer_connection_t *pc,
    ngx_http_upstream_rr_peer_data_t *rrp)
{
    ngx_int_t            rc;
    ngx_connection_t    *c;
    ngx_ntlm_pin_t  *pin;

    pin = np->pin;
    rc = NGX_DECLINED;

    /* inuse: only one request at a time may use the parked connection;
     * HTTP/1.x is serial per client connection, so this is a safeguard */
    if (pin != NULL && pin->up != NULL && !pin->inuse) {

        /* uncounted first: the request is counted by the selection below,
         * and the owner must not be refused because of its own parking */
        c = ngx_ntlm_unpark(pin);

        if (!ngx_ntlm_same_client(pin, np->request->connection)) {
            /*
             * Another end user on this client connection (see
             * ngx_ntlm_same_client): the parked connection is closed,
             * never handed over, and the record starts afresh.
             */
            if (!ngx_ntlm_warned_addr) {
                ngx_ntlm_warned_addr = 1;
                ngx_log_error(NGX_LOG_WARN, pc->log, 0,
                              "ntlm: the client address changed on one client "
                              "connection (a front proxy that shares its "
                              "connections?); the bound backend connection "
                              "was closed, not reused");
            }

            ngx_ntlm_close(c);
            pin->authed = 0;

        } else if (ngx_ntlm_rr_select(rrp, pc, &pin->addr, 0, np->tried_words)
                   != NGX_OK)
        {
            /*
             * The backend is marked down, failed, full or no longer a
             * server of the upstream: the binding cannot be kept. The
             * balancer picks another one; the client authenticates again
             * there.
             */
            ngx_ntlm_close(c);

        } else if (!ngx_ntlm_alive(c)) {
            ngx_ntlm_close(c);
            rc = NGX_OK;

        } else {
            /* hand the parked connection to the request the way keepalive
             * does: no longer idle, logs of this request (the parked one
             * used the cycle log), no idle timer */
            c->idle = 0;
            c->sent = 0;
            c->data = NULL;
            c->log = pc->log;
            c->read->log = pc->log;
            c->write->log = pc->log;
            c->pool->log = pc->log;

            if (c->read->timer_set) {
                ngx_del_timer(c->read);
            }

            pc->connection = c;
            pc->cached = 1;

            pin->inuse = 1;
            np->using_pin = 1;

            rc = NGX_DONE;
        }
    }

    return rc;
}

/*
* Function: ngx_http_upstream_get_ntlm_peer
*
* Description: Hands a request the backend connection parked for its client
*              connection, if there is one and it is still open; otherwise the
*              balancer below picks one.
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       pc         ngx_peer_connection_t *  -               IN/OUT
*       data       void *                   -               IN/OUT
*
* Side effects: Changes ngx_ntlm_warned_cached.
*               Through ngx_ntlm_use_parked: changes ngx_ntlm_warned_addr.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition (no jump to the balancer: the use of a parked connection is ngx_ntlm_use_parked)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_http_upstream_get_ntlm_peer(ngx_peer_connection_t *pc, void *data)
{
    ngx_ntlm_peer_data_t  *np = data;

    ngx_int_t                          rc;
    ngx_http_upstream_rr_peer_data_t  *rrp;

    rrp = np->data;          /* every round-robin based balancer starts so */

    /* NGX_DECLINED: not decided here - the balancer below picks */
    rc = NGX_DECLINED;

    if (np->attempts++ == 0) {
        if (np->bindable && np->conf->ntlm != NGX_NTLM_OFF) {
            np->pin = ngx_ntlm_pin_find(np->request, np->conf);
            rc = ngx_ntlm_use_parked(np, pc, rrp);
        }

    } else if (np->pin_stale) {
        /*
         * The bound connection broke during the request. The backend is not
         * known to be down, so it gets one more chance, on a fresh connection,
         * before the balancer moves the client.
         */
        np->pin_stale = 0;

        if (np->pin != NULL
            && ngx_ntlm_rr_select(rrp, pc, &np->pin->addr, 1, np->tried_words)
               == NGX_OK)
        {
            rc = NGX_OK;
        }
    }

    if (rc == NGX_DECLINED) {
        rc = np->original_get_peer(pc, np->data);

        if (rc == NGX_DONE && np->conf->ntlm != NGX_NTLM_OFF) {
            /*
             * An inner module ("keepalive" before "ntlm") offers a connection
             * from its cache. It may carry another user's authentication:
             * never use it, connect fresh to the same peer instead.
             */
            if (!ngx_ntlm_warned_cached) {
                ngx_ntlm_warned_cached = 1;
                ngx_log_error(NGX_LOG_ALERT, pc->log, 0,
                              "ntlm: refused a cached upstream connection; "
                              "remove \"keepalive\" from this upstream");
            }

            if (pc->connection) {
                ngx_ntlm_close(pc->connection);
                pc->connection = NULL;
            }

            pc->cached = 0;
            rc = NGX_OK;
        }
    }

    return rc;
}


/*
* Function: ngx_ntlm_parkable
*
* Description: At the end of a request: may its backend connection be parked? 1
*              when the request owns its client connection, the connection is
*              whole, the backend agreed to keep it, the worker is not shutting
*              down, and the backend is reached over TCP.
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       np         ngx_ntlm_peer_data_t *   -               IN/OUT
*       pc         ngx_peer_connection_t *  -               IN/OUT
*       state      ngx_uint_t               -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_uint_t
ngx_ntlm_parkable(ngx_ntlm_peer_data_t *np, ngx_peer_connection_t *pc,
    ngx_uint_t state)
{
    ngx_uint_t            ok;
    ngx_connection_t     *c;
    ngx_ntlm_pin_t   *pin;
    ngx_http_upstream_t  *u;

    u = np->request->upstream;
    pin = np->pin;
    c = pc->connection;

    ok = np->bindable && np->conf->ntlm != NGX_NTLM_OFF
         && !(pin != NULL && pin->closed);

    ok = ok && !(state & NGX_PEER_FAILED)
         && c != NULL
         && !c->read->eof
         && !c->read->error
         && !c->read->timedout
         && !c->write->error
         && !c->write->timedout;

    /* u->keepalive: the upstream module read the whole response and the
     * backend did not ask to close; request_body_sent: otherwise the backend
     * still expects body bytes. Both as in the keepalive module. */
    ok = ok && u->keepalive && u->request_body_sent;

    /* a worker that is shutting down parks nothing new */
    ok = ok && !ngx_terminate && !ngx_exiting;

    /*
     * Only a backend reached over TCP: the record keeps the backend's
     * socket address to find its peer again, and has room for an IPv4 or
     * an IPv6 one. The path of a unix socket does not fit, and an address
     * cut short cannot be compared (ngx_cmp_sockaddr takes the whole
     * path). NTLM and Negotiate backends are reached over TCP.
     */
    ok = ok && pc->sockaddr != NULL
         && (pc->sockaddr->sa_family == AF_INET
#if (NGX_HAVE_INET6)
             || pc->sockaddr->sa_family == AF_INET6
#endif
            )
         && (size_t) pc->socklen <= sizeof(((ngx_ntlm_addr_t *) 0)->u);

    return ok;
}


/*
* Function: ngx_ntlm_park
*
* Description: Park the backend connection of a request in the record of its
*              client connection - if the request belongs to an NTLM or
*              Negotiate handshake (or "ntlm always"), a record exists or can
*              be made, and nothing is parked there yet. The connection is
*              taken away from nginx (pc->connection = NULL) only when it is
*              parked; otherwise nginx closes it, as for any request.
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       np         ngx_ntlm_peer_data_t *   -               IN/OUT
*       pc         ngx_peer_connection_t *  -               IN/OUT
*
* Side effects: Through ngx_ntlm_pin_create: changes ngx_ntlm_pin_zone,
*               ngx_ntlm_tree_count, ngx_ntlm_tree_root and ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_ntlm_park(ngx_ntlm_peer_data_t *np, ngx_peer_connection_t *pc)
{
    ngx_uint_t                                 auth, wanted;
    ngx_connection_t                          *c;
    ngx_ntlm_pin_t                        *pin;
    ngx_http_request_t                        *r;
    struct dsc64$descriptor                    src, dst;

    r = np->request;
    pin = np->pin;
    c = pc->connection;

    auth = ngx_ntlm_auth_header(r);

    /* "authed" was earned by the address the record belongs to */
    if (pin != NULL && !ngx_ntlm_same_client(pin, r->connection)) {
        pin->authed = 0;
    }

    wanted = np->conf->ntlm == NGX_NTLM_ALWAYS || auth
             || (pin != NULL && pin->authed);

    if (wanted && pin == NULL) {
        pin = np->pin = ngx_ntlm_pin_create(r, np->conf);
    }

    /* only one connection per client connection, and only the record's own.
     * Read interest stays registered while parked, so a close by the backend
     * is seen at once (idle handler) and not only at the next use. */
    if (wanted && pin != NULL && pin->up == NULL && !pin->inuse
        && ngx_handle_read_event(c->read, 0) == NGX_OK)
    {
        pin->up = c;
        pin->authed |= auth;
        ngx_ntlm_set_client(pin, r->connection);

        /* the backend's address: ngx_ntlm_parkable has held its length
         * against the field */
        mem_fill(&pin->addr, 0, sizeof(ngx_ntlm_addr_t));
        (void) dsc64_view(&src, pc->sockaddr, (size_t) pc->socklen);
        (void) dsc64_view(&dst, &pin->addr.u, sizeof(pin->addr.u));
        wr_set(&dst, 0, &src);
        pin->addr.socklen = pc->socklen;

        /* count and reference on the peer, while the request still holds
         * its own */
        ngx_ntlm_peer_hold(pin, np->data);

        pc->connection = NULL;

        c->read->delayed = 0;

        if (c->read->timer_set) {
            ngx_del_timer(c->read);
        }

        if (c->write->timer_set) {
            ngx_del_timer(c->write);
        }

        /* parked: the request's log and pool go away with the request, so the
         * connection switches to the cycle log; its data is the record */
        c->write->handler = ngx_ntlm_dummy_handler;
        c->read->handler = ngx_ntlm_idle_handler;

        c->data = pin;
        c->idle = 1;
        c->log = ngx_cycle->log;
        c->read->log = ngx_cycle->log;
        c->write->log = ngx_cycle->log;
        c->pool->log = ngx_cycle->log;

        /* something arrived already: check it now, before the next request
         * (the handler takes the connection out again and closes it) */
        if (c->read->ready) {
            ngx_ntlm_idle_handler(c->read);
        }
    }
}

/*
* Function: ngx_http_upstream_free_ntlm_peer
*
* Description: At the end of a request: parks the backend connection for the
*              client connection when the request belongs to an NTLM or
*              Negotiate handshake (or "ntlm always"), otherwise hands it to
*              the balancer below.
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       pc         ngx_peer_connection_t *  -               IN/OUT
*       data       void *                   -               IN/OUT
*       state      ngx_uint_t               -               IN
*
* Side effects: Changes ngx_ntlm_pin_zone.
*               Through ngx_ntlm_park: changes ngx_ntlm_tree_count,
*               ngx_ntlm_tree_root and ngx_ntlm_tree_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition (ngx_ntlm_parkable, ngx_ntlm_park); the peer is counted and referenced before the balancer's free, which could free it; a unix-socket backend is not parked
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_http_upstream_free_ntlm_peer(ngx_peer_connection_t *pc, void *data,
    ngx_uint_t state)
{
    ngx_ntlm_peer_data_t  *np = data;

    ngx_uint_t           broke = 0;
    ngx_ntlm_pin_t  *pin;

    pin = np->pin;

    if (np->using_pin) {
        np->using_pin = 0;
        pin->inuse = 0;

        if (state & NGX_PEER_FAILED) {
            /*
             * Most likely closed by the backend just before we used it: not
             * a backend failure. nginx closes the connection; a retry goes
             * to the same backend first (pin_stale).
             */
            np->pin_stale = 1;
            state &= ~NGX_PEER_FAILED;
            broke = 1;
        }
    }

    if (!broke && ngx_ntlm_parkable(np, pc, state)) {
        ngx_ntlm_park(np, pc);
    }

    /* the balancer gives back the request's connection count and, where
     * nginx counts them, its reference on the peer; a parked connection
     * has taken its own before (ngx_ntlm_peer_hold) */
    np->original_free_peer(pc, np->data, state);

    pin = np->pin;                            /* ngx_ntlm_park may have made it */

    if (pin != NULL && pin->closed && !pin->inuse) {
        /* the client connection went away while this request ran */
        ngx_ntlm_put(&ngx_ntlm_pin_zone, pin, sizeof(ngx_ntlm_pin_t));
        np->pin = NULL;
    }
}


/*
* Function: ngx_http_upstream_ntlm_notify
*
* Description: Passes a notification on to the balancer below.
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       pc         ngx_peer_connection_t *  -               IN/OUT
*       data       void *                   -               IN/OUT
*       type       ngx_uint_t               -               IN
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_http_upstream_ntlm_notify(ngx_peer_connection_t *pc, void *data,
    ngx_uint_t type)
{
    ngx_ntlm_peer_data_t  *np = data;

    np->original_notify(pc, np->data, type);
}


#if (NGX_SSL || NGX_COMPAT)

/*
* Function: ngx_http_upstream_ntlm_set_session
*
* Description: a balancer without session callbacks simply gets no session
*              reuse
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       pc         ngx_peer_connection_t *  -               IN/OUT
*       data       void *                   -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_http_upstream_ntlm_set_session(ngx_peer_connection_t *pc, void *data)
{
    ngx_ntlm_peer_data_t  *np = data;

    return np->original_set_session != NULL
           ? np->original_set_session(pc, np->data) : NGX_OK;
}


/*
* Function: ngx_http_upstream_ntlm_save_session
*
* Description: Passes the saving of an SSL session on to the balancer below, if
*              it has one.
*
* Parameters:
*
*       Parameter  Datatype                 const/volatile  Input/Output/Both
*       pc         ngx_peer_connection_t *  -               IN/OUT
*       data       void *                   -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*
* Copyright: (C) Bruli, 2026
*
*/
static void
ngx_http_upstream_ntlm_save_session(ngx_peer_connection_t *pc, void *data)
{
    ngx_ntlm_peer_data_t  *np = data;

    if (np->original_save_session) {
        np->original_save_session(pc, np->data);
    }
}

#endif


/* ------------------------------------------------------------------------ */
/* configuration                                                            */
/* ------------------------------------------------------------------------ */

/*
* Function: ngx_http_upstream_ntlm_create_conf
*
* Description: The configuration of the module for one upstream block, every
*              value unset: a block of the zone NTLM$CONF, given back by a
*              cleanup of the configuration's pool. NULL without memory, which
*              nginx answers by refusing the configuration. The zone is made at
*              the first call in a process - the master, or a process that only
*              tests a configuration; a worker inherits the master's as its own
*              copy (a zone is a private mapping: copy-on-write after the
*              fork).
*
* Parameters:
*
*       Parameter  Datatype      const/volatile  Input/Output/Both
*       cf         ngx_conf_t *  -               IN/OUT
*
* Side effects: Changes ngx_ntlm_conf_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-27  Bruli       Claude       0.5.0: from the zone NTLM$CONF, no longer from nginx's pool (coding standard 10)
*
* Copyright: (C) Bruli, 2026
*
*/
static void *
ngx_http_upstream_ntlm_create_conf(ngx_conf_t *cf)
{
    static const $DESCRIPTOR(k_conf, "NTLM$CONF");
    ngx_pool_cleanup_t             *cln;
    ngx_http_upstream_ntlm_conf_t  *conf;

    if (ngx_ntlm_conf_zone == 0) {
        ngx_ntlm_conf_zone = ngx_ntlm_mkzone(cf->log, &k_conf,
                                             sizeof(ngx_http_upstream_ntlm_conf_t));
        if (ngx_ntlm_conf_zone == 0) {
            return NULL;
        }
    }

    /* added first, with a size of 0 (nginx allocates its own record and
     * nothing of the module's): no block is held without the cleanup that
     * frees it, and nginx skips a cleanup whose handler is still NULL */
    cln = ngx_pool_cleanup_add(cf->pool, 0);
    if (cln == NULL) {
        return NULL;
    }

    conf = ngx_ntlm_get(&ngx_ntlm_conf_zone, sizeof(ngx_http_upstream_ntlm_conf_t));
    if (conf == NULL) {
        return NULL;
    }

    cln->handler = ngx_ntlm_conf_cleanup;
    cln->data = conf;

    /*
     * zeroed by its zone:
     *
     *     conf->ntlm = NGX_NTLM_OFF;
     *     conf->id = 0;
     *     conf->ntlm_original_init = NULL;
     *     conf->ntlm_original_init_peer = NULL;
     */

    return conf;
}


/*
* Function: ngx_http_upstream_ntlm
*
* Description: ntlm [auth | always]: wraps the upstream's balancer, like
*              keepalive does, and gives the upstream block its number. A
*              balancer directive (hash, ip_hash, least_conn, random) must come
*              before it; init_module checks that.
*
* Parameters:
*
*       Parameter  Datatype         const/volatile  Input/Output/Both
*       cf         ngx_conf_t *     -               IN/OUT
*       cmd        ngx_command_t *  -               IN/OUT
*       conf       void *           -               IN/OUT
*
* Side effects: Changes ngx_ntlm_upstreams.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Review 0.4.1: its words and the upstream's configuration are reached through array descriptors (coding standard 21)
*   2026-12-27  Bruli       Claude       0.5.0: numbers the upstream block (the second half of the key of its binding records)
*
* Copyright: (C) Bruli, 2026
*
*/
static char *
ngx_http_upstream_ntlm(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    static const $DESCRIPTOR(k_auth, "auth");
    static const $DESCRIPTOR(k_always, "always");
    ngx_http_upstream_ntlm_conf_t  *dcf = conf;

    ngx_str_t                     *word;
    struct dsc$descriptor_a        args;
    ngx_http_upstream_srv_conf_t  *uscf;

    uscf = ngx_ntlm_srv_conf(((ngx_http_conf_ctx_t *) cf->ctx)->srv_conf,
                             ngx_http_upstream_module.ctx_index);

    if (dcf->ntlm != NGX_NTLM_OFF) {
        return "is duplicate";
    }

    /* the directive's words, reached by index through their descriptor:
     * word 0 is "ntlm", word 1 - if there is one - its parameter */
    arr_view(&args, cf->args->elts, sizeof(ngx_str_t), cf->args->nelts);
    word = cf->args->nelts > 1 ? arr_ref(&args, 1, sizeof(ngx_str_t)) : NULL;

    if (word == NULL || ngx_ntlm_is(word, &k_auth)) {
        dcf->ntlm = NGX_NTLM_AUTH;

    } else if (ngx_ntlm_is(word, &k_always)) {
        dcf->ntlm = NGX_NTLM_ALWAYS;

    } else {
        ngx_conf_log_error(NGX_LOG_EMERG, cf, 0,
                           "invalid parameter \"%V\", "
                           "expected \"always\" or \"auth\"", word);
        return NGX_CONF_ERROR;
    }

    /* this block's number among those with "ntlm": with a client
     * connection's number the key of a binding record */
    dcf->id = ++ngx_ntlm_upstreams;

    /* no balancer directive yet: round robin, which nginx would use anyway */
    dcf->ntlm_original_init = uscf->peer.init_upstream
                              ? uscf->peer.init_upstream
                              : ngx_http_upstream_init_round_robin;

    uscf->peer.init_upstream = ngx_http_upstream_init_ntlm;

    return NGX_CONF_OK;
}


/*
* Function: ngx_ntlm_next
*
* Description: Visit every upstream block that uses ntlm: the configuration of
*              the next one from *i on, or NULL when there is none left.
*
* Parameters:
*
*       Parameter  Datatype                         const/volatile  Input/Output/Both
*       cycle      ngx_cycle_t *                    -               IN/OUT
*       i          ngx_uint_t *                     -               IN/OUT
*       uscfout    ngx_http_upstream_srv_conf_t **  -               OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition; nginx's array of upstreams is reached through a descriptor (21)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_http_upstream_ntlm_conf_t *
ngx_ntlm_next(ngx_cycle_t *cycle, ngx_uint_t *i,
    ngx_http_upstream_srv_conf_t **uscfout)
{
    struct dsc$descriptor_a                ups;
    ngx_http_upstream_srv_conf_t          *uscf;
    ngx_http_upstream_main_conf_t         *umcf;
    ngx_http_upstream_ntlm_conf_t   *dcf, *found;

    found = NULL;

    /* NULL when the configuration has no http block at all */
    umcf = ngx_http_cycle_get_module_main_conf(cycle, ngx_http_upstream_module);

    if (umcf != NULL) {
        /* nginx's array of upstream blocks, reached by index through its
         * descriptor */
        arr_view(&ups, umcf->upstreams.elts, sizeof(ngx_http_upstream_srv_conf_t *),
                 umcf->upstreams.nelts);

        /* the search has its "found" in its condition */
        while (found == NULL && *i < umcf->upstreams.nelts) {
            uscf = arr_ptr(&ups, *i);
            (*i)++;

            /* implicit upstreams (proxy_pass http://host) have no srv_conf */
            dcf = uscf->srv_conf != NULL
                  ? ngx_ntlm_srv_conf(uscf->srv_conf,
                                      ngx_http_upstream_ntlm_module.ctx_index)
                  : NULL;

            if (dcf != NULL && dcf->ntlm != NGX_NTLM_OFF) {
                if (uscfout) {
                    *uscfout = uscf;
                }

                found = dcf;
            }
        }
    }

    return found;
}


/*
* Function: ngx_http_upstream_ntlm_init_module
*
* Description: Runs in the master after the configuration is complete: "ntlm"
*              must still be the outermost wrapper of its upstream. A balancer
*              directive after it (hash, ip_hash, ...) replaces it silently;
*              starting without the binding the configuration asks for is
*              refused. So is a module built without SSL in an nginx that has
*              it.
*
* Parameters:
*
*       Parameter  Datatype       const/volatile  Input/Output/Both
*       cycle      ngx_cycle_t *  -               IN/OUT
*
* Side effects: None.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       Brought to the whole of coding standard 17: one way out for the result, loops end by their condition; the names' descriptors are made at the call (19), nginx's module table is reached through a descriptor (21)
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_http_upstream_ntlm_init_module(ngx_cycle_t *cycle)
{
    ngx_uint_t                      i = 0;
    ngx_http_upstream_srv_conf_t   *uscf;
    ngx_http_upstream_ntlm_conf_t  *dcf;

#if !(NGX_HTTP_SSL)
    static const $DESCRIPTOR(k_ssl_module, "ngx_http_ssl_module");
    ngx_uint_t                            m;
    ngx_module_t                         *mod;
    struct dsc$descriptor_a               mods;

    /*
     * --with-compat gives this module the same signature with and without
     * SSL, so nginx loads a module built without SSL into an nginx with SSL.
     * Backend TLS connections parked by "ntlm" would then be closed without
     * TLS shutdown and their SSL objects leaked. Refuse to start instead.
     */
    arr_view(&mods, cycle->modules, sizeof(ngx_module_t *), cycle->modules_n);

    for (m = 0; m < cycle->modules_n; m++) {
        mod = arr_ptr(&mods, m);

        if (mod->name != NULL && ngx_ntlm_z_is(mod->name, &k_ssl_module)) {
            ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                          "ngx_http_upstream_ntlm_module was built "
                          "without SSL, but this nginx has "
                          "ngx_http_ssl_module: rebuild the module with the "
                          "configure arguments of this nginx (nginx -V)");
            return NGX_ERROR;
        }
    }
#endif

    while ((dcf = ngx_ntlm_next(cycle, &i, &uscf)) != NULL) {

        /* every block the walk visits has "ntlm" */
        if (uscf->peer.init_upstream != ngx_http_upstream_init_ntlm) {
            ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                          "\"ntlm\" must follow the load balancing directive "
                          "(hash, ip_hash, least_conn, random) in its "
                          "upstream block");
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}


/*
* Function: ngx_http_upstream_ntlm_init_process
*
* Description: After the fork: sets the report of a segmentation fault and
*              makes the zones of this worker, if an upstream block uses ntlm.
*              NGX_OK, or NGX_ERROR when a zone cannot be made - the worker
*              then does not start.
*
* Parameters:
*
*       Parameter  Datatype       const/volatile  Input/Output/Both
*       cycle      ngx_cycle_t *  -               IN/OUT
*
* Side effects: Changes ngx_ntlm_pin_zone, ngx_ntlm_tree_zone and
*               ngx_ntlm_zone.
*
* Change history:
*
*   Date        Designer    Coder        What was changed
*   2026-12-22  Bruli       Claude       Header added
*   2026-12-22  Bruli       Claude       A worker without its zones does not start (coding standard 10); the report of a segmentation fault is set (15)
*   2026-12-27  Bruli       Claude       0.5.0: the zone of the tree of binding records
*
* Copyright: (C) Bruli, 2026
*
*/
static ngx_int_t
ngx_http_upstream_ntlm_init_process(ngx_cycle_t *cycle)
{
    static const $DESCRIPTOR(k_peers, "NTLM$PEERS");
    static const $DESCRIPTOR(k_pins, "NTLM$PINS");
    static const $DESCRIPTOR(k_tree, "NTLM$TREE");
    ngx_uint_t  i = 0;

    /* nothing to do in a worker whose configuration has no "ntlm" */
    if (ngx_ntlm_next(cycle, &i, NULL) != NULL) {
        /*
         * A segmentation fault of the worker - a write into the guard page
         * behind a zone as much as any other - gets its report with the
         * call stack in the error log (the worker's stderr) and then ends
         * the worker as it would have ended anyway: nothing is caught
         * (coding standard 15; dsc.c, dsc_fault_init). The same report
         * serves VMSRT's own program errors. Set only in a worker that uses
         * the module; a handler another module set for SIGSEGV or SIGBUS
         * before is replaced.
         */
        dsc_fault_init();

        /* After the fork: the zones of requests, binding records and the
         * tree are per worker, and the master keeps no state of a request.
         * A worker without its zones does not start: the module's memory
         * comes from VMSRT zones and from nothing else (coding standard
         * 10), and without NTLM$PINS nothing can be parked and no
         * handshake completes. (Made once in a process: nginx without a
         * master calls this again at every reload.) */
        if (ngx_ntlm_zone == 0) {
            ngx_ntlm_zone = ngx_ntlm_mkzone(cycle->log, &k_peers,
                                            sizeof(ngx_ntlm_peer_data_t));
        }

        if (ngx_ntlm_pin_zone == 0) {
            ngx_ntlm_pin_zone = ngx_ntlm_mkzone(cycle->log, &k_pins,
                                                sizeof(ngx_ntlm_pin_t));
        }

        if (ngx_ntlm_tree_zone == 0) {
            ngx_ntlm_tree_zone = ngx_ntlm_mkzone(cycle->log, &k_tree, NGX_NTLM_BT_BYTES);
        }

        if (ngx_ntlm_zone == 0 || ngx_ntlm_pin_zone == 0 || ngx_ntlm_tree_zone == 0) {
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}

