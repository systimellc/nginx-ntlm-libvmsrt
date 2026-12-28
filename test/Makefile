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

# The tests of the nginx module and of the two scripts.
#
#   make test        the module, compiled against stand-in headers of nginx
#                    (test/ngx) and driven through configuration, workers
#                    and requests without an nginx
#   make test-tools  the scripts, against stand-ins for everything that
#                    would change the machine

CC      ?= gcc
VMSRT   ?= ../vmsrt
COMMON  ?= ../common
VMSRT_LIB = $(VMSRT)/libvmsrt.a
LIBS     = $(VMSRT_LIB) -lpthread

$(VMSRT_LIB):
	$(MAKE) -C $(VMSRT)

# The module is compiled with nginx's own warning flags, and with
# -fno-builtin as nginx/config builds it: the compiler must not turn byte
# loops back into memcpy, memset or strlen calls (coding standard 11).
NGX_CFLAGS = -std=gnu11 -O1 -g -W -Wall -Wpointer-arith -Wno-unused-parameter -Werror -fno-builtin \
             -Ingx -I$(VMSRT)/include -I$(COMMON)

NGX_DEPS = test_ngx.c ../nginx/ngx_http_upstream_ntlm_module.c ngx/ngx_config.h ngx/ngx_core.h ngx/ngx_http.h \
           $(COMMON)/dsc.c $(COMMON)/dsc.h $(COMMON)/dscacc.h $(wildcard $(VMSRT)/include/*.h) $(VMSRT_LIB)
NGX_SRCS = test_ngx.c $(COMMON)/dsc.c

# Four builds, as nginx can be configured: without SSL; with SSL and
# --with-compat (Debian); --with-compat only (the ssl field exists, TLS does
# not); and with SSL, --with-compat and the round robin of nginx 1.27.3 and
# later, whose servers can be resolved again while nginx runs (Ubuntu 26.04):
# peers carry reference counts, their list the number of its configuration.
#
# And two more of the Debian build with a small minimum degree of the tree
# of binding records (2 and 3: the smallest there is, and the smallest with
# an odd number of keys on each side of a split): a few hundred records
# then make a tree of five and more levels, where every split, loan and
# merge of leaves and of inner nodes happens thousands of times. With the
# degree the module is built with (16) the same test makes three levels.
t_ngx: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -o $@ $(NGX_SRCS) $(LIBS)
t_ngx_ssl: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -DNGX_SSL=1 -DNGX_HTTP_SSL=1 -DNGX_COMPAT=1 -o $@ $(NGX_SRCS) $(LIBS)
t_ngx_compat: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -DNGX_COMPAT=1 -o $@ $(NGX_SRCS) $(LIBS)
t_ngx_resolve: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -DNGX_SSL=1 -DNGX_HTTP_SSL=1 -DNGX_COMPAT=1 -DNGX_HTTP_UPSTREAM_ZONE=1 \
	    -DNGX_STANDIN_RESOLVE=1 -o $@ $(NGX_SRCS) $(LIBS)
t_ngx_deep2: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -DNGX_SSL=1 -DNGX_HTTP_SSL=1 -DNGX_COMPAT=1 -DNGX_NTLM_BT_T=2 -o $@ $(NGX_SRCS) $(LIBS)
t_ngx_deep3: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -DNGX_SSL=1 -DNGX_HTTP_SSL=1 -DNGX_COMPAT=1 -DNGX_NTLM_BT_T=3 -o $@ $(NGX_SRCS) $(LIBS)
# The Debian build once more with the sanitizers: what the tests reach
# through the accessors is also watched by a second pair of eyes. The
# zones keep their memory until the process ends, which is no leak.
t_ngx_asan: $(NGX_DEPS)
	$(CC) $(NGX_CFLAGS) -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer \
	    -DNGX_SSL=1 -DNGX_HTTP_SSL=1 -DNGX_COMPAT=1 -DNGX_NTLM_BT_T=3 -o $@ $(NGX_SRCS) \
	    $(VMSRT)/src/movc.c $(VMSRT)/src/ots.c $(VMSRT)/src/vm_zone.c $(VMSRT)/src/fatal.c \
	    $(VMSRT)/src/descrip.c $(VMSRT)/src/str.c -I$(VMSRT)/src -lpthread

NGX_TESTS = t_ngx t_ngx_ssl t_ngx_compat t_ngx_resolve t_ngx_deep2 t_ngx_deep3

test: $(NGX_TESTS) t_ngx_asan
	for t in $(NGX_TESTS); do ./$$t || exit 1; done
	ASAN_OPTIONS=detect_leaks=0 ./t_ngx_asan

test-tools:
	bash ./test_tools.sh

clean:
	rm -f $(NGX_TESTS) t_ngx_asan

.PHONY: test test-tools clean
