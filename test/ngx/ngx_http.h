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
 * ngx_http.h -- TEST STAND-IN (see ngx_core.h): the upstream and
 * round-robin declarations the ntlm module uses.
 */
#ifndef NGX_STANDIN_HTTP_H
#define NGX_STANDIN_HTTP_H

#include "ngx_core.h"

typedef struct ngx_http_request_s            ngx_http_request_t;
typedef struct ngx_http_upstream_srv_conf_s  ngx_http_upstream_srv_conf_t;

typedef struct {
    void        **main_conf;
    void        **srv_conf;
    void        **loc_conf;
} ngx_http_conf_ctx_t;

typedef struct {
    ngx_int_t   (*preconfiguration)(ngx_conf_t *cf);
    ngx_int_t   (*postconfiguration)(ngx_conf_t *cf);
    void       *(*create_main_conf)(ngx_conf_t *cf);
    char       *(*init_main_conf)(ngx_conf_t *cf, void *conf);
    void       *(*create_srv_conf)(ngx_conf_t *cf);
    char       *(*merge_srv_conf)(ngx_conf_t *cf, void *prev, void *conf);
    void       *(*create_loc_conf)(ngx_conf_t *cf);
    char       *(*merge_loc_conf)(ngx_conf_t *cf, void *prev, void *conf);
} ngx_http_module_t;

#define NGX_HTTP_MODULE           0x50545448   /* "HTTP" */
#define NGX_HTTP_UPS_CONF         0x10000000
#define NGX_HTTP_SRV_CONF_OFFSET  offsetof(ngx_http_conf_ctx_t, srv_conf)

/*
 * round robin (ngx_http_upstream_round_robin.h)
 *
 * NGX_STANDIN_RESOLVE=1 (with NGX_HTTP_UPSTREAM_ZONE=1) models nginx 1.27.3
 * and later, where the servers of an upstream in a zone can be resolved
 * again while nginx runs: a peer carries a reference count and can be a
 * "zombie" (removed from the list, freed with its last reference), the
 * list carries the number of its configuration, and the header defines
 * ngx_http_upstream_rr_peer_ref and _unref - with the bodies nginx gives
 * them. Without it the header is the older one (1.26, Debian 13), which has
 * none of this.
 */
typedef struct ngx_http_upstream_rr_peer_s   ngx_http_upstream_rr_peer_t;
struct ngx_http_upstream_rr_peer_s {
    struct sockaddr                 *sockaddr;
    socklen_t                        socklen;
    ngx_str_t                        name;
    ngx_uint_t                       conns;
    ngx_uint_t                       max_conns;
    ngx_uint_t                       fails;
    time_t                           checked;
    ngx_uint_t                       max_fails;
    time_t                           fail_timeout;
    ngx_uint_t                       down;
#if (NGX_STANDIN_RESOLVE && NGX_HTTP_UPSTREAM_ZONE)
    unsigned                         zombie:1;
    ngx_uint_t                       refs;
#endif
    ngx_http_upstream_rr_peer_t     *next;
};

typedef struct ngx_http_upstream_rr_peers_s  ngx_http_upstream_rr_peers_t;
struct ngx_http_upstream_rr_peers_s {
    ngx_uint_t                       number;
#if (NGX_STANDIN_RESOLVE && NGX_HTTP_UPSTREAM_ZONE)
    void                            *shpool;      /* set: the list is in a zone */
    ngx_uint_t                      *config;      /* set: the servers can change */
#endif
    ngx_http_upstream_rr_peers_t    *next;        /* the backup servers */
    ngx_http_upstream_rr_peer_t     *peer;
};

typedef struct {
    ngx_uint_t                       config;
    ngx_http_upstream_rr_peers_t    *peers;
    ngx_http_upstream_rr_peer_t     *current;
    uintptr_t                       *tried;
    uintptr_t                        data;
} ngx_http_upstream_rr_peer_data_t;

#define ngx_http_upstream_rr_peers_rlock(peers)
#define ngx_http_upstream_rr_peers_unlock(peers)
#define ngx_http_upstream_rr_peer_lock(peers, peer)
#define ngx_http_upstream_rr_peer_unlock(peers, peer)

#if (NGX_STANDIN_RESOLVE)

#if (NGX_HTTP_UPSTREAM_ZONE)

#define ngx_http_upstream_rr_peer_ref(peers, peer)                            \
    (peer)->refs++;

/* the test's stand-in for the slab: frees a peer that was removed */
void ngx_stub_peer_free(ngx_http_upstream_rr_peers_t *peers,
    ngx_http_upstream_rr_peer_t *peer);

static ngx_inline void
ngx_http_upstream_rr_peer_free_locked(ngx_http_upstream_rr_peers_t *peers,
    ngx_http_upstream_rr_peer_t *peer)
{
    if (peer->refs) {
        peer->zombie = 1;
        return;
    }

    ngx_stub_peer_free(peers, peer);
}

static ngx_inline ngx_int_t
ngx_http_upstream_rr_peer_unref(ngx_http_upstream_rr_peers_t *peers,
    ngx_http_upstream_rr_peer_t *peer)
{
    peer->refs--;

    if (peers->shpool == NULL) {
        return NGX_OK;
    }

    if (peer->refs == 0 && peer->zombie) {
        ngx_http_upstream_rr_peer_free_locked(peers, peer);
        return NGX_DONE;
    }

    return NGX_OK;
}

#else

#define ngx_http_upstream_rr_peer_ref(peers, peer)
#define ngx_http_upstream_rr_peer_unref(peers, peer)  NGX_OK

#endif

#endif

/* upstream (ngx_http_upstream.h) */
typedef ngx_int_t (*ngx_http_upstream_init_pt)(ngx_conf_t *cf,
    ngx_http_upstream_srv_conf_t *us);
typedef ngx_int_t (*ngx_http_upstream_init_peer_pt)(ngx_http_request_t *r,
    ngx_http_upstream_srv_conf_t *us);

typedef struct {
    ngx_http_upstream_init_pt        init_upstream;
    ngx_http_upstream_init_peer_pt   init;
    void                            *data;
} ngx_http_upstream_peer_t;

struct ngx_http_upstream_srv_conf_s {
    ngx_http_upstream_peer_t         peer;
    void                           **srv_conf;
    ngx_uint_t                       flags;
};

#define NGX_HTTP_UPSTREAM_CREATE        0x0001
#define NGX_HTTP_UPSTREAM_WEIGHT        0x0002
#define NGX_HTTP_UPSTREAM_MAX_FAILS     0x0004
#define NGX_HTTP_UPSTREAM_FAIL_TIMEOUT  0x0008
#define NGX_HTTP_UPSTREAM_DOWN          0x0010
#define NGX_HTTP_UPSTREAM_BACKUP        0x0020
#define NGX_HTTP_UPSTREAM_MAX_CONNS     0x0100

typedef struct {
    ngx_array_t                      upstreams;
} ngx_http_upstream_main_conf_t;

typedef struct {
    ngx_peer_connection_t            peer;
    unsigned                         keepalive:1;
    unsigned                         request_body_sent:1;
} ngx_http_upstream_t;

typedef struct {
    ngx_str_t                        key;
    ngx_str_t                        value;
} ngx_table_elt_t;

typedef struct {
    ngx_table_elt_t                 *authorization;
} ngx_http_headers_in_t;

#define NGX_HTTP_VERSION_10          1000
#define NGX_HTTP_VERSION_11          1001
#define NGX_HTTP_VERSION_20          2000

struct ngx_http_request_s {
    ngx_connection_t                *connection;
    ngx_pool_t                      *pool;
    ngx_http_upstream_t             *upstream;
    ngx_http_request_t              *main;
    ngx_uint_t                       http_version;
    ngx_http_headers_in_t            headers_in;
};

extern ngx_module_t  ngx_http_upstream_module;

/* the number of elements of every array of module configurations
 * (ngx_http_core_module.h); the module holds its indices against it and
 * does not use the macros that subscript without a bound */
extern ngx_uint_t  ngx_http_max_module;
#define ngx_http_cycle_get_module_main_conf(cycle, module)                    \
    ngx_stub_upstream_main_conf(cycle)

ngx_http_upstream_main_conf_t *ngx_stub_upstream_main_conf(ngx_cycle_t *c);

ngx_int_t ngx_http_upstream_init_round_robin(ngx_conf_t *cf,
    ngx_http_upstream_srv_conf_t *us);
ngx_int_t ngx_http_upstream_init_round_robin_peer(ngx_http_request_t *r,
    ngx_http_upstream_srv_conf_t *us);
ngx_int_t ngx_http_upstream_get_round_robin_peer(ngx_peer_connection_t *pc,
    void *data);
void ngx_http_upstream_free_round_robin_peer(ngx_peer_connection_t *pc,
    void *data, ngx_uint_t state);

#endif
