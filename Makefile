# Copyright (C) Bruli, 2026
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# nginx-ntlm-libvmsrt: the checks and tests of the whole tree.
#
#   make check     the coding standards (CODING-STANDARDS.md): function
#                  headers, descriptors, jumps, buffer access, the calls
#                  into the C library of every source, what VMSRT and the
#                  linked module take from outside themselves
#   make test      the tests: VMSRT (zones, descriptors, STR$), the nginx
#                  module in every build nginx has, the scripts
#   make all-checks  check and test
#
# To build the module for an nginx, and a package of it:
# tools/build-nginx-module.sh (INSTALL.md).

PY       = python3 -I
CFG      = --config standards.json
B        = build/check
LIBC_SO := $(shell $(CC) -print-file-name=libc.so.6)

.PHONY: all-checks check test check-headers check-dsc check-jumps check-buffers \
        check-calls check-syms check-linked clean

all-checks: check test

check: check-headers check-dsc check-jumps check-buffers check-calls check-syms check-linked

check-headers:
	$(PY) standards/tools/fnheader.py $(CFG) --check

check-dsc:
	$(PY) standards/test/check_dsc.py $(CFG)

check-jumps:
	$(PY) standards/test/check_jumps.py $(CFG)

# Coding standard 21: no subscript and no pointer arithmetic in the nginx
# module - clang's -Wunsafe-buffer-usage finds none outside the accessors
# of common/dscacc.h. Needs clang 16 or later, and fails without it: a
# check that was skipped has checked nothing.
check-buffers:
	$(PY) standards/test/check_buffers.py $(CFG)

# Every object of the nginx module, of the base library's dsc.c and of
# VMSRT, with gcc and clang (where installed), optimised and not: nothing
# of the C library but the system calls on the list of the source's owner -
# nginx/calls.txt, common/calls.txt, vmsrt/calls.txt - and what the
# toolchain adds (vmsrt/toolchain.txt). Each source against its own list:
# the module has no reason for a call only VMSRT has one for. -O0 matters:
# there htons and the like are calls, not inlined code.
#
# The verdict of check_calls.py goes through a file so that it can be
# printed with the compiler and the level in front of each line - and it is
# printed whatever it says, for all four compilations, before the target
# fails: a recipe that stopped at the first failing compilation would
# leave the verdict in the file, "Error 1" and no reason.
#
# VMSRT's objects are in this check like every other source: the library
# the rule is about is held to it as well.
CHK_INC    = -Ivmsrt/include -Icommon -Itest/ngx
CHK_MODULE = nginx/ngx_http_upstream_ntlm_module.c
CHK_DSC    = common/dsc.c
CHK_VMSRT  = $(wildcard vmsrt/src/*.c)
CHK_SRCS   = $(CHK_DSC) $(CHK_MODULE)
TOOLCHAIN  = --extra vmsrt/toolchain.txt
check-calls:
	@mkdir -p $(B)
	@nm -D --defined-only $(LIBC_SO) | awk '{print $$3}' | sed 's/@.*//' | sort -u > $(B)/libc.names
	@set -e; bad=; for cc in gcc clang; do \
	    command -v $$cc >/dev/null 2>&1 || { echo "check-calls: $$cc not installed, skipped"; continue; }; \
	    for opt in -O2 -O0; do \
	        d=$(B)/$$cc$$opt; rm -rf $$d; mkdir -p $$d/module $$d/dsc $$d/vmsrt; \
	        $$cc -std=gnu11 $$opt -fno-builtin -D_FORTIFY_SOURCE=2 $(CHK_INC) -c $(CHK_MODULE) -o $$d/module/module.o; \
	        $$cc -std=gnu11 $$opt -fno-builtin -D_FORTIFY_SOURCE=2 $(CHK_INC) -c $(CHK_DSC) -o $$d/dsc/dsc.o; \
	        for s in $(CHK_VMSRT); do \
	            $$cc -std=gnu11 $$opt -fno-builtin -D_FORTIFY_SOURCE=2 -pthread -Ivmsrt/include -Ivmsrt/src -c $$s -o $$d/vmsrt/$$(basename $$s .c).o; \
	        done; \
	        for part in module:nginx/calls.txt dsc:common/calls.txt vmsrt:vmsrt/calls.txt; do \
	            rc=0; $(PY) standards/test/check_calls.py --names $(B)/libc.names \
	                --extra $${part#*:} $(TOOLCHAIN) $$d/$${part%%:*}/*.o > $$d/calls.txt || rc=$$?; \
	            sed "s|^|check-calls: $$cc $$opt: $${part%%:*}: |" $$d/calls.txt; \
	            [ $$rc -eq 0 ] || bad="$$bad $$cc$$opt:$${part%%:*}"; \
	        done; \
	    done; \
	done; \
	[ -z "$$bad" ] || { echo "check-calls: failed for:$$bad"; exit 1; }

# The module as a whole: the nginx module, dsc.c and VMSRT linked into one
# shared object, as nginx loads it - here against the stand-in headers of
# test/ngx, with the hardening flags a distribution builds with, at both
# levels of _FORTIFY_SOURCE. Every name that shared object takes from
# outside itself has to be nginx's own (ngx_...) or stand on one of the
# four lists with its reason: the C library's, the compiler's run time's
# and the loader's alike. This is the check a source nobody looked at
# cannot slip past, because it looks at what was linked. The build of the
# real module makes the same check on the real file
# (tools/build-nginx-module.sh).
LISTS_ALL = --extra nginx/calls.txt --extra common/calls.txt --extra vmsrt/calls.txt $(TOOLCHAIN)
check-linked:
	@set -e; bad=; for cc in gcc clang; do \
	    command -v $$cc >/dev/null 2>&1 || { echo "check-linked: $$cc not installed, skipped"; continue; }; \
	    for f in 2 3; do \
	        d=$(B)/linked-$$cc-f$$f; rm -rf $$d; mkdir -p $$d; \
	        for s in $(CHK_SRCS); do \
	            $$cc -std=gnu11 -O2 -fPIC -pthread -fno-builtin -fstack-protector-strong -D_FORTIFY_SOURCE=$$f $(CHK_INC) -c $$s -o $$d/$$(basename $$s .c).o; \
	        done; \
	        for s in $(CHK_VMSRT); do \
	            nb=; [ $$(basename $$s) != movc.c ] || nb=-fno-builtin; \
	            $$cc -std=gnu11 -O2 -fPIC -pthread $$nb -fstack-protector-strong -D_FORTIFY_SOURCE=$$f -Ivmsrt/include -Ivmsrt/src -c $$s -o $$d/vmsrt_$$(basename $$s .c).o; \
	        done; \
	        $$cc -shared -pthread -o $$d/module.so $$d/*.o; \
	        rc=0; $(PY) standards/test/check_calls.py --linked --ours ngx_ $(LISTS_ALL) $$d/module.so > $$d/linked.txt || rc=$$?; \
	        sed "s|^|check-linked: $$cc _FORTIFY_SOURCE=$$f: |" $$d/linked.txt; \
	        [ $$rc -eq 0 ] || bad="$$bad $$cc-f$$f"; \
	    done; \
	done; \
	[ -z "$$bad" ] || { echo "check-linked: failed for:$$bad"; exit 1; }

check-syms:
	$(MAKE) -C vmsrt check-syms

# VMSRT's own tests (zones, descriptors, STR$, the block moves; with and
# without sanitizers), the nginx module against stand-in headers of nginx
# in every build nginx has, and the scripts against stand-ins for
# everything that would change the machine. tools/build-nginx-module.sh
# runs the first two before it builds a package.
test:
	$(MAKE) -C vmsrt test
	$(MAKE) -C test test
	$(MAKE) -C test test-tools

clean:
	rm -rf build
	$(MAKE) -C vmsrt clean
	$(MAKE) -C test clean
