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

# VMSRT - OpenVMS runtime for Linux: secure memory and string handling
# (zones of LIB$ virtual memory, descriptors, STR$, OTS$, the block moves
# LIB$MOVC3/MOVC5).

CC      ?= gcc
CFLAGS  ?= -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter
# override: the archive goes into an nginx module even when CFLAGS is given
# on the command line (make CFLAGS="$(dpkg-buildflags ...)").
# -pthread: the list of zones and each zone are guarded by a mutex
# (vrt_plat.h), so that a program with threads can use them
override CFLAGS += -fPIC -pthread
CPPFLAGS = -Iinclude -Isrc

SRCS = src/movc.c src/ots.c src/vm_zone.c src/fatal.c src/descrip.c src/str.c
OBJS = $(SRCS:.c=.o)

all: libvmsrt.a

libvmsrt.a: $(OBJS)
	ar rcs $@ $^

src/%.o: src/%.c src/vrt_int.h src/vrt_plat.h include/*.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<

# movc.c holds the routines that replace memmove/memset: the compiler must
# not turn their byte loops back into calls of exactly those functions
NOBUILTIN = -fno-builtin $(shell $(CC) -Werror -fno-tree-loop-distribute-patterns -E -x c - </dev/null >/dev/null 2>&1 && echo -fno-tree-loop-distribute-patterns)
src/movc.o: src/movc.c src/vrt_int.h src/vrt_plat.h include/*.h
	$(CC) $(CFLAGS) $(NOBUILTIN) $(CPPFLAGS) -c -o $@ $<

# What VMSRT takes from outside itself: the operating system's interfaces
# in calls.txt, what the compiler and the linker add (toolchain.txt), and
# nothing else. Every copy goes through LIB$MOVC5 or LIB$MOVC5_64 (movc.c),
# every allocation through a zone, every line VMSRT writes is put together
# by its own routines (fatal.c) - so no memory, string, formatting or
# parsing routine of the C library is called, and none is on the list.
#
# The check takes every undefined name of the library's objects that is
# not defined by one of them, and fails for each that no list names: a
# list of what is allowed. (A list of forbidden names would catch only
# what somebody thought of.)
# The objects are built into test/syms/ with the same flags as the
# library, so the check does not touch the real objects.
SYMS_OBJS = $(SRCS:src/%.c=test/syms/%.o)
SYMS_LISTS = calls.txt toolchain.txt
test/syms/%.o: src/%.c src/vrt_int.h src/vrt_plat.h include/*.h
	@mkdir -p test/syms
	$(CC) $(CFLAGS) $(CPPFLAGS) -c -o $@ $<
test/syms/movc.o: src/movc.c src/vrt_int.h src/vrt_plat.h include/*.h
	@mkdir -p test/syms
	$(CC) $(CFLAGS) $(NOBUILTIN) $(CPPFLAGS) -c -o $@ $<

check-syms: $(SYMS_OBJS) $(SYMS_LISTS)
	@noreason=$$(sed 's/#.*//' $(SYMS_LISTS) | awk 'NF == 1 { print $$1 }'); \
	if [ -n "$$noreason" ]; then echo "check-syms: listed without a reason:" $$noreason; exit 1; fi
	@sed 's/#.*//' $(SYMS_LISTS) | awk 'NF >= 2 { print $$1 }' | sort -u > test/syms/allowed
	@nm --defined-only $(SYMS_OBJS) | awk 'NF == 3 { print $$3 }' | sort -u > test/syms/own
	@nm -u $(SYMS_OBJS) | awk 'NF == 2 { sub(/@.*/, "", $$2); print $$2 }' | sort -u > test/syms/undefined
	@[ -s test/syms/allowed ] && [ -s test/syms/own ] && [ -s test/syms/undefined ] \
	    || { echo "check-syms: a list is empty - the check would pass for the wrong reason"; exit 1; }
	@comm -23 test/syms/undefined test/syms/own > test/syms/outside
	@bad=$$(comm -23 test/syms/outside test/syms/allowed); \
	if [ -n "$$bad" ]; then \
	    echo "check-syms: VMSRT takes from outside itself what no list names (calls.txt, toolchain.txt):"; \
	    echo "$$bad" | sed 's/^/    /'; exit 1; \
	fi; \
	echo "check-syms: $$(wc -l < test/syms/outside) names from outside VMSRT, each on the list with its reason; no other"

# ---- tests, with sanitizers ------------------------------------------------
# -fno-sanitize-recover: what the undefined-behaviour sanitizer finds ends
# the test with a failure, as an address error always did. Without it a
# finding is a line among a thousand lines of output and the test passes -
# which is how a word read through a pointer to an odd address (str.c,
# class VS) went unseen: the result was right on x86-64, and nothing failed.
SANITIZE  = -fsanitize=address,undefined -fno-sanitize-recover=undefined
TESTFLAGS = -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -pthread \
            $(SANITIZE) -fno-omit-frame-pointer
TESTDEPS  = $(SRCS) src/vrt_int.h src/vrt_plat.h include/*.h

# zones, array descriptors, STR$: what a zone refuses, damaged blocks and
# links, descriptors STR$ does not read
test/vrt_test: test/vrt_test.c $(TESTDEPS)
	$(CC) $(TESTFLAGS) -Iinclude -Isrc -o $@ test/vrt_test.c $(SRCS)

test/vrt_test_plain: test/vrt_test.c $(TESTDEPS)
	$(CC) -std=gnu11 -O2 -g -Wall -pthread -Iinclude -Isrc -o $@ test/vrt_test.c $(SRCS)

# The same program without optimisation and without a sanitizer. What a test
# calls "no fault" must not rest on a read the optimiser happened to leave
# out: LIB$VERIFY_VM_ZONE read through a link it had just refused, the two
# builds above passed (gcc 13), and this one faults at that read.
test/vrt_test_O0: test/vrt_test.c $(TESTDEPS)
	$(CC) -std=gnu11 -O0 -g -Wall -pthread -Iinclude -Isrc -o $@ test/vrt_test.c $(SRCS)

# the block moves, zones under threads, the guard pages, the report of
# every kind of program error
test/vrt_mem_test: test/vrt_mem_test.c $(TESTDEPS)
	$(CC) $(TESTFLAGS) -Iinclude -Isrc -o $@ test/vrt_mem_test.c $(SRCS)

# The same test without a sanitizer. With one, movc.c is compiled to its C
# loops alone (the sanitizer has to see every access to memory); without
# one, on x86-64, long blocks are moved and filled by the processor's
# block instructions, REP MOVSB and REP STOSB - which is what the library
# runs, so it is what has to be tested. _lib links libvmsrt.a, the objects
# exactly as the nginx module gets them; _O0 compiles everything
# unoptimised, where the compiler loads the registers of the two
# instructions from memory and movc.c's routines are not built into each
# other.
test/vrt_mem_test_lib: test/vrt_mem_test.c libvmsrt.a src/vrt_int.h src/vrt_plat.h include/*.h
	$(CC) -std=gnu11 -O2 -g -Wall -Wextra -Wno-unused-parameter -pthread -Iinclude -Isrc -o $@ \
	    test/vrt_mem_test.c libvmsrt.a
test/vrt_mem_test_O0: test/vrt_mem_test.c $(TESTDEPS)
	$(CC) -std=gnu11 -O0 -g -Wall -Wextra -Wno-unused-parameter $(NOBUILTIN) -pthread -Iinclude -Isrc -o $@ \
	    test/vrt_mem_test.c $(SRCS)

# OTS$MOVE3/MOVE5, STR$ANALYZE_SDESC_64, and that STR$ reads a 32-bit
# descriptor as one whatever its padding holds. Built twice, unoptimised and
# optimised: what a compiler leaves in a descriptor's padding differs
# between the two, and the test must pass with either.
test/ots_sdesc64_test_O0: test/ots_sdesc64_test.c $(TESTDEPS)
	$(CC) -std=gnu11 -O0 -g -Wall $(SANITIZE) -fno-builtin -pthread -Iinclude -Isrc -o $@ \
	    test/ots_sdesc64_test.c $(SRCS)
test/ots_sdesc64_test_O2: test/ots_sdesc64_test.c $(TESTDEPS)
	$(CC) -std=gnu11 -O2 -g -Wall $(SANITIZE) -fno-builtin -pthread -Iinclude -Isrc -o $@ \
	    test/ots_sdesc64_test.c $(SRCS)

# The entries of a zone's lists, damaged the way a write past the end of the
# block in front damages them - links, sizes, footers, free blocks somebody
# built, a list made a ring or cut short - and array descriptors of up to
# 255 dimensions. With the sanitizers, and without them at -O0 for the
# reason given at vrt_test_O0: a link read from an entry that has just been
# refused shows only where the compiler does not leave the read out.
test/vrt_lists_test: test/vrt_lists_test.c $(TESTDEPS)
	$(CC) $(TESTFLAGS) -Iinclude -Isrc -o $@ test/vrt_lists_test.c $(SRCS)
test/vrt_lists_test_O0: test/vrt_lists_test.c $(TESTDEPS)
	$(CC) -std=gnu11 -O0 -g -Wall -Wextra -Wno-unused-parameter -pthread -Iinclude -Isrc -o $@ \
	    test/vrt_lists_test.c $(SRCS)

# The zones keep their memory until the process ends, which the sanitizer
# must not report as a leak (detect_leaks=0).
TESTS_SAN   = test/vrt_test test/vrt_lists_test test/vrt_mem_test test/ots_sdesc64_test_O0 test/ots_sdesc64_test_O2
TESTS_PLAIN = test/vrt_test_plain test/vrt_test_O0 test/vrt_lists_test_O0 test/vrt_mem_test_lib test/vrt_mem_test_O0
test: $(TESTS_SAN) $(TESTS_PLAIN) check-syms
	for t in $(TESTS_PLAIN); do ./$$t || exit 1; done
	for t in $(TESTS_SAN); do ASAN_OPTIONS=detect_leaks=0 ./$$t || exit 1; done

clean:
	rm -f $(OBJS) libvmsrt.a libvmsrt.so libvmsrt_core.a $(TESTS_SAN) $(TESTS_PLAIN)
	rm -rf test/syms

.PHONY: all test clean check-syms
