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
 * ngx_core.h -- TEST STAND-IN for the nginx headers, for compiling and
 * running ngx_http_upstream_ntlm_module.c without nginx sources.
 *
 * Only what the module uses is declared. Member names and types follow
 * nginx 1.2x; the layout of structures is NOT nginx's (members the module
 * does not touch are left out), so objects built against this header must
 * never be loaded into a real nginx. ngx_config.h and ngx_http.h include
 * this file. The functions are implemented by test/test_ngx.c.
 */
#ifndef NGX_STANDIN_CORE_H
#define NGX_STANDIN_CORE_H

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <signal.h>
#include <strings.h>

#define NGX_HAVE_INET6  1

typedef intptr_t        ngx_int_t;
typedef uintptr_t       ngx_uint_t;
typedef intptr_t        ngx_flag_t;
typedef ngx_uint_t      ngx_msec_t;
/* as nginx on a 64-bit machine (ngx_atomic.h): the type of a connection's
 * number */
typedef uint64_t        ngx_atomic_uint_t;

#define NGX_OK          0
#define NGX_ERROR      -1
#define NGX_AGAIN      -2
#define NGX_BUSY       -3
#define NGX_DONE       -4
#define NGX_DECLINED   -5

#define ngx_inline     inline

typedef int             ngx_err_t;
#define ngx_socket_errno     errno
#define NGX_EAGAIN           EAGAIN

typedef struct {
    size_t      len;
    u_char     *data;
} ngx_str_t;

#define ngx_string(str)     { sizeof(str) - 1, (u_char *) str }
#define ngx_null_string     { 0, NULL }

#define ngx_min(val1, val2)  ((val1 > val2) ? (val2) : (val1))

ngx_int_t ngx_cmp_sockaddr(struct sockaddr *sa1, socklen_t slen1,
    struct sockaddr *sa2, socklen_t slen2, ngx_uint_t cmp_port);

/* time */
extern time_t ngx_stub_time;
#define ngx_time()           ngx_stub_time

/* log */
typedef struct ngx_log_s  ngx_log_t;
struct ngx_log_s {
    int         dummy;
};

#define NGX_LOG_EMERG    1
#define NGX_LOG_ALERT    2
#define NGX_LOG_CRIT     3
#define NGX_LOG_ERR      4
#define NGX_LOG_WARN     5

void ngx_log_error(ngx_uint_t level, ngx_log_t *log, int err,
    const char *fmt, ...);

/* pools */
typedef struct ngx_pool_s          ngx_pool_t;
typedef void (*ngx_pool_cleanup_pt)(void *data);
typedef struct ngx_pool_cleanup_s  ngx_pool_cleanup_t;

struct ngx_pool_cleanup_s {
    ngx_pool_cleanup_pt   handler;
    void                 *data;
    ngx_pool_cleanup_t   *next;
};

struct ngx_pool_s {                  /* nginx: also d, max, current, ... */
    ngx_pool_cleanup_t   *cleanup;
    ngx_log_t            *log;
    void                **chunks;    /* stand-in bookkeeping */
    int                   n;
};

void ngx_destroy_pool(ngx_pool_t *pool);

void *ngx_palloc(ngx_pool_t *pool, size_t size);
void *ngx_pcalloc(ngx_pool_t *pool, size_t size);
ngx_pool_cleanup_t *ngx_pool_cleanup_add(ngx_pool_t *p, size_t size);

/* arrays */
typedef struct {
    void        *elts;
    ngx_uint_t   nelts;
    size_t       size;
    ngx_uint_t   nalloc;
    ngx_pool_t  *pool;
} ngx_array_t;

/* cycle and configuration */
typedef struct ngx_module_s  ngx_module_t;
typedef struct ngx_cycle_s  ngx_cycle_t;
struct ngx_cycle_s {
    ngx_pool_t     *pool;
    ngx_log_t      *log;
    ngx_module_t  **modules;        /* real order differs; stand-in only */
    ngx_uint_t      modules_n;
};

extern volatile ngx_cycle_t  *ngx_cycle;

extern ngx_uint_t            ngx_exiting;
extern sig_atomic_t          ngx_terminate;

typedef struct ngx_conf_s  ngx_conf_t;
struct ngx_conf_s {
    ngx_array_t  *args;
    ngx_cycle_t  *cycle;
    ngx_pool_t   *pool;
    ngx_log_t    *log;
    void         *ctx;
};

typedef struct ngx_command_s  ngx_command_t;
struct ngx_command_s {
    ngx_str_t     name;
    ngx_uint_t    type;
    char       *(*set)(ngx_conf_t *cf, ngx_command_t *cmd, void *conf);
    ngx_uint_t    conf;
    ngx_uint_t    offset;
    void         *post;
};

#define ngx_null_command  { ngx_null_string, 0, NULL, 0, 0, NULL }
#define NGX_CONF_OK          NULL
#define NGX_CONF_ERROR       (void *) -1
#define NGX_CONF_NOARGS      0x00000001
#define NGX_CONF_TAKE1       0x00000002
#define NGX_CONF_1MORE       0x00000800

void ngx_conf_log_error(ngx_uint_t level, ngx_conf_t *cf, int err,
    const char *fmt, ...);

/* modules */
struct ngx_module_s {
    ngx_uint_t            ctx_index;
    ngx_uint_t            index;
    char                 *name;
    ngx_uint_t            spare0;
    ngx_uint_t            spare1;
    ngx_uint_t            version;
    const char           *signature;
    void                 *ctx;
    ngx_command_t        *commands;
    ngx_uint_t            type;
    ngx_int_t           (*init_master)(ngx_log_t *log);
    ngx_int_t           (*init_module)(ngx_cycle_t *cycle);
    ngx_int_t           (*init_process)(ngx_cycle_t *cycle);
    ngx_int_t           (*init_thread)(ngx_cycle_t *cycle);
    void                (*exit_thread)(ngx_cycle_t *cycle);
    void                (*exit_process)(ngx_cycle_t *cycle);
    void                (*exit_master)(ngx_cycle_t *cycle);
    uintptr_t             spare_hook0;
    uintptr_t             spare_hook1;
    uintptr_t             spare_hook2;
    uintptr_t             spare_hook3;
    uintptr_t             spare_hook4;
    uintptr_t             spare_hook5;
    uintptr_t             spare_hook6;
    uintptr_t             spare_hook7;
};

#define NGX_MODULE_UNSET_INDEX  (ngx_uint_t) -1
#define NGX_MODULE_V1          NGX_MODULE_UNSET_INDEX, NGX_MODULE_UNSET_INDEX, \
                               NULL, 0, 0, 1, "standin"
#define NGX_MODULE_V1_PADDING  0, 0, 0, 0, 0, 0, 0, 0

/* events and connections (event/ngx_event.h, core/ngx_connection.h) */
typedef struct ngx_event_s       ngx_event_t;
typedef struct ngx_connection_s  ngx_connection_t;
typedef void (*ngx_event_handler_pt)(ngx_event_t *ev);
typedef void (*ngx_connection_handler_pt)(ngx_connection_t *c);

struct ngx_event_s {
    void                     *data;
    unsigned                  write:1;
    unsigned                  active:1;
    unsigned                  ready:1;
    unsigned                  eof:1;
    unsigned                  error:1;
    unsigned                  timedout:1;
    unsigned                  timer_set:1;
    unsigned                  delayed:1;
    ngx_event_handler_pt      handler;
    ngx_log_t                *log;
};

/*
 * As in nginx: the type name always exists (core/ngx_core.h), the structure
 * and ngx_ssl_shutdown() only with SSL (event/ngx_event_openssl.h), the
 * connection's ssl field with SSL or --with-compat.
 */
typedef struct ngx_ssl_connection_s  ngx_ssl_connection_t;

#if (NGX_SSL)
struct ngx_ssl_connection_s {
    ngx_connection_handler_pt handler;
    unsigned                  no_wait_shutdown:1;
    unsigned                  no_send_shutdown:1;
};

ngx_int_t ngx_ssl_shutdown(ngx_connection_t *c);
#endif

struct ngx_connection_s {
    void                     *data;
    ngx_event_t              *read;
    ngx_event_t              *write;
    int                       fd;
    ngx_log_t                *log;
    ngx_pool_t               *pool;
    struct sockaddr          *sockaddr;
    socklen_t                 socklen;
    off_t                     sent;
    /* the number nginx gives every connection it accepts, counted up for
     * the whole instance and never given twice (ngx_connection_counter) */
    ngx_atomic_uint_t         number;
    ngx_uint_t                requests;
#if (NGX_SSL || NGX_COMPAT)
    ngx_ssl_connection_t     *ssl;
#endif
    unsigned                  idle:1;
    unsigned                  close:1;
};

void ngx_close_connection(ngx_connection_t *c);
ngx_int_t ngx_handle_read_event(ngx_event_t *rev, ngx_uint_t flags);
#define ngx_del_timer(ev)    ((ev)->timer_set = 0)

/* peer connection (event/ngx_event_connect.h) */
#define NGX_PEER_KEEPALIVE   1
#define NGX_PEER_NEXT        2
#define NGX_PEER_FAILED      4

typedef struct ngx_peer_connection_s  ngx_peer_connection_t;
typedef ngx_int_t (*ngx_event_get_peer_pt)(ngx_peer_connection_t *pc,
    void *data);
typedef void (*ngx_event_free_peer_pt)(ngx_peer_connection_t *pc, void *data,
    ngx_uint_t state);
typedef void (*ngx_event_notify_peer_pt)(ngx_peer_connection_t *pc,
    void *data, ngx_uint_t type);
typedef ngx_int_t (*ngx_event_set_peer_session_pt)(ngx_peer_connection_t *pc,
    void *data);
typedef void (*ngx_event_save_peer_session_pt)(ngx_peer_connection_t *pc,
    void *data);

struct ngx_peer_connection_s {
    ngx_connection_t         *connection;
    struct sockaddr          *sockaddr;
    socklen_t                 socklen;
    ngx_str_t                *name;
    ngx_uint_t                tries;
    ngx_event_get_peer_pt     get;
    ngx_event_free_peer_pt    free;
    ngx_event_notify_peer_pt  notify;
    void                     *data;
#if (NGX_SSL || NGX_COMPAT)
    ngx_event_set_peer_session_pt   set_session;
    ngx_event_save_peer_session_pt  save_session;
#endif
    ngx_log_t                *log;
    unsigned                  cached:1;
};

#endif
